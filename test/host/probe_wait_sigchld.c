/* Characterize SIGCHLD reentry into the loaded wait hook with an owned child.
 * The injected allocator runs inside the ledger's grow critical section.
 * The existing waitstub provides a kernel-backed test forwarding target when
 * RTLD_NEXT cannot see libc. This is not automatic preload or PLT verification.
 * A watchdog reports a specific stall, not a PASS. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PX_PURE_LOGIC 1
#include "proc.h"

static pid_t (*wait_hook)(pid_t, int *, int);
static volatile sig_atomic_t child_pid, in_grow, saw_grow;
static volatile sig_atomic_t handler_entered, entered_in_grow, handler_returned;
static volatile sig_atomic_t waited;
static int gate_writer = -1;

static pid_t kernel_wait_nohang(pid_t pid)
{
    return (pid_t)syscall(SYS_wait4, (long)pid, 0L, (long)WNOHANG, 0L, 0L, 0L);
}

static void on_child(int sig, siginfo_t *info, void *context)
{
    int saved = errno;
    (void)sig;
    (void)context;
    if (child_pid <= 0 || info == NULL || info->si_pid != (pid_t)child_pid ||
        info->si_code != CLD_EXITED || info->si_status != 0)
        return;
    handler_entered = 1;
    entered_in_grow = in_grow;
    waited = wait_hook((pid_t)child_pid, NULL, WNOHANG);
    handler_returned = 1;
    errno = saved;
}

static void watchdog(int sig)
{
    static const char stalled[] = "SIGCHLD_LEDGER_REENTRY_TIMEOUT kernel_reaped=1\n";
    static const char failed[] = "SIGCHLD_LEDGER_FIXTURE_TIMEOUT\n";
    (void)sig;
    if (child_pid > 0 && handler_entered && entered_in_grow && !handler_returned &&
        kernel_wait_nohang((pid_t)child_pid) == -1 && errno == ECHILD) {
        ssize_t n = write(STDOUT_FILENO, stalled, sizeof(stalled) - 1);
        _exit(n == (ssize_t)(sizeof(stalled) - 1) ? 42 : 2);
    }
    ssize_t n = write(STDERR_FILENO, failed, sizeof(failed) - 1);
    _exit(n == (ssize_t)(sizeof(failed) - 1) ? 2 : 3);
}

static void *triggered_calloc(void *opaque, size_t n, size_t size)
{
    (void)opaque;
    if (gate_writer >= 0) {
        int fd = gate_writer;
        sigset_t pending;
        gate_writer = -1;
        saw_grow = 1;
        in_grow = 1;
        if (close(fd) != 0)
            _exit(2);
        /* No guessed sleep before the critical region. Wait until the child
         * exit is actually pending, or the handler already returned. */
        while (!handler_returned) {
            if (sigpending(&pending) != 0)
                _exit(2);
            if (sigismember(&pending, SIGCHLD) == 1)
                break;
            usleep(1000);
        }
        in_grow = 0;
    }
    return calloc(n, size);
}

static void *owned_symbol(void *lib, const char *name)
{
    struct link_map *map = NULL;
    Dl_info info;
    void *owner = NULL, *sym = dlsym(lib, name);
    if (sym == NULL || dlinfo(lib, RTLD_DI_LINKMAP, &map) != 0 ||
        dladdr1(sym, &info, &owner, RTLD_DL_LINKMAP) == 0 || owner != map) {
        fprintf(stderr, "SIGCHLD fixture: missing runtime export %s\n", name);
        exit(2);
    }
    return sym;
}

#define REQUIRE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "SIGCHLD fixture:%d: %s (errno=%d)\n", __LINE__, #expr, errno); \
        _exit(2); \
    } \
} while (0)

