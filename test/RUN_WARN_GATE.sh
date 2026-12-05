#!/system/bin/sh
# =====================================================================
# bxroot 编译告警门禁
# =====================================================================
#
# 为什么需要这个脚本
# ------------------
# BUILD_RUNTIME.sh 原来用 `-w`，把**全部**警告静默掉了。这不是"图省事"，
# 而是造成过真实缺陷：
#
#   launcher.c 里一处 `fprintf(fd, fmt, a, b, c)` 少传了两个实参，
#   被调用方从栈上取到垃圾指针 → 进程 exit 139。编译期本可由
#   -Wformat=2 直接拦下，但 -w 把它一起关掉了，直到有人肉眼看代码
#   才发现。
#
# 所以修复分两步：
#   ① BUILD_RUNTIME.sh 改用精确警告集（-Wall -Wextra -Wformat=2，
#      只压掉确认无意义的 -Wnonnull-compare / -Wunused-parameter）；
#   ② 本脚本作为**独立门禁**跑在回归里 —— 编译通过不等于没有回归，
#      新代码带进来的告警必须让 CI 变红，否则下次还会有人用 -w 图快。
#
# 判据
# ----
# 对每个编译单元做**真实编译**（`-c -o /dev/null`，与构建同级别 -O1），
# 统计 `warning:` 行数。任何一条都算失败。
#
# ★ 为什么不是 -fsyntax-only ★
# 实测：同一份 launcher.c，-fsyntax-only 报 0 条，-c -O1 报 3 条。
# 后端才产生的告警（-Wformat-truncation / -Wstringop-truncation 等）
# 全部漏掉。本门禁的价值就是"不让告警被静默"，用 -fsyntax-only 等于
# 自己把同一类问题又静默了一遍。详见下方循环里的注释。
#
# 已知的两类"假告警"及其处理
# --------------------------
# ① `"_GNU_SOURCE" redefined`
#    部分文件（preload.c / sigsys.c / livepatch.c / launcher.c / bridge.c）
#    在文件头自行 #define _GNU_SOURCE，另一些（l2s.c / proc.c /
#    fakeroot.c）依赖命令行提供。两边都传就会重复定义。
#    → 构建脚本改为传**空定义** `-D_GNU_SOURCE=`：需要它的文件照样拿到
#      特性，自备定义的文件不再报重复。本脚本沿用同一写法。
#    注意：**不要**改用 -Wno-cpp 掩盖。那会连 `#warning` 和
#    `#if` 中的可疑写法一起吞掉，属于用 -w 换了个马甲。
#
# ② `-Wnonnull-compare`（防御性判空）
#    我们对几乎所有 hook 入口都做 `if (path == NULL) { errno = EFAULT; ... }`。
#    这些 hook 声明带 `__nonnull`（必须与 libc 原型逐字一致，否则
#    LD_PRELOAD 插入的符号签名对不上），于是 gcc 认定判空是死代码。
#    但这些判空恰恰是防上层乱传 NULL 的，不能删。
#    → 显式 -Wno-nonnull-compare。
#
# 用法
# ----
#   sh RUN_WARN_GATE.sh          # 门禁：有告警则 exit 1
#   sh RUN_WARN_GATE.sh -v       # 同时打印每条告警的上下文
#
# 退出码
# ------
#   0 = 零告警
#   1 = 有告警（回归失败）
#   2 = 环境问题（找不到 gcc / 源文件）
# =====================================================================

set -u

VERBOSE=0
[ "${1:-}" = "-v" ] && VERBOSE=1

# ---------------------------------------------------------------------
# 定位仓库根目录：以 BUILD_RUNTIME.sh 为锚点，避免依赖调用者的 cwd
# ---------------------------------------------------------------------
SELF_DIR=$(dirname "$0")
ROOT=$(cd "$SELF_DIR/.." && pwd)
cd "$ROOT" || { echo "❌ 无法进入仓库根目录"; exit 2; }

