/* SPDX-License-Identifier: MIT */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "l2s-transaction.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define LOCK_NAME ".bxroot-l2s-transactions.lock"
#define DIR_MAX 4096

#ifndef BXROOT_L2S_FLOCK
#define BXROOT_L2S_FLOCK(fd, op) syscall(SYS_flock, (fd), (op))
#endif

static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static int configured;
static int ready;
static int anchor_fd = -1;
static dev_t anchor_dev;
static ino_t anchor_ino;
static dev_t lock_dev;
static ino_t lock_ino;
static int lock_identity_set;
/* Keep the inode alive without sharing the open description that owns flock. */
static int lock_identity_fd = -1;
static char anchor_path[DIR_MAX];
static __thread unsigned depth;
static __thread int held_fd = -1;
static __thread int busy;
static __thread int fork_reentered_transaction;

static void fork_prepare(void)
{
    /* pthread_atfork cannot fail fork. If the same thread forks from inside a
     * transaction (usually via a signal handler), let the parent continue and
     * make that unsafe child fail closed instead of self-deadlocking here. */
    if (busy || depth != 0) {
        fork_reentered_transaction = 1;
        return;
    }
    (void)pthread_mutex_lock(&gate);
}

static void fork_parent(void)
{
    if (fork_reentered_transaction) {
        fork_reentered_transaction = 0;
        return;
    }
    (void)pthread_mutex_unlock(&gate);
}

static void fork_child(void)
{
    if (fork_reentered_transaction) {
        int fd = held_fd;
        held_fd = -1;
        depth = 0;
        busy = 0;
        if (fd >= 0)
            (void)syscall(SYS_close, fd); /* never LOCK_UN the parent's OFD */
        (void)syscall(SYS_exit_group, 127);
        _exit(127);
    }
    /* prepare waited for every other-thread transaction to close its fd. */
    depth = 0;
    held_fd = -1;
    busy = 0;
    pthread_mutex_t fresh = PTHREAD_MUTEX_INITIALIZER;
    memcpy(&gate, &fresh, sizeof(fresh));
}

static int lock_inode_still_named(void)
{
    struct stat held, named;
    long fd;

    if (anchor_fd < 0 || fstat(anchor_fd, &held) != 0 ||
        held.st_dev != anchor_dev || held.st_ino != anchor_ino ||
        !S_ISDIR(held.st_mode) || (held.st_mode & 0077) != 0 ||
        held.st_uid != geteuid())
        return 0;
    fd = syscall(SYS_openat, AT_FDCWD, anchor_path,
                 O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW, 0);
    if (fd < 0)
        return 0;
    int ok = fstat((int)fd, &named) == 0 && S_ISDIR(named.st_mode) &&
             named.st_dev == anchor_dev && named.st_ino == anchor_ino &&
             (named.st_mode & 0077) == 0 && named.st_uid == geteuid();
    (void)syscall(SYS_close, (int)fd);
    return ok;
}

int bxroot_l2s_transaction_configure(const char *dir)
{
    struct stat st;
    long fd;
    int r;

    if (dir == NULL)
        return 0;
    if (dir[0] != '/')
        return -EINVAL; /* The anchor must not drift with a later chdir. */
    if (configured) {
        if (strcmp(anchor_path, dir) != 0)
            return -EBUSY;
        return ready ? 0 : -EIO;
    }
    configured = 1;
    size_t n = strnlen(dir, sizeof(anchor_path));
    if (n == 0 || n >= sizeof(anchor_path))
        return -ENAMETOOLONG;
    memcpy(anchor_path, dir, n + 1);
    fd = syscall(SYS_openat, AT_FDCWD, dir,
                 O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW, 0);
    if (fd < 0)
        return -errno;
    if (fstat((int)fd, &st) != 0) {
        r = -errno;
        (void)syscall(SYS_close, (int)fd);
        return r;
    }
    if (!S_ISDIR(st.st_mode) || (st.st_mode & 0077) != 0 ||
        st.st_uid != geteuid()) {
        (void)syscall(SYS_close, (int)fd);
        return -EACCES;
    }
    anchor_fd = (int)fd;
    anchor_dev = st.st_dev;
    anchor_ino = st.st_ino;
    r = pthread_atfork(fork_prepare, fork_parent, fork_child);
    if (r != 0) {
        (void)syscall(SYS_close, anchor_fd);
        anchor_fd = -1;
        return -r;
    }
    ready = 1;
    return 0;
}

