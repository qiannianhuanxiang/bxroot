/* SPDX-License-Identifier: MIT */
/* Exercise the production .cnt API in a private subdirectory of argv[1]. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>

#include "l2s-count.h"

#define COUNT_NAME "ref.cnt"
#define CANARY_NAME "unrelated"
#define OUT_SENTINEL UINT_MAX
#define MAX_COUNT 9999u

enum { CRASH_EXIT = 73, CHILD_TIMEOUT = 30 };

static const char *test_case = "fixture setup";
static char fixture[PATH_MAX], count_path[PATH_MAX], canary_path[PATH_MAX];
static struct stat parent_stat;
static pid_t active_workers[8];
static size_t active_worker_count;

static void forget_worker(pid_t pid)
{
    for (size_t i = 0; i < active_worker_count; ++i) {
        if (active_workers[i] == pid) {
            active_workers[i] = 0;
            return;
        }
    }
}

static void reap_workers(void)
{
    for (size_t i = 0; i < active_worker_count; ++i) {
        pid_t pid = active_workers[i];
        if (pid <= 0) continue;
        (void)kill(pid, SIGTERM);
        int status;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        active_workers[i] = 0;
    }
    active_worker_count = 0;
}

static _Noreturn void fail(int line, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static _Noreturn void fail(int line, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "FAIL l2s count safety [%s, line %d]: ", test_case, line);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    reap_workers();
    exit(EXIT_FAILURE);
}

#define CHECK(ok, ...) do { if (!(ok)) fail(__LINE__, __VA_ARGS__); } while (0)

static void join_path(char *out, size_t cap, const char *dir, const char *name)
{
    int n = snprintf(out, cap, "%s/%s", dir, name);
    CHECK(n >= 0 && (size_t)n < cap, "fixture path for %s is too long", name);
}

static void seed(const char *path, const char *bytes)
{
    size_t len = strlen(bytes);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL, "open %s for fixture write: %s", path, strerror(errno));
    CHECK(fwrite(bytes, 1, len, f) == len, "could not seed %s", path);
    CHECK(fclose(f) == 0, "close %s: %s", path, strerror(errno));
}

/* Compare the published bytes independently of the production reader. */
static void expect_bytes(const char *path, const char *want)
{
    char buf[32];
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL, "open %s for readback: %s", path, strerror(errno));
    size_t len = fread(buf, 1, sizeof(buf), f);
    CHECK(!ferror(f), "readback failed for %s", path);
    CHECK(fclose(f) == 0, "close %s: %s", path, strerror(errno));
    CHECK(len == strlen(want) && memcmp(buf, want, len) == 0,
          "%s: expected '%s', got '%.*s' (%zu bytes)",
          path, want, (int)len, buf, len);
}