int main(int argc, char **argv)
{
    if (argc != 4 || argv[1][0] != '/' || argv[2][0] != '/' ||
        (strcmp(argv[3], "unblocked") != 0 && strcmp(argv[3], "blocked") != 0)) {
        fprintf(stderr, "usage: %s /absolute/runtime.so /absolute/waitstub.so blocked|unblocked\n", argv[0]);
        return 2;
    }
    if (getenv("LD_PRELOAD") != NULL || getenv("LD_AUDIT") != NULL) {
        fputs("SIGCHLD fixture: run without LD_PRELOAD or LD_AUDIT\n", stderr);
        return 2;
    }
    int blocked = strcmp(argv[3], "blocked") == 0;
    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_GLOBAL);
    if (lib == NULL) {
        fprintf(stderr, "SIGCHLD fixture dlopen: %s\n", dlerror());
        return 2;
    }
    if (dlopen(argv[2], RTLD_NOW | RTLD_GLOBAL) == NULL) {
        fprintf(stderr, "SIGCHLD fixture waitstub dlopen: %s\n", dlerror());
        return 2;
    }
    wait_hook = owned_symbol(lib, "waitpid");
    px_ledger *(*runtime_ledger)(void) = owned_symbol(lib, "px_runtime_ledger");
    px_ledger *(*create)(size_t, const px_alloc *) = owned_symbol(lib, "px_ledger_create");
    void (*destroy)(px_ledger *) = owned_symbol(lib, "px_ledger_destroy");
    int (*add)(px_ledger *, pid_t, pid_t, uint32_t) = owned_symbol(lib, "px_ledger_add");
    int (*get)(const px_ledger *, pid_t, px_entry_kind, px_procinfo *) =
        owned_symbol(lib, "px_ledger_get");
    px_ledger *ledger = runtime_ledger();
    REQUIRE(ledger != NULL);
    /* Resolve the underlying wait before the experiment. */
    errno = 0;
    REQUIRE(wait_hook(-1, NULL, WNOHANG) == -1 && errno == ECHILD);

    px_alloc ops = { .calloc = triggered_calloc };
    px_ledger *trigger = create(4, &ops);
    REQUIRE(trigger != NULL);
    for (pid_t key = 101; key <= 103; ++key)
        REQUIRE(add(trigger, key, 0, PX_TAG_FORK) == PX_OK);

    struct sigaction child_action = {
        .sa_sigaction = on_child,
        .sa_flags = SA_SIGINFO | SA_NOCLDSTOP,
    };
    struct sigaction timer_action = { .sa_handler = watchdog };
    sigset_t chld, alarms, unrelated, before, after, pending;
    REQUIRE(sigemptyset(&child_action.sa_mask) == 0 && sigemptyset(&timer_action.sa_mask) == 0);
    REQUIRE(sigaction(SIGCHLD, &child_action, NULL) == 0);
    REQUIRE(sigaction(SIGALRM, &timer_action, NULL) == 0);
    REQUIRE(sigemptyset(&chld) == 0 && sigaddset(&chld, SIGCHLD) == 0);
    REQUIRE(sigemptyset(&alarms) == 0 && sigaddset(&alarms, SIGALRM) == 0);
    REQUIRE(sigprocmask(SIG_UNBLOCK, &alarms, NULL) == 0);
    REQUIRE(sigemptyset(&unrelated) == 0 && sigaddset(&unrelated, SIGUSR1) == 0);
    REQUIRE(sigprocmask(SIG_BLOCK, &unrelated, NULL) == 0);
    REQUIRE(sigprocmask(blocked ? SIG_BLOCK : SIG_UNBLOCK, &chld, NULL) == 0);
    REQUIRE(sigprocmask(SIG_BLOCK, NULL, &before) == 0);
    REQUIRE(sigismember(&before, SIGCHLD) == blocked && sigismember(&before, SIGUSR1) == 1);
    alarm(6);

    int gate[2];
    REQUIRE(pipe(gate) == 0);
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        char byte;
        ssize_t nr;
        close(gate[1]);
        do { nr = read(gate[0], &byte, 1); } while (nr < 0 && errno == EINTR);
        _exit(nr == 0 ? 0 : 3);
    }
    close(gate[0]);
    child_pid = pid;
    REQUIRE(add(ledger, pid, getpid(), PX_TAG_FORK) == PX_OK);
    gate_writer = gate[1];
    REQUIRE(add(trigger, 104, 0, PX_TAG_FORK) == PX_OK && saw_grow);
    REQUIRE(sigprocmask(SIG_BLOCK, NULL, &after) == 0);
    for (int sig = 1; sig <= SIGRTMAX; ++sig)
        REQUIRE(sigismember(&before, sig) == sigismember(&after, sig));

    if (blocked) {
        REQUIRE(!handler_entered && sigpending(&pending) == 0 &&
                sigismember(&pending, SIGCHLD) == 1);
        REQUIRE(sigprocmask(SIG_UNBLOCK, &chld, NULL) == 0);
    }
    while (!handler_returned)
        usleep(1000);
    alarm(0);
    px_procinfo entry;
    REQUIRE(waited == pid && !entered_in_grow);
    REQUIRE(get(ledger, pid, PX_ENTRY_PID, &entry) == PX_OK && entry.life == PX_REAPED);
    REQUIRE(kernel_wait_nohang(pid) == -1 && errno == ECHILD);
    destroy(trigger);
    printf("SIGCHLD_LEDGER_REENTRY mask=%s status=returned_after_reap\n", argv[3]);
    REQUIRE(fflush(stdout) == 0);
    _exit(0);
}
