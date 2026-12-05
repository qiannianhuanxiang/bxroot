/*
 * AArch64 static-exec fixed-address reexec fixture.
 *
 * Build this as a no-interpreter ET_EXEC at 0x400000. The initial image calls
 * px_static_exec through a function pointer exported by the glibc setup
 * process. The reload target shares the same fixed PT_LOAD range; the wide
 * target additionally has a PT_LOAD at 0x500000 for the safe-refusal case.
 */
#include <elf.h>
#include <stdint.h>

#define NR_WRITE       64
#define NR_MUNMAP      215
#define NR_MMAP        222
#define NR_RT_SIGPROCMASK 135
#define NR_EXIT_GROUP  94
#define SIG_SETMASK    2
#define MAP_PRIVATE    2
#define MAP_ANONYMOUS  0x20
#define MAP_FIXED_NOREPLACE 0x100000
#define PROT_READ      1
#define PROT_WRITE     2
#define EXPECTED_MASK  UINT64_C(0x4200) /* blocked SIGUSR1 and SIGTERM */

#if defined(STATIC_EXEC_REEXEC_TARGET) && defined(STATIC_EXEC_WIDE_LAYOUT)
__attribute__((section(".late"), used, aligned(4096)))
static const unsigned char late_load_anchor[4096] = { 0x5a };
#endif

static long raw_call6(long nr, long a0, long a1, long a2,
                      long a3, long a4, long a5)
{
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    register long x8 __asm__("x8") = nr;

    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
                     : "memory", "cc");
    return x0;
}

static _Noreturn void raw_exit(int code)
{
    (void)raw_call6(NR_EXIT_GROUP, code, 0, 0, 0, 0, 0);
    __builtin_trap();
}

