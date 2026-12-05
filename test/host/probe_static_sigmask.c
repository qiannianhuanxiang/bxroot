/* Set up one disposable, single-threaded process for either execution path.
 * The guest is the same freestanding probe used by RUN_ULX_SIGMASK.sh. */
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "static_exec.h"

static _Noreturn void setup_error(const char *what)
{
    perror(what);
    _exit(125);
}

static _Noreturn void run_static_exec_overlap(const char *old_path,
                                              const char *target_path,
                                              const char *mode)
{
    char fn_env[64], errno_env[64], target_env[4096], mode_env[64];
    char *const args[] = { (char *)old_path, NULL };
    char *const env[] = { fn_env, errno_env, target_env, mode_env, NULL };
    int *errno_slot = &errno;

    if (snprintf(fn_env, sizeof fn_env, "PX_STATIC_EXEC_FN=%" PRIxPTR,
                 (uintptr_t)px_static_exec) >= (int)sizeof fn_env ||
        snprintf(errno_env, sizeof errno_env, "PX_ERRNO_PTR=%" PRIxPTR,
                 (uintptr_t)errno_slot) >= (int)sizeof errno_env ||
        snprintf(target_env, sizeof target_env, "PX_TARGET_PATH=%s", target_path) >=
                 (int)sizeof target_env ||
        snprintf(mode_env, sizeof mode_env, "PX_MODE=%s", mode) >= (int)sizeof mode_env) {
        errno = ENAMETOOLONG;
        setup_error("setup: overlap environment");
    }
    (void)px_static_exec(old_path, NULL, args, env);
    setup_error("setup: initial px_static_exec returned");
}

int main(int argc, char **argv)
{
    struct sigaction dfl = { .sa_handler = SIG_DFL };
    sigset_t mask;
    char probe[] = "./probe";
    char *const args[] = { probe, NULL };
    char *const env[] = { "LC_ALL=C", NULL };
    int pending, blocked;

    if (argc == 5 && strcmp(argv[1], "overlap") == 0) {
        closefrom(3);
        if (sigemptyset(&dfl.sa_mask) || sigaction(SIGUSR1, &dfl, NULL) ||
            sigaction(SIGTERM, &dfl, NULL) || sigemptyset(&mask) ||
            sigaddset(&mask, SIGUSR1) || sigaddset(&mask, SIGTERM) ||
            sigprocmask(SIG_SETMASK, &mask, NULL))
            setup_error("setup: overlap signal state");
        run_static_exec_overlap(argv[2], argv[3], argv[4]);
    }
    if (argc != 3 || (strcmp(argv[1], "execve") && strcmp(argv[1], "static")))
        return 2;
    pending = strcmp(argv[2], "pending") == 0;
    blocked = pending || strcmp(argv[2], "blocked") == 0;
    if (!blocked && strcmp(argv[2], "empty") != 0)
        return 2;

    closefrom(3);
    if (sigemptyset(&dfl.sa_mask) || sigaction(SIGUSR1, &dfl, NULL) ||
        sigaction(SIGTERM, &dfl, NULL))
        setup_error("setup: sigaction");
    if (sigemptyset(&mask) ||
        (blocked && (sigaddset(&mask, SIGUSR1) || sigaddset(&mask, SIGTERM))) ||
        sigprocmask(SIG_SETMASK, &mask, NULL))
        setup_error("setup: sigprocmask");

    /* Queue ordinary signals to this experiment only, after blocking them. */
    if (pending && (raise(SIGUSR1) || raise(SIGTERM)))
        setup_error("setup: raise");

    if (strcmp(argv[1], "static") == 0) {
        (void)px_static_exec(probe, NULL, args, env);
        setup_error("setup: px_static_exec returned");
    }
    execve(probe, args, env);
    setup_error("setup: execve");
}
