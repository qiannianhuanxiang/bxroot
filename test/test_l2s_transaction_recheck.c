#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

/* Simulate a changed directory mode at the instant a blocking lock returns.
 * No timing, competing writer, or external filesystem target is needed. */
static int fixture_fd;
static int relax_on_acquire;
static int fixture_flock(int fd, int op)
{
    int rc = flock(fd, op);
    if (rc == 0 && op == LOCK_EX && relax_on_acquire) {
        relax_on_acquire = 0;
        if (fchmod(fixture_fd, 0755) != 0)
            _exit(2);
    }
    return rc;
}

#define BXROOT_L2S_FLOCK(fd, op) fixture_flock((fd), (op))
#include "../src/l2s/l2s-transaction.c"

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    fixture_fd = open(argv[1], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fixture_fd < 0 || bxroot_l2s_transaction_configure(argv[1]) != 0)
        return 2;
    relax_on_acquire = 1;
    int rc = bxroot_l2s_transaction_lock();
    if (fchmod(fixture_fd, 0700) != 0)
        return 2;
    if (rc != -EIO || lock_identity_set || lock_identity_fd >= 0 || held_fd >= 0 || depth != 0) {
        fprintf(stderr, "FAIL: failed first acquisition published ownership: rc=%d\n", rc);
        return 1;
    }
    if (bxroot_l2s_transaction_lock() != 1 || !lock_identity_set ||
        lock_identity_fd < 0 || lock_identity_fd == held_fd ||
        bxroot_l2s_transaction_unlock() != 0)
        return 1;
    struct stat identity;
    int flags = fcntl(lock_identity_fd, F_GETFD);
    if (flags < 0 || !(flags & FD_CLOEXEC) ||
        fstat(lock_identity_fd, &identity) != 0 ||
        identity.st_dev != lock_dev || identity.st_ino != lock_ino ||
        !bxroot_l2s_transaction_preserve_fd(lock_identity_fd) ||
        !bxroot_l2s_transaction_preserve_fd(anchor_fd) ||
        bxroot_l2s_transaction_preserve_fd(fixture_fd))
        return 1;
    if (close(fixture_fd) != 0)
        return 1;
    puts("L2S_TRANSACTION_RECHECK_PASS");
    return 0;
}