CC="${CC:-gcc}"
command -v "$CC" >/dev/null 2>&1 || { echo "❌ 找不到编译器 $CC"; exit 2; }

# proc.c 的编译单元位置（与 BUILD_RUNTIME.sh 保持同一套回退逻辑）
PROC_DIR=""
if [ -n "${BXROOT_PROC_DIR:-}" ]; then
    PROC_DIR="$BXROOT_PROC_DIR"
elif [ -f "src/proc/proc.c" ]; then
    PROC_DIR="src/proc"
elif [ -f "../proc/proc.c" ]; then
    PROC_DIR="../proc"
fi
if [ -z "$PROC_DIR" ] || [ ! -f "$PROC_DIR/proc.c" ]; then
    echo "❌ 缺少必需编译单元: ${PROC_DIR:-src/proc}/proc.c" >&2
    exit 2
fi

# ---------------------------------------------------------------------
# 与 BUILD_RUNTIME.sh 完全一致的警告策略。
# 这里刻意**复制**而不是 source 构建脚本 —— 构建脚本会在被 source 时
# 直接开始编译，门禁必须能独立跑。
# 两处若不一致，本脚本结尾会检测（见底下 SANITY 段）。
# ---------------------------------------------------------------------
WARN="-Wall -Wextra -Wformat=2 -Wno-nonnull-compare -Wno-unused-parameter"
BASE="-shared -fPIC $WARN -D_GNU_SOURCE= -Isrc/l2s -Isrc/runtime"
DEFS="-DFAKEROOT_PURE_LOGIC -DPX_PURE_LOGIC=0"

# ---------------------------------------------------------------------
# 一致性自检：确保本脚本的警告集没和构建脚本漂移
# ---------------------------------------------------------------------
if [ -f BUILD_RUNTIME.sh ]; then
    if ! grep -q 'Wno-nonnull-compare' BUILD_RUNTIME.sh; then
        echo "⚠️  BUILD_RUNTIME.sh 里已没有 -Wno-nonnull-compare，"
        echo "    门禁与构建策略可能已漂移，请同步后重跑。"
    fi
    if grep -qE '^\s*CFLAGS=.*\s-w\s' BUILD_RUNTIME.sh; then
        echo "❌ BUILD_RUNTIME.sh 又用回了 -w（全量静默），这会让门禁失去意义。"
        echo "   请改回精确警告集。"
        exit 1
    fi
fi

UNITS="src/runtime/preload.c
src/runtime/syscall_guard.c
src/runtime/sigsys.c
src/runtime/sysvshm.c
src/runtime/crash.c
src/runtime/livepatch.c
src/runtime/fakeroot.c
src/l2s/l2s.c
src/l2s/l2s-runtime.c
src/l2s/l2s-count.c
src/l2s/l2s-transaction.c
src/launcher/launcher.c
src/bridge/bridge.c
src/stub-loader/stub-loader.c
src/linker/linker.c
src/host/host-world.c
src/host/session.c
src/host/native-session.c
src/runtime/static_exec.c"

# AArch64-only executables, not portable components.
#
# ulx.c / bx-host.c / enter-libc.c are standalone AArch64 programs: they
# emit raw svc, hand-rolled _start stack parsing or AArch64 machine code
# as their entire reason to exist, and enter-libc.c even starts with
# #error unless BX_ENTER_NATIVE && __aarch64__. Compiling them on an
# x86_64 runner therefore cannot succeed by construction -- it is not a
# warning we can (or should) silence. Gate them on the target arch so the
# portability gate keeps checking everything that IS portable.
if [ "$(uname -m)" = aarch64 ]; then
    UNITS="$UNITS
src/ldr/ulx.c
src/host/bx-host.c
src/host/bx-enter.c
src/host/enter-libc.c"
fi