#if !defined(STATIC_EXEC_REEXEC_TARGET)
static int text_eq(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static int text_has_prefix(const char *s, const char *prefix)
{
    while (*prefix != '\0') {
        if (*s++ != *prefix++)
            return 0;
    }
    return 1;
}

static uintptr_t parse_hex(const char *s)
{
    uintptr_t value = 0;
    int digits = 0;

    while (*s != '\0') {
        unsigned d;
        if (*s >= '0' && *s <= '9')
            d = (unsigned)(*s - '0');
        else if (*s >= 'a' && *s <= 'f')
            d = (unsigned)(*s - 'a' + 10);
        else if (*s >= 'A' && *s <= 'F')
            d = (unsigned)(*s - 'A' + 10);
        else
            return 0;
        value = (value << 4) | d;
        ++digits;
        ++s;
    }
    return digits != 0 ? value : 0;
}

static unsigned long page_size_from_stack(uintptr_t *sp)
{
    uintptr_t argc = *sp++;
    char **env = (char **)(sp + argc + 1);
    uintptr_t *aux;

    while (*env != 0)
        ++env;
    aux = (uintptr_t *)(env + 1);
    while (aux[0] != AT_NULL) {
        if (aux[0] == AT_PAGESZ && aux[1] != 0)
            return (unsigned long)aux[1];
        aux += 2;
    }
    return 4096;
}
#endif

static _Noreturn void write_and_exit(const char *text, unsigned long len, int code)
{
    (void)raw_call6(NR_WRITE, 1, (long)(uintptr_t)text, (long)len, 0, 0, 0);
    raw_exit(code);
}

#if defined(STATIC_EXEC_REEXEC_TARGET)
static __attribute__((used, noinline)) int fixture_target_main(void)
{
    uint64_t mask = 0;
    static const char ok[] = "STATIC_EXEC_ET_EXEC_RELOAD_TARGET_OK\n";
    static const char bad[] = "STATIC_EXEC_ET_EXEC_RELOAD_BAD_MASK\n";
    long r = raw_call6(NR_RT_SIGPROCMASK, SIG_SETMASK, 0,
                       (long)(uintptr_t)&mask, sizeof mask, 0, 0);

    if (r == 0 && mask == EXPECTED_MASK)
        write_and_exit(ok, sizeof ok - 1, 0);
    write_and_exit(bad, sizeof bad - 1, 41);
}
#else
static __attribute__((used, noinline)) int fixture_initial_main(uintptr_t *sp)
{
    uintptr_t *const initial_sp = sp;
    uintptr_t argc = *sp++;
    char **env = (char **)(sp + argc + 1);
    const char *fn_text = 0, *errno_text = 0, *target = 0, *mode = 0;
    uintptr_t fn_bits, errno_bits;
    typedef int (*static_exec_fn)(const char *, const char *,
                                  char *const [], char *const []);
    static_exec_fn static_exec;
    int *errno_slot;
    char *const empty_env[] = { 0 };
    char *target_argv[2];
    long rc;

    while (*env != 0) {
        if (text_has_prefix(*env, "PX_STATIC_EXEC_FN="))
            fn_text = *env + sizeof("PX_STATIC_EXEC_FN=") - 1;
        else if (text_has_prefix(*env, "PX_ERRNO_PTR="))
            errno_text = *env + sizeof("PX_ERRNO_PTR=") - 1;
        else if (text_has_prefix(*env, "PX_TARGET_PATH="))
            target = *env + sizeof("PX_TARGET_PATH=") - 1;
        else if (text_has_prefix(*env, "PX_MODE="))
            mode = *env + sizeof("PX_MODE=") - 1;
        ++env;
    }
    fn_bits = fn_text != 0 ? parse_hex(fn_text) : 0;
    errno_bits = errno_text != 0 ? parse_hex(errno_text) : 0;
    if (fn_bits == 0 || errno_bits == 0 || target == 0 || mode == 0)
        return 20;

    static_exec = (static_exec_fn)fn_bits;
    errno_slot = (int *)errno_bits;
    target_argv[0] = (char *)target;
    target_argv[1] = 0;

    if (text_eq(mode, "rollback")) {
        unsigned long ps = page_size_from_stack(initial_sp);
        void *const conflict = (void *)(uintptr_t)0x500000UL;
        long mapped = raw_call6(NR_MMAP, (long)(uintptr_t)conflict, (long)ps,
                                PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                                -1, 0);
        if (mapped != (long)(uintptr_t)conflict)
            return 21;

        rc = static_exec(target, 0, target_argv, empty_env);
        if (rc != -1 || *errno_slot != 17) /* EEXIST */
            return 22;
        if (raw_call6(NR_MUNMAP, (long)(uintptr_t)conflict, (long)ps, 0, 0, 0, 0) != 0)
            return 23;
        {
            uint64_t mask = 0;
            static const char ok[] = "STATIC_EXEC_ET_EXEC_SAFE_ROLLBACK_TARGET_OK\n";
            long r = raw_call6(NR_RT_SIGPROCMASK, SIG_SETMASK, 0,
                               (long)(uintptr_t)&mask, sizeof mask, 0, 0);
            if (r != 0 || mask != EXPECTED_MASK)
                return 24;
            write_and_exit(ok, sizeof ok - 1, 0);
        }
    }
    if (!text_eq(mode, "reload"))
        return 25;

    (void)static_exec(target, 0, target_argv, empty_env);
    return 26; /* Successful static_exec never returns. */
}
#endif

#if defined(__aarch64__)
__asm__(
    ".text\n"
    ".globl _start\n"
    ".type _start,%function\n"
    "_start:\n"
#if defined(STATIC_EXEC_REEXEC_TARGET)
    "    bl fixture_target_main\n"
#else
    "    mov x0, sp\n"
    "    bl fixture_initial_main\n"
#endif
    "    mov x8, #94\n"
    "    svc #0\n"
    "    brk #0\n"
    ".size _start, .-_start\n");
#else
#error This fixture must be built for AArch64
#endif
