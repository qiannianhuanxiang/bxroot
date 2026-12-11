/*
 * Local characterization only: dlopen + direct hooks, not preload injection.
 * The leader PID and PGID have different lifetimes. All kill probes use signal
 * zero, against only the group created and populated by our two direct children.
 * Invoke with an absolute runtime .so path and no preload. Exit statuses:
 * 0 = matches the kernel, 41 = known mismatch, 2 = invalid or incomplete fixture.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PX_PURE_LOGIC 1
#include "proc.h"

enum { LEADER, MEMBER, CHILD_COUNT };
enum { FIXTURE_MS = 5000, CLEANUP_MS = 2000 };

struct runtime {
    int (*kill_hook)(pid_t, int);
    px_ledger *ledger;
    int (*add)(px_ledger *, pid_t, pid_t, uint32_t);
    int (*reap)(px_ledger *, pid_t);
    int (*get)(const px_ledger *, pid_t, px_entry_kind, px_procinfo *);
    proc_kill_verdict (*check_kill)(const px_ledger *, const px_killpolicy *,
                                    const px_sysops *, pid_t, pid_t, int);
};

struct child {
    pid_t pending;
    int gate[2];
    int event[2];
};

struct observation {
    int kernel_rc, kernel_errno, hook_rc, hook_errno;
};

static int protocol_error(void)
{
    errno = EPROTO;
    return -1;
}

static void *runtime_symbol(void *handle, struct link_map *runtime_map,
                            const char *name)
{
    Dl_info info;
    void *owner = NULL;
    void *symbol = dlsym(handle, name);
    if (symbol == NULL || dladdr1(symbol, &info, &owner, RTLD_DL_LINKMAP) == 0 ||
        owner != runtime_map) {
        fprintf(stderr, "group liveness: missing runtime-owned symbol %s\n", name);
        return NULL;
    }
    return symbol;
}

static int load_runtime(const char *path, struct runtime *rt)
{
    struct link_map *map = NULL;
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (h == NULL || dlinfo(h, RTLD_DI_LINKMAP, &map) != 0 || map == NULL) {
        const char *err = dlerror();
        fprintf(stderr, "group liveness: load %s: %s\n", path,
                err ? err : (h == NULL ? "dlopen failed" : "no link map"));
        return -1;
    }
    rt->kill_hook = (int (*)(pid_t, int))runtime_symbol(h, map, "kill");
    rt->add = (int (*)(px_ledger *, pid_t, pid_t, uint32_t))
              runtime_symbol(h, map, "px_ledger_add");
    rt->reap = (int (*)(px_ledger *, pid_t))runtime_symbol(h, map, "px_ledger_reap");
    rt->get = (int (*)(const px_ledger *, pid_t, px_entry_kind, px_procinfo *))
              runtime_symbol(h, map, "px_ledger_get");
    rt->check_kill = (proc_kill_verdict (*)(const px_ledger *, const px_killpolicy *,
                                            const px_sysops *, pid_t, pid_t, int))
                      runtime_symbol(h, map, "px_check_kill");
    px_ledger *(*runtime_ledger)(void) = (px_ledger *(*)(void))
                                       runtime_symbol(h, map, "px_runtime_ledger");
    if (rt->kill_hook == NULL || rt->add == NULL || rt->reap == NULL ||
        rt->get == NULL || rt->check_kill == NULL || runtime_ledger == NULL)
        return -1;
    if ((rt->ledger = runtime_ledger()) == NULL) {
        fprintf(stderr, "group liveness: no runtime ledger\n");
        return -1;
    }
    /* Leave the runtime loaded until this standalone process exits. */
    return 0;
}

static int child_has_state(const struct runtime *rt, pid_t pid, px_life life)
{
    px_procinfo entry;
    return rt->get(rt->ledger, pid, PX_ENTRY_PID, &entry) == PX_OK &&
           entry.life == life && entry.tag == PX_TAG_FORK;
}

static int register_child(const struct runtime *rt, pid_t child)
{
    /* The ordinary fork is not intercepted by a late, local dlopen. */
    if (rt->add(rt->ledger, child, 0, PX_TAG_FORK) != PX_OK ||
        !child_has_state(rt, child, PX_LIVE))
        return protocol_error();
    return 0;
}

static int64_t monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return -1;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int remaining_ms(int64_t end)
{
    int64_t now = monotonic_ms();
    if (now < 0)
        return -1;
    if (now >= end) {
        errno = ETIMEDOUT;
        return -1;
    }
    return (int)(end - now);
}

static void close_fd(int *fd)
{
    if (*fd >= 0) {
        (void)close(*fd);
        *fd = -1;
    }
}

