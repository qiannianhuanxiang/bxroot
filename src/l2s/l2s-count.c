/* SPDX-License-Identifier: MIT */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "l2s-count.h"
#include "l2s.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>

/* Keep the digit token usable by the runtime's 32-byte read_small buffer. */
#define COUNT_TEXT_MAX 31u
#define COUNT_TMP_PREFIX ".l2s-count-tmp-"
#define COUNT_TMP_ATTEMPTS 256u

static long call_retry(l2s_count_syscall_fn call, long nr, long a0, long a1,
                       long a2, long a3, long a4, long a5)
{
    long rc;

    do {
        rc = call(nr, a0, a1, a2, a3, a4, a5);
    } while (rc == -1 && errno == EINTR);
    return rc;
}

static long open_parent(l2s_count_syscall_fn call, const char *path,
                        const char **base)
{
    char parent[L2S_PATH_MAX];
    const char *slash;
    size_t len = strnlen(path, sizeof(parent));
    long fd;

    if (len == sizeof(parent))
        return -ENAMETOOLONG;
    if (len == 0)
        return -ENOENT;
    slash = strrchr(path, '/');
    *base = slash != NULL ? slash + 1 : path;
    if (**base == '\0' || strcmp(*base, ".") == 0 || strcmp(*base, "..") == 0)
        return -EINVAL;

    if (slash == NULL) {
        memcpy(parent, ".", 2);
    } else {
        /* Keep the last slash (also handles a root parent and repeated '/'). */
        len = (size_t)(slash - path) + 1;
        memcpy(parent, path, len);
        parent[len] = '\0';
    }
    fd = call_retry(call, SYS_openat, AT_FDCWD, (long)parent,
                    O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
    return fd < 0 ? -errno : fd;
}

static int close_status(l2s_count_syscall_fn call, long fd, int rc)
{
    /* On Linux, retrying close after EINTR can close an unrelated reused fd. */
    if (call(SYS_close, fd, 0, 0, 0, 0, 0) < 0 && rc == 0)
        return -errno;
    return rc;
}

static int regular_entry(l2s_count_syscall_fn call, long dirfd, const char *base)
{
    struct stat st;

    if (call_retry(call, SYS_newfstatat, dirfd, (long)base, (long)&st,
                   AT_SYMLINK_NOFOLLOW, 0, 0) < 0)
        return -errno;
    return S_ISREG(st.st_mode) ? 0 : -EIO;
}

static long open_regular(l2s_count_syscall_fn call, long dirfd, const char *base,
                         int access)
{
    struct stat st;
    /* Reject existing special files before open, and check the opened fd too. */
    int rc = regular_entry(call, dirfd, base);
    if (rc != 0)
        return rc;
    long fd = call_retry(call, SYS_openat, dirfd, (long)base,
                         access | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW, 0, 0, 0);
    if (fd < 0)
        return -errno;
    if (call_retry(call, SYS_fstat, fd, (long)&st, 0, 0, 0, 0) < 0)
        return close_status(call, fd, -errno);
    if (!S_ISREG(st.st_mode))
        return close_status(call, fd, -EIO);
    return fd;
}

/* Read to EOF, or far enough to prove the count exceeds the on-disk limit. */
static int read_at(l2s_count_syscall_fn call, long dirfd, const char *base,
                   char *buf, size_t *len, int access)
{
    size_t used = 0;
    long fd = open_regular(call, dirfd, base, access);
    int rc = 0;

    if (fd < 0)
        return (int)fd;
    for (;;) {
        size_t room = COUNT_TEXT_MAX + 1 - used;
        long n = call_retry(call, SYS_read, fd, (long)(buf + used),
                            (long)room, 0, 0, 0);
        if (n < 0) {
            rc = -errno;
            break;
        }
        if (n == 0)
            break;
        if ((size_t)n >= room) {
            rc = -EIO;
            break;
        }
        used += (size_t)n;
    }
    rc = close_status(call, fd, rc);
    if (rc == 0)
        *len = used;
    return rc;
}

static int edge_space(char c)
{
    /* Older update accepted space and newline anywhere, even between digits.
     * Keep only edge whitespace compatible, never interpret split digits. */
    return c == ' ' || c == '\n';
}

static int parse_count(const char *text, size_t len, const char **digits,
                       size_t *ndigits, unsigned int *value)
{
    unsigned int v = 0;
    size_t i;

    if (len > COUNT_TEXT_MAX)
        return -EIO;
    while (len != 0 && edge_space(*text)) {
        ++text;
        --len;
    }
    while (len != 0 && edge_space(text[len - 1]))
        --len;
    if (len == 0)
        return -EIO;
    for (i = 0; i < len; ++i) {
        if (text[i] < '0' || text[i] > '9')
            return -EIO;
        /* Saturate the arithmetic after the first out-of-range digit, but
         * still detect malformed text instead of classifying it by a prefix. */
        if (v <= L2S_NLINK_MAX)
            v = 10 * v + (unsigned int)(text[i] - '0');
    }
    if (v > L2S_NLINK_MAX)
        return -ERANGE;
    if (digits != NULL)
        *digits = text;
    if (ndigits != NULL)
        *ndigits = len;
    if (value != NULL)
        *value = v;
    return 0;
}

static int writer_lock(l2s_count_syscall_fn call, long dirfd)
{
    if (call_retry(call, SYS_flock, dirfd, LOCK_EX, 0, 0, 0, 0) < 0)
        return -errno;
    return 0;
}

static void writer_done(l2s_count_syscall_fn call, long dirfd, int locked)
{
    /* flock is associated with the open file description. A concurrent fork
     * may have kept a reference, so close alone is not sufficient. If the
     * owner crashes before unlock, the child can hold the lock until it closes
     * or execs. An unlock error can't undo a successful rename; close is the
     * best available cleanup. */
    if (locked)
        (void)call_retry(call, SYS_flock, dirfd, LOCK_UN, 0, 0, 0, 0);
    (void)call(SYS_close, dirfd, 0, 0, 0, 0, 0);
}

/* Uniqueness within the directory comes from holding the parent lock and
 * using O_EXCL, not from a random source. Walk a bounded set of short names
 * to skip leftovers or collisions. No globbing/unlinking other temp entries. */
static int publish_at(l2s_count_syscall_fn call, long dirfd, const char *base,
                      const char *buf, size_t len)
{
    static const char hex[] = "0123456789abcdef";
    char temp[] = COUNT_TMP_PREFIX "00";
    unsigned int i;
    size_t used = 0;
    long fd = -1;
    int rc = 0;

    for (i = 0; i < COUNT_TMP_ATTEMPTS; ++i) {
        temp[sizeof(COUNT_TMP_PREFIX) - 1] = hex[i >> 4];
        temp[sizeof(COUNT_TMP_PREFIX)] = hex[i & 15u];
        if (strcmp(temp, base) == 0)
            continue; /* Never expose a not-yet-published count at base. */
        fd = call_retry(call, SYS_openat, dirfd, (long)temp,
                        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600, 0, 0);
        if (fd >= 0)
            break;
        if (errno != EEXIST)
            return -errno;
    }
    if (fd < 0)
        return -EEXIST;

    while (used < len) {
        long n = call_retry(call, SYS_write, fd, (long)(buf + used),
                            (long)(len - used), 0, 0, 0);
        if (n < 0) {
            rc = -errno;
            break;
        }
        if (n == 0 || (size_t)n > len - used) {
            rc = -EIO;
            break;
        }
        used += (size_t)n;
    }
    rc = close_status(call, fd, rc);
    if (rc == 0) {
        if (call(SYS_renameat, dirfd, (long)temp, dirfd, (long)base, 0, 0) == 0)
            return 0;
        rc = -errno;
    }

    /* A failed pre-commit operation leaves the old sidecar untouched. On a
     * cleanup error (or process death before rename), our temp may remain. */
    (void)call_retry(call, SYS_unlinkat, dirfd, (long)temp, 0, 0, 0, 0);
    return rc;
}

int l2s_count_read_small(l2s_count_syscall_fn call, const char *path, char *buf,
                         size_t cap, size_t *len)
{
    char text[COUNT_TEXT_MAX + 1];
    const char *base, *digits;
    size_t n, ndigits;
    long dirfd;
    int rc;

    if (call == NULL || path == NULL || buf == NULL || cap == 0)
        return -EINVAL;
    dirfd = open_parent(call, path, &base);
    if (dirfd < 0)
        return (int)dirfd;
    rc = close_status(call, dirfd, read_at(call, dirfd, base, text, &n, O_RDONLY));
    if (rc != 0)
        return rc;
    rc = parse_count(text, n, &digits, &ndigits, NULL);
    if (rc != 0)
        return rc;
    if (ndigits >= cap)
        return -ENOSPC;
    memcpy(buf, digits, ndigits);
    buf[ndigits] = '\0';
    if (len != NULL)
        *len = ndigits;
    return 0;
}

int l2s_count_write_small(l2s_count_syscall_fn call, const char *path,
                          const char *buf, size_t len)
{
    const char *base;
    long dirfd, existing;
    int rc;

    if (call == NULL || path == NULL || buf == NULL)
        return -EINVAL;
    rc = parse_count(buf, len, NULL, NULL, NULL);
    if (rc != 0)
        return rc;
    dirfd = open_parent(call, path, &base);
    if (dirfd < 0)
        return (int)dirfd;
    rc = writer_lock(call, dirfd);
    if (rc != 0) {
        writer_done(call, dirfd, 0);
        return rc;
    }
    /* Preserve the access check of the old O_RDWR writer even though the
     * eventual rename only requires permission on the parent directory. */
    existing = open_regular(call, dirfd, base, O_RDWR);
    if (existing >= 0)
        rc = close_status(call, existing, 0);
    else
        rc = existing == -ENOENT ? 0 : (int)existing;
    if (rc == 0)
        rc = publish_at(call, dirfd, base, buf, len);
    writer_done(call, dirfd, 1);
    return rc;
}

int l2s_count_update_small(l2s_count_syscall_fn call, const char *path, int delta,
                           unsigned int *out_value)
{
    char text[COUNT_TEXT_MAX + 1];
    const char *base;
    size_t n;
    unsigned int old, next;
    long dirfd;
    int rc;

    if (call == NULL || path == NULL || out_value == NULL)
        return -EINVAL;
    dirfd = open_parent(call, path, &base);
    if (dirfd < 0)
        return (int)dirfd;
    rc = writer_lock(call, dirfd);
    if (rc != 0) {
        writer_done(call, dirfd, 0);
        return rc;
    }
    rc = read_at(call, dirfd, base, text, &n, O_RDWR);
    if (rc != 0)
        goto done;
    rc = parse_count(text, n, NULL, NULL, &old);
    if (rc != 0)
        goto done;
    if (delta < -(int)old) {
        rc = -ERANGE;
        goto done;
    }
    if (old == 0) {
        rc = -ENOENT;
        goto done;
    }
    if (delta > (int)(L2S_NLINK_MAX - old)) {
        rc = -EMLINK;
        goto done;
    }
    next = (unsigned int)((int)old + delta);
    if (delta != 0) {
        char out[L2S_DIGITS];
        char *end = out + sizeof(out);
        char *p = end;
        unsigned int v = next;
        do {
            *--p = (char)('0' + v % 10);
            v /= 10;
        } while (v != 0);
        rc = publish_at(call, dirfd, base, p, (size_t)(end - p));
    }
    if (rc == 0)
        *out_value = next;
done:
    writer_done(call, dirfd, 1);
    return rc;
}
