#!/bin/sh
# libbxroot-runtime.so 构建脚本（P0-3 / D4 进程管理层已接入）
#
#   ./BUILD_RUNTIME.sh            构建（-O2 → -O1 → -O0 逐级回退，每级带 ICE 重试）
#   ./BUILD_RUNTIME.sh -O1        指定起始优化等级
#   ./BUILD_RUNTIME.sh clean      只删产物
#
# 为什么需要这个脚本而不是直接敲 gcc：
#
#   1. ★ 本容器 aarch64 gcc 13.3.0 有**间歇性 ICE**（internal compiler
#      error，实测出现在 fakeroot.c:292、l2s.c:520、test_l2s_rt.c:481 等，
#      位置随机、RTL/IRA 阶段段错误）。同一条命令重试几次往往就过，
#      所以下面每级优化都重试若干次。**不因为 ICE 而降低整个项目的
#      优化等级** —— 只有在重试全部失败时才逐级回退。
#   2. 构建到临时文件再 mv：失败时**不会**留下半截 .so 覆盖掉可用的旧产物。
#   3. proc.c（D4 进程管理层）是独立编译单元，需要 -I 到它所在目录。
#
# 关于宏（INTEGRATION.md §1.2，两个宏名字不同、语义不同、可以共存）：
#   -DFAKEROOT_PURE_LOGIC  存在性宏（#ifndef）→ fakeroot 只编纯逻辑
#   -DPX_PURE_LOGIC=0       取值宏（#if !PX_PURE_LOGIC）→ proc.c 编钩子层
# ★ 必须是 `-DPX_PURE_LOGIC=0` 而不是 `-DPX_PURE_LOGIC` ★
#   后者会被当成「已定义但取值为空」→ 钩子层声明被跳过而实现仍编译
#   → 整片 `unknown type name 'px_rtconfig'`。
set -u

usage() { echo 'usage: BUILD_RUNTIME.sh [-O0|-O1|-O2|clean]' >&2; }
if [ "$#" -gt 1 ]; then usage; exit 1; fi
START_OPT=${1--O2}
case "$START_OPT" in
    -O0) LEVELS=-O0 ;;
    -O1) LEVELS='-O1 -O0' ;;
    -O2) LEVELS='-O2 -O1 -O0' ;;
    clean) ;;
    *) usage; exit 1 ;;
esac

ROOT=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd -P) || exit 1
cd "$ROOT" || exit 1

check_output_dir() {
    case "$1" in
        /|/bin|/boot|/dev|/etc|/lib|/lib64|/proc|/root|/sbin|/sys|/system|/usr|/var)
            echo "Output must not be a filesystem root or system directory" >&2
            return 1
            ;;
    esac
}

