#define _GNU_SOURCE
#include "../src/l2s/l2s-transaction.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile int fork_parent_returned;
static int fork_thread_errno;
static volatile int libc_atfork_seen;
static pid_t active_child = -1;
static volatile pid_t active_thread_child = -1;
static pthread_t active_fork_thread;
static int active_fork_thread_valid;

static pid_t waitpid_retry(pid_t pid, int *status, int options)
{
    pid_t rc;
    do {
        rc = waitpid(pid, status, options);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

static void cleanup_one_child(pid_t pid)
{
    int status;
    pid_t rc;
    if (pid <= 0) return;
    do {
        rc = waitpid(pid, &status, WNOHANG);
    } while (rc < 0 && errno == EINTR);
    if (rc != 0) return; /* already reaped/not ours; never signal a reused PID */
    (void)kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

static void cleanup_child(void)
{
    if (active_fork_thread_valid) {
        /* This thread owns any still-held gate; release it before joining the
         * worker that may be waiting in pthread_atfork prepare. */
        (void)bxroot_l2s_transaction_unlock();
        (void)pthread_join(active_fork_thread, NULL);
        active_fork_thread_valid = 0;
    }
    cleanup_one_child(active_child);
    active_child = -1;
    cleanup_one_child(__atomic_load_n(&active_thread_child, __ATOMIC_ACQUIRE));
    __atomic_store_n(&active_thread_child, -1, __ATOMIC_RELEASE);
}

static void test_atfork_prepare(void)
{
    __atomic_add_fetch(&libc_atfork_seen, 1, __ATOMIC_RELEASE);
}

static void *fork_while_locked_thread(void *unused)
{
    (void)unused;
    pid_t child = fork();
    if (child == 0) {
        int rc = bxroot_l2s_transaction_lock();
        if (rc == 1)
            (void)bxroot_l2s_transaction_unlock();
        _exit(rc == 1 ? 0 : 20);
    }
    if (child < 0) {
        fork_thread_errno = errno;
        return NULL;
    }
    __atomic_store_n(&active_thread_child, child, __ATOMIC_RELEASE);
    __atomic_store_n(&fork_parent_returned, 1, __ATOMIC_RELEASE);
    return NULL;
}

static int wait_at_least(const volatile int *flag, int value, int milliseconds)
{
    struct timespec pause = { .tv_sec = 0, .tv_nsec = 1000000 };
    for (int i = 0; i < milliseconds; ++i) {
        if (__atomic_load_n(flag, __ATOMIC_ACQUIRE) >= value) return 1;
        nanosleep(&pause, NULL);
    }
    return __atomic_load_n(flag, __ATOMIC_ACQUIRE) >= value;
}

static int io_full(int fd, void *buffer, size_t length, int writing)
{
    size_t done = 0;
    while (done < length) {
        ssize_t n = writing ? write(fd, (char *)buffer + done, length - done)
                            : read(fd, (char *)buffer + done, length - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

int main(int argc, char **argv)
{
    /* A failed child handshake must reach the normal cleanup path rather
     * than terminate the parent on a broken pipe. */
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || atexit(cleanup_child) != 0) return 2;
    char path[4096];
    int start[2], result[2], active, status;
    struct stat st;
    pid_t child;
    char token = 'G', got = 0;

    if (argc != 2 || argv[1][0] != '/' ||
        snprintf(path, sizeof(path), "%s/anchor", argv[1]) >= (int)sizeof(path))
        return 2;
    if (mkdir(path, 0700) != 0) { perror("mkdir fixture"); return 2; }
    if (bxroot_l2s_transaction_configure(NULL) != 0 ||
        bxroot_l2s_transaction_lock() != 0) {
        fprintf(stderr, "NULL configure must leave transactions disabled\n"); return 1;
    }
    if (bxroot_l2s_transaction_configure("relative-store") != -EINVAL) {
        fprintf(stderr, "relative transaction store was not rejected\n"); return 1;
    }
    char missing_store[4096];
    int missing_len = snprintf(missing_store, sizeof(missing_store), "%s/missing-store", argv[1]);
    if (missing_len <= 0 || (size_t)missing_len >= sizeof(missing_store)) return 2;
    pid_t config_child = fork();
    if (config_child < 0) { perror("fork configure failure case"); return 2; }
    if (config_child == 0) {
        int first = bxroot_l2s_transaction_configure(missing_store);
        int null_after_failure = bxroot_l2s_transaction_configure(NULL);
        int after_null = bxroot_l2s_transaction_lock();
        int retry = bxroot_l2s_transaction_configure(missing_store);
        int alternate = bxroot_l2s_transaction_configure(path);
        _exit(first == -ENOENT && null_after_failure == 0 && after_null == -EIO &&
              retry == -EIO && alternate == -EBUSY ? 0 : 21);
    }
    active_child = config_child;
    int config_status;
    pid_t config_waited = waitpid_retry(config_child, &config_status, 0);
    if (config_waited == config_child) active_child = -1;
    if (config_waited != config_child || !WIFEXITED(config_status) ||
        WEXITSTATUS(config_status) != 0) {
        fprintf(stderr, "failed configure did not remain fail-closed\n"); return 1;
    }
    if (bxroot_l2s_transaction_configure(path) != 0) {
        fprintf(stderr, "configure lock failed: %s\n", strerror(errno));
        (void)rmdir(path); return 1;
    }
    if (bxroot_l2s_transaction_configure(path) != 0) {
        fprintf(stderr, "idempotent configure failed\n"); return 1;
    }
    char other[4096];
    int other_len = snprintf(other, sizeof(other), "%s-other", path);
    if (other_len <= 0 || (size_t)other_len >= sizeof(other) || mkdir(other, 0700) != 0) {
        perror("create alternate store"); return 2;
    }
    int other_rc = bxroot_l2s_transaction_configure(other);
    if (other_rc != -EBUSY) {
        fprintf(stderr, "different store configure returned %d, expected %d\n", other_rc, -EBUSY);
        return 1;
    }
    if (rmdir(other) != 0) { perror("remove alternate store"); return 2; }
    struct stat lock_before, lock_after;
    int storefd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (storefd < 0) { perror("open transaction store"); return 2; }
    if (symlinkat("target", storefd, ".bxroot-l2s-transactions.lock") != 0) {
        perror("create symlink lock fixture"); return 2;
    }
    int symlink_rc = bxroot_l2s_transaction_lock();
    if (symlink_rc != -ELOOP) {
        fprintf(stderr, "symlink lock entry returned %d, expected %d\n", symlink_rc, -ELOOP);
        return 1;
    }
    if (unlinkat(storefd, ".bxroot-l2s-transactions.lock", 0) != 0) {
        perror("remove symlink lock fixture"); return 2;
    }
    int unsafe_fd = openat(storefd, ".bxroot-l2s-transactions.lock",
                           O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (unsafe_fd < 0 || fchmod(unsafe_fd, 0644) != 0) {
        perror("create unsafe transaction lock fixture"); return 2;
    }
    close(unsafe_fd);
    int unsafe_rc = bxroot_l2s_transaction_lock();
    if (unsafe_rc != -EACCES) {
        fprintf(stderr, "unsafe lock mode returned %d, expected %d\n", unsafe_rc, -EACCES);
        return 1;
    }
    if (fchmodat(storefd, ".bxroot-l2s-transactions.lock", 0600, 0) != 0) {
        perror("repair lock mode fixture"); return 2;
    }
    if (bxroot_l2s_transaction_lock() != 1 || bxroot_l2s_transaction_unlock() != 0) {
        fprintf(stderr, "initial transaction lock failed\n"); return 1;
    }
    if (fstatat(storefd, ".bxroot-l2s-transactions.lock", &lock_before,
                AT_SYMLINK_NOFOLLOW) != 0) {
        perror("stat transaction lock inode"); return 2;
    }
    if (bxroot_l2s_transaction_lock() != 1 || bxroot_l2s_transaction_unlock() != 0) {
        fprintf(stderr, "repeat transaction lock failed\n"); return 1;
    }
    if (bxroot_l2s_transaction_configure(NULL) != 0 ||
        bxroot_l2s_transaction_lock() != 1 || bxroot_l2s_transaction_unlock() != 0) {
        fprintf(stderr, "NULL configure unexpectedly reset an active lock configuration\n");
        return 1;
    }
    if (storefd < 0 || fstatat(storefd, ".bxroot-l2s-transactions.lock", &lock_after,
                               AT_SYMLINK_NOFOLLOW) != 0 ||
        lock_before.st_dev != lock_after.st_dev || lock_before.st_ino != lock_after.st_ino) {
        fprintf(stderr, "transaction lock inode was not stable across acquisitions\n"); return 1;
    }
    if (fchmod(storefd, 0755) != 0) { perror("relax store fixture mode"); return 2; }
    int public_store = bxroot_l2s_transaction_lock();
    if (public_store == 1)
        (void)bxroot_l2s_transaction_unlock();
    if (fchmod(storefd, 0700) != 0) { perror("restore store fixture mode"); return 2; }
    if (public_store != -EIO || bxroot_l2s_transaction_lock() != 1 ||
        bxroot_l2s_transaction_unlock() != 0) {
        fprintf(stderr, "store permission revalidation failed (rc=%d)\n", public_store);
        return 1;
    }
    /* Permission changes to the pinned lock file must not change identity
     * or make recovery require restarting the runtime. */
    if (fchmodat(storefd, ".bxroot-l2s-transactions.lock", 0644, 0) != 0) {
        perror("relax lock fixture mode"); return 2;
    }
    int public_lock = bxroot_l2s_transaction_lock();
    if (public_lock == 1)
        (void)bxroot_l2s_transaction_unlock();
    if (fchmodat(storefd, ".bxroot-l2s-transactions.lock", 0600, 0) != 0) {
        perror("restore lock fixture mode"); return 2;
    }
    if (public_lock != -EACCES || bxroot_l2s_transaction_lock() != 1 ||
        bxroot_l2s_transaction_unlock() != 0) {
        fprintf(stderr, "pinned lock permission revalidation failed (rc=%d)\n", public_lock);
        return 1;
    }
    close(storefd);
    /* The runtime, not this fixture, keeps the lock inode alive. */
    if (pthread_atfork(test_atfork_prepare, NULL, NULL) != 0) return 1;
    if (pipe(start) != 0 || pipe(result) != 0) { perror("pipe"); return 2; }
    child = fork();
    if (child < 0) { perror("fork"); return 2; }
    if (child == 0) {
        char go;
        close(start[1]); close(result[0]);
        if (io_full(start[0], &go, 1, 0) != 0 || go != 'G') _exit(10);
        if (io_full(result[1], "A", 1, 1) != 0) _exit(11);
        int rc = bxroot_l2s_transaction_lock();
        if (rc != 1) _exit(12);
        if (io_full(result[1], "L", 1, 1) != 0) _exit(13);
        if (bxroot_l2s_transaction_unlock() != 0) _exit(14);
        close(start[0]); close(result[1]);
        _exit(0);
    }
    active_child = child;
    close(start[0]); close(result[1]);
    active = bxroot_l2s_transaction_lock();
    if (active != 1) { fprintf(stderr, "parent lock result=%d\n", active); return 1; }
    if (bxroot_l2s_transaction_lock() != -EDEADLK) {
        fprintf(stderr, "same-thread nested transaction was not rejected\n"); return 1;
    }
    if (io_full(start[1], &token, 1, 1) != 0) { perror("start child"); return 1; }
    if (io_full(result[0], &got, 1, 0) != 0 || got != 'A') {
        fprintf(stderr, "child did not acknowledge start\n"); return 1;
    }
    struct pollfd pfd = { .fd = result[0], .events = POLLIN };
    int ready = poll(&pfd, 1, 100);
    if (ready < 0) { perror("poll child before parent unlock"); return 1; }
    if (ready > 0) {
        if ((pfd.revents & POLLIN) && io_full(result[0], &got, 1, 0) == 0 && got == 'L')
            fprintf(stderr, "FAIL child crossed parent transaction lock\n");
        else
            fprintf(stderr, "child result pipe failed before parent unlock (revents=%#x)\n",
                    (unsigned int)pfd.revents);
        return 1;
    }
    if (bxroot_l2s_transaction_unlock() != 0) {
        fprintf(stderr, "parent unlock failed\n"); return 1;
    }
    if (io_full(result[0], &got, 1, 0) != 0 || got != 'L') {
        fprintf(stderr, "child did not acquire after parent unlock\n"); return 1;
    }
    pid_t waited_child = waitpid_retry(child, &status, 0);
    if (waited_child == child)
        active_child = -1;
    if (waited_child != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "child failed\n"); return 1;
    }
    if (fstatat(AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode))
        return 1;
    if (access(path, F_OK) != 0) return 1;
    if (__atomic_load_n(&libc_atfork_seen, __ATOMIC_ACQUIRE) != 0) {
        pthread_t thread;
        if (bxroot_l2s_transaction_lock() != 1) return 1;
        if (pthread_create(&thread, NULL, fork_while_locked_thread, NULL) != 0) return 1;
        active_fork_thread = thread;
        active_fork_thread_valid = 1;
        /* Our prepare callback was registered last, so it runs before the
         * production callback that should now block on the held gate. */
        if (!wait_at_least(&libc_atfork_seen, 2, 1000)) {
            fprintf(stderr, "fork worker did not reach pthread_atfork prepare\n"); return 1;
        }
        if (wait_at_least(&fork_parent_returned, 1, 100)) {
            fprintf(stderr, "fork returned while a transaction lock was held\n"); return 1;
        }
        if (bxroot_l2s_transaction_unlock() != 0) return 1;
        if (pthread_join(thread, NULL) != 0) {
            fprintf(stderr, "fork worker thread failed to join\n"); return 1;
        }
        active_fork_thread_valid = 0;
        pid_t fork_child = __atomic_load_n(&active_thread_child, __ATOMIC_ACQUIRE);
        if (fork_child <= 0) {
            fprintf(stderr, "fork worker did not publish a child (errno=%d)\n",
                    fork_thread_errno);
            return 1;
        }
        int fork_status;
        pid_t fork_waited = waitpid_retry(fork_child, &fork_status, 0);
        if (fork_waited == fork_child)
            __atomic_store_n(&active_thread_child, -1, __ATOMIC_RELEASE);
        if (fork_waited != fork_child || !WIFEXITED(fork_status) ||
            WEXITSTATUS(fork_status) != 0) {
            fprintf(stderr, "fork worker's child failed to acquire after parent unlock\n");
            return 1;
        }
        /* The owning thread cannot wait for itself in prepare; its child
         * must exit before doing any work, without altering the parent's gate. */
        if (bxroot_l2s_transaction_lock() != 1) return 1;
        pid_t owning_fork = fork();
        if (owning_fork < 0) { perror("fork in transaction owner"); return 1; }
        if (owning_fork == 0) _exit(20); /* Reached only if child hook did not exit. */
        active_child = owning_fork;
        pid_t owning_waited = waitpid_retry(owning_fork, &fork_status, 0);
        if (owning_waited == owning_fork) active_child = -1;
        if (owning_waited != owning_fork || !WIFEXITED(fork_status) ||
            WEXITSTATUS(fork_status) != 127 ||
            bxroot_l2s_transaction_lock() != -EDEADLK || bxroot_l2s_transaction_unlock() != 0) {
            fprintf(stderr, "owner-thread fork did not fail closed in its child\n");
            return 1;
        }
    } else {
        if (getenv("BXROOT_REQUIRE_ATFORK") != NULL) {
            fprintf(stderr, "required pthread_atfork callbacks were not observed\n");
            return 2;
        }
        puts("L2S_TRANSACTION_FORK_WAIT_SKIP (outer runtime bypasses pthread_atfork)");
    }
    close(start[1]); close(result[0]);
    storefd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (storefd < 0) { perror("reopen transaction store"); return 2; }
    if (unlinkat(storefd, ".bxroot-l2s-transactions.lock", 0) != 0) {
        perror("unlink transaction lock for fail-closed test"); return 2;
    }
    int stale_rc = bxroot_l2s_transaction_lock();
    if (stale_rc != -EIO) {
        fprintf(stderr, "lock after inode removal returned %d, expected %d\n", stale_rc, -EIO);
        return 1;
    }
    int replacementfd = openat(storefd, ".bxroot-l2s-transactions.lock",
                               O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (replacementfd < 0) {
        perror("create replacement lock inode"); return 2;
    }
    close(replacementfd);
    int replacement_rc = bxroot_l2s_transaction_lock();
    if (replacement_rc != -EIO) {
        fprintf(stderr, "lock after inode replacement returned %d, expected %d\n",
                replacement_rc, -EIO);
        return 1;
    }
    close(storefd);
    puts("L2S_TRANSACTION_LOCK_PASS");
    if (__atomic_load_n(&libc_atfork_seen, __ATOMIC_ACQUIRE) != 0)
        puts("L2S_TRANSACTION_ATFORK_PASS");
    return 0;
}
