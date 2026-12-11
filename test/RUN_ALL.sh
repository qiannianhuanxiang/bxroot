#!/bin/sh
# =====================================================================
# bxroot 全量回归入口
# =====================================================================
#
# 由来
# ----
# Makefile 里的 `make test` 一直指向 `test/full_test.sh` —— 而那个文件
# **从来不存在**。也就是说"跑测试"这个动作在过去是空转的：谁执行
# `make test` 都会拿到 "No such file or directory"，于是没人真的跑过
# 全量回归。本脚本把它补成一个真实可跑的总入口。
#
# 覆盖范围
# --------
#   1. 编译告警门禁        test/RUN_WARN_GATE.sh
#   2. l2s 运行时          test/test_l2s_rt.c
#   3. l2s × fakeroot 协同 test/RUN_INTEGRATION.sh
#   4. fakeroot 纯逻辑     test/RUN_TESTS.sh
#   5. 系统调用参数位置    test/test_syscall_argpos.c
#   5b. rename/link 双路径 test/test_rename_link_argpos.c（含 syscall_guard.c）
#   5c. 身份 syscall 伪装  test/test_id_syscall_guard.c（含 syscall_guard.c）
#   6. crash 崩溃处理器    src/runtime/RUN_CRASH_TESTS.sh
#   7. D4 进程管理         src/proc/RUN_TESTS.sh
#   8. wait 家族钩子       test/RUN_WAIT_TESTS.sh
#   9. 运行时构建 + 符号导出  BUILD_RUNTIME.sh
#
# 为什么第 9 项也算回归
# --------------------
# 构建脚本结尾会核对 D4 的 19 个符号是否在**动态符号表**里。LD_PRELOAD
# 靠动态符号表插入，符号漏导出 = 钩子静默失效，而进程照样能跑 ——
# 这类缺陷只有构建期检查能拦住。
#
# 可选：端到端（默认**不跑**）
# ---------------------------
#   sh test/RUN_ALL.sh --e2e
# 会额外尝试在真机容器里用 bxroot 启动 dsh。它需要真实 rootfs 与
# Android 环境，在纯 Ubuntu 容器里会跳过。
#
# 用法
# ----
#   sh test/RUN_ALL.sh             # 全量回归
#   sh test/RUN_ALL.sh --quick     # 跳过构建（只跑测试）
#   sh test/RUN_ALL.sh --e2e       # 追加端到端
#
# 退出码
# ------
#   0 = 无 FAIL/BLOCKED/TIMEOUT（可能含 SKIP/ENV，汇总会标明范围不完整）
#   1 = 有失败、隔离阻止或超时
# =====================================================================

set -u

SELF_DIR=$(dirname "$0")
ROOT=$(cd "$SELF_DIR/.." && pwd)
cd "$ROOT" || { echo "❌ 无法进入仓库根目录"; exit 1; }

QUICK=0
DO_E2E=0
RUNNER_SELFTEST=0
RUNNER_SELFTEST_SUMMARY=""
for a in "$@"; do
    case "$a" in
    --quick) QUICK=1 ;;
    --e2e)   DO_E2E=1 ;;
    --runner-selftest) RUNNER_SELFTEST=1 ;;
    --runner-selftest-summary-scope) RUNNER_SELFTEST=1; RUNNER_SELFTEST_SUMMARY=scope ;;
    --runner-selftest-summary-failures) RUNNER_SELFTEST=1; RUNNER_SELFTEST_SUMMARY=failures ;;
    esac
done

# ---------------------------------------------------------------------
# 持久结果账本：不使用 /tmp，不自动删除原始日志。
# 单纯 fork 不隔离文件系统；每步前后检查运行器健康，未审查的副作用
# 必须 BLOCKED，不能因后续命令/路径损坏而制造大量 SKIP。
# ---------------------------------------------------------------------
# Persist evidence outside /tmp and retain every per-step log. Child tests may
# mutate /tmp; a transient log directory must never also own the result ledger.
RUNNER_PATH=$PATH
RUNNER_PYTHON=$(command -v python3) || exit 1
RUNNER_TAIL=$(command -v tail) || exit 1
RUNNER_CUT=$(command -v cut) || exit 1
RUNNER_RM=$(command -v rm) || exit 1
RUNNER_TIMEOUT=$(command -v timeout) || exit 1
# Default the ledger to a per-user cache directory instead of a hard-coded
# /root/work. A fixed absolute default made every CI runner (non-root, no
# /root/work) exit 1 on the very first mkdir, before a single test had run.
# The explicit override is still honoured verbatim.
if [ -n "${BXROOT_RESULT_BASE:-}" ]; then
    RESULT_BASE=$BXROOT_RESULT_BASE
elif [ -n "${XDG_CACHE_HOME:-}" ]; then
    RESULT_BASE=$XDG_CACHE_HOME/bxroot-regression-results
elif [ -n "${HOME:-}" ]; then
    RESULT_BASE=$HOME/.cache/bxroot-regression-results
else
    RESULT_BASE=$ROOT/.cache/bxroot-regression-results