# ★ 最后两项是 2026-09-19 补进来的 ★
#
# 它们此前**整体不在清单里**，于是被门禁静默漏检 —— 而两者都是
# `make` 真正编译、并随发行产出的组件（见 Makefile 的 TARGETS：
# libbxroot-stub-loader.so / libbxroot-linker.so）。
#
# 实测危害：stub-loader.c 积累了 **7 条告警**，其中
#   - `-Wdangling-pointer`：load_runtime() 里 `runtime_path` 指向块内局部
#     数组 `path`，出块后 dlopen/fprintf 仍在使用 → 真实 UB（活路径，
#     该函数被 main 调用）；
#   - `-Wformat-truncation`：两处 snprintf 无截断检查；
#     ← 这两类正是门禁注释里自称要拦的"后端才产生的告警"
# 一条告警都没拦住，因为门禁根本没编译这个文件。这与该注释描述的
# 历史缺陷（用 -fsyntax-only 导致漏掉 3 条现存告警）是同一失效模式：
# **门禁的覆盖面本身没有判据**。
#
# 教训：新增任何参与构建的 .c 都必须同时加进这个清单。清单与 Makefile
# 的 TARGETS/BUILD_RUNTIME.sh 的源文件列表应保持一一对应。
# Keep proc.c out of the whitespace-delimited list: overrides may contain spaces.
set -- $UNITS "$PROC_DIR/proc.c"
for unit do
    if [ ! -f "$unit" ]; then
        echo "❌ 缺少必需编译单元: $unit" >&2
        exit 2
    fi
done

# ---------------------------------------------------------------------
# ★ 覆盖面自检：清单必须覆盖构建真正编译的每一个 .c ★
#
# 上面那次漏检（stub-loader.c 静默带 7 条告警）**没有判据能发现**——
# 门禁只报"检查了 N 个单元、零告警"，而 N 少了没人知道。静态清单靠
# 人记得维护，本项目已经漏过一次，所以这里加一条实测判据：
# 从 Makefile/BUILD_RUNTIME.sh 里抽出所有被编译的 .c，逐个核对是否在
# UNITS 里；不在就报出来（新组件一进来就会立刻被看见）。
# ---------------------------------------------------------------------
BUILT_CS=$(grep -hoE 'src/[a-z0-9_/-]+\.c' Makefile BUILD_RUNTIME.sh 2>/dev/null \
           | sort -u)
# ★ UNITS 是**多行**变量，匹配前必须归一化 ★
#
# `case " $UNITS " in *" $c "*)` 直接拿多行串去匹配**永远不中** ——
# 模式里的空格对不上原文里的换行。第一版自检就踩了这个坑：它把
# UNITS 里明明已有的 13 个单元全部报成"遗漏"（一个都没匹配上）。
# 教训：这类"看起来在检查、实际恒为假"的断言比没有检查更危险，
# 所以自检本身也要用"能区分正反例"的方式验证（见下面 NORM 用法 +
# 结尾对空前缀的断言）。
# Units that Makefile/BUILD_RUNTIME.sh compile but that cannot be
# checked on this host by design: the AArch64-only standalone programs
# listed above. They are absent from UNITS off AArch64 on purpose, so the
# coverage self-check has to know about them, otherwise it reports them
# as silently skipped on every non-AArch64 run. Keep in sync with the
# arch gate right below the UNITS definition.
ARCH_ONLY_UNITS="src/ldr/ulx.c src/host/bx-host.c src/host/bx-enter.c src/host/enter-libc.c"
if [ "$(uname -m)" = aarch64 ]; then
    ARCH_ONLY_UNITS=""   # on AArch64 they are already inside UNITS