static int same_inode(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

/* The canary must survive cleanup; only the crash may strand a temp. */
static void expect_entries(const struct stat *temp)
{
    DIR *dir = opendir(fixture);
    struct dirent *ent;
    unsigned int files = 0, temps = 0;
    CHECK(dir != NULL, "opendir %s: %s", fixture, strerror(errno));
    for (;;) {
        errno = 0;
        ent = readdir(dir);
        if (ent == NULL) {
            CHECK(errno == 0, "readdir %s: %s", fixture, strerror(errno));
            break;
        }
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        if (strcmp(ent->d_name, COUNT_NAME) == 0 ||
            strcmp(ent->d_name, CANARY_NAME) == 0) {
            ++files;
            continue;
        }
        struct stat st;
        CHECK(temp != NULL, "unexpected leftover entry: %s", ent->d_name);
        CHECK(fstatat(dirfd(dir), ent->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
              same_inode(&st, temp), "the short write did not target %s", ent->d_name);
        ++temps;
    }
    CHECK(closedir(dir) == 0, "closedir %s: %s", fixture, strerror(errno));
    CHECK(files == 2 && temps == (unsigned int)(temp != NULL),
          "expected count, canary and %d temp, found %u files and %u temps",
          temp != NULL, files, temps);
    expect_bytes(canary_path, "keep");
}

/* Match the fixed callback type; syscall itself is variadic. */
static long real_syscall(long nr, long a, long b, long c, long d, long e, long f)
{
    return syscall(nr, a, b, c, d, e, f);
}

enum fault {
    LOCK_FAILURE,
    EXISTING_WRITE_DENIED,
    EINTR_AND_SHORT,
    READ_EINTR_AND_SHORT,
    SHORT_THEN_ZERO,
    SHORT_THEN_ENOSPC,
    RENAME_FAILURE,
    TEMP_CLOSE_INTERRUPTED,
    EXIT_AFTER_SHORT,
};

static struct {
    enum fault mode;
    int locked_fd, written_fd;
    unsigned int parent_opens, locks, reads, writes, short_writes, renames, temp_closes;
} trace;

static void start_trace(enum fault mode)
{
    memset(&trace, 0, sizeof(trace));
    trace.mode = mode;
    trace.locked_fd = -1;
    trace.written_fd = -1;
}

static long injected_error(int err)
{
    errno = err;
    return -1;
}

static long fault_syscall(long nr, long a, long b, long c, long d, long e, long f)
{
    if (nr == SYS_openat) {
        if (trace.mode == EXISTING_WRITE_DENIED && a != AT_FDCWD &&
            (c & O_ACCMODE) == O_RDWR && strcmp((const char *)b, COUNT_NAME) == 0)
            return injected_error(EACCES);
        long fd = real_syscall(nr, a, b, c, d, e, f);
        int saved_errno = errno;
        struct stat st;
        if (fd >= 0 && fstat((int)fd, &st) == 0 && same_inode(&st, &parent_stat))
            ++trace.parent_opens;
        errno = saved_errno;
        return fd;
    }
    if (nr == SYS_flock && (b & LOCK_EX) != 0) {
        struct stat st;
        ++trace.locks;
        CHECK(trace.parent_opens > 0 && fstat((int)a, &st) == 0 &&
              same_inode(&st, &parent_stat), "LOCK_EX must target the opened parent");
        if (trace.mode == LOCK_FAILURE)
            return injected_error(EACCES);
        long rc = real_syscall(nr, a, b, c, d, e, f);
        if (rc == 0)
            trace.locked_fd = (int)a;
        return rc;
    }
    if (a == trace.locked_fd &&
        (nr == SYS_close || (nr == SYS_flock && (b & LOCK_UN) != 0)))
        trace.locked_fd = -1;

    if (nr == SYS_read && trace.mode == READ_EINTR_AND_SHORT) {
        ++trace.reads;
        if (trace.reads == 1)
            return injected_error(EINTR);
        if (trace.reads == 2 && c > 1)
            return real_syscall(nr, a, b, 1, d, e, f);
    }
    if (nr == SYS_close && a == trace.written_fd && trace.mode == TEMP_CLOSE_INTERRUPTED) {
        ++trace.temp_closes;
        if (trace.temp_closes == 1) {
            /* Linux consumes the descriptor even when close reports EINTR. */
            CHECK(real_syscall(nr, a, b, c, d, e, f) == 0, "close fixture failed");
            return injected_error(EINTR);
        }
        return injected_error(EBADF);
    }
    if (nr == SYS_write) {
        trace.written_fd = (int)a;
        ++trace.writes;
        CHECK(trace.locked_fd >= 0, "write attempted without acquiring the parent lock");
        CHECK(trace.writes <= 16, "write made no bounded progress");
        if (trace.mode == EINTR_AND_SHORT && trace.writes == 1)
            return injected_error(EINTR);
        if ((trace.mode == EINTR_AND_SHORT && trace.writes == 2) ||
            ((trace.mode == SHORT_THEN_ZERO || trace.mode == SHORT_THEN_ENOSPC ||
              trace.mode == EXIT_AFTER_SHORT) && trace.writes == 1)) {
            struct stat tmp;
            CHECK(c > 1, "fixture must exercise a positive short write (requested %ld)", c);
            long n = real_syscall(nr, a, b, 1, d, e, f);
            CHECK(n == 1, "the real partial write returned %ld", n);
            CHECK(fstat((int)a, &tmp) == 0 && S_ISREG(tmp.st_mode) && tmp.st_size == 1,
                  "partial write must reach a one-byte temporary file");
            expect_entries(&tmp);
            ++trace.short_writes;
            if (trace.mode == EXIT_AFTER_SHORT)
                _exit(CRASH_EXIT);  /* No close, unlink, or rename in the child. */
            return n;
        }
        if (trace.mode == SHORT_THEN_ZERO)
            return 0;
        if (trace.mode == SHORT_THEN_ENOSPC)
            return injected_error(ENOSPC);
    }
    if (nr == SYS_renameat) {
        ++trace.renames;
        CHECK(trace.locked_fd >= 0 && trace.writes > 0,
              "rename attempted before writing under the parent lock");
        if (trace.mode == RENAME_FAILURE) {
            /* Verify the completed temp actually exists before refusing commit. */
            struct stat tmp;
            CHECK(fstatat((int)a, (const char *)b, &tmp, AT_SYMLINK_NOFOLLOW) == 0 &&
                  S_ISREG(tmp.st_mode) && tmp.st_size > 0,
                  "rename must publish a completed temporary file");
            expect_entries(&tmp);
            return injected_error(EACCES);
        }
    }
    return real_syscall(nr, a, b, c, d, e, f);
}

static size_t read_count(char *buf, size_t cap)
{
    size_t len = (size_t)-1;
    memset(buf, 'x', cap);
    int rc = l2s_count_read_small(real_syscall, count_path, buf, cap, &len);
    CHECK(rc == 0, "read_small returned %d", rc);
    CHECK(len > 0 && len < cap && buf[len] == '\0',
          "read_small did not return a nonempty, NUL-terminated count (len %zu)", len);
    return len;
}

static void expect_count(unsigned int expected)
{
    char buf[32];
    size_t len = read_count(buf, sizeof(buf));
    unsigned int value = 0;
    for (size_t i = 0; i < len; ++i) {
        CHECK(buf[i] >= '0' && buf[i] <= '9', "count '%.*s' is not decimal", (int)len, buf);
        value = value * 10 + (unsigned int)(buf[i] - '0');
        CHECK(value <= MAX_COUNT, "count '%s' exceeds %u", buf, MAX_COUNT);
    }
    CHECK(value == expected, "published count %u, expected %u", value, expected);
}

static void test_faults(void)
{
    static const struct {
        enum fault mode;
        const char *name;
        int expected;
    } cases[] = {
        { LOCK_FAILURE, "lock failure", -EACCES },
        { EXISTING_WRITE_DENIED, "existing count is not writable", -EACCES },
        { EINTR_AND_SHORT, "EINTR followed by a short write", 0 },
        { SHORT_THEN_ZERO, "zero after a short write", -EIO },
        { SHORT_THEN_ENOSPC, "ENOSPC after a short write", -ENOSPC },
        { RENAME_FAILURE, "rename failure", -EACCES },
        { TEMP_CLOSE_INTERRUPTED, "EINTR closing the completed temporary file", -EINTR },
    };
    for (int update = 0; update <= 1; ++update) {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            char label[80];
            snprintf(label, sizeof(label), "%s: %s", update ? "update" : "initial write",
                     cases[i].name);
            test_case = label;
            seed(count_path, "0012");
            start_trace(cases[i].mode);
            unsigned int out = OUT_SENTINEL;
            int rc = update ? l2s_count_update_small(fault_syscall, count_path, +1, &out)
                            : l2s_count_write_small(fault_syscall, count_path, "856", 3);
            CHECK(rc == cases[i].expected, "returned %d, expected %d", rc, cases[i].expected);
            CHECK(trace.locks > 0, "never attempted to lock the parent");
            if (cases[i].mode == LOCK_FAILURE || cases[i].mode == EXISTING_WRITE_DENIED) {
                CHECK(trace.writes == 0 && trace.renames == 0,
                      "after access failure: %u writes, %u renames", trace.writes, trace.renames);
            } else if (cases[i].mode == RENAME_FAILURE) {
                CHECK(trace.renames > 0, "rename fault was not reached");
            } else if (cases[i].mode == TEMP_CLOSE_INTERRUPTED) {
                CHECK(trace.temp_closes == 1 && trace.renames == 0,
                      "interrupted close must not be retried or followed by rename");
            } else {
                CHECK(trace.short_writes == 1 && trace.writes >= (rc == 0 ? 3u : 2u),
                      "short-write sequence not reached: %u writes, %u short",
                      trace.writes, trace.short_writes);
                CHECK((trace.renames > 0) == (rc == 0), "unexpected rename count %u", trace.renames);
            }
            if (update)
                CHECK(out == (rc == 0 ? 13u : OUT_SENTINEL), "unexpected *out = %u", out);
            if (rc != 0)
                expect_bytes(count_path, "0012");
            else if (update)
                expect_count(13);
            else
                expect_bytes(count_path, "856");
            expect_entries(NULL);
        }
    }
    test_case = "fault tests completed";
}

static void update_ok(int delta, unsigned int expected)
{
    unsigned int out = OUT_SENTINEL;
    int rc = l2s_count_update_small(real_syscall, count_path, delta, &out);
    CHECK(rc == 0 && out == expected, "delta %d returned %d, *out %u, expected %u",
          delta, rc, out, expected);
    expect_count(expected);
}

static void expect_read_token(const char *want)
{
    char buf[32];
    size_t len = read_count(buf, sizeof(buf));
    CHECK(len == strlen(want) && memcmp(buf, want, len) == 0,
          "read_small returned '%s' (%zu bytes), expected '%s'", buf, len, want);
}

static void read_rejected(const char *path, int expected)
{
    char buf[] = "unchanged";
    size_t len = (size_t)-1;
    int rc = l2s_count_read_small(real_syscall, path, buf, sizeof(buf), &len);
    CHECK(rc == expected && len == (size_t)-1 && memcmp(buf, "unchanged", sizeof(buf)) == 0,
          "read_small returned %d (expected %d) or changed outputs on failure", rc, expected);
}

static void update_rejected(const char *path, int delta, int expected)
{
    unsigned int out = OUT_SENTINEL;
    int rc = l2s_count_update_small(real_syscall, path, delta, &out);
    CHECK(rc == expected && out == OUT_SENTINEL,
          "delta %d returned %d and *out %u; expected %d with *out intact",
          delta, rc, out, expected);
}

static void test_read_boundaries(void)
{
    char buf[8];
    size_t len = 0x1234;

    test_case = "read output capacity boundary";
    seed(count_path, "1234");
    memset(buf, 'Q', sizeof(buf));
    int rc = l2s_count_read_small(real_syscall, count_path, buf, 4, &len);
    CHECK(rc == -ENOSPC && len == 0x1234 &&
          memcmp(buf, "QQQQQQQQ", sizeof(buf)) == 0,
          "cap equal to digit count must fail without changing outputs");
    rc = l2s_count_read_small(real_syscall, count_path, buf, 5, &len);
    CHECK(rc == 0 && len == 4 && memcmp(buf, "1234\0", 5) == 0,
          "cap one larger than digit count must succeed and terminate");

    test_case = "interrupted read followed by a short positive read";
    seed(count_path, " 1234\n");
    start_trace(READ_EINTR_AND_SHORT);
    rc = l2s_count_read_small(fault_syscall, count_path, buf, sizeof(buf), &len);
    CHECK(rc == 0 && len == 4 && memcmp(buf, "1234\0", 5) == 0 && trace.reads == 4,
          "read_small did not reconstruct the count through EINTR, partial read and EOF");
    expect_bytes(count_path, " 1234\n");

    test_case = "31-byte valid count token";
    char token31[32];
    memset(token31, '0', 27);
    memcpy(token31 + 27, "9999", 4);
    token31[31] = '\0';
    seed(count_path, token31);
    expect_read_token(token31);

    test_case = "32-byte count token rejected";
    char token32[33];
    memset(token32, '0', 28);
    memcpy(token32 + 28, "9999", 4);
    token32[32] = '\0';
    seed(count_path, token32);
    read_rejected(count_path, -EIO);

    test_case = "malformed byte after long zero prefix";
    memset(token31, '0', 27);
    memcpy(token31 + 27, "999x", 4);
    token31[31] = '\0';
    seed(count_path, token31);
    read_rejected(count_path, -EIO);
}

static void test_special_entries(void)
{
    struct stat st;

    test_case = "symlink sidecar rejected without following";
    CHECK(unlink(count_path) == 0 || errno == ENOENT, "remove count fixture: %s", strerror(errno));
    CHECK(symlink("unrelated", count_path) == 0, "create sidecar symlink: %s", strerror(errno));
    read_rejected(count_path, -EIO);
    update_rejected(count_path, +1, -EIO);
    CHECK(l2s_count_write_small(real_syscall, count_path, "4", 1) == -EIO,
          "write_small followed/replaced sidecar symlink");
    CHECK(lstat(count_path, &st) == 0 && S_ISLNK(st.st_mode),
          "sidecar symlink was replaced");
    expect_bytes(canary_path, "keep");
    CHECK(unlink(count_path) == 0, "remove sidecar symlink: %s", strerror(errno));

    test_case = "FIFO sidecar rejected without blocking";
    CHECK(mkfifo(count_path, 0600) == 0, "create sidecar FIFO: %s", strerror(errno));
    read_rejected(count_path, -EIO);
    update_rejected(count_path, +1, -EIO);
    CHECK(l2s_count_write_small(real_syscall, count_path, "4", 1) == -EIO,
          "write_small accepted sidecar FIFO");
    CHECK(lstat(count_path, &st) == 0 && S_ISFIFO(st.st_mode),
          "sidecar FIFO was replaced");
    CHECK(unlink(count_path) == 0, "remove sidecar FIFO: %s", strerror(errno));

    test_case = "directory sidecar rejected without replacement";
    CHECK(mkdir(count_path, 0700) == 0, "create sidecar directory: %s", strerror(errno));
    read_rejected(count_path, -EIO);
    update_rejected(count_path, +1, -EIO);
    CHECK(l2s_count_write_small(real_syscall, count_path, "4", 1) == -EIO,
          "write_small accepted sidecar directory");
    CHECK(lstat(count_path, &st) == 0 && S_ISDIR(st.st_mode),
          "sidecar directory was replaced");
    CHECK(rmdir(count_path) == 0, "remove sidecar directory: %s", strerror(errno));
}

static void test_count_values(void)
{
    static const struct {
        const char *name, *bytes;
        int delta, error;
    } bad[] = {
        { "invalid count", "1x2", +1, -EIO },
        { "empty count", "", +1, -EIO },
        { "stored count above 9999", "10000", -1, -ERANGE },
    };
    test_case = "legacy decimal";
    seed(count_path, "37");
    expect_read_token("37");
    update_ok(+1, 38);
    test_case = "legacy edge spaces and zero padding";
    seed(count_path, " 0009\n");
    expect_read_token("0009");
    update_ok(+1, 10);

    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        test_case = bad[i].name;
        seed(count_path, bad[i].bytes);
        read_rejected(count_path, bad[i].error);
        update_rejected(count_path, bad[i].delta, bad[i].error);
        expect_bytes(count_path, bad[i].bytes);
    }

    test_case = "write rejects malformed and over-limit input before locking";
    static const struct { const char *text; size_t len; int error; } bad_writes[] = {
        { "1x", 2, -EIO }, { "10000", 5, -ERANGE },
    };
    for (size_t i = 0; i < sizeof(bad_writes) / sizeof(bad_writes[0]); ++i) {
        seed(count_path, "12");
        start_trace(EINTR_AND_SHORT);
        int rc = l2s_count_write_small(fault_syscall, count_path,
                                       bad_writes[i].text, bad_writes[i].len);
        CHECK(rc == bad_writes[i].error && trace.parent_opens == 0 &&
              trace.locks == 0 && trace.writes == 0 && trace.renames == 0,
              "invalid write returned %d and touched storage", rc);
        expect_bytes(count_path, "12");
    }

    test_case = "missing count";
    char missing[PATH_MAX];
    join_path(missing, sizeof(missing), fixture, "missing.cnt");
    read_rejected(missing, -ENOENT);
    update_rejected(missing, +1, -ENOENT);
    struct stat st;
    errno = 0;
    CHECK(lstat(missing, &st) == -1 && errno == ENOENT, "update created a missing count");

    test_case = "9999 nlink cap";
    seed(count_path, "9998");
    update_ok(+1, MAX_COUNT);
    update_rejected(count_path, +1, -EMLINK);
    expect_bytes(count_path, "9999");

    test_case = "zero cannot be resurrected";
    seed(count_path, "1");
    update_ok(-1, 0);
    update_rejected(count_path, +1, -ENOENT);
    expect_bytes(count_path, "0");
    seed(count_path, "0000");
    update_rejected(count_path, +1, -ENOENT);
    expect_bytes(count_path, "0000");
    update_rejected(count_path, 0, -ENOENT);
    expect_bytes(count_path, "0000");

    test_case = "underflow preserves outputs and contents";
    seed(count_path, "2");
    update_rejected(count_path, -3, -ERANGE);
    expect_bytes(count_path, "2");
    update_rejected(count_path, INT_MIN, -ERANGE);
    expect_bytes(count_path, "2");
    update_rejected(count_path, INT_MAX, -EMLINK);
    expect_bytes(count_path, "2");

    test_case = "zero delta preserves inode and bytes";
    seed(count_path, "0002");
    struct stat before, after;
    CHECK(stat(count_path, &before) == 0, "stat before no-op update: %s", strerror(errno));
    update_ok(0, 2);
    CHECK(stat(count_path, &after) == 0 && same_inode(&before, &after),
          "zero delta replaced the count inode");
    expect_bytes(count_path, "0002");
    expect_entries(NULL);
}