fi
case "$RESULT_BASE" in /*) ;; *) echo "ERROR: result base must be absolute"; exit 1 ;; esac
# The ledger must survive a guest that wipes /tmp, so /tmp is still rejected.
case "$RESULT_BASE" in /tmp|/tmp/*) echo "ERROR: result ledger must be outside /tmp"; exit 1 ;; esac
mkdir -p "$RESULT_BASE" || exit 1
#
# Per-step scratch space, chosen AFTER RESULT_BASE exists.
#
# ★ Ordering bug fixed: this block used to sit above the RESULT_BASE
# assignment and fall back to "$RESULT_BASE" when /tmp was unusable. Under
# `set -u` (line 50) that is an unbound-variable error, so on hosts without a
# writable /tmp -- notably Termux, where /tmp is drwxrwx--x shell -- the whole
# regression runner aborted before running a single test with:
#     test/RUN_ALL.sh: 82: RESULT_BASE: parameter not set
# A host without /tmp is exactly the case this fallback exists for, so the
# fallback has to be able to reference RESULT_BASE. Keep this block below the
# ledger setup; ${RESULT_BASE:-} keeps it safe if that ever regresses.
if [ -d /tmp ] && [ -w /tmp ]; then
    STEP_TMP_BASE=${TMPDIR:-/tmp}
else
    STEP_TMP_BASE=${RESULT_BASE:?RESULT_BASE must be set before STEP_TMP_BASE}/step-tmp
    mkdir -p "$STEP_TMP_BASE" || exit 1
fi
WORK_DIR=$(mktemp -d "$RESULT_BASE/quick-XXXXXX") || exit 1
RESULT_FILE="$WORK_DIR/results.txt"
: > "$RESULT_FILE" || exit 1
exec 9>>"$RESULT_FILE" || exit 1
printf '%s\n' "$ROOT" > "$WORK_DIR/root-sentinel"
STEP_NO=0
BLOCKED=0
ERRORS=0
runner_health() {
    [ -d "$ROOT" ] && [ -r "$ROOT/test/RUN_ALL.sh" ] &&
    [ -d "${STEP_TMP_BASE:-/tmp}" ] && [ -r "$WORK_DIR/root-sentinel" ] &&
    [ -x "$RUNNER_TAIL" ] && [ -x "$RUNNER_CUT" ] && [ -x "$RUNNER_RM" ] &&
    "$RUNNER_TAIL" -n 0 "$WORK_DIR/root-sentinel" >/dev/null 2>&1 &&
    "$RUNNER_PYTHON" -c 'import sys; f=open(sys.argv[1],"a"); f.close()' "$RESULT_FILE"
}

PASS=0
FAIL=0
SKIP=0
KNOWN=0
ENVFAIL=0
TIMEOUTS=0

# 已知缺陷登记表：这些项当前**预期失败**，失败记为 KNOWN 而不是 FAIL，
# 免得整轮回归长期红着、把别的新问题掩盖掉。
# 修复后把对应条目删掉即可（那时它应当 PASS，也就不会再走这条分支）。
#
# ★ 2026-09-16：`l2s 端到端契约` 已修复并移除 ★
#
# 它曾在这里登记过一段时间（三个独立缺陷叠加：scheme 自相矛盾 /
# fstatat 漏接 l2s / node 走裸 syscall(291) 而补丁接在 statx() 符号上）。
# 修复后实测与官方逐项一致：
#     bxroot: nlink=2 islink=false content="hello"
#     官方  : nlink=2 islink=false content="hello"
# 完整分析见 docs/l2s-stat伪装三缺陷分析.md。
#
# 保留这行注释而不是直接删干净，是为了让后来者知道：这张表**是可以清空的** ——
# 登记不是"把测试关掉"，而是"承认缺陷存在、让它可见但不污染回归信号"。
#
# ★ 2026-09-16（第二次登记）→ 已修复，第三次清空 ★
#
# 这一轮修的是 `size` 与 `ino`/`blocks` 的回填：
#   - `l2s_rt_patch_stat` 现在会 lstat 最终数据文件并回填真实元数据
#   - 新增 `l2s_rt_patch_statx_buf`（传整个结构体），覆盖 statx 路
#     （`stat` 命令与 node 走这条）
#
# 实测与官方逐项一致：
#     bxroot: nlink=2 islink=false size=5 stsize=5 reallink=true content="hello"
#     官方  : nlink=2 islink=false size=5 stsize=5 reallink=true content="hello"
#
# ⚠️ 但 `readlink` 那一项**仍待修**（另一个子代理在做）——
# 它不影响本回归项（本项测的是 stat 的字段），但会让 `tar` / `cp -a` 仍失败。
# 见 docs/l2s-真实工具链缺陷-tar与lstat-size.md
KNOWN_FAIL=""

# 记录一条结果：$1=状态(PASS/FAIL/SKIP) $2=名称 $3=摘要
note() {
    printf '%s|%s|%s\n' "$1" "$2" "$3" >&9 || exit 1
}

# Record a skip outside run_step (for example a missing artifact or a disabled
# optional scenario) and keep the live counter in sync with the result ledger.
record_skip() {
    note SKIP "$1" "$2"
    SKIP=$((SKIP + 1))
}

finish_summary() {
    echo
    echo "======================================================"
    echo " 回归汇总"
    echo "======================================================"
    while IFS='|' read -r st nm sm; do
        case "$st" in
        PASS) printf '  ✅ %-24s %s\n' "$nm" "$sm" ;;
        FAIL) printf '  ❌ %-24s %s\n' "$nm" "$sm" ;;
        SKIP) printf '  ⏭️  %-24s %s\n' "$nm" "$sm" ;;
        BLOCKED) printf '  BLOCKED %-24s %s\n' "$nm" "$sm" ;;
        ERROR) printf '  ERROR %-24s %s\n' "$nm" "$sm" ;;
        KNOWN) printf '  ⚠️  %-24s %s\n' "$nm" "$sm" ;;
        ENV) printf '  🌐 %-24s %s\n' "$nm" "$sm" ;;
        TIMEOUT) printf '  ⏱️  %-24s %s\n' "$nm" "$sm" ;;
        esac
    done < "$RESULT_FILE"
    echo "------------------------------------------------------"
    echo "  通过 $PASS / 失败 $FAIL$([ "$KNOWN" -gt 0 ] && echo " / 已知缺陷 $KNOWN")"
    echo "  Evidence: $WORK_DIR (results and all logs retained)"
    echo
    echo "  跳过 $SKIP / 隔离阻止 $BLOCKED / 基础设施错误 $ERRORS / 环境限制 $ENVFAIL / 超时 $TIMEOUTS"
    if [ "$TIMEOUTS" -gt 0 ]; then
        echo "  ⚠️  其中 $TIMEOUTS 项是超时，不是失败：测试还在推进时预算用完，结果未知"
    fi
    if [ "$ENVFAIL" -gt 0 ]; then
        echo "  ⚠️  其中 $ENVFAIL 项因宿主环境无法运行（未验证到 bxroot 代码，不等于通过）"
    fi
    if [ "$FAIL" -gt 0 ] || [ "$BLOCKED" -gt 0 ] || [ "$TIMEOUTS" -gt 0 ]; then
        echo "  ❌ 回归未通过或未完整执行"
        return 1
    fi
    if [ "$SKIP" -gt 0 ] || [ "$ENVFAIL" -gt 0 ]; then
        echo "  ⚠️ 已执行项目通过，但有跳过或环境限制；回归范围不完整，未全部验证"
        return 0
    fi
    echo "  ✅ 全部通过"
    return 0
}

echo "======================================================"
echo " bxroot 全量回归"
echo " 仓库: $ROOT"
echo "======================================================"
echo

# ---------------------------------------------------------------------
# 通用执行器：跑一条命令，捕获退出码与输出尾部
#
# 之所以不直接 `set -e`：需要跑完所有测试再统一汇报，
# 第一个失败就退出会掩盖后面测试的状态。
# ---------------------------------------------------------------------
# A fork/subshell isolates shell variables, cwd, signal handling and environment;
# it does NOT isolate shared filesystems. BLOCKED is never a successful test or SKIP.
runner_requires_isolation() {
    case "$1" in
    "路径参数表实测审计"|"TRAP 号官方对照审计"|"审计修复回归"|"沙箱逃逸"|"身份权限爆破"|"路径爆破边界") return 0 ;;
    *) return 1 ;;
    esac
}
runner_reviewed() {
    if [ "$RUNNER_SELFTEST" -eq 1 ]; then
        case "$1" in
        "mock pass"|"mock prerequisite"|"mock false skip"|"mock actual fail"|"mock infrastructure"|"mock environment"|"mock timeout") return 0 ;;
        esac
    fi
    case "$1" in
    "编译告警门禁") return 0 ;;
    "l2s 运行时") return 0 ;;
    "l2s×fakeroot 协同") return 0 ;;
    "fakeroot 纯逻辑") return 0 ;;
    "fakeroot 账本并发") return 0 ;;
    "系统调用参数位置") return 0 ;;
    "rename/link 双路径") return 0 ;;
    "身份 syscall 伪装") return 0 ;;
    "crash 崩溃处理器") return 0 ;;
    "D4 进程管理") return 0 ;;
    "运行时构建") return 0 ;;
    "proot CLI 兼容") return 0 ;;
    "上游 proot 选项表覆盖") return 0 ;;
    "路径形态回归") return 0 ;;
    "D3 /proc 泄漏反向翻译") return 0 ;;
    "realpath 返回值反向翻译") return 0 ;;
    "RAW_SYSCALL 透传开关") return 0 ;;
    "sigsys 裸系统调用号/sigsetsize") return 0 ;;
    "l2s 端到端契约") return 0 ;;
    "l2s 散落布局端到端") return 0 ;;
    "l2s × 真实 git") return 0 ;;
    "kill-on-exit 监督") return 0 ;;
    "exec 家族与失败诊断") return 0 ;;
    "静态 ELF / ld.so / ldd") return 0 ;;
    "bx-host 宿主 ELF 入口") return 0 ;;
    "native world 分类与环境") return 0 ;;
    "native exec/spawn 绑定语义") return 0 ;;
    "native 会话与双向路径") return 0 ;;
    "native 会话后端生命周期") return 0 ;;
    "native host 到 guest 回入口") return 0 ;;
    "native 回入口 ELF 契约") return 0 ;;
    "proc fd 句柄解析") return 0 ;;
    "最低内核依据") return 0 ;;
    "clone3 回退链") return 0 ;;
    "stub-loader PT_INTERP 补丁") return 0 ;;
    "AF_UNIX 地址翻译") return 0 ;;
    "非默认 rootfs") return 0 ;;
    "官方配置块 CFG_FD") return 0 ;;
    "copyout probe compile") return 0 ;;
    "native fork/wait compile") return 0 ;;
    "native fork/wait 自动插入") return 0 ;;
    "PTC trampoline 配对") return 0 ;;
    "PTC fork/exec 取消") return 0 ;;
    "copyout syscall capability") return 0 ;;
    "SHM runtime copyout") return 0 ;;
    "static SHM fd lifecycle") return 0 ;;
    "SHM anchor 生命周期") return 0 ;;
    "SHM claim 协议") return 0 ;;
    "SHM ID ABA") return 0 ;;
    "SHM fork gate") return 0 ;;
    "static SHM syscall") return 0 ;;
    "l2s syscall flags") return 0 ;;
    "l2s mock 契约") return 0 ;;
    "l2s 计数写回") return 0 ;;
    "SysV 共享内存") return 0 ;;
    "/proc 视角") return 0 ;;
    "wait 家族钩子") return 0 ;;
    "dl 家族契约") return 0 ;;
    "system/popen 子进程") return 0 ;;
    "pthread_create 栈") return 0 ;;
    "shebang 脚本 exec") return 0 ;;
    "降权族 chage") return 0 ;;
    "workdir 回退") return 0 ;;
    "端到端 dsh") return 0 ;;
    "l2s 中间文件清理") return 0 ;;
    "ulx 早期 SIGSYS") return 0 ;;
    "exec 参数边界") return 0 ;;
    "fakeroot chown 读回") return 0 ;;
    "livepatch 指令扫描") return 0 ;;
    "livepatch 多段 r-x 全扫描") return 0 ;;
    "guest SIGSYS 影子槽 / 自发 SIGSYS") return 0 ;;
    "livepatch 审计") return 0 ;;
    "livepatch seccomp 端到端") return 0 ;;
    "livepatch 静态主映像") return 0 ;;
    "DNS 解析") return 0 ;;
    "POSIX /dev/shm") return 0 ;;
    "任意 -i uid:gid 映射") return 0 ;;
    "只读 bind") return 0 ;;
    "statx 空路径") return 0 ;;
    "statx NULL 不崩") return 0 ;;
    "mkfifo/mknod/utime") return 0 ;;
    "execve argv0") return 0 ;;
    "裸 syscall stat 伪装") return 0 ;;
    # Anything not registered above stays BLOCKED on purpose: an unregistered
    # step is an unreviewed step, not a passing one.
    *) return 1 ;;
    esac
}
run_step() {
    name="$1"; shift
    STEP_NO=$((STEP_NO + 1))
    logf="$WORK_DIR/step-$STEP_NO.log"
    if ! runner_health; then
        note ERROR "$name" "runner prerequisites damaged; not executed"
        echo "ERROR: runner health failed before $name; stop, no cascade SKIPs"
        exit 1
    fi
    if [ "$#" -eq 0 ]; then
        note SKIP "$name" "explicit missing source/artifact prerequisite"
        SKIP=$((SKIP + 1))
        printf 'SKIP %-26s prerequisite absent\n' "$name"
        return 0
    fi
    if runner_requires_isolation "$name" || ! runner_reviewed "$name"; then
        note BLOCKED "$name" "filesystem/syscall effects require disposable-root isolation review"
        BLOCKED=$((BLOCKED + 1))
        printf 'BLOCKED %-26s not executed; isolation review required\n' "$name"
        return 0
    fi
    step_tmp="$WORK_DIR/tmp-$STEP_NO"
    mkdir -p "$step_tmp" || { note ERROR "$name" "cannot create private TMPDIR"; exit 1; }
    printf 'RUN %-26s ' "$name"
    # No shared shell state. Preserve original PATH; retain stdout/stderr forever.
    if (PATH=$RUNNER_PATH; export PATH; TMPDIR=$step_tmp; export TMPDIR;
        if [ "${1:-}" = sh ]; then
            "$RUNNER_TIMEOUT" --kill-after=5 "${BXROOT_STEP_TIMEOUT:-180}" "$@"
        else
            "$@"
        fi) >"$logf" 2>&1; then rc=0; else rc=$?; fi
    if ! runner_health; then
        note ERROR "$name" "shared filesystem/tooling damaged; rc=$rc log=$logf"
        echo "ERROR shared filesystem/tooling damaged; stop, log=$logf"
        exit 1
    fi
    # Use a captured interpreter, not a pipeline that may be unavailable after a probe.
    summary=$("$RUNNER_PYTHON" - "$logf" <<'SUMMARY'
import sys
lines=open(sys.argv[1],errors='replace').read().splitlines()
print((lines[-1] if lines else '(empty output)')[:160].replace('|','/'))
SUMMARY
)
    if [ "$rc" -eq 0 ]; then
        note PASS "$name" "rc=0 $summary log=$logf"
        PASS=$((PASS + 1)); echo "PASS $summary"
    elif [ "$rc" -eq 124 ]; then
        # timeout(1) was the one that gave up, not the code under test. Reporting
        # this as a plain FAIL claims a correctness result we do not have: the
        # step was still making progress when the budget ran out.
        note TIMEOUT "$name" "rc=124 exceeded ${BXROOT_STEP_TIMEOUT:-180}s; last=$summary log=$logf"
        TIMEOUTS=$((TIMEOUTS + 1)); echo "TIMEOUT $summary"
    elif [ "$rc" -eq 2 ] && "$RUNNER_PYTHON" - "$logf" <<'PREREQ'
import re, sys
s=open(sys.argv[1],errors='replace').read()
# Only an explicit positive prerequisite diagnostic justifies SKIP.
valid = re.search(r'(SKIP:|跳过[:：]|rc=2 跳过|环境不满足)',s)
broken = re.search(r'(not found|Directory nonexistent|Permission denied|cannot create|编译失败|FAIL:)',s)
sys.exit(0 if valid and not broken else 1)
PREREQ
    then
        note SKIP "$name" "rc=2 explicit prerequisite $summary log=$logf"
        SKIP=$((SKIP + 1)); echo "SKIP $summary"
    elif "$RUNNER_PYTHON" - "$logf" <<'INJECTOR'
import re, sys
s = open(sys.argv[1], errors='replace').read()
# ---------------------------------------------------------------------
# A failure that is purely about the *host* being unable to host the
# test is not a bxroot defect. Mark it ENV instead of FAIL so it cannot
# masquerade as a regression.
#
# Two markers, both emitted before any bxroot code runs:
#   DSHA_PROROOT_PRELOAD_ENTRY_UNAVAILABLE
#       the outer proroot could not vend its preload entry, so
#       tools/bxroot-run cannot inject our runtime at all.
#   bxroot-run: /bin/sh: No such file or directory
#   bxroot-run: 找不到自检程序
#       the injector's own self-check failed for the same reason.
#
# Observed impact in a plain Ubuntu container: 24 of 37 failures came from
# this single cause. Without this classification they look like 24 separate
# correctness bugs and bury the ones that matter.
# ---------------------------------------------------------------------
pat = re.compile(r'DSHA_PROROOT_PRELOAD_ENTRY_UNAVAILABLE'
                 r'|bxroot-run: /bin/sh: No such file'
                 r'|找不到自检程序')
sys.exit(0 if pat.search(s) else 1)
INJECTOR
    then
        note ENV "$name" "host injector unavailable (not a bxroot defect) log=$logf"
        ENVFAIL=$((ENVFAIL + 1))
        echo "ENV  $summary"
    else
        note FAIL "$name" "rc=$rc $summary log=$logf"
        FAIL=$((FAIL + 1)); echo "FAIL rc=$rc $summary"
        "$RUNNER_TAIL" -n 15 "$logf"
    fi
    return 0
}

# Summary selftests use only inert commands and call the same summary routine as
# a normal run. They are separate modes so each terminal-status contract can be
# asserted without entering the real test matrix.
if [ -n "$RUNNER_SELFTEST_SUMMARY" ]; then
    case "$RUNNER_SELFTEST_SUMMARY" in
    scope)
        run_step "mock pass" sh -c 'echo PASS; exit 0'
        run_step "mock missing optional"
        record_skip "mock direct skip" "synthetic missing prerequisite"
        run_step "mock environment" sh -c 'echo DSHA_PROROOT_PRELOAD_ENTRY_UNAVAILABLE; exit 2'
        ;;
    failures)
        run_step "mock pass" sh -c 'echo PASS; exit 0'
        run_step "mock prerequisite" sh -c 'echo "SKIP: unavailable fixture"; exit 2'
        run_step "mock environment" sh -c 'echo DSHA_PROROOT_PRELOAD_ENTRY_UNAVAILABLE; exit 2'
        run_step "mock unreviewed" sh -c 'printf ran >"$1"' sh "$WORK_DIR/summary-unreviewed-ran"
        [ ! -e "$WORK_DIR/summary-unreviewed-ran" ] || exit 1
        run_step "mock actual fail" sh -c 'echo "FAIL: assertion"; exit 1'
        run_step "mock timeout" "$RUNNER_PYTHON" -c 'import sys; sys.exit(124)'
        ;;
    *)
        echo "ERROR: unknown summary selftest scenario"
        exit 1
        ;;
    esac
    finish_summary
    summary_rc=$?
    echo "RUNNER_SELFTEST_SUMMARY_RC=$summary_rc"
    exit "$summary_rc"
fi

# Regression for the runner itself; sabotage only its owned sentinel, never /tmp.
if [ "$RUNNER_SELFTEST" -eq 1 ]; then
    # These are inert stand-ins, not the real audit commands. No command that
    # should be blocked may run even in selftest mode.
    for label in "路径参数表实测审计" "TRAP 号官方对照审计" "审计修复回归" \
                 "沙箱逃逸" "身份权限爆破" "路径爆破边界" "l2s fork 安全" \
                 "小栈线程崩溃" "environ/system 崩溃" "mock unreviewed"; do
        run_step "$label" sh -c 'printf ran >"$1"' sh "$WORK_DIR/unreviewed-ran"
    done
    [ ! -e "$WORK_DIR/unreviewed-ran" ] || exit 1
    run_step "mock pass" sh -c 'echo PASS; exit 0'
    run_step "mock prerequisite" sh -c 'echo "SKIP: unavailable fixture"; exit 2'
    run_step "mock false skip" sh -c 'echo "compiler not found"; exit 2'
    run_step "mock actual fail" sh -c 'echo "FAIL: assertion"; exit 1'
    run_step "mock infrastructure" "$RUNNER_PYTHON" -c 'import os,sys; os.unlink(sys.argv[1])' "$WORK_DIR/root-sentinel"
    echo "ERROR: health sabotage was not detected"; exit 1
fi

# =====================================================================
# 1. 编译告警门禁 —— 放第一位：编译不过后面都没意义
# =====================================================================
run_step "编译告警门禁" sh test/RUN_WARN_GATE.sh

# ---------------------------------------------------------------------
# 带 ICE 重试的「编译 + 运行」。
#
# ★ 不能用 exec ★ run_step 是在**当前 shell**里调用命令的，一旦 exec
# 就会把整个回归进程替换成被测程序，后面的测试全部消失、汇总也打不出来。
# 所以这里只运行并返回它的退出码。
#
# 输出路径统一放 $WORK_DIR（/tmp 不可写时已自动回退），不再散落 /tmp。
# ---------------------------------------------------------------------
retry_gcc_run() {
    out="$WORK_DIR/$1"; shift
    i=1
    while [ "$i" -le 8 ]; do
        if gcc "$@" -o "$out" 2>"$WORK_DIR/cc.err"; then
            "$out"
            return $?
        fi
        if ! grep -q 'internal compiler error' "$WORK_DIR/cc.err" 2>/dev/null; then
            cat "$WORK_DIR/cc.err" 2>/dev/null
            return 1
        fi
        i=$((i + 1))
    done
    echo "gcc 持续 ICE，退回 -O0"
    gcc "$@" -O0 -o "$out" && "$out"
    return $?
}

# =====================================================================
# 2. l2s 运行时（完整套件，不接受 mock 或多进程子集的成功标记）
# =====================================================================
if [ -f test/test_l2s_rt.c ]; then
    run_step "l2s 运行时" sh test/RUN_L2S_FULL.sh
else
    run_step "l2s 运行时"
fi

# =====================================================================
# 3. 协同（l2s × fakeroot）
# =====================================================================
[ -f test/RUN_INTEGRATION.sh ] && run_step "l2s×fakeroot 协同" sh test/RUN_INTEGRATION.sh \
    || run_step "l2s×fakeroot 协同"

# =====================================================================
# 4. fakeroot 纯逻辑
# =====================================================================
[ -f test/RUN_TESTS.sh ] && run_step "fakeroot 纯逻辑" sh test/RUN_TESTS.sh \
    || run_step "fakeroot 纯逻辑"

# =====================================================================
# 4b. fakeroot 账本多线程并发（评估报告 8.7）
#
# 无锁版实测稳定堆破坏（double free / unaligned tcache chunk）；
# 本项钉住加锁后的并发正确性（不变量 + 计数精确）。
# =====================================================================
if [ -f test/RUN_CONCUR.sh ]; then
    run_step "fakeroot 账本并发" sh test/RUN_CONCUR.sh
else
    run_step "fakeroot 账本并发"
fi

# =====================================================================
# 5. 系统调用参数位置（防回归：symlinkat 的 a1 不是路径）
# =====================================================================
if [ -f test/test_syscall_argpos.c ]; then
    # ★ 必须链接 src/runtime/syscall_guard.c ★
    #
    # 这是一处**实测出来的漏洞**（红队复核发现）：本项原先只编测试自己，
    # 从不链接 syscall_guard.c（`nm` 里 0 个 guard 符号），于是它测的全是
    # **内核 ABI** —— 而那部分永远稳定，不会因为我们改坏"路径参数表"而变红。
    #
    # 后果：把 path_arg_index() 改回 `return 1`（历史缺陷本体），本项仍然
    # PASS、门禁 0 条、全回归绿。**这套回归声称能防的那个具体缺陷，它防不住。**
    #
    # 现在链接真实源文件，并通过 syscall_guard.h 里的测试钩子
    # bxroot_test_path_arg_mask() 直接断言表内容 —— 那才是主证据。
    run_step "系统调用参数位置" retry_gcc_run t-argpos \
        -std=c11 -O1 -Wall -Wextra -Wno-nonnull-compare -Wno-unused-parameter \
        -D_GNU_SOURCE= -Isrc/runtime -Isrc/l2s \
        test/test_syscall_argpos.c src/runtime/syscall_guard.c
else
    run_step "系统调用参数位置"
fi

# =====================================================================
# 5c. 路径参数表实测审计（评估报告 8.6）
#
# 与 5/5b 的分工：那两项断言表内容（快，但只覆盖已知编号）；
# 本项用**裸 svc** 对内核逐号实测，能发现"表里完全没有的路径型调用"
# —— 2026-09-18 正是它报出 25 个遗漏（xattr 族/chdir/truncate/openat2 等
# 走裸 syscall 时绕过翻译），补齐后遗漏归零。
# 判据：遗漏 0 且不一致 0。存疑项（seccomp 遮挡）不判失败。
# =====================================================================
if [ -f test/RUN_SYSCALL_TABLE_AUDIT.sh ]; then
    run_step "路径参数表实测审计" sh test/RUN_SYSCALL_TABLE_AUDIT.sh
else
    run_step "路径参数表实测审计"
fi

# =====================================================================
# 5b. rename/link 第二路径参数（防回归：a3 必须被翻译；260 不是 linkat）
#
# 与上一项的分工：上一项验 symlinkat 的 a1 是 dirfd；本项验
# renameat/renameat2/linkat 的 **两个** 路径参数（a1 与 a3）位置正确，
# 且 260（真身 wait4）不被误当 linkat 翻译。
#
# ★ 必须与被测模块 syscall_guard.c 一起编译 ★ —— 本测试自带一个翻译桩，
#   借此在**同一个进程内**观察并驱动 guard 的翻译层，从而真正区分
#   "翻译了" 与 "没翻译"（而不是只看返回值）。
# =====================================================================
if [ -f test/test_rename_link_argpos.c ]; then
    run_step "rename/link 双路径" retry_gcc_run t-rename-link \
        -std=c11 -O1 -Wall -Wextra -D_GNU_SOURCE= -Isrc/runtime \
        test/test_rename_link_argpos.c src/runtime/syscall_guard.c
else
    run_step "rename/link 双路径"
fi

# =====================================================================
# 5c. 裸 syscall 层身份伪装（fakeroot 的 uid/gid）
#
# 与 5/5b 是**同一个文件**（syscall_guard.c）的另一半契约：前两项钉住
# "哪些参数寄存器是路径"，本项钉住"哪些**返回值**要被改写"。
#
# 为什么也必须与 syscall_guard.c 一起编译：被测的就是那个文件里的
# syscall() 接管层。它有两次明确记录的事故都在"号码/位置"上
# （case 36 把 dirfd 当路径、case 260 把 wait4 当 linkat），所以本项
# 除正向判据外还带**负向判据**（172 getpid / 178 gettid / 148 / 150
# 不得被波及），防止"为了加身份把别的调用卷进来"。
#
# 编译参数收在 test/RUN_ID_SYSCALL.sh 里（只有一份，避免与别处漂移）。
# =====================================================================
run_step "身份 syscall 伪装" sh test/RUN_ID_SYSCALL.sh

# =====================================================================
# 6. crash 崩溃处理器
# =====================================================================
[ -f src/runtime/RUN_CRASH_TESTS.sh ] \
    && run_step "crash 崩溃处理器" sh src/runtime/RUN_CRASH_TESTS.sh \
    || run_step "crash 崩溃处理器"

# =====================================================================
# 7. D4 进程管理
# =====================================================================
if [ -f src/proc/RUN_TESTS.sh ]; then
    run_step "D4 进程管理" sh -c 'cd src/proc && sh RUN_TESTS.sh'
else
    run_step "D4 进程管理"
fi

# =====================================================================
# 8. 运行时构建 + 符号导出核对
# =====================================================================
#
# ★ 顺序很关键 ★ 构建必须排在第 9 项（wait 家族钩子）**之前** ——
# 那个测试用 dlopen 打开 build/libbxroot-runtime.so，没有产物就直接
# "找不到被测库"失败。这一点是在干净克隆里跑出来的：建库放在最后时，
# `--quick` 跳过构建 → wait 测试必然红。
#
# 另外 `--quick` 不再"静默跳过"：若产物已存在就照跑（不重新编译，
# 但符号导出核对仍然有效）；确实没有产物才跳过，且明确标注原因。
if [ "$QUICK" = 0 ]; then
    run_step "运行时构建" sh BUILD_RUNTIME.sh
elif [ -f build/libbxroot-runtime.so ]; then
    run_step "运行时构建" sh -c '
        SZ=$(wc -c < build/libbxroot-runtime.so)
        NSYM=$(nm -D --defined-only build/libbxroot-runtime.so 2>/dev/null | wc -l)
        echo "跳过重编译（--quick）；复用现有产物"
        echo "大小: $SZ 字节 / 导出符号: $NSYM"
        [ "$NSYM" -ge 300 ] || { echo "❌ 导出符号过少（$NSYM），产物可疑"; exit 1; }
        MISSING=""
        for s in fork vfork posix_spawn kill tgkill tkill system popen \
                 execve execvp execl waitpid wait4 wait3 waitid; do
            nm -D --defined-only build/libbxroot-runtime.so 2>/dev/null \
                | awk "{print \$3}" | grep -qx "$s" || MISSING="$MISSING $s"
        done
        if [ -n "$MISSING" ]; then
            echo "❌ 未导出的 D4 符号:$MISSING"; exit 1
        fi
        echo "✅ D4 进程管理符号全部导出（复用产物核对）"
    '
else
    record_skip "运行时构建" "--quick 且无产物，wait 测试将跳过"
    printf '⏭️  %-26s 跳过（--quick 且无产物）\n' "运行时构建"
fi

# =====================================================================
# 8b. proot CLI 兼容性
# =====================================================================
#
# 独立于运行时构建（只编 launcher），所以放在构建之前也行。
# 它钉住「proot 的每个选项都有明确行为」这条契约 —— 这类东西最容易
# 在重构参数解析时悄悄退化（删掉一个不常用的别名，没有任何测试会红）。
if [ -f test/RUN_CLI_COMPAT.sh ]; then
    run_step "proot CLI 兼容" sh test/RUN_CLI_COMPAT.sh
else
    run_step "proot CLI 兼容"
fi

# ---------------------------------------------------------------------
# 8b-2. 上游 proot 选项表全覆盖（35 个选项名逐一对照）
# ---------------------------------------------------------------------
#
# 与上一项的分工：
#   RUN_CLI_COMPAT.sh  钉「每个已识别选项的**语义**对不对」（看输出内容）
#   本项                钉「上游选项表里的名字**一个都没漏**」（看识别与否）
#
# 为什么必须分开：`-l` 曾经就是被漏掉的那一个 —— 只认长名
# `--link2symlink`。漏别名的后果是**静默不生效**（不是报错）：用户的
# 启动脚本写 `-l`，l2s 全程没开，硬链接在 f2fs 上失败，错误现象
# （tar 解包 EPERM、pnpm 崩在无关步骤）离原因很远。
# 语义测试测不出"名字都没被认下"这种情况。
#
# 判据来源是**上游源码的选项表**（`cli/proot.h` 的 arguments[]），
# 不是 `--help` 文本 —— 因为一个 arguments[] 组里的多个名字共用
# 同一个 handler，只读 --help 必然漏别名。
# 有真实源码时用 `UPSTREAM_PROOT_H=/path/to/proot.h` 覆盖内置抄录表。
if [ -f test/RUN_UPSTREAM_CLI.sh ]; then
    run_step "上游 proot 选项表覆盖" sh test/RUN_UPSTREAM_CLI.sh
else
    run_step "上游 proot 选项表覆盖"
fi

# ---------------------------------------------------------------------
# 8b-3. 路径形态回归（裸相对名 / ./ 前缀 / 绝对 / dirfd+相对）
# ---------------------------------------------------------------------
#
# 动机来自一个**踩在 proroot 上的实际缺陷**（见
# `docs/proroot容器裸文件名堆溢出缺陷.md`）：proroot 容器内对"裸相对
# 文件名"做原地改写的工具 100% 堆溢出，加 `./` 就正常。那条缺陷最终
# 判定不是 bxroot 的，但它暴露了我们自己的盲区 ——
#
# ★ 既有测试全部在用「绝对 guest 路径」调用 ★
# `/bin/true`、`/etc/passwd`、`$ROOTFS/tmp/x`……
# 而"相对路径"恰恰是用户在容器里最常用的方式（`cat foo.txt`）。
# 绝对路径全绿**推不出**相对路径也对：裸名要走 getcwd 拼接、
# dirfd+相对要走 /proc/self/fd 解析，是完全不同的代码入口。
#
# 已记录在案的同型缺陷：`utimensat` 先只处理绝对路径，补了
# AT_FDCWD+相对后又漏了 dirfd+相对（dpkg 崩在第三种）。三种形态
# 三个入口，覆盖不全等于没覆盖。
if [ -f test/RUN_PATH_FORMS.sh ]; then
    run_step "路径形态回归" sh test/RUN_PATH_FORMS.sh
else
    run_step "路径形态回归"
fi

# =====================================================================
# D3 /proc 泄漏反向翻译（源码级单元，见 probe_d3_fixup.c 头注）
# =====================================================================
if [ -f test/RUN_D3_FIXUP.sh ]; then
    run_step "D3 /proc 泄漏反向翻译" sh test/RUN_D3_FIXUP.sh
else
    run_step "D3 /proc 泄漏反向翻译"
fi

# =====================================================================
# D3 同族：realpath 返回值反向翻译（源码级单元，见 probe_realpath_fixup.c 头注）
# =====================================================================
#
# 与上一项的分工：上一项钉「readlink 系返回值」（/proc/fd、/proc/cwd），
# 本项钉「realpath 系返回值」（realpath / __realpath_chk /
# canonicalize_file_name 三个入口）。修前返回的是宿主绝对路径，
# tar/git 的绝对路径与路径相等性判断全错（评估报告 8.2）。
# 两者共用 strip_rootfs_prefix_inplace + detranslate_binds 反向核心。
if [ -f test/RUN_REALPATH_FIXUP.sh ]; then
    run_step "realpath 返回值反向翻译" sh test/RUN_REALPATH_FIXUP.sh
else
    run_step "realpath 返回值反向翻译"
fi

# =====================================================================
# RAW_SYSCALL 透传开关（源码级单元，见 probe_raw_syscall.c 头注）
# =====================================================================
if [ -f test/RUN_RAW_SYSCALL.sh ]; then
    run_step "RAW_SYSCALL 透传开关" sh test/RUN_RAW_SYSCALL.sh
else
    run_step "RAW_SYSCALL 透传开关"
fi

# =====================================================================
# sigsys 裸系统调用号 / sigsetsize（源码级单元，见 probe_sigprocmask_num.c 头注）
# =====================================================================
#
# 为什么必须有这一项：src/runtime/sigsys.c 里"主线程解除 SIGSYS 屏蔽"
# 的裸调用曾同时错三处 —— 号写成 175（aarch64 上是 geteuid，正确是 135）、
# sigsetsize 传 128（内核只接受 8）、注释断言内核与 glibc 的 sigset_t 都是
# 128 字节（事实相反）。
#
# 后果是**完全静默**的：调用返回 0（因为 geteuid 本来就会成功），从不报错，
# 但 SIGSYS 屏蔽位原封不动 → 处理器装了收不到信号 → 进程被 159 杀掉。
# 编译、返回值、静态检查全都看不出问题，只有实测**副作用**才暴露。
if [ -f test/RUN_SIGSYS_NUM.sh ]; then
    run_step "sigsys 裸系统调用号/sigsetsize" sh test/RUN_SIGSYS_NUM.sh
else
    run_step "sigsys 裸系统调用号/sigsetsize"
fi

# =====================================================================
# 8c. l2s 端到端契约（依赖真机 rootfs；不在真机上会自行跳过）
# =====================================================================
#
# 为什么这个必须端到端：`test_l2s_rt.c` 是纯逻辑测试（全过），但
# **库正确 ≠ 接线正确**。实测缺口：bxroot 下 l2s 的"创建"那半正常
# （目录里有 .l2s.* 中间文件），"伪装"那半没生效 ——
#   官方: nlink=2 islink=false     bxroot: nlink=1 islink=true
# 纯逻辑测试注入的是 l2s 自己的 ops 表，走的路径与真实 stat 钩子不同，
# 所以永远测不出来。
#
# ★ 这是一项**已知缺陷**，当前预期就是 FAIL ★
# 用 BXROOT_KNOWN_FAIL 标记：失败时记为"已知缺陷"而不是"回归失败"，
# 免得整轮回归长期红着、掩盖别的新问题。修复后把该变量去掉即可。
if [ -f test/RUN_L2S_E2E.sh ]; then
    run_step "l2s 端到端契约" sh test/RUN_L2S_E2E.sh
else
    run_step "l2s 端到端契约"
fi

# ---------------------------------------------------------------------
# 8b. l2s **散落布局**的端到端覆盖
#
# 【为什么必须单独加这一条】`tools/bxroot-run` 现在会给
# `BXROOT_L2S_DIR` 兜底（默认 `<rootfs>/.l2s`，与 launcher 对齐），
# 所以**不设该变量已经不再走散落布局**了 —— 散落这条端到端路径
# 因此失去了覆盖（只有 test_l2s_rt.c 用注入的内存 FS 在测，
# 它走的路径与真实 stat 钩子不同，测不出布局问题）。
#
# 本步显式把 `BXROOT_L2S_DIR` 清空，强制走散落布局，再验一次
# 硬链接契约：中间层生成在客户文件旁边，但 stat/lstat 必须仍然
# 报 nlink=2、非符号链接、size 是真实内容长度。
# ---------------------------------------------------------------------
if [ -f test/RUN_L2S_SCATTERED.sh ]; then
    run_step "l2s 散落布局端到端" sh test/RUN_L2S_SCATTERED.sh
else
    run_step "l2s 散落布局端到端"
fi

# ---------------------------------------------------------------------
# l2s × 真实 git，三种 BXROOT_L2S_DIR 入口形态（行动清单 #2）
# 未设 / 容器视角路径 两形态曾静默退化为散落布局 → git fsck 报损坏、
# 本地 clone 失败。强制 l2s 并先证明它真的生效（tmpfs 上真硬链接可用，
# 不强制就是假绿）。
# ---------------------------------------------------------------------
if [ -f test/RUN_L2S_GIT.sh ]; then
    run_step "l2s × 真实 git" sh test/RUN_L2S_GIT.sh
else
    run_step "l2s × 真实 git"
fi

# ---------------------------------------------------------------------
# --kill-on-exit 监督进程（行动清单 #3）：六种退出方式 × 3 个后代
# （含 setsid 脱离的孙进程），带无监督对照；信号转发；PDEATHSIG。
# ---------------------------------------------------------------------
if [ -f test/RUN_KILL_ON_EXIT.sh ]; then
    run_step "kill-on-exit 监督" sh test/RUN_KILL_ON_EXIT.sh
else
    run_step "kill-on-exit 监督"
fi

# ---------------------------------------------------------------------
# exec 家族与失败诊断（行动清单 #8）：execveat/fexecve 走 trampoline；
# launcher 按文件内容给出具体失败原因；127/126 退出码；默认静默。
# ---------------------------------------------------------------------
if [ -f test/RUN_EXEC_DIAG.sh ]; then
    run_step "exec 家族与失败诊断" sh test/RUN_EXEC_DIAG.sh
else
    run_step "exec 家族与失败诊断"
fi

# ---------------------------------------------------------------------
# 无 PT_INTERP 的 ELF（静态 / static-PIE / ld.so / ldd）经 stub-loader（行动清单 #6）
# ---------------------------------------------------------------------
if [ -f test/RUN_STATIC_ELF.sh ]; then
    run_step "静态 ELF / ld.so / ldd" sh test/RUN_STATIC_ELF.sh
else
    run_step "静态 ELF / ld.so / ldd"
fi

# ---------------------------------------------------------------------
# 显式 Android bionic world 入口：bx-host 产物形状（第一版）
# ---------------------------------------------------------------------
if [ -f test/RUN_HOST_EXEC.sh ]; then
    run_step "bx-host 宿主 ELF 入口" sh test/RUN_HOST_EXEC.sh
else
    run_step "bx-host 宿主 ELF 入口"
fi
if [ -f test/RUN_HOST_WORLD.sh ]; then
    run_step "native world 分类与环境" sh test/RUN_HOST_WORLD.sh
else
    run_step "native world 分类与环境"
fi
if [ -f test/RUN_HOST_DISPATCH.sh ]; then
    run_step "native exec/spawn 绑定语义" sh test/RUN_HOST_DISPATCH.sh
else
    run_step "native exec/spawn 绑定语义"
fi
if [ -f test/RUN_HOST_SESSION.sh ]; then
    run_step "native 会话与双向路径" sh test/RUN_HOST_SESSION.sh
else
    run_step "native 会话与双向路径"
fi
if [ -f test/RUN_NATIVE_SESSION.sh ]; then
    run_step "native 会话后端生命周期" sh test/RUN_NATIVE_SESSION.sh
else
    run_step "native 会话后端生命周期"
fi
if [ -f test/RUN_HOST_ENTER.sh ]; then
    run_step "native host 到 guest 回入口" sh test/RUN_HOST_ENTER.sh
else
    run_step "native host 到 guest 回入口"
fi
if [ -f test/RUN_ENTER_ELF.sh ]; then
    run_step "native 回入口 ELF 契约" sh test/RUN_ENTER_ELF.sh
else
    run_step "native 回入口 ELF 契约"
fi
if [ -f test/RUN_PROC_FD.sh ]; then
    run_step "proc fd 句柄解析" sh test/RUN_PROC_FD.sh
else
    run_step "proc fd 句柄解析"
fi

# ---------------------------------------------------------------------
# 最低内核版本依据（行动清单 #10，上游 #417）：实测 statx/execveat 可用性 +
# 源码回退策略 + README 声明一致性（门槛 4.11，非照搬上游的 4.19）
# ---------------------------------------------------------------------
if [ -f test/RUN_KERNEL_MIN.sh ]; then
    run_step "最低内核依据" sh test/RUN_KERNEL_MIN.sh
else
    run_step "最低内核依据"
fi

# ---------------------------------------------------------------------
# clone3 回退链（行动清单 #9）：人为拦 clone3(435) 为 ENOSYS 后，
# pthread_create / fork 必须仍然成功（glibc 回退到 clone(2)）。
# 本容器无 glib，但这条链不依赖 glib —— g_spawn_async 只是调用方之一。
# ---------------------------------------------------------------------
if [ -f test/RUN_CLONE3_FALLBACK.sh ]; then
    run_step "clone3 回退链" sh test/RUN_CLONE3_FALLBACK.sh
else
    run_step "clone3 回退链"
fi

# ---------------------------------------------------------------------
# bxroot stub-loader 的 patch_static_elf：临时目录 + 产物 ELF 结构（行动清单 #6）
# ---------------------------------------------------------------------
if [ -f test/RUN_STUB_PATCH.sh ]; then
    run_step "stub-loader PT_INTERP 补丁" sh test/RUN_STUB_PATCH.sh
else
    run_step "stub-loader PT_INTERP 补丁"
fi

# ---------------------------------------------------------------------
# AF_UNIX sockaddr 双向翻译 + accept(202) 重放（行动清单 #5）
#
# sendto/sendmsg 的目标地址正向翻译；getsockname/getpeername/accept/
# recvfrom/recvmsg 回填地址反向剥前缀；Android 白名单缺 202，glibc
# accept() 由 SIGSYS 层用 accept4(…,0) 精确重放。带官方对照：对照组
# 若也全绿则按 rc=2 上报（缺口在本环境不可观测）。
# ---------------------------------------------------------------------
if [ -f test/RUN_UNIX_SOCKADDR.sh ]; then
    run_step "AF_UNIX 地址翻译" sh test/RUN_UNIX_SOCKADDR.sh
else
    run_step "AF_UNIX 地址翻译"
fi

# ---------------------------------------------------------------------
# seccomp TRAP 号 × 官方对照（审计型：主动发现"官方可用、bxroot ENOSYS"）
# 首次运行即发现 accept(202) 与 initgroups 的内联 setgroups(159)。
# ---------------------------------------------------------------------
if [ -f test/RUN_TRAP_PARITY.sh ]; then
    run_step "TRAP 号官方对照审计" sh test/RUN_TRAP_PARITY.sh
else
    run_step "TRAP 号官方对照审计"
fi

# ---------------------------------------------------------------------
# 非默认 rootfs（--rootfs <另一棵树>）：sh -c cat 0 崩溃 + 输出来自那棵树；
# 有异 glibc rootfs（默认探测 /root/rootfs-trixie，或 BXROOT_ALT_ROOTFS）
# 时再测 exec 重入后的 _Fork/fork/pthread_create/posix_spawn ——
# 这是 glibc 2.41 站点表 / struct pthread 偏移（92d7355）的回归钉。
# 同 glibc 子用例用 cp -al 现做硬链接镜像，本环境总能跑。
# ---------------------------------------------------------------------
if [ -f test/RUN_ALT_ROOTFS.sh ]; then
    run_step "非默认 rootfs" sh test/RUN_ALT_ROOTFS.sh
else
    run_step "非默认 rootfs"
fi

# ---------------------------------------------------------------------
# 官方 launcher 配置块（PROROOT_CFG_FD）：runtime 替换进官方 DSHA APK 后，
# -b 绑定 / -0 / --link2symlink 全靠读这块配置。没有外层 proroot 时按
# 环境不满足跳过（rc=2）。
# ---------------------------------------------------------------------
if [ -f test/RUN_PROROOT_CFG.sh ]; then
    run_step "官方配置块 CFG_FD" sh test/RUN_PROROOT_CFG.sh
else
    run_step "官方配置块 CFG_FD"
fi

# ---------------------------------------------------------------------
# Copyout 构建始终检查；能力探测独立子进程，不代表最终APK过滤链。
run_step "copyout probe compile" sh test/RUN_COPYOUT_FAULT.sh --compile-only
run_step "native fork/wait compile" sh test/RUN_NATIVE_FORK_WAIT.sh --compile-only
run_step "native fork/wait 自动插入" sh test/RUN_NATIVE_FORK_WAIT.sh
run_step "copyout syscall capability" sh test/RUN_COPYOUT_FAULT.sh
run_step "SHM runtime copyout" sh test/RUN_RUNTIME_STAT.sh
run_step "static SHM fd lifecycle" sh test/RUN_STATIC_SHM_FD.sh
run_step "SHM anchor 生命周期" sh test/RUN_SHM_ANCHOR.sh
run_step "SHM claim 协议" sh test/RUN_SHM_CLAIM.sh
run_step "SHM ID ABA" sh test/RUN_SHM_ID_ABA.sh
run_step "SHM fork gate" sh test/RUN_SHM_FORK_GATE.sh
run_step "static SHM syscall" sh test/RUN_STATIC_SHM_SYSCALL.sh
run_step "l2s syscall flags" retry_gcc_run t-l2s-flags \
    -std=c11 -O1 -Wall -Wextra -Werror test/test_l2s_flags.c
run_step "l2s mock 契约" sh test/RUN_L2S_MOCK.sh
run_step "l2s 计数写回" sh test/RUN_L2S_COUNT.sh
# SysV 共享内存模拟（sysvshm.c）：语义对照官方 + 双向互通 + 并发
# ---------------------------------------------------------------------
if [ -f test/RUN_SYSVSHM.sh ]; then
    run_step "SysV 共享内存" sh test/RUN_SYSVSHM.sh
else
    run_step "SysV 共享内存"
fi

# ---------------------------------------------------------------------
# /proc 视角（上游 #421 / #438 / #384 / #385）：
# /proc/<self|pid>/{exe,cwd,root,fd/N} 的 readlink 四入口、stat -L、open
# 经魔法链接、自重执行；只读 rootfs 下同样验证；与官方 runtime 双基线。
# ---------------------------------------------------------------------
if [ -f test/RUN_PROC_VIEW.sh ]; then
    run_step "/proc 视角" sh test/RUN_PROC_VIEW.sh
else
    run_step "/proc 视角"
fi

# =====================================================================
# 9. wait 家族钩子（依赖上一步的构建产物）
# =====================================================================
if [ -f test/RUN_WAIT_TESTS.sh ] && [ -f build/libbxroot-runtime.so ]; then
    run_step "wait 家族钩子" sh test/RUN_WAIT_TESTS.sh
elif [ -f test/RUN_WAIT_TESTS.sh ]; then
    record_skip "wait 家族钩子" "无 build/libbxroot-runtime.so"
    printf '⏭️  %-26s 跳过（缺构建产物）\n' "wait 家族钩子"
else
    run_step "wait 家族钩子"
fi

# =====================================================================
# 9b. dl 家族契约（dlerror / dlsym 同源 + dl_iterate_phdr 模块视图）
# =====================================================================
#
# ★ 本项**只新增判据，不改动上面任何一项的判据** ★
#
# 为什么必须单列一项：这两个符号的缺陷**编译期完全看不出来**，
# 只有真的挂在 proroot linker 下跑才有判据 ——
#   - dlerror 恒 NULL（本库 dlsym 走 linker 服务，不写 glibc 的
#     __libc_dlerror_result），症状是"失败原因被静默吞掉"；
#   - dl_iterate_phdr 模块视图从 N 个塌成 1 个。
# 而且二者互为前提：修 dlerror 若做"薄转发"会解析回本库自己 →
# 无限自递归 → SIGSEGV；能拦住它的自递归检测垫片又依赖
# dl_iterate_phdr 的完整视图（详见 docs/dl家族符号修复.md）。
#
# 依赖构建产物；构建在非 --quick 时已由第 8 项完成。
# 在非真机/无 proroot linker 的环境里，脚本自己会明确 SKIP 并 exit 0。
if [ -f test/RUN_DL_TESTS.sh ]; then
    run_step "dl 家族契约" sh test/RUN_DL_TESTS.sh
else
    run_step "dl 家族契约"
fi

# ---------------------------------------------------------------------
# 9c. system()/popen() 子进程契约
# ---------------------------------------------------------------------
# 这两个符号**曾经长期是坏的**（所有 exec 出来的子进程都起不来），
# 而当时的回归**完全没发现** —— 因为旧检查只 grep `nm -D` 的符号表，
# 看 `system`/`popen` 是否导出。符号导出是**必要**条件，不是充分条件。
#
# 这个脚本真的去调 system()/popen()，并验证子进程里**路径翻译仍生效**
# （防止用"关掉功能"换"不报错"——只清 environ 会让 system() 返回 0，
# 但子进程实际跑在宿主 Android 的 /system/bin/sh 上，即"静默越狱"）。
#
# 详见 docs/子进程全部失败-LD_PRELOAD注入缺陷.md
if [ -f test/RUN_SYSTEM_POPEN.sh ]; then
    run_step "system/popen 子进程" sh test/RUN_SYSTEM_POPEN.sh
else
    run_step "system/popen 子进程"
fi

# ---------------------------------------------------------------------
# 9d. pthread_create 栈下限契约
# ---------------------------------------------------------------------
# 与官方逐档对照"真实栈大小"（不只是返回码 —— 旧现象正是 rc=0 但栈太小、
# 随后 SIGSEGV）。详见 docs/pthread_create栈哨兵修复.md
if [ -f test/RUN_PTHREAD_CREATE.sh ]; then
    run_step "pthread_create 栈" sh test/RUN_PTHREAD_CREATE.sh
else
    run_step "pthread_create 栈"
fi

# ---------------------------------------------------------------------
# 9e. shebang 脚本直接 exec 契约
# ---------------------------------------------------------------------
# `sh script.sh` 两侧本来就是好的，所以这个缺陷**只有测"直接 exec 脚本文件"
# 才抓得到**。修前 bxroot 报 `bad read`（linker 只认 ELF）；修法是按内核语义
# 改写 argv 后 exec 解释器。详见 docs/shebang脚本无法执行修复.md
if [ -f test/RUN_SHEBANG.sh ]; then
    run_step "shebang 脚本 exec" sh test/RUN_SHEBANG.sh
else
    run_step "shebang 脚本 exec"
fi

# ---------------------------------------------------------------------
# 9f. 降权族（缺口 C）—— 真实程序 chage 验收
# ---------------------------------------------------------------------
# 修前 `chage -l root` 报 `failed to drop privileges (Function not
# implemented)`（官方 rc=0 正常输出）。根因是符号层与 syscall 层**两条**
# 路径都没覆盖降权族，而真实程序走的是符号层那条（`readelf` 证实 chage
# 引用 `setreuid` 符号、零处 svc）。
#
# 判据含"账本自洽"一条 —— 那是"假装返回 0"与"真账本"的分水岭：
# 只返回 0 而回读没变，程序会看到自相矛盾的世界（比报错更难查）。
# 详见 docs/缺口B-身份查询族修复.md 与 docs/身份查询与降权族-原始数据.md
if [ -f test/RUN_PRIVDROP.sh ]; then
    run_step "降权族 chage" sh test/RUN_PRIVDROP.sh
else
    run_step "降权族 chage"
fi

# ---------------------------------------------------------------------
# 9g. workdir 不可用时回退到 "/"（上游 #307/#66）
# ---------------------------------------------------------------------
# 修前 BXROOT_WORKDIR 指向不存在/非目录时 chdir 失败只 LOG 就放行：cwd 留在
# **宿主启动目录**，rootfs 为子目录时 `/bin/pwd`/$PWD 泄漏 /data/data/... 路径、
# `cd .` ENOENT。修后：stderr 警告 + chdir(rootfs 根) + PWD=/ + 打 DONE 标记。
if [ -f test/RUN_WORKDIR_FALLBACK.sh ]; then
    run_step "workdir 回退" sh test/RUN_WORKDIR_FALLBACK.sh
else
    run_step "workdir 回退"
fi

# =====================================================================
# 10. 可选端到端
# =====================================================================
#
# ★ 真机判据必须用**宿主视角**的 rootfs 路径 ★
#
# 踩过的坑（2026-09-19 发现）：这里原先判 `[ -d /data/data/com.dsh.client ]`
# —— 那是**容器视角**路径。在干净的真机容器里它可能是假的，于是 `--e2e`
# 即使加了参数也永远打印「跳过（需真机 rootfs）」，E2E 从来没跑过。
#
# 更糟的是它会**假真**：任何在 rootfs 内产生 `data/data/com.dsh.client`
# 空目录的操作（例如某个探针里 `mkdir -p` 的路径被翻译了两次）都会让
# 这个守卫变 TRUE。实测：把该空壳目录移走，守卫立刻从 TRUE 变 FALSE，
# 而真正的 rootfs 与 node 一直都在（宿主视角判据为真）。
# 也就是说这个守卫测的不是"有没有真机 rootfs"，而是"有没有人误建过目录"。
#
# 改用宿主视角判 rootfs 本体（与本文件其它项一致：ROOTFS 是宿主观的）。
E2E_ROOTFS="${BXROOT_ROOTFS:-/data/data/com.dsh.client/files/linux/ubuntu}"
if [ "$DO_E2E" = 1 ]; then
    if [ ! -f test/RUN_E2E.sh ]; then
        record_skip "端到端 dsh" "runner 缺失：test/RUN_E2E.sh"
        printf '⏭️  %-26s 跳过（runner 缺失）\n' "端到端 dsh"
    elif [ -d "$E2E_ROOTFS" ]; then
        run_step "端到端 dsh" sh test/RUN_E2E.sh --version
    else
        record_skip "端到端 dsh" "非真机环境（宿主视角 rootfs 不存在：$E2E_ROOTFS）"
        printf '⏭️  %-26s 跳过（需真机 rootfs：%s）\n' "端到端 dsh" "$E2E_ROOTFS"
    fi
fi

# ---------------------------------------------------------------------
# l2s 中间文件清理（上游 #131/#28）：unlink / 裸 unlinkat / rename 覆盖 /
# 裸 renameat2 覆盖 的引用计数记账，集中与散落两种布局，客户树与集中
# 目录归零残留；期望按 Linux 硬链接语义，官方 runtime 作对照信息。
# ---------------------------------------------------------------------
if [ -f test/RUN_L2S_CLEANUP.sh ]; then
    run_step "l2s 中间文件清理" sh test/RUN_L2S_CLEANUP.sh
else
    run_step "l2s 中间文件清理"
fi

# ulx 用户态 exec + 早期 SIGSYS 处理器（Android app 沙箱 seccomp TRAP，
# 2026-09-27 Termux 真机）。端到端在 test/device/run-termux.sh。
if [ -f test/RUN_ULX.sh ]; then
    run_step "ulx 早期 SIGSYS" sh test/RUN_ULX.sh
else
    run_step "ulx 早期 SIGSYS"
fi

# l2s 计数锁 fork 安全（2026-10-26）
if [ -f test/RUN_L2S_FORK.sh ]; then
    run_step "l2s fork 安全" sh test/RUN_L2S_FORK.sh
else
    run_step "l2s fork 安全"
fi

# 小栈线程崩溃（resolver 单帧 64KB，2026-10-26）
if [ -f test/RUN_STACK_DEPTH.sh ]; then
    run_step "小栈线程崩溃" sh test/RUN_STACK_DEPTH.sh
else
    run_step "小栈线程崩溃"
fi

# environ / system() 崩溃（environ realloc 后悬垂指针，2026-10-26）
if [ -f test/RUN_SYSTEM_ENV.sh ]; then
    run_step "environ/system 崩溃" sh test/RUN_SYSTEM_ENV.sh
else
    run_step "environ/system 崩溃"
fi

# PTC/nested-container trampoline pair selection.
if [ -f test/RUN_PTC_TRAMP_PAIR.sh ]; then
    run_step "PTC trampoline 配对" sh test/RUN_PTC_TRAMP_PAIR.sh
else
    run_step "PTC trampoline 配对"
fi
if [ -f test/RUN_PTC_FORK_EXEC.sh ]; then
    run_step "PTC fork/exec 取消" sh test/RUN_PTC_FORK_EXEC.sh
else
    run_step "PTC fork/exec 取消"
fi

# 沙箱逃逸（`..` 夹紧 / 宿主绝对链接 × 跟随型钩子，2026-09-27 真机爆破）
if [ -f test/RUN_ESCAPE.sh ]; then
    run_step "沙箱逃逸" sh test/RUN_ESCAPE.sh
else
    run_step "沙箱逃逸"
fi

# 安全审计修复（链接环 ELOOP / 裸 syscall dirfd / 用户 SIGSYS / set*id 透传 / 空 argv）
if [ -f test/RUN_AUDIT_FIXES.sh ]; then
    run_step "审计修复回归" sh test/RUN_AUDIT_FIXES.sh
else
    run_step "审计修复回归"
fi

# exec 参数条数 / 长环境变量 / 嵌套 shebang（BXR-ARG-1 / ENV-1 / SB-1）
if [ -f test/RUN_ARG_LIMITS.sh ]; then
    run_step "exec 参数边界" sh test/RUN_ARG_LIMITS.sh
else
    run_step "exec 参数边界"
fi

# fakeroot chown 读回（BXR-FR-1）
if [ -f test/RUN_FR_CHOWN_READBACK.sh ]; then
    run_step "fakeroot chown 读回" sh test/RUN_FR_CHOWN_READBACK.sh
else
    run_step "fakeroot chown 读回"
fi

# 身份/权限层降权族爆破（BXR-FR-2）
if [ -f test/RUN_FUZZ_ID.sh ]; then
    run_step "身份权限爆破" sh test/RUN_FUZZ_ID.sh
else
    run_step "身份权限爆破"
fi

# livepatch 运行期指令扫描（99/293 覆盖任意 glibc 版本）
if [ -f test/RUN_LIVEPATCH_SCAN.sh ]; then
    run_step "livepatch 指令扫描" sh test/RUN_LIVEPATCH_SCAN.sh
else
    run_step "livepatch 指令扫描"
fi
if [ -f test/RUN_LIVEPATCH_MULTISEG.sh ]; then
    run_step "livepatch 多段 r-x 全扫描" sh test/RUN_LIVEPATCH_MULTISEG.sh
else
    run_step "livepatch 多段 r-x 全扫描"
fi
if [ -f test/RUN_SIGSYS_GUEST.sh ]; then
    run_step "guest SIGSYS 影子槽 / 自发 SIGSYS" sh test/RUN_SIGSYS_GUEST.sh
else
    run_step "guest SIGSYS 影子槽 / 自发 SIGSYS"
fi

# livepatch 对抗性审计（对两个真实 libc 交叉核对命中，无误伤）
if [ -f test/RUN_LIVEPATCH_AUDIT.sh ]; then
    run_step "livepatch 审计" sh test/RUN_LIVEPATCH_AUDIT.sh
else
    run_step "livepatch 审计"
fi

# livepatch 真实 seccomp 端到端（A: 2.41 rootfs 派生族 + B: 容器内自装 TRAP 隔离）
if [ -f test/RUN_LIVEPATCH_E2E.sh ]; then
    run_step "livepatch seccomp 端到端" sh test/RUN_LIVEPATCH_E2E.sh
else
    run_step "livepatch seccomp 端到端"
fi

# livepatch 静态链接 guest 主映像扫描（静态多线程在 seccomp 下存活）
if [ -f test/RUN_STATIC_THREAD.sh ]; then
    run_step "livepatch 静态主映像" sh test/RUN_STATIC_THREAD.sh
else
    run_step "livepatch 静态主映像"
fi

# DNS/NSS 解析（path-relay：libc openat 内联 svc 接路径翻译，修 getaddrinfo TEMP_FAIL）
if [ -f test/RUN_DNS.sh ]; then
    run_step "DNS 解析" sh test/RUN_DNS.sh
else
    run_step "DNS 解析"
fi

# 路径翻译沙箱边界爆破（BXR-ESC-4：相对 `..` / *at dirfd `..` 夹紧）
if [ -f test/RUN_FUZZ_PATH.sh ]; then
    run_step "路径爆破边界" sh test/RUN_FUZZ_PATH.sh
else
    run_step "路径爆破边界"
fi

# POSIX 共享内存 / 命名信号量（/dev/shm 缺口修复：shm_open/sem_open + multiprocessing）
if [ -f test/RUN_DEVSHM.sh ]; then
    run_step "POSIX /dev/shm" sh test/RUN_DEVSHM.sh
else
    run_step "POSIX /dev/shm"
fi

# 任意 -i <uid>:<gid> 身份映射（runtime 采纳 BXROOT_FAKE_UID/GID + launcher 解析）
if [ -f test/RUN_IDMAP.sh ]; then
    run_step "任意 -i uid:gid 映射" sh test/RUN_IDMAP.sh
else
    run_step "任意 -i uid:gid 映射"
fi

# 只读 bind（-b host:guest:ro）：读放行 + 各写入入口 EROFS + 非只读 bind 不受影响
if [ -f test/RUN_RO_BIND.sh ]; then
    run_step "只读 bind" sh test/RUN_RO_BIND.sh
else
    run_step "只读 bind"
fi

# statx AT_EMPTY_PATH 空路径：statx(fd,"",AT_EMPTY_PATH) 不得被误导到 CWD
if [ -f test/RUN_STATX_EMPTY.sh ]; then
    run_step "statx 空路径" sh test/RUN_STATX_EMPTY.sh
else
    run_step "statx 空路径"
fi

# statx(fd,NULL,AT_EMPTY_PATH)：glibc __nonnull 让编译器删掉 NULL 守卫，
# 合法的 NULL 调用曾致整进程 SIGSEGV；此项守护"不崩溃"。
if [ -f test/RUN_STATX_NULL.sh ]; then
    run_step "statx NULL 不崩" sh test/RUN_STATX_NULL.sh
else
    run_step "statx NULL 不崩"
fi

# mkfifo/mknod/utime/utimes 路径翻译 + mknod 设备节点 errno 归一化为 EPERM
if [ -f test/RUN_MKNOD_UTIME.sh ]; then
    run_step "mkfifo/mknod/utime" sh test/RUN_MKNOD_UTIME.sh
else
    run_step "mkfifo/mknod/utime"
fi

# execve 家族保留调用方 argv[0]（trampoline --argv0 用 raw_argv0）
if [ -f test/RUN_EXEC_ARGV0.sh ]; then
    run_step "execve argv0" sh test/RUN_EXEC_ARGV0.sh
else
    run_step "execve argv0"
fi

# 裸 syscall(newfstatat/statx) 的 l2s nlink + fakeroot 属主伪装
# （node/libuv/静态程序绕过 libc 符号钩子，syscall_guard 需补齐结果补丁）
if [ -f test/RUN_RAW_STAT.sh ]; then
    run_step "裸 syscall stat 伪装" sh test/RUN_RAW_STAT.sh
else
    run_step "裸 syscall stat 伪装"
fi

# =====================================================================
# 汇总
# =====================================================================
finish_summary
exit $?
