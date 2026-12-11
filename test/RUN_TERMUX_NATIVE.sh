#!/bin/sh
# Run manually from native Termux; do not run inside proot-distro.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"
[ "$(uname -m)" = aarch64 ] || { echo 'REFUSED: AArch64 required'; exit 1; }
[ -n "${PREFIX:-}" ] && [ -x "$PREFIX/bin/clang" ] || { echo 'REFUSED: native Termux clang required'; exit 1; }
python - <<'PY'
import pathlib,re,os,sys
pid=os.getpid();seen=set();chain=[];me=None
while pid>0 and pid not in seen:
 seen.add(pid);root=pathlib.Path('/proc')/str(pid)
 try:
  s=(root/'status').read_text();cmd=(root/'cmdline').read_bytes()
 except OSError as e:
  # /proc is mounted hidepid=invisible: other UIDs' processes (zygote, init)
  # do not exist for us. A PRoot/ptrace parent is the SAME uid and stays
  # visible, so an invisible ancestor is the Android UID boundary only when
  # we have already walked at least one readable same-uid ancestor.
  if chain and getattr(e,'errno',None) in (2,13):
   print('ANCESTRY_BOUNDARY pid=%d (%s); readable same-uid chain=%s'%(pid,e.strerror,chain),file=sys.stderr);break
  raise SystemExit('REFUSED: process ancestry unreadable '+str(e))
 uid=int(re.search(r'^Uid:\s*(\d+)',s,re.M).group(1))
 if me is None:me=uid
 if uid!=me:raise SystemExit('REFUSED: ancestor pid %d has different uid %d'%(pid,uid))
 tracer=int(re.search(r'^TracerPid:\s*(\d+)',s,re.M).group(1))
 if tracer or b'proot' in cmd:raise SystemExit('REFUSED: traced/PRoot process')
 chain.append(pid)
 parent=int(re.search(r'^PPid:\s*(\d+)',s,re.M).group(1))
 if parent==1:break
 pid=parent
PY
CC="$PREFIX/bin/clang"; export CC
# Termux has no writable /tmp. Each run gets a private scratch tree alongside
# its logs, independent of caller TMPDIR and concurrent runs.
umask 077
W=$(mktemp -d "$ROOT/termux-results-XXXXXX")
TMPDIR="$W/tmp"; export TMPDIR
mkdir -- "$TMPDIR"
FAIL=0
printf 'uid=%s\nprefix=%s\narch=%s\nkernel_release=%s\n' \
 "$(id -u)" "$PREFIX" "$(uname -m)" "$(uname -r)" >"$W/environment.txt"
# Keep the full compiler identity separate from the key=value ledger.
# A failed version check must not be reported as a completed native run.
if ! timeout --kill-after=2s 5s "$CC" --version >"$W/compiler-version.log" 2>&1; then
 echo "REFUSED: cannot identify Termux compiler; evidence=$W" >&2
 exit 1
fi
run() {
 name=$1;marker=$2;shift 2
 step_tmp="$TMPDIR/$name"
 mkdir -m 700 -- "$step_tmp" || exit 1
 rc=0
 TMPDIR="$step_tmp" timeout --kill-after=5 120 "$@" >"$W/$name.log" 2>&1 || rc=$?
 cat "$W/$name.log" || exit 1
 hits=$(grep -Fxc -- "$marker" "$W/$name.log") || {
  case $? in 1) hits=0 ;; *) hits=error ;; esac
 }
 case "$rc:$hits" in
  0:1) status=PASS ;;
  124:*) status=TIMEOUT ;;
  137:*) status=KILLED ;;
  *) status=FAIL ;;
 esac
 printf '%s|rc=%s|marker_hits=%s|status=%s|log=%s\n' "$name" "$rc" "$hits" "$status" "$W/$name.log" >>"$W/results.txt"
 if [ "$status" != PASS ]; then
  echo "FAIL: $name status=$status rc=$rc marker_hits=$hits (expected rc=0 and one marker)"; FAIL=$((FAIL+1))
 fi
}
run l2s_flags 'RESULT: PASS l2s syscall flags' sh -ec '
    "$CC" -std=c11 -O1 -Wall -Wextra -Werror -o "$1/l2s-flags" test/test_l2s_flags.c
    exec "$1/l2s-flags"
' sh "$W"
run shm_anchor_identity 'SHM_ANCHOR_IDENTITY_PASS' sh -ec '
    "$CC" -std=c11 -O0 -Wall -Wextra -Werror -o "$1/shm-anchor" \
        test/shm/probe_shm_anchor_identity.c
    cd "$TMPDIR"
    TMPDIR=. exec "$1/shm-anchor"
' sh "$W"
run ulx_contracts 'ULX_CONTRACTS_PASS' sh -ec '
    "$CC" -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-function \
        -o "$1/ulx-contracts" test/ldr/probe_ulx_contracts.c
    exec "$1/ulx-contracts"
' sh "$W"
run copyout 'RESULT: runtime IPC_STAT both modes PASS' sh test/RUN_RUNTIME_STAT.sh
run claim 'RESULT: SHM claim PASS' sh test/RUN_SHM_CLAIM.sh
run id_aba 'SHM_ID_ABA_PASS' sh test/RUN_SHM_ID_ABA.sh
run fork_gate 'SHM_FORK_GATE_PASS' sh test/RUN_SHM_FORK_GATE.sh
run static_reset 'STATIC_SHM_FD_PASS' sh test/RUN_STATIC_SHM_FD.sh
run static_trap 'RESULT: static SHM syscall PASS' sh test/RUN_STATIC_SHM_SYSCALL.sh
run l2s_mock 'RESULT: L2S mock closure PASS' sh test/RUN_L2S_MOCK.sh
run l2s_count 'RESULT: PASS l2s count safety' env -u BXROOT_COMPILE_ONLY sh test/RUN_L2S_COUNT.sh
run l2s_transaction 'L2S_TRANSACTION_ATFORK_PASS' \
    env -u BXROOT_COMPILE_ONLY BXROOT_REQUIRE_ATFORK=1 sh test/RUN_L2S_TRANSACTION.sh
run l2s_native 'L2S_FULL_SUITE_PASS' sh test/RUN_L2S_FULL.sh
run l2s_entrypoints 'RESULT: PASS' sh test/RUN_L2S_ENTRYPOINTS.sh
run integration 'RESULT: PASS' sh test/RUN_INTEGRATION.sh
printf 'TERMUX_NATIVE_RESULT failures=%s directory=%s\n' "$FAIL" "$W"
[ "$FAIL" -eq 0 ]
