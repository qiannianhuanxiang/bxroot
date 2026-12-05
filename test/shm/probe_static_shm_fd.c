#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
/* Exercise the real reset and descriptor predicates in one translation unit. */
#include "../../src/runtime/static_exec.c"
#include "../../src/runtime/sysvshm.c"
#include "../../src/l2s/l2s-transaction.c"
#include "../bx_tmpdir.h"

static int cloexec_file(void) {
    int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    return fd;
}
static int is_open(int fd) { return fcntl(fd, F_GETFD) >= 0; }

int main(int argc, char **argv) {
    if (argc == 5 && strcmp(argv[1], "exec-check") == 0) {
        for (int i = 2; i < argc; ++i) {
            int fd;
            unsigned long long dev, ino;
            struct stat st;
            if (sscanf(argv[i], "%d:%llu:%llu", &fd, &dev, &ino) != 3)
                return 1;
            /* A loader or outer runtime can reuse a closed descriptor number. */
            if (fstat(fd, &st) == 0) {
                if ((unsigned long long)st.st_dev == dev && (unsigned long long)st.st_ino == ino) {
                    fprintf(stderr, "FAIL real exec retained runtime descriptor %d\n", fd);
                    return 1;
                }
            } else if (errno != EBADF) {
                return 1;
            }
        }
        return 0;
    }
    /* Keep the SHM anchor fixture above the standard slots even when this
     * probe is launched with stdin closed. The reset assertions own fd 0. */
    if (!is_open(STDIN_FILENO)) {
        int fd = open("/dev/null", O_RDONLY);
        if (fd < 0) return 1;
        if (fd != STDIN_FILENO) {
            if (dup2(fd, STDIN_FILENO) != STDIN_FILENO) return 1;
            close(fd);
        }
    }
    char dir[PATH_MAX]; if (bx_tmppath(dir, sizeof dir, "bxroot-static-anchor-XXXXXX")) return 1;
    int anchor;
    int ordinary, reused;
    if (!mkdtemp(dir) || bxroot_sysvshm_init(dir) != 0) { perror("anchor init"); return 1; }
    anchor = bxroot_sysvshm_anchor_fd();
    if (anchor < 0) return 1;
    char absolute_store[PATH_MAX];
    if (realpath(dir, absolute_store) == NULL ||
        bxroot_l2s_transaction_configure(absolute_store) != 0 ||
        bxroot_l2s_transaction_lock() != 1 ||
        bxroot_l2s_transaction_unlock() != 0) {
        fprintf(stderr, "FAIL l2s transaction fixture initialization\n");
        return 1;
    }
    int mapping_fd=openat(anchor,"seg-77",O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    if(mapping_fd<0 || ftruncate(mapping_fd,4096) || close(mapping_fd)) return 1;
    long old_mapping=shm_do_at(77,0);
    if(old_mapping<0 && old_mapping>-4096) return 1;
    ((char *)old_mapping)[0]='X';
    if(shm_att_count(77)!=1) return 1;
    ordinary = cloexec_file();
    if (ordinary < 0) return 1;
    int high_cloexec = fcntl(ordinary, F_DUPFD_CLOEXEC, 1024);
    int high_inherited = fcntl(ordinary, F_DUPFD, 1024);
    if (high_cloexec < 1024 || high_inherited < 1024 ||
        high_cloexec == high_inherited) {
        perror("allocate high descriptor fixtures");
        return 1;
    }
    /* The test process may change its own stdin; restore it immediately
     * after observing whether static reset honored the descriptor flag. */
    int saved_flags = fcntl(STDIN_FILENO, F_GETFD);
    int saved_stdin = fcntl(STDIN_FILENO, F_DUPFD, 3);
    if (saved_stdin < 0 && errno != EBADF) return 1;
    if (ordinary == STDIN_FILENO || dup2(ordinary, STDIN_FILENO) != STDIN_FILENO ||
        fcntl(STDIN_FILENO, F_SETFD, FD_CLOEXEC) != 0) return 1;
    long reset_rc = sx_reset_process_state(NULL);
    int stdin_was_closed = !is_open(STDIN_FILENO);
    if (saved_stdin >= 0) {
        if (dup2(saved_stdin, STDIN_FILENO) != STDIN_FILENO ||
            fcntl(STDIN_FILENO, F_SETFD, saved_flags) != 0) return 1;
        close(saved_stdin);
    } else {
        close(STDIN_FILENO);
    }
    if (!stdin_was_closed) {
        fprintf(stderr, "FAIL static reset kept CLOEXEC stdin\n");
        return 1;
    }
    errno = 0;
    if (fcntl(high_cloexec, F_GETFD) != -1 || errno != EBADF ||
        fcntl(high_inherited, F_GETFD) != 0) {
        fprintf(stderr, "FAIL static reset high descriptor close/inherit contract\n");
        return 1;
    }
    close(high_inherited);
    if (reset_rc != 0) {
        fprintf(stderr, "FAIL static exec signal mask reset\n");
        return 1;
    }
    unsigned char resident=0;
    errno=0;
    if(shm_att_count(77)!=0 || mincore((void *)old_mapping,4096,&resident)!=-1 || errno!=ENOMEM) {
        fprintf(stderr,"FAIL static exec kept old SHM mapping\n");return 1;
    }
    if(unlinkat(anchor,"seg-77",0)) return 1;
    if (!is_open(anchor) || is_open(ordinary)) {
        fprintf(stderr, "FAIL valid anchor preservation ordinary close anchor=%d ordinary=%d\n",
                is_open(anchor), is_open(ordinary));
        return 1;
    }
    pid_t child=fork();
    if(child<0){perror("fork exec check");return 1;}
    if (child == 0) {
        int fds[] = { anchor, anchor_fd, lock_identity_fd };
        char tokens[3][64];
        for (size_t i = 0; i < sizeof(fds) / sizeof(fds[0]); ++i) {
            struct stat st;
            if (fstat(fds[i], &st) != 0) _exit(98);
            snprintf(tokens[i], sizeof(tokens[i]), "%d:%llu:%llu", fds[i],
                     (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
        }
        execl("/proc/self/exe", argv[0], "exec-check", tokens[0], tokens[1], tokens[2], (char *)NULL);
        _exit(99);
    }
    int status;pid_t waited;do{waited=waitpid(child,&status,0);}while(waited<0&&errno==EINTR);
    if(waited!=child||!WIFEXITED(status)||WEXITSTATUS(status)!=0){fprintf(stderr,"FAIL real exec CLOEXEC anchor\n");return 1;}
    close(anchor);
    reused = cloexec_file();
    if (reused != anchor) {
        fprintf(stderr, "FAIL fd reuse expected=%d got=%d\n", anchor, reused);
        return 1;
    }
    /* getter no longer identifies the closed anchor; reused CLOEXEC fd must close. */
    if (bxroot_sysvshm_anchor_fd() != -1) { fprintf(stderr, "FAIL real getter accepted reused fd\n"); return 1; }
    if (sx_reset_process_state(NULL) != 0) {
        fprintf(stderr, "FAIL static exec signal mask reset\n");
        return 1;
    }
    if (is_open(reused)) {
        fprintf(stderr, "FAIL reused fd survived static reset\n");
        return 1;
    }
    ordinary = cloexec_file();
    if (ordinary < 0) return 1;
    if (sx_reset_process_state(NULL) != 0) {
        fprintf(stderr, "FAIL static exec signal mask reset\n");
        return 1;
    }
    if (is_open(ordinary)) {
        fprintf(stderr, "FAIL invalid getter did not close ordinary fd\n");
        return 1;
    }
    if (!is_open(anchor_fd) || !is_open(lock_identity_fd) ||
        bxroot_l2s_transaction_lock() != 1 || bxroot_l2s_transaction_unlock() != 0) {
        fprintf(stderr, "FAIL static reset lost l2s transaction state\n");
        return 1;
    }
    /* A stale numeric slot must not preserve an unrelated descriptor. */
    int identity_slot = lock_identity_fd;
    ordinary = cloexec_file();
    if (ordinary < 0 || dup3(ordinary, identity_slot, O_CLOEXEC) != identity_slot ||
        close(ordinary) != 0 || sx_reset_process_state(NULL) != 0 || is_open(identity_slot)) {
        fprintf(stderr, "FAIL static reset preserved reused l2s identity slot\n");
        return 1;
    }
    if (unlinkat(anchor_fd, LOCK_NAME, 0) != 0 || close(anchor_fd) != 0 || rmdir(dir) != 0) {
        perror("clean private runtime anchor"); return 1;
    }
    puts("STATIC_SHM_FD_PASS");
    return 0;
}
