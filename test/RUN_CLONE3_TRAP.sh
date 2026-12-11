#!/bin/sh
# ---------------------------------------------------------------------
# Android 11-14 SECCOMP_RET_TRAP(clone3=435) 对抗性端到端验证
#
# 验证：
#   1. 基线对照（无 BXROOT_PATCH_CLONE3）：在 SECCOMP_RET_TRAP(435) 下，
#      glibc pthread_create 必然被内核强杀（SIGSYS, exit=159）—— 复现真机故障；
#   2. 修复验证（LD_PRELOAD=libbxroot-runtime.so + BXROOT_PATCH_CLONE3=1）：
#      - pthread_create 多线程并发创建与 join 全部成功；
#      - posix_spawn 子进程创建并 waitpid 成功；
#      - 直接 syscall(435, ...) 返回 -1 且 errno == ENOSYS；
#      - bxroot_livepatch_clone3_hits() >= 1。
# ---------------------------------------------------------------------
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
RT="${BXROOT_RUNTIME_SO:-$ROOT/build/libbxroot-runtime.so}"
NCC=${NATIVE_CC:-gcc}

case "$(uname -m)" in
aarch64|arm64) ;;
*) echo "⏭️  跳过：本机非 aarch64（$(uname -m)）"; exit 2 ;;
esac

[ -f "$RT" ] || { echo "❌ 缺少 $RT，请先运行 ./BUILD_RUNTIME.sh"; exit 1; }

W=$(mktemp -d "${TMPDIR:-/tmp}/bxroot-clone3-trap-XXXXXX")
trap 'rm -rf "$W"' EXIT

cat > "$W/guest.c" << 'EOF'
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
__attribute__((weak)) int bxroot_livepatch_clone3_hits(void);

static void *worker(void *arg)
{
    int id = *(int *)arg;
    return (void *)(long)(id * 10 + 1);
}

int main(void)
{
    pthread_t th[4];
    int ids[4] = {1, 2, 3, 4};
    for (int i = 0; i < 4; i++) {
        int rc = pthread_create(&th[i], NULL, worker, &ids[i]);
        if (rc != 0) {
            fprintf(stderr, "FAIL pthread_create[%d] rc=%d\n", i, rc);
            return 10;
        }
    }
    for (int i = 0; i < 4; i++) {
        void *ret = NULL;
        pthread_join(th[i], &ret);
        if ((long)ret != ids[i] * 10 + 1) {
            fprintf(stderr, "FAIL pthread_join[%d] ret=%ld\n", i, (long)ret);
            return 11;
        }
    }

    /* Verify direct syscall(435, ...) returns -1/ENOSYS instead of SIGSYS */
    errno = 0;
    long r435 = syscall(435, NULL, 0);
    if (r435 != -1 || errno != ENOSYS) {
        fprintf(stderr, "FAIL syscall(435) r=%ld errno=%d (want -1/ENOSYS=%d)\n",
                r435, errno, ENOSYS);
        return 12;
    }

    /* Verify posix_spawn also falls back cleanly to clone(2) */
    pid_t pid = -1;
    char *av[] = { "/bin/true", NULL };
    int sp = posix_spawn(&pid, "/bin/true", NULL, NULL, av, environ);
    if (sp != 0 || pid <= 0) {
        fprintf(stderr, "FAIL posix_spawn rc=%d pid=%d\n", sp, (int)pid);
        return 13;
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        fprintf(stderr, "FAIL waitpid st=%d\n", st);
        return 14;
    }

    int c3_hits = bxroot_livepatch_clone3_hits ? bxroot_livepatch_clone3_hits() : -1;
    printf("PASS threads=4 syscall435=ENOSYS posix_spawn=0 clone3_hits=%d\n", c3_hits);
    if (c3_hits < 1) {
        fprintf(stderr, "FAIL clone3_hits=%d (expected >= 1)\n", c3_hits);
        return 15;
    }
    return 0;
}
EOF

"$NCC" -O1 -Wall -Wextra -o "$W/trap" "$ROOT/test/clone3/seccomp_trap_clone3.c" || exit 1
"$NCC" -O1 -Wall -Wextra -pthread -o "$W/guest" "$W/guest.c" || exit 1

echo "== 1. 基线对照：无 BXROOT_PATCH_CLONE3，预期被 SECCOMP_RET_TRAP(435) 以 159 杀掉 =="
LD_PRELOAD="$RT" BXROOT_PATCH_CLONE3=0 "$W/trap" "$W/guest" >/dev/null 2>&1
rc_base=$?
echo "baseline exit=$rc_base"
if [ "$rc_base" -ne 159 ]; then
    echo "❌ 基线对照未复现 SIGSYS(159)，实得 $rc_base（无法证明探针判别力）"
    exit 1
fi
echo "✓ 基线精准复现 exit=159 (SIGSYS)"

echo "== 2. 修复验证：BXROOT_PATCH_CLONE3=1，预期多线程 + posix_spawn + syscall(435) 全通 =="
out=$(LD_PRELOAD="$RT" BXROOT_PATCH_CLONE3=1 BXROOT_VERBOSE=1 "$W/trap" "$W/guest" 2>&1)
rc_fix=$?
echo "$out"
echo "fixed exit=$rc_fix"
if [ "$rc_fix" -ne 0 ]; then
    echo "❌ 修复验证失败 exit=$rc_fix"
    exit 1
fi
printf '%s\n' "$out" | grep -q 'PASS threads=4 syscall435=ENOSYS posix_spawn=0 clone3_hits=' || {
    echo "❌ 缺少预期 PASS 输出"
    exit 1
}

echo "RESULT: PASS"
exit 0
