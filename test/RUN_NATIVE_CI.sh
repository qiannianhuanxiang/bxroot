#!/bin/sh
# Compile locally; execution requires a native, untraced external AArch64 runner.
set -eu
usage() { echo 'usage: RUN_NATIVE_CI.sh [run|--compile-only]' >&2; }
if [ "$#" -gt 1 ]; then usage; exit 1; fi
MODE=${1-run}
case "$MODE" in run|--compile-only) ;; *) usage; exit 1 ;; esac
ROOT=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
cd "$ROOT"
[ "${CI:-}" = true ] || { echo 'REFUSED: CI=true required'; exit 2; }
[ "$(uname -m)" = aarch64 ] || { echo 'REFUSED: native AArch64 required'; exit 2; }
if [ "$MODE" = run ]; then
    python3 - <<'PY'
import os,pathlib,re,sys
for key in ('DSH_HOME','DSH_PERMISSION_MODE','DSHA_WORKSPACE_DOCUMENTS','PROROOT_ROOTFS','BXROOT_ROOTFS'):
    if key in os.environ:sys.exit('REFUSED: device/guest marker '+key)
for marker in ('/root/.dsh/.bridge_headers', '/apex'):
    try:
        os.stat(marker)
    except (FileNotFoundError, NotADirectoryError):
        continue
    except OSError as exc:
        sys.exit('REFUSED: cannot check DSHA/Android filesystem marker '+marker+': '+str(exc))
    sys.exit('REFUSED: DSHA/Android filesystem detected')
pid=os.getpid(); seen=set()
while pid>0 and pid not in seen:
    seen.add(pid); base=pathlib.Path('/proc')/str(pid)
    try:
        status=(base/'status').read_text(); cmd=(base/'cmdline').read_bytes()
        parent=int(re.search(r'^PPid:\s*(\d+)',status,re.M).group(1))
        tracer=int(re.search(r'^TracerPid:\s*(\d+)',status,re.M).group(1))
    except (OSError,ValueError,AttributeError) as exc:
        sys.exit('REFUSED: cannot validate process ancestry: '+str(exc))
    if tracer or re.search(rb'libproot|libproroot|proroot|deepseek-ai/dsh|/system/bin|/data/app/',cmd):
        sys.exit('REFUSED: traced/PRoot/Android ancestor')
    pid=parent
PY
fi
# The runner's explicit mode, not an inherited sub-runner toggle, determines
# coverage. Compile-only steps set this flag individually after this point.
unset BXROOT_COMPILE_ONLY BXROOT_PROC_DIR
# The direct probe compiles below use GCC and src/proc. Keep nested runners
# and both runtime profiles on the same toolchain and repository sources.
CC=gcc
export CC LC_ALL=C
BASE=${BXROOT_NATIVE_CI_OUTPUT:-${TMPDIR:-/tmp}/bxroot-native-ci-results}
source_commit=$(git rev-parse HEAD)
# Evidence must include untracked sources even if local Git config hides them.
source_changes=$(git status --porcelain --untracked-files=normal --ignore-submodules=none)
source_tree=clean
[ -z "$source_changes" ] || source_tree=dirty
mkdir -p "$BASE"
BASE=$(CDPATH= cd -P -- "$BASE" && pwd -P)
W=$(mktemp -d "$BASE/run-XXXXXX")
# Let sub-runners inherit a private scratch directory rather than the caller's
# TMPDIR. Keep it with the local evidence; the workflow uploads only text logs.
TMPDIR="$W/tmp"
mkdir -m 700 -- "$TMPDIR"
export TMPDIR
# Keep logs on both failure and success. CI uploads only logs/results, not binaries.
printf 'mode=%s\narch=%s\nkernel_release=%s\nsource_commit=%s\nsource_tree=%s\n' \
    "$MODE" "$(uname -m)" "$(uname -r)" "$source_commit" "$source_tree" >"$W/metadata.txt"
