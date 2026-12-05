#!/bin/sh
# 协同测试运行器 —— l2s × fakeroot 在同一进程里的交互
#
#   ./RUN_INTEGRATION.sh          编译 + 运行
#   ./RUN_INTEGRATION.sh ubsan    带 UndefinedBehaviorSanitizer
#   ./RUN_INTEGRATION.sh --compile-only  仅编译链接，不执行探针
#
# 注意：本容器 aarch64 gcc 13.3.0 会间歇性内部编译器错误（ICE），
# 所以带重试循环。实测 fakeroot.c 的 fakeroot_lookup() 在 RTL/IRA 阶段
# 大约每两次编译崩一次。
#
# ★ 路径修正 ★ 与 RUN_TESTS.sh 同因：原脚本 cd 到 test/ 后按**老布局**
# 引用 l2s.c / fakeroot.c，源码迁到 src/ 后即失效。改为以仓库根为 cwd，
# 源文件写全路径。
set -eu
mode=${1-plain}
if [ "$#" -gt 1 ] || { [ "$mode" != plain ] && [ "$mode" != ubsan ] && [ "$mode" != --compile-only ]; }; then
    echo 'usage: RUN_INTEGRATION.sh [plain|ubsan|--compile-only]' >&2
    exit 1
fi
ROOT=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
BASE=$(CDPATH= cd -P -- "${TMPDIR:-/tmp}" && pwd -P)
cd "$ROOT"
umask 077
W=$(mktemp -d "${BASE%/}/bxroot-integration-XXXXXX")
case "$W" in "${BASE%/}"/bxroot-integration-??????) ;; *) exit 2 ;; esac
uid=$(id -u)
cleanup() {
    if [ ! -L "$W" ] && [ -d "$W" ] &&
       [ "$(CDPATH= cd -P -- "$W" && pwd -P)" = "$W" ] &&
       [ "$(stat -c '%a:%u' -- "$W")" = "700:$uid" ]; then
        rm -rf -- "${W:?}"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
CC=${CC:-gcc}
# ICE recognition uses GCC's English diagnostic.
export LC_ALL=C

retry_build() {
    i=1
    while [ "$i" -le 10 ]; do
        probe="$W/probe-$i"
        if timeout --kill-after=2s 60s "$CC" "$@" -o "$probe" 2>"$W/compiler.log"; then
            return 0
        else
            rc=$?
        fi
        if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ] ||
           ! grep -q 'internal compiler error' "$W/compiler.log"; then
            cat "$W/compiler.log" >&2
            echo "FAIL: integration compiler rc=$rc" >&2
            return "$rc"
        fi
        echo "gcc ICE（第 $i 次），重试"
        i=$((i + 1))
    done
    echo "gcc 持续 ICE，退回 -O0"
    probe="$W/probe-fallback"
    timeout --kill-after=2s 60s "$CC" "$@" -O0 -o "$probe"
}

SRC="test/test_integration.c src/l2s/l2s-runtime.c src/l2s/l2s.c src/runtime/fakeroot.c"
FLAGS="-std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -DFAKEROOT_PURE_LOGIC -Itest -Isrc/l2s -Isrc/runtime"

case "$mode" in
ubsan)
    # ASan 在本容器不可用（外层 proot 吞掉预加载），只用 UBSan。
    retry_build -O1 -g $FLAGS \
        -fsanitize=undefined -fno-sanitize-recover=all $SRC
    ;;
*)
    retry_build -O1 $FLAGS $SRC
    ;;
esac
if [ -L "$probe" ] || [ ! -f "$probe" ] || [ ! -s "$probe" ] || [ ! -x "$probe" ]; then
    echo 'FAIL: integration compiler did not produce an executable file' >&2
    exit 1
fi
if [ "$mode" = --compile-only ]; then
    echo INTEGRATION_COMPILE_PASS
    exit 0
fi
rc=0
(cd "$W" && TMPDIR=. timeout --kill-after=5s 45s "$probe") >"$W/probe.log" 2>&1 || rc=$?
cat "$W/probe.log"
[ "$rc" -eq 0 ] || exit "$rc"
hits=$(grep -Fxc -- 'RESULT: PASS' "$W/probe.log") || {
    case $? in 1) hits=0 ;; *) hits=error ;; esac
}
[ "$hits" = 1 ] || {
    echo "FAIL: integration expected one 'RESULT: PASS', got $hits" >&2
    exit 1
}