fi
UNITS_NORM=$(printf '%s' "$UNITS" | tr '\n' ' ')
UNITS_NORM="$UNITS_NORM $ARCH_ONLY_UNITS src/proc/proc.c"
MISSING=""
for c in $BUILT_CS; do
    # This Make prerequisite is an included implementation, not a standalone
    # compile unit. The already-checked static_exec.c compiles its contents.
    if [ "$c" = src/runtime/seccomp_fallback.c ] &&
       grep -Eq '^[[:space:]]*#[[:space:]]*include[[:space:]]+"seccomp_fallback\.c"' src/runtime/static_exec.c; then
        continue
    fi
    # 注意 src/preload.c 与 src/config.h 是**不参与构建**的死文件
    # （见 src/遗留文件说明.md），它们不会出现在 Makefile/BUILD_RUNTIME.sh
    # 的源文件列表里，所以上面这条 grep 天然不会把它们抽进来。
    case " $UNITS_NORM " in
        *" $c "*) ;;
        *) [ -f "$c" ] && MISSING="$MISSING $c" ;;
    esac
done
if [ -n "$MISSING" ]; then
    echo "❌ 告警门禁的 UNITS 清单漏了构建里真实编译的源文件:"
    for c in $MISSING; do echo "     $c"; done
    echo "   → 这些单元本轮**未被检查**（本项目已因此漏检过 stub-loader.c 的"
    echo "     7 条告警，含真实 UB）。请把它们加进上面的 UNITS 后重跑。"
    exit 1
fi

# Evaluate only logical shell command blocks formed by backslash continuation;
# comments/dead references elsewhere must not hide a missing link object.
L2S_DEP_AWK='
function inspect(    needs, has_txn) {
    needs = index(block, "src/l2s/l2s-runtime.c") &&
            index(block, "src/l2s/l2s-count.c")
    has_txn = index(block, "src/l2s/l2s-transaction.c")
    if (needs && !has_txn) missing = 1
    block = ""
}
/^[[:space:]]*#/ {
    if (block != "") inspect()
    next
}
{
    line = $0
    if (line ~ /^[[:space:]]*$/ && block == "") next
    sub(/[[:space:]]+$/, "", line)
    continued = (line ~ /\\$/)
    if (continued) sub(/\\$/, "", line)
    block = block " " line
    if (!continued) inspect()
}
END {
    if (block != "") inspect()
    exit (missing ? 0 : 1)
}'
missing_l2s_transaction() {
    if [ "$#" -gt 0 ]; then
        awk "$L2S_DEP_AWK" "$1"
    else
        awk "$L2S_DEP_AWK"
    fi
}
if ! printf '%s\n' 'gcc -c src/l2s/l2s-runtime.c \' ' src/l2s/l2s-count.c' | missing_l2s_transaction; then
    echo "❌ command-block dependency checker failed missing-transaction positive control"
    exit 1
fi
if printf '%s\n' 'gcc -c src/l2s/l2s-count.c' | missing_l2s_transaction ||
   printf '%s\n' 'gcc -c src/l2s/l2s-runtime.c \' ' src/l2s/l2s-count.c \' ' src/l2s/l2s-transaction.c' | missing_l2s_transaction ||
   printf '%s\n' 'gcc -c src/l2s/l2s-runtime.c \' '# unrelated comment' 'gcc -c src/l2s/l2s-count.c' | missing_l2s_transaction; then
    echo "❌ command-block dependency checker failed valid-list negative control"
    exit 1
fi
for runner in test/RUN_D3_FIXUP.sh test/RUN_REALPATH_FIXUP.sh \
              test/RUN_RAW_SYSCALL.sh test/RUN_PROC_FD.sh test/RUN_PTR_SAFETY.sh; do
    if [ -f "$runner" ] && missing_l2s_transaction "$runner"; then
        echo "❌ $runner has an l2s runtime/count command missing transaction.c"
        exit 1
    fi
done

TOTAL=0
FAILED=""
CHECKED=0
COMPILE_FAILED=0
# 因 ICE 耗尽而**未被检查**的单元（见下方重试循环的注释）。
# 与 FAILED 分开统计：ICE 是环境噪声，不是代码缺陷，不该让门禁变红；
# 但也必须显式报出来，否则就成了新的"静默跳过"。
SKIPPED=""

