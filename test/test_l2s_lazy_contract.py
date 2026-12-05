#!/usr/bin/env python3
"""Exercise lazy-init result handling with in-memory callbacks, not live hooks."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature + "\n{")
    return source[start:source.index("\n}\n", start) + 3]


def main():
    source = (ROOT / "src/runtime/preload.c").read_text(encoding="utf-8")
    fixture = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#define MAX_PATH_LEN 128
static int enabled, calls, init_error;
static const char *target;
static int file_kind = S_IFLNK;
static int l2s_rt_enabled(void) { return enabled; }
static int l2s_enable_core(void) {
    ++calls;
    errno = EINVAL;
    if (init_error) return init_error;
    enabled = 1;
    return 0;
}
static int fake_lstat(const char *path, struct stat *st) {
    if (strcmp(path, "missing") == 0) { errno = ENOENT; return -1; }
    st->st_mode = file_kind; return 0;
}
static ssize_t fake_readlink(const char *path, char *buf, size_t cap) {
    if (strcmp(path, "embedded-nul") == 0) {
        static const char content[] = ".l2s.example0001\0suffix";
        if (cap < sizeof(content) - 1) return -1;
        memcpy(buf, content, sizeof(content) - 1);
        return sizeof(content) - 1;
    }
    const char *text = strcmp(path, "ordinary") == 0 ? "ordinary-target" : target;
    size_t n = strlen(text);
    if (n > cap) n = cap;
    memcpy(buf, text, n);
    return n;
}
static int (*real_lstat)(const char *, struct stat *) = fake_lstat;
static ssize_t (*real_readlink)(const char *, char *, size_t) = fake_readlink;
''' + function(source, "int bxroot_l2s_lazy_enable(const char *host_path)") + \
        function(source, "static int l2s_lazy_rename(const char *source, const char *destination)") + r'''
int main(void) {
    init_error = -EACCES;
    target = ".l2s.example0001";
    file_kind = S_IFREG;
    if (bxroot_l2s_lazy_enable("fixture") != 0 || calls != 0) return 1;
    file_kind = S_IFLNK;
    target = "ordinary-link";
    if (bxroot_l2s_lazy_enable("fixture") != 0 || calls != 0) return 2;
    target = "store/.l2s.example0001";
    errno = EBUSY;
    if (bxroot_l2s_lazy_enable("fixture") != -EACCES || calls != 1 || enabled || errno != EBUSY) return 3;
    init_error = 0;
    if (bxroot_l2s_lazy_enable("fixture") != 1 || calls != 2 || !enabled || errno != EBUSY) return 4;
    if (bxroot_l2s_lazy_enable("fixture") != 0 || calls != 2) return 5;
    enabled = calls = 0;
    init_error = -EACCES;
    if (l2s_lazy_rename("ordinary", "ordinary") != 0 || calls != 0) return 6;
    if (l2s_lazy_rename("alias", "alias") != -EACCES || calls != 1) return 7;
    if (l2s_lazy_rename("ordinary", "alias") != -EACCES || calls != 2) return 8;
    if (bxroot_l2s_lazy_enable("embedded-nul") != 0 || calls != 2) return 9;
    char truncated[MAX_PATH_LEN * 2];
    memset(truncated, 'x', sizeof(truncated) - 1);
    memcpy(truncated, ".l2s.", 5);
    truncated[sizeof(truncated) - 1] = '\0';
    target = truncated;
    if (bxroot_l2s_lazy_enable("fixture") != 0 || calls != 2) return 10;
    errno = EBUSY;
    if (bxroot_l2s_lazy_enable("missing") != 0 || calls != 2 || errno != EBUSY) return 11;
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix="bxroot-l2s-lazy-contract-") as tmp:
        src = Path(tmp) / "fixture.c"
        binary = Path(tmp) / "fixture"
        src.write_text(fixture, encoding="utf-8")
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-o", str(binary), str(src)],
                       check=True, timeout=30)
        subprocess.run([str(binary)], check=True, timeout=5)
        core_fixture = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
static pthread_mutex_t g_l2s_init_mutex = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local int g_l2s_init_reentry;
static int g_l2s_init_state, core_error, core_calls;
static int l2s_enable_core_impl(void) { ++core_calls; return core_error; }
''' + function(source, "static int l2s_enable_core(void)") + r'''
static pthread_barrier_t start;
static int results[8];
static void *worker(void *arg) {
    int *result = arg;
    int rc = pthread_barrier_wait(&start);
    if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD) { *result = 1; return NULL; }
    *result = l2s_enable_core();
    return NULL;
}

static int concurrent_case(int expected) {
    pthread_t threads[8];
    g_l2s_init_state = core_calls = 0;
    core_error = expected;
    if (pthread_barrier_init(&start, NULL, 8) != 0) return 1;
    for (int i = 0; i < 8; ++i)
        if (pthread_create(&threads[i], NULL, worker, &results[i]) != 0) return 1;
    for (int i = 0; i < 8; ++i)
        if (pthread_join(threads[i], NULL) != 0 || results[i] != expected) return 1;
    return pthread_barrier_destroy(&start) != 0 || core_calls != 1 ||
           g_l2s_init_state != (expected == 0 ? 1 : expected);
}

int main(void) {
    core_error = -ENOSPC;
    if (l2s_enable_core() != -ENOSPC || core_calls != 1 || g_l2s_init_state != -ENOSPC) return 1;
    core_error = 0;
    if (l2s_enable_core() != -ENOSPC || core_calls != 1 || g_l2s_init_reentry) return 2;
    g_l2s_init_state = 0;
    if (l2s_enable_core() != 0 || core_calls != 2 || g_l2s_init_state != 1) return 3;
    if (l2s_enable_core() != 0 || core_calls != 2 || g_l2s_init_reentry) return 4;
    g_l2s_init_reentry = 1;
    if (l2s_enable_core() != -EDEADLK || core_calls != 2 || !g_l2s_init_reentry) return 5;
    g_l2s_init_reentry = 0;
    if (concurrent_case(0)) return 6;
    if (concurrent_case(-ENOSPC)) return 7;
    return 0;
}
'''
        src.write_text(core_fixture, encoding="utf-8")
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pthread",
                        "-o", str(binary), str(src)], check=True, timeout=30)
        subprocess.run([str(binary)], check=True, timeout=5)
        start = source.index("static void init_l2s(void) {")
        end = source.index("\n}\n", start) + 3
        diagnostic_fixture = r'''
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define LOG(...) ((void)0)
static int g_fix_symlink_size, calls;
static int l2s_enable_core(void) {
    ++calls;
    errno = EINVAL;
    return getenv("FIXTURE_FAIL") ? -ENOSPC : 0;
}
''' + source[start:end] + r'''
int main(void) {
    errno = EBUSY;
    init_l2s();
    return errno != EBUSY || !g_fix_symlink_size ||
           calls != (getenv("BXROOT_LINK2SYMLINK")[0] == '1');
}
'''
        src.write_text(diagnostic_fixture, encoding="utf-8")
        subprocess.run(["gcc", "-std=c11", "-O1", "-D_FORTIFY_SOURCE=2", "-Wall", "-Wextra", "-Werror",
                        "-o", str(binary), str(src)], check=True, timeout=30)
        for on, fail in (("0", True), ("1", False), ("1", True)):
            env = {"BXROOT_LINK2SYMLINK": on, "BXROOT_FIX_SYMLINK_SIZE": "1"}
            if fail:
                env["FIXTURE_FAIL"] = "1"
            result = subprocess.run([str(binary)], env=env, capture_output=True, text=True, timeout=5)
            expected = "bxroot: requested l2s initialization failed (errno=28)\n" if on == "1" and fail else ""
            if (result.returncode, result.stdout, result.stderr) != (0, "", expected):
                raise AssertionError(f"init diagnostics: rc={result.returncode} {result.stderr!r}")
    print("L2S_LAZY_CONTRACT_PASS cases=21")


if __name__ == "__main__":
    main()