if ! timeout --kill-after=2s 5s "$CC" --version >"$W/compiler-version.log" 2>&1; then
    echo "REFUSED: cannot identify native CI compiler; evidence=$W" >&2
    exit 1
fi
FAILED=0
step() {
    name=$1; marker=$2; shift 2
    step_tmp="$TMPDIR/$name"
    mkdir -m 700 -- "$step_tmp" || exit 1
    rc=0
    TMPDIR="$step_tmp" timeout --kill-after=5 600 "$@" >"$W/$name.log" 2>&1 || rc=$?
    cat "$W/$name.log" || exit 1
    marker_hits=-
    if [ -n "$marker" ]; then
        marker_hits=$(grep -Fxc -- "$marker" "$W/$name.log") || {
            case $? in 1) marker_hits=0 ;; *) marker_hits=error ;; esac
        }
    fi
    case "$rc:$marker_hits" in
        0:1|0:-) status=PASS ;;
        124:*) status=TIMEOUT ;;
        137:*) status=KILLED ;;
        *) status=FAIL ;;
    esac
    printf '%s|rc=%s|marker_hits=%s|status=%s|log=%s\n' \
        "$name" "$rc" "$marker_hits" "$status" "$W/$name.log" >>"$W/results.txt" || exit 1
    if [ "$rc" -ne 0 ]; then
        echo "FAIL: $name status=$status rc=$rc evidence=$W" >&2
        return 1
    fi
    if [ -n "$marker" ] && [ "$marker_hits" != 1 ]; then
        echo "FAIL: $name expected one exact marker '$marker', found $marker_hits evidence=$W" >&2
        return 1
    fi
    return 0
}
run() {
    STEP_PASSED=0
    if step "$@"; then STEP_PASSED=1; else FAILED=$((FAILED+1)); fi
}
blocked_dependency() {
    printf '%s|status=BLOCKED|dependency=%s\n' "$1" "$2" >>"$W/results.txt"
    printf 'BLOCKED: %s (failed dependency: %s)\n' "$1" "$2"
}
if [ "$MODE" = --compile-only ]; then
    step l2s_runtime_compile 'L2S_FULL_COMPILE_PASS' sh test/RUN_L2S_FULL.sh --compile-only
    step l2s_mock_compile 'L2S_MOCK_COMPILE_PASS' sh test/RUN_L2S_MOCK.sh --compile-only
    step l2s_entrypoints_compile 'L2S_ENTRYPOINTS_COMPILE_PASS' sh test/RUN_L2S_ENTRYPOINTS.sh --compile-only
    step d3 '   COMPILE PASS' env BXROOT_COMPILE_ONLY=1 sh test/RUN_D3_FIXUP.sh
    step realpath '   COMPILE PASS' env BXROOT_COMPILE_ONLY=1 sh test/RUN_REALPATH_FIXUP.sh
    step raw_syscall '   COMPILE PASS' env BXROOT_COMPILE_ONLY=1 sh test/RUN_RAW_SYSCALL.sh
    step proc_fd '   COMPILE PASS' env BXROOT_COMPILE_ONLY=1 sh test/RUN_PROC_FD.sh
    step l2s_count 'COMPILE PASS' env BXROOT_COMPILE_ONLY=1 sh test/RUN_L2S_COUNT.sh
    step l2s_transaction 'COMPILE PASS' env BXROOT_COMPILE_ONLY=1 sh test/RUN_L2S_TRANSACTION.sh
    step l2s_preload_probe 'COMPILE PASS' env BXROOT_COMPILE_ONLY=1 sh test/RUN_L2S_PRELOAD_LOCK.sh
    step runtime_build '' env BXROOT_BUILD_PROFILE=default \
        BXROOT_BUILD_LOG="$W/runtime-compiler.log" BXROOT_BUILD_OUTPUT_DIR="$W/runtime-build" \
        sh BUILD_RUNTIME.sh -O1
    step runtime_metadata '' python3 tools/check-runtime-metadata.py --profile default "$W/runtime-build"
    step runtime_elf '' python3 tools/check-arm64-elf.py "$W/runtime-build/libbxroot-runtime.so"
    step runtime_metadata_evidence '' cp -- "$W/runtime-build/BUILD-METADATA" "$W/runtime-build-metadata.txt"
    step runtime_exports 'L2S_PRELOAD_RUNTIME_EXPORTS_PASS' \
        sh tools/check-l2s-runtime-exports.sh "$W/runtime-build/libbxroot-runtime.so"
    step integration_compile 'INTEGRATION_COMPILE_PASS' sh test/RUN_INTEGRATION.sh --compile-only
    # Like the anchor fixture below, this includes sysvshm.c and needs no
    # optimization for its contract; avoid the local GCC 13 IRA failure.
    step runtime_stat_compile '' gcc -std=c11 -O0 -Wall -Wextra -Werror -pthread \
        -o "$W/runtime-stat" test/shm/probe_runtime_stat.c
    step native_fork_compile '' gcc -std=c11 -O1 -Wall -Wextra -Werror -DPX_PURE_LOGIC=0 -Isrc/proc \
        -o "$W/native-fork" test/host/probe_native_fork_wait.c
    step wait_hooks_syntax '' gcc -std=c11 -O1 -Wall -Wextra -Werror -Isrc/proc \
        -fsyntax-only test/test_wait_hooks.c test/waitstub.c
    step l2s_flags_compile '' gcc -std=c11 -O1 -Wall -Wextra -Werror \
        -o "$W/l2s-flags" test/test_l2s_flags.c
    step ulx_contracts_compile '' gcc -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-function \
        -o "$W/ulx-contracts" test/ldr/probe_ulx_contracts.c
    # This directory-identity fixture does not rely on optimization; GCC 13
    # in the development container can ICE in IRA at -O1 for this unit.
    step shm_anchor_compile '' gcc -std=c11 -O0 -Wall -Wextra -Werror \
        -o "$W/shm-anchor" test/shm/probe_shm_anchor_identity.c
    step ulx_sigmask 'ULX_SIGMASK_COMPILE_PASS' sh test/RUN_ULX_SIGMASK.sh --compile-only
    step static_sigmask 'STATIC_SIGMASK_COMPILE_PASS' sh test/RUN_STATIC_SIGMASK.sh --compile-only
    step static_fd_compile 'STATIC_SHM_FD_COMPILE_PASS' sh test/RUN_STATIC_SHM_FD.sh --compile-only
    step proc_boundaries 'PROC_BOUNDARIES_COMPILE_PASS' sh test/RUN_PROC_BOUNDARIES.sh --compile-only
    printf 'NATIVE_CI_COMPILE_PASS\ncompile evidence=%s\n' "$W"
    exit 0