# Set up diagnostics before invoking any compiler. A scratch-path failure is
# an environment error, not a compiler or source failure.
WARN_BASE=${TMPDIR:-${XDG_CACHE_HOME:-$HOME/.cache}}
if ! mkdir -p -- "$WARN_BASE"; then
    echo "❌ 无法创建告警诊断目录: $WARN_BASE" >&2
    exit 2
fi
if ! WARN_LOG=$(mktemp -- "$WARN_BASE/bxroot-warn.XXXXXX"); then
    echo "❌ 无法创建告警诊断文件: $WARN_BASE" >&2
    exit 2
fi
trap 'rm -f -- "$WARN_LOG"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

if version=$(timeout --kill-after=2s 5s "$CC" -dumpversion 2>"$WARN_LOG"); then
    :
else
    rc=$?
    cat "$WARN_LOG" >&2
    echo "❌ 无法查询编译器版本（rc=$rc）" >&2
    exit 2
fi
echo "== bxroot 编译告警门禁 =="
echo "   编译器 : $CC ($version)"
echo "   警告集 : $WARN"
echo "   proc.c : $PROC_DIR"

for f do

    # ★ CHECKED 必须在**编译成功之后**才自增 ★
    #
    # 踩过的坑（2026-09-19 发现）：这行原先在循环开头，于是"因 ICE 耗尽
    # 而根本没被检查"的单元也被计入。实测：让 bridge.c（注入 2 条真实
    # 告警）撞满 10 次 ICE，脚本照样打印
    #     ✅ 零告警（检查了 13 个编译单元）   ← 实际只检查了 12 个
    # 而 FAILED/TOTAL 仍为 0 → 带 2 条真实告警的单元被判"零告警"且 exit 0。
    # 也就是说：**门禁唯一卖点（拦住告警）在 ICE 路径上完全失效**，
    # 而它给出的数字还是虚的。下面把自增挪到编译判定之后。

    # gcc 13.3.0 在本环境有随机 ICE（RTL / IRA / sched-deps），重试即可。
    #
    # ★ 必须真的编译，不能用 -fsyntax-only ★
    #
    # 这是一处**实测出来的漏洞**（红队复核发现）：-fsyntax-only 只跑前端，
    # 任何在后端才产生的告警**全部漏报**。实测同一份 launcher.c：
    #     -fsyntax-only           → 0 条告警   ← 门禁看到的
    #     -c -O1 -o /dev/null     → 3 条告警   ← 真实情况
    # 也就是说本门禁"唯一卖点是拦住告警"，却自己静默了 3 条现存告警。
    # 典型受害者是 -Wformat-truncation / -Wstringop-truncation —— 它们的
    # 数据流分析在后端做，前端根本不报。
    #
    # 同时补上 -O1：gcc 的 -O2 才有的那批告警（如 bridge.c 的
    # -Wstringop-truncation）在 -O0 下不报，而构建脚本实际用 -O2/-O1。
    # 门禁的优化级别必须与真实构建**对齐**，否则策略漂移。
    #
    # ★ 重试次数必须与真实构建一致：都取 10 ★
    #
    # 实测缺陷（2026-09-17，由"回归偶发变红"暴露）：这里原先只重试 **3**
    # 次，而 BUILD_RUNTIME.sh 重试 **10** 次。实测 sigsys.c 的 ICE 发生率：
    #
    #     $ for i in $(seq 1 30); do gcc ... -c -o /dev/null src/runtime/sigsys.c; done
    #     ICE 次数 = 5 / 30        ← 约 17%
    #
    # 3 次重试全部撞上 ICE 的概率约 0.5%，单看很小；但全量回归里这一项
    # 每轮都跑、且经常连跑多轮，累积起来就成了**偶发假红**：
    #
    #     通过 11 / 失败 1   ← 报的是 sigsys.c "编译失败（非告警，是真错误）"
    #     通过 12 / 失败 0   ← 同一条命令重跑就绿
    #
    # 而报错信息会把 ICE 说成"真错误"，把排查方向指向 src/runtime/sigsys.c
    # 的代码 —— 那里其实没有任何问题。**假红比不红更贵**。
    EXTRA=""
    case "$f" in
        src/host/enter-libc.c) EXTRA="-DBX_ENTER_NATIVE -ffreestanding -fno-builtin -fno-stack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0" ;;
    esac
    rc=1
    i=1
    ICE=0
    while [ "$i" -le 10 ]; do
        # shellcheck disable=SC2086
        timeout --kill-after=2s 60s "$CC" $BASE $EXTRA -O1 -I"${PROC_DIR:-.}" $DEFS -c -o /dev/null "$f" \
            >/dev/null 2>"$WARN_LOG"
        rc=$?
        ICE=0
        [ "$rc" -eq 0 ] && break
        case "$rc" in
            124|137)
                echo "❌ $f —— 编译超时或被终止（rc=$rc）" >&2
                exit "$rc"
                ;;
        esac
        ice_rc=0
        grep -q 'internal compiler error' "$WARN_LOG" || ice_rc=$?
        case "$ice_rc" in
            0) ICE=1; i=$((i + 1)) ;;
            1) break ;;
            *) echo "❌ 无法读取编译器诊断: $WARN_LOG" >&2; exit 1 ;;
        esac
    done

    # A failed compiler invocation is never a warning-only success. Only the
    # current attempt's diagnosed ICE can justify another attempt/incomplete.
    if [ "$rc" -ne 0 ]; then
        # ★ 区分"ICE 耗尽"与"真错误" ★
        #
        # 两者的处置完全不同：真错误要改代码，ICE 耗尽只说明这次运气差
        # （重跑即可），且**不能算作告警门禁失败** —— 那会把一个环境噪声
        # 报成代码缺陷。但也不能静默放过：ICE 耗尽意味着这个编译单元
        # 这一轮**没被检查到**，必须显式说出来，否则门禁又在"静默跳过"。
        if [ "$ICE" = 1 ] && [ "$i" -gt 10 ]; then
            echo "⚠️  $f —— 10 次重试均遇 gcc ICE（环境问题，非代码缺陷）"
            echo "     该单元本轮**未被检查**。重跑本脚本即可；"
            echo "     若持续复现，说明 ICE 命中率异常高，需单独排查。"
            SKIPPED="$SKIPPED $f"
            continue
        fi
        echo "❌ $f —— 编译失败（退出码 $rc，非 ICE）"
        head -20 "$WARN_LOG" | sed 's/^/     /'
        FAILED="$FAILED $f"
        COMPILE_FAILED=1
        TOTAL=$((TOTAL + 1))
        continue
    fi

    # 走到这里 = 本轮真的编译过了（可能 0 条告警），才计入"已检查"
    CHECKED=$((CHECKED + 1))

    #
    # ★ 只统计**代码**告警，不统计工具链/命令行告警 ★
    #
    # 原先用 `grep -c 'warning:'`，把这几类也算了进去：
    #   gcc: warning: argument unused during compilation: '-shared' ...
    #   warning: unknown warning option '-Wno-nonnull-compare' ...
    # 它们来自**编译器自身的命令行处理**（clang 不认某个 -Wno- 开关时
    # 必然报一条），与源码质量无关。实测 Termux（clang 21）上每个编译单元
    # 都稳定产生 2 条，22 个单元 ⇒ 45 条"告警"，但源码里一条都没有。
    #
    # 后果不是"多报几条"那么轻：一个必然为真的误报把整块门禁淹了，
    # 真正的告警混在里面看不出来 —— 门禁失去意义。
    #
    # 过滤规则：匹配 `file:line:col: warning:` 形式（代码位置前缀）。
    # 这样 `gcc: warning:` / `clang: warning:` 没有行号列号，自然被排除。
    CODE_WARN_RE='^[A-Za-z0-9_./-]+:[0-9]+:[0-9]+: warning:'
    counts=$(awk -v code="$CODE_WARN_RE" '
        /warning:/ { if ($0 ~ code) source++; else tool++ }
        END { printf "%d %d\n", source, tool }
    ' "$WARN_LOG") || {
        echo "❌ 无法读取告警诊断: $WARN_LOG" >&2
        exit 1
    }
    n=${counts% *}
    tool_n=${counts#* }

    if [ "$n" -gt 0 ]; then
        printf '⚠️  %-34s %s 条告警\n' "$f" "$n"
        TOTAL=$((TOTAL + n))
        FAILED="$FAILED $f"
        if [ "$VERBOSE" = 1 ]; then
            grep -E "$CODE_WARN_RE" "$WARN_LOG" | sed 's/^/     /'
        fi
    elif [ "$tool_n" -gt 0 ]; then
        # Compiled clean; the only warnings were about the compiler invocation.
        printf '✅ %-34s 0 条（另有 %s 条工具链告警，不计）\n' "$f" "$tool_n"
        if [ "$VERBOSE" = 1 ]; then
            grep 'warning:' "$WARN_LOG" | grep -vE "$CODE_WARN_RE" | sed 's/^/     /'
        fi
    else
        printf '✅ %-34s 0 条\n' "$f"
    fi
done

echo "---------------------------------------------------------------------"
if [ "$COMPILE_FAILED" -eq 1 ]; then
    echo "❌ 一个或多个编译单元发生真实编译失败"
    exit 1
fi
if [ "$CHECKED" -eq 0 ]; then
    echo "❌ 一个源文件都没检查到 —— 脚本可能跑错了目录"
    exit 2
fi

# ICE 跳过的单元单独汇报：它不构成"告警失败"，但**绝不能算通过**。
# 静默跳过是本项目反复出现的缺陷模式（见 docs/测试基础设施红队报告.md）。
if [ -n "$SKIPPED" ]; then
    echo "⚠️  因 gcc ICE 耗尽而**未被检查**的单元:$SKIPPED"
    echo "    （环境问题，非代码缺陷；重跑本脚本即可。上面已逐个列出原因）"
fi

if [ "$TOTAL" -eq 0 ] && [ -n "$SKIPPED" ]; then
    # ★ 有单元未被检查 → 不是"零告警"，而是"无法完成检查" ★
    #
    # 踩过的坑（2026-09-19 发现）：这里原先无条件打印
    #     ✅ 零告警（检查了 N 个编译单元）; exit 0
    # 于是"某个单元撞满 10 次 ICE 而根本没被检查"这个状态被读成**通过**。
    # 实测：给 bridge.c 注入 2 条真实告警、再让它撞满 ICE →
    # 脚本报 `✅ 零告警 / exit 0`，2 条告警凭空消失。
    #
    # 门禁的价值全在"拦住告警"，而它恰恰在 ICE 路径上失效 —— 这类
    # "看起来在检查、其实没检查"的绿灯比红灯危险得多。
    # 处置：沿用本项目 rc=2 = "环境不满足，无法测"的约定（RUN_ALL.sh:178
    # 会把 rc=2 记为 SKIP ⏭️ 并打印原因，既不算失败也不算通过）。
    # 说"本轮无法完成检查"是准确的：未检查 ≠ 无告警。
    echo "⚠️  本轮**无法完成检查**：$CHECKED 个单元已查、$(echo $SKIPPED | wc -w) 个因 ICE 未查"
    echo "    → 按 rc=2（环境不满足）上报，**不代表零告警**。重跑本脚本即可。"
    exit 2
fi

if [ "$TOTAL" -eq 0 ]; then
    echo "✅ 零告警（检查了 $CHECKED 个编译单元）"
    exit 0
fi

echo "❌ 共 $TOTAL 条告警，涉及:$FAILED"
echo "   加 -v 可看上下文。修掉再提交 —— 这些正是 -w 时代漏掉的那类问题。"
exit 1