# Build profiles are deliberately separate. The safe default remains gate-off until
# the complete APK guest filter chain is verified. BXROOT_BUILD_OUTPUT_DIR only
# affects the default profile; with an explicit override, clean removes only the
# runtime artifact in that selected directory. The verified profile stays fixed.
PROFILE="${BXROOT_BUILD_PROFILE:-default}"
case "$PROFILE" in
    default)
        COPYOUT_VERIFIED=0
        CLAIM_VERIFIED=0
        OUT_DIR="${BXROOT_BUILD_OUTPUT_DIR:-$ROOT/build}"
        case "$OUT_DIR" in
            /*) ;;
            *) echo "BXROOT_BUILD_OUTPUT_DIR must be absolute" >&2; exit 1 ;;
        esac
        check_output_dir "$OUT_DIR" || exit 1
        ;;
    verified)
        COPYOUT_VERIFIED="${BXROOT_BUILD_SHM_COPYOUT_VERIFIED:-}"
        CLAIM_VERIFIED="${BXROOT_BUILD_SHM_CLAIM_VERIFIED:-}"
        [ "$COPYOUT_VERIFIED" = 1 ] && [ "$CLAIM_VERIFIED" = 1 ] || {
            echo "verified profile requires BXROOT_BUILD_SHM_COPYOUT_VERIFIED=1 and BXROOT_BUILD_SHM_CLAIM_VERIFIED=1" >&2
            exit 1
        }
        OUT_DIR="$ROOT/build/verified"
        ;;
    *)
        echo "invalid BXROOT_BUILD_PROFILE: use default or verified" >&2
        exit 1
        ;;
esac
# Keep the two profile destinations distinct even through existing aliases.
check_profile_destination() {
    check_output_dir "$1" || return 1
    case "$PROFILE" in
        default) other=$(realpath -m -- "$ROOT/build/verified") || return 1 ;;
        verified) other=$(realpath -m -- "$ROOT/build") || return 1 ;;
    esac
    if [ "$1" = "$other" ]; then
        echo '❌ default 与 verified 不能共用同一产物目录' >&2
        return 1
    fi
}

# Check the physical destination too, before creating, publishing or cleaning.
OUT_DIR=$(realpath -m -- "$OUT_DIR") || exit 1
check_profile_destination "$OUT_DIR" || exit 1
if [ "${1:-}" = clean ] && [ ! -e "$OUT_DIR" ]; then
    exit 0
fi
mkdir -p -- "$OUT_DIR" || { echo "❌ 无法创建产物目录 $OUT_DIR"; exit 1; }
OUT_DIR=$(CDPATH= cd -P -- "$OUT_DIR" && pwd -P) || exit 1
check_profile_destination "$OUT_DIR" || exit 1
OUT="$OUT_DIR/libbxroot-runtime.so"
META="$OUT_DIR/BUILD-METADATA"

# Lock the output directory inode, not an artifact that clean or rename can
# replace. The lock is scoped to the subprocess that publishes or cleans.
with_output_lock() (
    if ! flock -x -w 30 9; then
        echo '❌ 无法获取运行库发布锁' >&2
        exit 1
    fi
    "$@"
) 9<"$OUT_DIR"

if [ "${1:-}" = clean ]; then
    with_output_lock rm -f -- "$OUT" || exit 1
    echo "已删除 $OUT"
    exit 0
fi

# ★ 中间产物与日志必须按进程隔离 ★
#
# 实测教训（另一个 agent 报告的，我复现确认）：`TMP` 与 `LOG` 原先都是
# **固定路径**，于是两个构建并发跑时会互相破坏：
#
#   1. `LOG=/tmp/bxroot-runtime-cc.err` —— 两边同时写同一个文件，
#      后写的把先写的清空。症状是**"编译失败但编译器输出为空"**，
#      看起来像工具坏了，实际是日志被对方覆盖。这个症状极具误导性：
#      你以为是编译器没输出，于是去查编译器。
#   2. `TMP=$OUT.tmp` —— 两个进程写同一个临时文件，`mv -f` 的时候
#      可能搬走对方写了一半的内容，或者一方 rm 掉另一方正在写的文件。
#
# 由 mktemp 独占创建临时产物，同目录发布不跨文件系统。
TMP=
META_TMP=
LOG=${BXROOT_BUILD_LOG:-}
if [ -z "$LOG" ]; then
    LOG=$(mktemp -- "${TMPDIR:-/tmp}/bxroot-runtime-cc.XXXXXX") || exit 1
else
    # Protect this destination and both standard profiles, including when
    # the current build publishes to a private override directory.
    resolved_log=$(realpath -m -- "$LOG") || exit 1
    for published_dir in "$OUT_DIR" "$ROOT/build" "$ROOT/build/verified"; do
        for published_name in libbxroot-runtime.so BUILD-METADATA; do
            published="$published_dir/$published_name"
            resolved_published=$(realpath -m -- "$published") || exit 1
            if [ "$resolved_log" = "$resolved_published" ] || [ "$LOG" -ef "$published" ]; then
                echo '❌ 编译日志不能指向已发布的运行库或元数据' >&2
                exit 1
            fi
        done
    done
    if [ -e "$LOG" ] && [ ! -f "$LOG" ]; then
        echo '❌ 编译日志路径必须是普通文件' >&2
        exit 1
    fi
fi

# 退出时清理自己的临时文件（保留日志以便排障，除非显式要求删）
cleanup_tmp() {
    if [ -n "$TMP" ]; then rm -f -- "$TMP"; fi
    if [ -n "$META_TMP" ]; then rm -f -- "$META_TMP"; fi
}
trap cleanup_tmp EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# 编译器：默认用 PATH 里的 gcc（本容器是 aarch64 原生 gcc 13.3.0）。
# 允许 CC=<交叉前缀 gcc> 覆盖，与顶层 Makefile 的 CC 变量对齐。
CC="${CC:-gcc}"

# proc.c / proc.h 所在目录（D4 域源）。允许用环境变量覆盖，
# 但默认按仓库布局推导，避免把绝对路径写死进仓库。
# 优先仓库内的 src/proc（自足），其次仓库外的 ../proc（开发期布局）。
PROC_DIR="${BXROOT_PROC_DIR:-}"
if [ -z "$PROC_DIR" ]; then
    if [ -f "$ROOT/src/proc/proc.c" ]; then
        PROC_DIR="$ROOT/src/proc"
    else
        PROC_DIR="$(cd "$ROOT/../proc" 2>/dev/null && pwd)"
    fi
fi

SRC="src/runtime/preload.c \
     src/l2s/l2s.c src/l2s/l2s-runtime.c src/l2s/l2s-count.c src/l2s/l2s-transaction.c \
     src/runtime/fakeroot.c src/runtime/crash.c src/runtime/sigsys.c \
     src/runtime/syscall_guard.c src/runtime/livepatch.c \
     src/runtime/static_exec.c src/host/host-world.c \
     src/host/session.c src/host/native-session.c"

# 警告策略：原先的 -w 会把**全部**警告静默掉 —— 包括 -Wformat=2。
# 真实教训：launcher.c 里一处 fprintf 少传两个实参（栈上取垃圾指针），
# 就是被 -w 掩盖的（现已修）。这里改为精确开启，只压掉确认无意义的类别。
#   -Wnonnull-compare：我们对所有防御性判空都会触发，属误报（函数声明带
#     __nonnull，gcc 认为判空是死代码，但这些判空正是防上层乱传 NULL 的）。
#   -Wunused-parameter：大量 hook 签名必须与 libc 原型逐字一致，用不到也得留。
#   -D_GNU_SOURCE=（空定义）：部分编译单元（l2s.c / proc.c / fakeroot.c）
#     依赖命令行提供该宏，而另一些（preload.c / sigsys.c / …）在文件头
#     自行 #define，两边一撞就是 "redefined" 告警。写成空定义后，
#     需要它的文件照样拿到特性，自备定义的文件也不再报重复。
WARN="-Wall -Wextra -Wformat=2 -Wno-nonnull-compare -Wno-unused-parameter"
CFLAGS="-shared -fPIC $WARN -D_GNU_SOURCE="
INCS="-Isrc/l2s -Isrc/runtime"
DEFS="-DFAKEROOT_PURE_LOGIC -DPX_PURE_LOGIC=0"
# Gate values are selected by PROFILE above; default is deliberately disabled.
DEFS="$DEFS -DBXROOT_SHM_COPYOUT_VERIFIED=$COPYOUT_VERIFIED"
DEFS="$DEFS -DBXROOT_SHM_CLAIM_VERIFIED=$CLAIM_VERIFIED"
# ★ 16KB 页对齐（Android 15+ 16KB 内核设备硬要求；DSHA 集成调研 §六.2）
# ★ 符号版本脚本（2026-10-26）★
# node 的 PLT 引用带版本标签（execvp@GLIBC_2.17）。导出无版本符号会让 glibc
# 版本化解析不匹配 → 钩子对 node 失效 → spawn 绕过路径翻译 → 直 exec
# app_data_file → EACCES。必须带这个脚本链接。
VERSCRIPT="-Wl,--version-script=src/proc/bxroot-hooks.ver"
LDFLAGS="-ldl -nostartfiles -Wl,-z,max-page-size=16384"

# ------------------------------------------------------------------
# 前置检查
# ------------------------------------------------------------------
if ! command -v "$CC" >/dev/null 2>&1; then
    echo "❌ 找不到编译器 $CC"; exit 1
fi
if [ -z "$PROC_DIR" ] || [ ! -f "$PROC_DIR/proc.c" ]; then
    echo "❌ 找不到 proc.c（D4 进程管理层的编译单元）"
    echo "   期望位置：$ROOT/../proc/proc.c"
    echo "   可用 BXROOT_PROC_DIR=<dir> 显式指定"
    exit 1
fi
for f in src/runtime/preload.c src/runtime/syscall_guard.c src/runtime/sigsys.c; do
    if [ ! -f "$f" ]; then
        echo "❌ 缺少源文件 $f"; exit 1
    fi
done
if compiler_version=$(timeout --kill-after=2s 5s "$CC" -dumpversion 2>>"$LOG"); then
    :
else
    rc=$?
    echo "   ❌ 无法查询编译器版本（rc=$rc，日志：$LOG）" >&2
    exit 1
fi
echo "== 构建 libbxroot-runtime.so =="
echo "   编译器     : $CC ($compiler_version)"
echo "   proc.c     : $PROC_DIR/proc.c"
echo "   profile    : $PROFILE (copyout=$COPYOUT_VERIFIED claim=$CLAIM_VERIFIED)"
echo "   output     : $OUT"
echo "   compiler log: $LOG"
echo "   start opt  : $START_OPT"

# ------------------------------------------------------------------
# 单次尝试。成功返回 0（产物已在 $TMP）。
# ------------------------------------------------------------------
attempt() {
    opt="$1"
    # shellcheck disable=SC2086
    LC_ALL=C timeout --kill-after=5s 120s "$CC" $CFLAGS "$opt" $INCS -I"$PROC_DIR" $DEFS \
        -o "$TMP" $SRC "$PROC_DIR/proc.c" $LDFLAGS "$VERSCRIPT" 2>"$LOG"
}

# 逐级优化；每级最多 10 次（ICE 是随机的，重试即可）
tier() {
    opt="$1"
    i=1
    while [ "$i" -le 10 ]; do
        # Do not validate bytes left by a failed compiler attempt.
        if [ -L "$TMP" ] || [ ! -f "$TMP" ] || ! : > "$TMP"; then
            echo '❌ 无法重置本次链接暂存文件' >&2
            return 1
        fi
        if attempt "$opt"; then
            echo "   ✅ 链接成功（$opt，第 $i 次尝试）"
            return 0
        else
            rc=$?
        fi
        if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
            echo "   ❌ $opt 编译超时或被终止（rc=$rc，日志：$LOG）" >&2
            return 1
        fi
        if ! grep -q 'internal compiler error' "$LOG"; then
            echo "   ❌ $opt 编译失败（rc=$rc，非 ICE）"
            echo "--- 编译器输出 ---"
            cat "$LOG"
            return 1
        fi
        echo "   gcc ICE（$opt 第 $i 次），重试"
        i=$((i + 1))
    done
    echo "   ⚠️  $opt 连续 10 次 ICE，回退下一级优化"
    return 2
}

TMP=$(mktemp "$OUT_DIR/.libbxroot-runtime.XXXXXX") || exit 1
RC=0

for opt in $LEVELS; do
    tier "$opt"
    RC=$?
    case "$RC" in
    0) break ;;
    1) exit 1 ;;                 # 真错误，不回退；EXIT 清理暂存文件
    *) continue ;;                # 持续 ICE → 试下一级
    esac
done

if [ "$RC" -ne 0 ]; then
    echo "❌ 所选优化等级均因 ICE 失败（$LEVELS，各 10 次）"
    echo "   这是已知的编译器问题，请稍后重跑；旧产物未被破坏。"
    exit 1
fi

# 校验本次独立临时产物；验证失败不能覆盖上一份可用库或元数据。
if [ -L "$TMP" ] || [ ! -f "$TMP" ]; then
    echo '❌ 链接产物不是普通文件' >&2
    exit 1
fi
SIZE=$(wc -c < "$TMP") || exit 1
[ "$SIZE" -gt 0 ] || { echo "❌ 链接产物为空" >&2; exit 1; }
DYNAMIC_SYMBOLS=$(nm -D --defined-only "$TMP") || {
    echo "❌ 无法读取本次链接产物的动态符号表" >&2
    exit 1
}
SYMBOL_NAMES=$(printf '%s\n' "$DYNAMIC_SYMBOLS" | awk 'NF >= 3 {print $3}') || exit 1
NSYM=$(printf '%s\n' "$SYMBOL_NAMES" | awk 'NF {n++} END {print n+0}') || exit 1

# D4 的进程管理符号必须在**动态符号表**里。
#
# ★ 为什么这一条必须让构建失败（而不是打个 ⚠️ 就走）★
#
# 这处是回归第 9 项唯一的实质内容，而它此前**永远不会让构建变红**：
# `MISSING` 非空时只打印一行 ⚠️ 然后 `exit 0`。实测（红队复核）：往清单里
# 塞一个不存在的符号 `THIS_SYMBOL_DOES_NOT_EXIST_ZZZ`，得到
#     ⚠️  未导出的 D4 符号: THIS_SYMBOL_DOES_NOT_EXIST_ZZZ
# 而退出码是 **0**。
#
# 后果不是"少个功能"而是**静默失效**：LD_PRELOAD 靠动态符号表插入，符号
# 漏导出意味着那个钩子根本没被装上，而进程照样能跑 —— 容器在那条路径上
# 悄悄失去翻译/fakeroot/进程管理能力，现象离原因极远。
# 这正是本文档自己点名"只有构建期检查能拦住"的那类缺陷，所以这里必须
# 硬失败。
#
# 顺带修正一处**文档错误**：注释原写"19 个符号"，实际清单是 23 个。
# 用下面的计数自动核对，避免以后再漂移。
D4="fork vfork posix_spawn posix_spawnp kill killpg tgkill tkill system popen \
    execve execv execvp execvpe execl execlp execle execveat fexecve \
    waitpid wait4 wait3 waitid"
D4_N=0
for s in $D4; do D4_N=$((D4_N + 1)); done

MISSING=""
for s in $D4; do
    if ! printf '%s\n' "$SYMBOL_NAMES" | grep -Eq "^${s}(@@.*)?$"; then
        MISSING="$MISSING $s"
    fi
done
if [ -n "$MISSING" ]; then
    echo "   ❌ 未导出的 D4 符号:$MISSING"
    echo "      （共核对 $D4_N 个；漏导出 = 对应钩子静默失效，容器照样能启动，"
    echo "        只是那条路径上不再有翻译/fakeroot/进程管理）"
    echo "      构建按失败处理。"
    exit 1
fi
for s in execl execle execlp execv execve execvp execvpe execveat; do
    case "$s" in execveat) expected=GLIBC_2.34 ;; *) expected=GLIBC_2.17 ;; esac
    if ! printf '%s\n' "$SYMBOL_NAMES" | grep -Fxq "$s@@$expected"; then
        echo "❌ 缺少默认版本导出 $s@@$expected" >&2
        exit 1
    fi
done
for s in bx_host_world_enabled bx_host_world_exec bx_host_world_classify bx_host_world_resolve \
         bx_host_world_classify_mapped bx_host_world_exec_mapped bx_host_world_prepare_mapped \
         bx_host_world_prepare bx_host_world_dispose bx_host_world_build_env \
         bx_host_world_free_env bx_host_world_init_path bx_host_world_guest_path \
         bx_host_world_script_access bx_native_session_capture bx_native_session_init \
         bx_native_session_value bx_session_create_fd bx_session_read \
         bx_session_to_host bx_session_to_guest; do
    printf '%s\n' "$SYMBOL_NAMES" | grep -Fxq "$s" || {
        echo "missing native backend symbol: $s"; exit 1;
    }
done
echo "   ✅ D4 进程管理符号全部导出（$D4_N/$D4_N，含 waitpid/wait4/wait3/waitid）"

# Stage metadata first, then publish by rename; never truncate the old file.
# Publishing two directory entries is not a single atomic transaction.
if [ -d "$META" ]; then
    echo "❌ 构建能力元数据路径是目录" >&2
    exit 1
fi
checksum=$(sha256sum < "$TMP") || exit 1
checksum=${checksum%% *}
META_TMP=$(mktemp "$OUT_DIR/.BUILD-METADATA.XXXXXX") || exit 1
printf 'profile=%s\ncopyout_verified=%s\nclaim_verified=%s\ncompiler=%s\noptimization=%s\nruntime_sha256=%s\n' \
    "$PROFILE" "$COPYOUT_VERIFIED" "$CLAIM_VERIFIED" "$CC" "$opt" "$checksum" > "$META_TMP" || {
        echo "❌ 无法写入暂存的构建能力元数据" >&2
        exit 1
    }
publish_runtime() {
    # Recheck while holding the lock, before replacing either entry.
    if [ -d "$META" ]; then
        echo '❌ 构建能力元数据路径是目录' >&2
        return 1
    fi
    mv -fT -- "$TMP" "$OUT" || { echo "❌ 发布库失败" >&2; return 1; }
    mv -fT -- "$META_TMP" "$META" || { echo "❌ 发布元数据失败" >&2; return 1; }
}
with_output_lock publish_runtime || exit 1
META_TMP=
echo "   产物: $OUT"
echo "   大小: $SIZE 字节"
echo "   导出符号（nm -D --defined-only）: $NSYM"
exit 0