fi
run l2s_flags 'RESULT: PASS l2s syscall flags' sh -c \
    'gcc -std=c11 -O1 -Wall -Wextra -Werror -o "$1" test/test_l2s_flags.c && "$1"' \
    sh "$W/l2s-flags"
run ulx_contracts 'ULX_CONTRACTS_PASS' sh -ec '
    gcc -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-function \
        -o "$1/ulx-contracts" test/ldr/probe_ulx_contracts.c
    exec "$1/ulx-contracts"
' sh "$W"
run shm_anchor_identity 'SHM_ANCHOR_IDENTITY_PASS' sh -ec '
    gcc -std=c11 -O0 -Wall -Wextra -Werror -o "$1/shm-anchor" \
        test/shm/probe_shm_anchor_identity.c
    cd "$1"
    TMPDIR=. exec ./shm-anchor
' sh "$W"
run l2s_mock 'RESULT: L2S mock closure PASS' sh test/RUN_L2S_MOCK.sh
# The native acceptance suite checks the locking contract below; it does not
# run the separate diagnostic that reproduces unlocked stale-name failures.
run l2s_count 'RESULT: PASS l2s count safety' sh test/RUN_L2S_COUNT.sh
run l2s_transaction_lock 'L2S_TRANSACTION_ATFORK_PASS' \
    env BXROOT_REQUIRE_ATFORK=1 sh test/RUN_L2S_TRANSACTION.sh
