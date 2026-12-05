#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
[ "$(uname -m)" = aarch64 ] || { echo 'SKIP: SHM fork gate requires AArch64'; exit 2; }
BASE=$(CDPATH= cd -P -- "${TMPDIR:-/tmp}" && pwd -P)
umask 077
W=$(mktemp -d "${BASE%/}/bxroot-shm-fork-gate-XXXXXX") || exit 1
case "$W" in "${BASE%/}"/bxroot-shm-fork-gate-??????) ;; *) exit 2 ;; esac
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
python3 - "$ROOT/src/runtime/sysvshm.c" "$W/sysvshm_gate_impl.c" <<'PY'
import pathlib,sys
s=pathlib.Path(sys.argv[1]).read_text()
a='                    K_MAP_SHARED, fd, 0);\n'
b=a+'    test_shm_window(1);\n'
if s.count(a)!=1: raise SystemExit('mmap injection anchor mismatch')
s=s.replace(a,b)
a='    r = SVC(NR_MUNMAP, addr, len, 0);\n'
b='    test_shm_window(2);\n'+a
if s.count(a)!=1: raise SystemExit('munmap injection anchor mismatch')
s=s.replace(a,b)
pathlib.Path(sys.argv[2]).write_text(s)
PY
"${CC:-gcc}" -std=c11 -O1 -Wall -Wextra -Werror -pthread \
  -I"$ROOT/src/runtime" -I"$W" -o "$W/probe" "$ROOT/test/shm/probe_shm_fork_gate.c" || exit 1
rc=0
(cd "$W" && TMPDIR=. timeout --kill-after=5 45 ./probe) >"$W/output" 2>&1 || rc=$?
cat "$W/output"
[ "$rc" -eq 0 ] || { echo "FAIL: SHM fork gate probe rc=$rc" >&2; exit 1; }
hits=$(grep -Fxc -- SHM_FORK_GATE_PASS "$W/output") || {
    case $? in 1) hits=0 ;; *) hits=error ;; esac
}
[ "$hits" = 1 ] || {
    echo "FAIL: SHM fork gate expected one 'SHM_FORK_GATE_PASS', got $hits" >&2
    exit 1
}