static ssize_t read_retry(int fd, void *buf, size_t len)
{
    ssize_t n;
    do {
        n = read(fd, buf, len);
    } while (n < 0 && errno == EINTR);
    return n;
}

static int child_status(pid_t pid)
{
    int status;
    pid_t got;
    do {
        got = waitpid(pid, &status, 0);
    } while (got < 0 && errno == EINTR);
    CHECK(got == pid, "waitpid %ld: %s", (long)pid, strerror(errno));
    return status;
}

static void test_concurrent(void)
{
    enum { WORKERS = 4, ROUNDS = 32, START = 12, TOTAL = WORKERS * ROUNDS };
    pid_t pids[WORKERS];
    int gate[2], reports[2], started = 0, fork_error = 0, failed = 0;
    unsigned int results[TOTAL];
    unsigned char seen[TOTAL] = {0};
    size_t received = 0;

    test_case = "four concurrent +1 writers";
    seed(count_path, "12");
    /* Pin the original inode so the filesystem cannot reuse its number. */
    int oldfd = open(count_path, O_RDONLY);
    CHECK(oldfd >= 0, "open original count: %s", strerror(errno));
    CHECK(pipe(gate) == 0 && pipe(reports) == 0, "pipe: %s", strerror(errno));
    for (; started < WORKERS; ++started) {
        pid_t pid = fork();
        if (pid < 0) {
            fork_error = errno;
            break;
        }
        if (pid == 0) {
            char ignored;
            unsigned int updates[ROUNDS];
            close(gate[1]);
            close(reports[0]);
            close(oldfd);
            alarm(CHILD_TIMEOUT);
            /* All workers wait for the parent to close the start gate. */
            if (read_retry(gate[0], &ignored, 1) != 0)
                _exit(2);
            close(gate[0]);
            for (int i = 0; i < ROUNDS; ++i) {
                updates[i] = OUT_SENTINEL;
                int rc = l2s_count_update_small(real_syscall, count_path, +1, &updates[i]);
                if (rc != 0 || updates[i] <= START || updates[i] > START + TOTAL) {
                    dprintf(STDERR_FILENO, "worker %d round %d: rc=%d out=%u\n",
                            started, i, rc, updates[i]);
                    _exit(3);
                }
            }
            /* One atomic pipe write per worker. */
            _Static_assert(sizeof(updates) <= _POSIX_PIPE_BUF, "worker report exceeds PIPE_BUF");
            ssize_t n;
            do {
                n = write(reports[1], updates, sizeof(updates));
            } while (n < 0 && errno == EINTR);
            _exit(n == (ssize_t)sizeof(updates) ? 0 : 4);
        }
        pids[started] = pid;
        active_workers[active_worker_count++] = pid;
    }
    close(gate[0]);
    close(gate[1]);
    close(reports[1]);
    while (received < sizeof(results)) {
        ssize_t n = read_retry(reports[0], (char *)results + received, sizeof(results) - received);
        if (n <= 0)
            break;
        received += (size_t)n;
    }
    close(reports[0]);
    for (int i = 0; i < started; ++i) {
        int status = child_status(pids[i]);
        forget_worker(pids[i]);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "worker %d (pid %ld) wait status 0x%x\n",
                    i, (long)pids[i], (unsigned int)status);
            ++failed;
        }
    }
    CHECK(started == WORKERS, "forked only %d of %d workers: %s",
          started, WORKERS, strerror(fork_error));
    CHECK(failed == 0 && received == sizeof(results),
          "%d worker failures; received %zu of %zu report bytes", failed, received, sizeof(results));
    for (size_t i = 0; i < TOTAL; ++i) {
        unsigned int value = results[i];
        CHECK(value > START && value <= START + TOTAL, "out-of-range update result %u", value);
        CHECK(!seen[value - START - 1], "duplicate update result %u", value);
        seen[value - START - 1] = 1;
    }
    expect_count(START + TOTAL);
    struct stat old, now;
    CHECK(fstat(oldfd, &old) == 0 && stat(count_path, &now) == 0,
          "stat original/published count: %s", strerror(errno));
    CHECK(!same_inode(&old, &now), "updates did not replace the published inode");
    char old_bytes[3] = {0};
    CHECK(pread(oldfd, old_bytes, 2, 0) == 2 && memcmp(old_bytes, "12", 2) == 0,
          "atomic publication changed the already-open original inode");
    CHECK(close(oldfd) == 0, "close original inode: %s", strerror(errno));
    expect_entries(NULL);
}