int bxroot_l2s_transaction_lock(void)
{
    struct stat st, named;
    long fd;
    int r;

    if (!configured)
        return 0;
    if (!ready || !lock_inode_still_named())
        return -EIO;
    if (busy || depth != 0)
        return -EDEADLK;
    /* Publish same-thread reentry state before any blocking lock call so a
     * signal handler cannot wait forever on a mutex held by its own thread. */
    busy = 1;
    r = pthread_mutex_lock(&gate);
    if (r != 0) {
        busy = 0;
        return -r;
    }
    fd = syscall(SYS_openat, anchor_fd, LOCK_NAME,
                 O_RDWR | O_CLOEXEC | O_NOFOLLOW |
                     (lock_identity_set ? 0 : O_CREAT), 0600);
    if (fd < 0) {
        r = (lock_identity_set && errno == ENOENT) ? -EIO : -errno;
        goto fail_gate;
    }
    if (fstat((int)fd, &st) != 0) {
        r = -errno;
        (void)syscall(SYS_close, (int)fd);
        goto fail_gate;
    }
    if (syscall(SYS_newfstatat, anchor_fd, LOCK_NAME, &named,
                AT_SYMLINK_NOFOLLOW) != 0 ||
        named.st_dev != st.st_dev || named.st_ino != st.st_ino) {
        r = -EIO; /* opened fd no longer names the persistent lock path */
        (void)syscall(SYS_close, (int)fd);
        goto fail_gate;
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0077) != 0) {
        r = -EACCES;
        (void)syscall(SYS_close, (int)fd);
        goto fail_gate;
    }
    if (lock_identity_set &&
        (fstat(lock_identity_fd, &named) != 0 ||
         named.st_dev != lock_dev || named.st_ino != lock_ino ||
         st.st_dev != lock_dev || st.st_ino != lock_ino)) {
        r = -EIO; /* the persistent lock path was replaced */
        (void)syscall(SYS_close, (int)fd);
        goto fail_gate;
    }
    do {
        r = (int)BXROOT_L2S_FLOCK((int)fd, LOCK_EX);
    } while (r < 0 && errno == EINTR);
    if (r < 0) {
        r = -errno;
        (void)syscall(SYS_close, (int)fd);
        goto fail_gate;
    }
    /* The wait can outlive the observations made before flock. Recheck
     * the store and the named lock before handing the transaction to callers. */
    if (!lock_inode_still_named() ||
        syscall(SYS_newfstatat, anchor_fd, LOCK_NAME, &named,
                AT_SYMLINK_NOFOLLOW) != 0 ||
        named.st_dev != st.st_dev || named.st_ino != st.st_ino ||
        !S_ISREG(named.st_mode) || named.st_uid != geteuid() ||
        (named.st_mode & 0077) != 0) {
        r = -EIO;
        (void)syscall(SYS_close, (int)fd); /* closing releases this flock */
        goto fail_gate;
    }
    /* Pin the identity only once an acquisition has succeeded. */
    if (!lock_identity_set) {
        long identity = syscall(SYS_openat, anchor_fd, LOCK_NAME,
                                O_PATH | O_NOFOLLOW | O_CLOEXEC, 0);
        if (identity < 0 || fstat((int)identity, &named) != 0 ||
            named.st_dev != st.st_dev || named.st_ino != st.st_ino) {
            r = identity < 0 && errno != ENOENT ? -errno : -EIO;
            if (identity >= 0)
                (void)syscall(SYS_close, (int)identity);
            (void)syscall(SYS_close, (int)fd);
            goto fail_gate;
        }
        lock_identity_fd = (int)identity;
        lock_dev = st.st_dev;
        lock_ino = st.st_ino;
        lock_identity_set = 1;
    }
    held_fd = (int)fd;
    depth = 1;
    busy = 0;
    return 1;

fail_gate:
    (void)pthread_mutex_unlock(&gate);
    busy = 0;
    return r;
}

int bxroot_l2s_transaction_preserve_fd(int fd)
{
    struct stat st;
    if (fd < 0 || (fd != anchor_fd && fd != lock_identity_fd) || fstat(fd, &st) != 0)
        return 0;
    if (fd == anchor_fd)
        return S_ISDIR(st.st_mode) && st.st_dev == anchor_dev && st.st_ino == anchor_ino;
    return S_ISREG(st.st_mode) && st.st_dev == lock_dev && st.st_ino == lock_ino;
}

int bxroot_l2s_transaction_unlock(void)
{
    int fd, rc = 0, saved_errno = errno;

    if (!configured || depth == 0 || held_fd < 0)
        return 0;
    if (busy)
        return -EDEADLK;
    busy = 1;
    fd = held_fd;
    if (syscall(SYS_flock, fd, LOCK_UN) < 0)
        rc = -errno;
    if (syscall(SYS_close, fd) < 0 && rc == 0)
        rc = -errno;
    held_fd = -1;
    depth = 0;
    (void)pthread_mutex_unlock(&gate);
    busy = 0;
    errno = saved_errno;
    return rc;
}