run host_enter 'RESULT: PASS bx-enter static and native PIE' sh test/RUN_HOST_ENTER.sh
run ulx_sigmask 'RESULT: PASS ULX signal mask' sh test/RUN_ULX_SIGMASK.sh
run static_sigmask 'RESULT: PASS static signal mask and ET_EXEC reexec' sh test/RUN_STATIC_SIGMASK.sh
run ledger_pressure 'RESULT: PASS ledger pressure' sh test/RUN_PROC_BOUNDARIES.sh --pressure
run l2s_runtime 'L2S_FULL_SUITE_PASS' sh test/RUN_L2S_FULL.sh
run l2s_entrypoints 'RESULT: PASS' sh test/RUN_L2S_ENTRYPOINTS.sh
run integration 'RESULT: PASS' sh test/RUN_INTEGRATION.sh
run shm_backend 'RESULT: runtime IPC_STAT both modes PASS' sh test/RUN_RUNTIME_STAT.sh
run shm_claim 'RESULT: SHM claim PASS' sh test/RUN_SHM_CLAIM.sh
run shm_id_aba 'SHM_ID_ABA_PASS' sh test/RUN_SHM_ID_ABA.sh
run shm_fork_gate 'SHM_FORK_GATE_PASS' sh test/RUN_SHM_FORK_GATE.sh
run static_fd 'STATIC_SHM_FD_PASS' sh test/RUN_STATIC_SHM_FD.sh
run static_syscall 'RESULT: static SHM syscall PASS' sh test/RUN_STATIC_SHM_SYSCALL.sh
# Bind all downstream tests to this round's verified artifact, not a shared
# build/verified pathname that a concurrent build or clean can replace.
run runtime_build 'NATIVE_RUNTIME_BUILD_PASS' env BXROOT_BUILD_LOG="$W/runtime-compiler.log" \
    sh tools/build-native-ci-verified.sh "$W/verified-source" "$W/runtime-build-metadata.txt"
verified_built=$STEP_PASSED
verified_lib="$W/verified-source/build/verified/libbxroot-runtime.so"
if [ "$verified_built" = 1 ]; then
    run l2s_preload_lock 'L2S_PRELOAD_TRANSACTION_PASS' sh test/RUN_L2S_PRELOAD_LOCK.sh "$verified_lib"
    run wait_hooks 'RESULT: PASS' env BXROOT_SO="$verified_lib" sh test/RUN_WAIT_TESTS.sh
    run wait_sigchld 'RESULT: PASS wait SIGCHLD ledger reentry' \
        env BXROOT_SO="$verified_lib" sh test/RUN_PROC_BOUNDARIES.sh --wait-sigchld
else
    for dependent in l2s_preload_lock wait_hooks wait_sigchld; do
        blocked_dependency "$dependent" runtime_build
    done
fi
run native_fork_compile '' gcc -std=c11 -O1 -Wall -Wextra -Werror -DPX_PURE_LOGIC=0 -Isrc/proc \
    -o "$W/native-fork" test/host/probe_native_fork_wait.c
if [ "$verified_built" != 1 ]; then
    blocked_dependency native_fork_wait runtime_build
elif [ "$STEP_PASSED" != 1 ]; then
    blocked_dependency native_fork_wait native_fork_compile
else
    # Native Linux resolves LD_PRELOAD normally; no Android bridge is required here.
    run native_fork_wait 'NATIVE_CHAIN_FORK_WAIT_PASS' env BXROOT_ROOTFS=/ \
        LD_PRELOAD="$verified_lib" "$W/native-fork"
fi
if [ "$FAILED" -ne 0 ]; then
    printf 'NATIVE_CI_FAIL failures=%s evidence=%s\n' "$FAILED" "$W"
    exit 1
fi
printf 'NATIVE_CI_PASS evidence=%s\n' "$W"