/* Returns 1 for a byte, 0 for EOF, or -1 on error/timeout. */
static int receive(int fd, char *byte, int64_t end)
{
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    for (;;) {
        int ms = remaining_ms(end);
        if (ms < 0)
            return -1;
        int ready = poll(&pfd, 1, ms);
        if (ready == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        ssize_t n = read(fd, byte, 1);
        if (n >= 0)
            return (int)n;
        if (errno != EINTR && errno != EAGAIN)
            return -1;
    }
}

static int expect_byte(int fd, char expected, int64_t end)
{
    char byte;
    int n = receive(fd, &byte, end);
    if (n < 0)
        return -1;
    return n == 1 && byte == expected ? 0 : protocol_error();
}

static _Noreturn void child_main(struct child children[CHILD_COUNT], int which,
                                 pid_t group, int64_t end)
{
    struct child *self = &children[which], *other = &children[1 - which];
    char ready = which == LEADER ? 'L' : 'M';
    char byte;
    close_fd(&other->gate[0]);
    close_fd(&other->gate[1]);
    close_fd(&other->event[0]);
    close_fd(&other->event[1]);
    close_fd(&self->gate[1]);
    /* Keep our event read end open to avoid SIGPIPE if the parent abandons it. */
    if (setpgid(0, group) != 0 || write(self->event[1], &ready, 1) != 1)
        _exit(10);
    if (which == MEMBER) {
        int n = receive(self->gate[0], &byte, end);
        if (n == 0)
            _exit(0);  /* Parent closed the gate before asking for a heartbeat. */
        if (n != 1 || byte != 'Q' || write(self->event[1], "H", 1) != 1)
            _exit(11);
    }
    _exit(receive(self->gate[0], &byte, end) == 0 ? 0 : 12);
}

static int start_child(struct child children[CHILD_COUNT], int which,
                       pid_t group, int64_t end)
{
    pid_t child = fork();
    if (child == 0)
        child_main(children, which, group, end);
    if (child < 0)
        return -1;
    children[which].pending = child;
    close_fd(&children[which].event[1]);
    /* Retain the gate read end: a failed child cannot make our ping SIGPIPE. */
    return 0;
}

static int wait_until(pid_t child, int *status, int64_t end)
{
    if (child <= 0)
        return protocol_error();
    for (;;) {
        pid_t got = waitpid(child, status, WNOHANG);
        if (got == child)
            return 0;
        if (got != 0 && !(got == -1 && errno == EINTR))
            return got < 0 ? -1 : protocol_error();
        int ms = remaining_ms(end);
        if (ms < 0)
            return -1;
        if (poll(NULL, 0, ms < 10 ? ms : 10) < 0 && errno != EINTR)
            return -1;
    }
}

static int reap_normally(const struct runtime *rt, struct child *child, int64_t end)
{
    int status;
    pid_t pid = child->pending;
    if (wait_until(pid, &status, end) != 0)
        return -1;
    child->pending = 0;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return protocol_error();

    /* Like fork registration, this bookkeeping is explicit, not a wait-hook test. */
    if (rt->reap(rt->ledger, pid) != PX_OK || !child_has_state(rt, pid, PX_REAPED))
        return protocol_error();
    return 0;
}

static int observe_group(const struct runtime *rt, pid_t group, struct observation *o)
{
    pid_t caller_group = getpgrp();
    if (group <= 1 || caller_group <= 0 || group == caller_group)
        return protocol_error();

    /* The executable's libc syscall is outside the locally loaded hook's scope. */
    o->kernel_rc = (int)syscall(SYS_kill, -(long)group, 0L);
    o->kernel_errno = o->kernel_rc < 0 ? errno : 0;
    o->hook_rc = rt->kill_hook(-group, 0);
    o->hook_errno = o->hook_rc < 0 ? errno : 0;
    return 0;
}

static int characterize(const struct runtime *rt, struct child children[CHILD_COUNT],
                        struct observation observations[2], size_t *count)
{
    const char *stage = "pipes";
    struct child *l = &children[LEADER], *m = &children[MEMBER];
    pid_t group, member;
    int64_t start = monotonic_ms();
    if (start < 0)
        goto fail;
    int64_t end = start + FIXTURE_MS;
    for (int i = 0; i < CHILD_COUNT; ++i) {
        if (pipe2(children[i].gate, O_CLOEXEC | O_NONBLOCK) != 0 ||
            pipe2(children[i].event, O_CLOEXEC | O_NONBLOCK) != 0)
            goto fail;
    }

    stage = "leader creates group";
    if (start_child(children, LEADER, 0, end) != 0 ||
        expect_byte(l->event[0], 'L', end) != 0)
        goto fail;
    group = l->pending;
    if (group <= 1 || group == getpgrp() || getpgid(group) != group)
        goto bad_fixture;
    if (register_child(rt, group) != 0)
        goto fail;

    stage = "member joins while leader is alive";
    if (start_child(children, MEMBER, group, end) != 0 ||
        expect_byte(m->event[0], 'M', end) != 0)
        goto fail;
    member = m->pending;
    if (member <= 1 || member == group || getpgid(member) != group)
        goto bad_fixture;
    if (register_child(rt, member) != 0)
        goto fail;

    stage = "release and reap leader";
    close_fd(&l->gate[1]);
    if (reap_normally(rt, l, end) != 0)
        goto fail;

    /* A live member does not authorize group signals after leader reap. This
     * checks only the pure policy verdict; it never sends a nonzero signal. */
    if (rt->check_kill(rt->ledger, NULL, NULL, getpid(), -group, SIGTERM) !=
        PROC_KILL_DENY)
        goto bad_fixture;

    stage = "member heartbeat and membership after leader reap";
    if (write(m->gate[1], "Q", 1) != 1 || expect_byte(m->event[0], 'H', end) != 0)
        goto fail;
    if (getpgid(member) != group || !child_has_state(rt, member, PX_LIVE))
        goto bad_fixture;
    if (observe_group(rt, group, &observations[0]) != 0)
        goto fail;
    *count = 1;

    stage = "release and reap member";
    close_fd(&m->gate[1]);
    if (reap_normally(rt, m, end) != 0)
        goto fail;
    /* Recheck the fixture's former PGID immediately, still with signal zero. */
    if (observe_group(rt, group, &observations[1]) != 0)
        goto fail;
    *count = 2;
    return 0;

bad_fixture:
    (void)protocol_error();
fail:
    fprintf(stderr, "group liveness: %s: %s\n", stage, strerror(errno));
    return -1;
}

static void cleanup(struct child children[CHILD_COUNT])
{
    /* Close all gate writers first. No signal or group-based cleanup. */
    for (int i = 0; i < CHILD_COUNT; ++i) {
        close_fd(&children[i].gate[1]);
        close_fd(&children[i].gate[0]);
        close_fd(&children[i].event[1]);
        close_fd(&children[i].event[0]);
    }
    int64_t start = monotonic_ms();
    for (int i = 0; i < CHILD_COUNT; ++i) {
        int status;
        if (children[i].pending > 0 &&
            wait_until(children[i].pending, &status,
                       start < 0 ? 0 : start + CLEANUP_MS) != 0 && errno != ECHILD)
            fprintf(stderr, "group liveness: cleanup wait: %s\n", strerror(errno));
    }
}

int main(int argc, char **argv)
{
    static const char *const phases[] = { "leader_reaped_member_alive", "member_reaped" };
    struct runtime rt = {0};
    struct child children[CHILD_COUNT] = {
        { .gate = { -1, -1 }, .event = { -1, -1 } },
        { .gate = { -1, -1 }, .event = { -1, -1 } },
    };
    struct observation o[2];
    size_t count = 0;
    int code = 2;
    const char *result = "fixture_error";
    pid_t self = getpid();

    if (argc != 2 || argv[1][0] != '/') {
        fprintf(stderr, "usage: %s /absolute/path/to/libbxroot-runtime.so\n", argv[0]);
    } else if (getenv("LD_PRELOAD") != NULL || getenv("LD_AUDIT") != NULL) {
        fprintf(stderr, "group liveness: run without LD_PRELOAD or LD_AUDIT\n");
    } else if (getsid(0) != self && setsid() != self) {
        perror("group liveness: create private session");
    } else if (unsetenv("BXROOT_KILL_ON_EXIT") != 0) {
        perror("group liveness: remove exit-cleanup option");
    } else if (load_runtime(argv[1], &rt) == 0 && characterize(&rt, children, o, &count) == 0) {
        int matched_end = o[0].kernel_rc == 0 &&
                          o[1].kernel_rc == -1 && o[1].kernel_errno == ESRCH &&
                          o[1].hook_rc == -1 && o[1].hook_errno == ESRCH;
        if (matched_end && o[0].hook_rc == 0) {
            code = 0;
            result = "matches_kernel";
        } else if (matched_end && o[0].hook_rc == -1 && o[0].hook_errno == ESRCH) {
            code = 41;
            result = "known_mismatch";
        } else {
            result = "unexpected_result";
        }
    }

    cleanup(children);
    for (size_t i = 0; i < count; ++i) {
        printf("GROUP_LIVENESS phase=%s kernel_rc=%d kernel_errno=%d hook_rc=%d hook_errno=%d\n",
               phases[i], o[i].kernel_rc, o[i].kernel_errno, o[i].hook_rc, o[i].hook_errno);
    }
    printf("GROUP_LIVENESS_RESULT status=%s\n", result);
    if (fflush(stdout) != 0)
        code = 2;
    _exit(code);
}
