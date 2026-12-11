/* Built twice: glibc setup that execs in place, and the same freestanding
 * _start reached by Linux execve and by the ULX interpreter handoff. */
#include <signal.h>
#include <unistd.h>

#ifdef ULX_SIGMASK_SETUP
#include <stdio.h>
#include <string.h>

static _Noreturn void setup_error(const char *what)
{
    perror(what);
    _exit(125);
}

int main(int argc, char **argv)
{
    struct sigaction dfl = { .sa_handler = SIG_DFL };
    sigset_t mask;
    char *const env[] = { "LC_ALL=C", NULL };
    int pending, blocked;

    if (argc < 3)
        return 2;
    pending = strcmp(argv[1], "pending") == 0;
    blocked = pending || strcmp(argv[1], "blocked") == 0;
    if (!blocked && strcmp(argv[1], "empty") != 0)
        return 2;

    closefrom(3);
    if (sigemptyset(&dfl.sa_mask) || sigaction(SIGUSR1, &dfl, NULL) ||
        sigaction(SIGTERM, &dfl, NULL))
        setup_error("setup: sigaction");
    if (sigemptyset(&mask) ||
        (blocked && (sigaddset(&mask, SIGUSR1) || sigaddset(&mask, SIGTERM))) ||
        sigprocmask(SIG_SETMASK, &mask, NULL))
        setup_error("setup: set mask");

    /* Queue signals only in this single-threaded fixture, after blocking them. */
    if (pending && (raise(SIGUSR1) || raise(SIGTERM)))
        setup_error("setup: raise");
    execve(argv[2], argv + 2, env);
    setup_error("setup: execve");
}

#else
#include <asm/unistd.h>
#include <stdint.h>

#if !defined(__aarch64__) || __SIZEOF_LONG__ != 8
#error This fixture reads the 64-bit Linux AArch64 kernel signal sets
#endif

static long call4(long nr, long a, long b, long c, long d)
{
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x8 __asm__("x8") = nr;

    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8)
                     : "memory", "cc");
    return x0;
}

static _Noreturn void finish(int code)
{
    (void)call4(__NR_exit_group, code, 0, 0, 0);
    __builtin_trap();
}

static _Noreturn void probe_error(const char *msg, long len)
{
    (void)call4(__NR_write, STDERR_FILENO, (long)msg, len, 0);
    finish(3);
}

#define PROBE_ERROR(msg) probe_error(msg "\n", sizeof(msg "\n") - 1)

static void hex16(char *out, uint64_t value)
{
    int i;
    for (i = 15; i >= 0; --i) {
        unsigned nibble = (unsigned)(value & 15);
        out[i] = (char)(nibble < 10 ? '0' + nibble : 'a' + nibble - 10);
        value >>= 4;
    }
}

__attribute__((visibility("hidden"))) _Noreturn void _start(void)
{
    uint64_t mask, pending;
    char out[34];

    /* NULL 'set': only observe the mask, never unblock or deliver signals. */
    if (call4(__NR_rt_sigprocmask, SIG_SETMASK, 0, (long)&mask, sizeof(mask)))
        PROBE_ERROR("probe: rt_sigprocmask failed");
    if (call4(__NR_rt_sigpending, (long)&pending, sizeof(pending), 0, 0))
        PROBE_ERROR("probe: rt_sigpending failed");

    hex16(out, mask);
    out[16] = ' ';
    hex16(out + 17, pending);
    out[33] = '\n';
    if (call4(__NR_write, STDOUT_FILENO, (long)out, sizeof(out), 0) != sizeof(out))
        PROBE_ERROR("probe: short or failed write");
    finish(0);
}
#endif