static void test_crash(void)
{
    test_case = "child exits after partial write but before commit";
    seed(count_path, "0012");
    start_trace(EXIT_AFTER_SHORT);
    pid_t pid = fork();
    CHECK(pid >= 0, "fork for interrupted publication: %s", strerror(errno));
    if (pid == 0) {
        unsigned int out = OUT_SENTINEL;
        alarm(CHILD_TIMEOUT);
        int rc = l2s_count_update_small(fault_syscall, count_path, +1, &out);
        dprintf(STDERR_FILENO, "crash injection was not reached: rc=%d out=%u\n", rc, out);
        _exit(5);
    }
    int status = child_status(pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == CRASH_EXIT,
          "child did not exit from the partial write (wait status 0x%x)", (unsigned int)status);
    expect_bytes(count_path, "0012");
    char buf[32];
    CHECK(read_count(buf, sizeof(buf)) == 4 && memcmp(buf, "0012", 4) == 0,
          "read_small did not return the original bytes after the child exited");
    /* The runner owns teardown, including the uncommitted temporary entry. */
}

int main(int argc, char **argv)
{
    struct stat root;
    CHECK(argc == 2, "usage: %s PRIVATE_FIXTURE_DIRECTORY", argv[0]);
    CHECK(argv[1][0] != '\0' && stat(argv[1], &root) == 0 && S_ISDIR(root.st_mode),
          "fixture root must be an existing directory: %s", argv[1]);
    join_path(fixture, sizeof(fixture), argv[1], "l2s-count-XXXXXX");
    CHECK(mkdtemp(fixture) != NULL, "mkdtemp %s: %s", fixture, strerror(errno));
    CHECK(stat(fixture, &parent_stat) == 0, "stat %s: %s", fixture, strerror(errno));
    join_path(count_path, sizeof(count_path), fixture, COUNT_NAME);
    join_path(canary_path, sizeof(canary_path), fixture, CANARY_NAME);
    seed(canary_path, "keep");

    test_faults();
    test_read_boundaries();
    test_special_entries();
    test_count_values();
    test_concurrent();
    test_crash();
    puts("RESULT: PASS l2s count safety");
    return EXIT_SUCCESS;
}
