#!/bin/sh
# Deterministic ID ABA regression: allocator source is unchanged except randomness.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
[ "$(uname -m)" = aarch64 ] || { echo 'SKIP: allocator source requires AArch64'; exit 2; }
BASE=$(CDPATH= cd -P -- "${TMPDIR:-/tmp}" && pwd -P)
umask 077
W=$(mktemp -d "${BASE%/}/bxroot-id-build-XXXXXX")
case "$W" in "${BASE%/}"/bxroot-id-build-??????) ;; *) exit 2 ;; esac
cleanup() {
    if [ ! -L "$W" ] && [ -d "$W" ] && [ "$(CDPATH= cd -- "$W" && pwd -P)" = "$W" ]; then
        rm -rf -- "${W:?}"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
python3 - "$ROOT/src/runtime/sysvshm.c" "$W/sysvshm-id-test.c" <<'PY'
import pathlib,sys
source=pathlib.Path(sys.argv[1]).read_text()
old='SVC(NR_GETRANDOM, &r, sizeof r, 0)'
if source.count(old)!=1:
    raise SystemExit('FAIL: allocator randomness injection must match exactly once')
pathlib.Path(sys.argv[2]).write_text(source.replace(old,'fixed_random(&r, sizeof r)'))
PY
"${CC:-gcc}" -std=c11 -O1 -Wall -Wextra -Werror -DBXROOT_SHM_CLAIM_VERIFIED=1 \
    -I"$W" -I"$ROOT/src/runtime" -o "$W/probe" "$ROOT/test/shm/probe_shm_id_aba.c"
rc=0
(cd "$W" && TMPDIR=. timeout --kill-after=5 30 ./probe) >"$W/output" 2>&1 || rc=$?
cat "$W/output"
[ "$rc" -eq 0 ] || { echo "FAIL: ID ABA probe rc=$rc"; exit 1; }
hits=$(grep -Fxc -- SHM_ID_ABA_PASS "$W/output") || {
    case $? in 1) hits=0 ;; *) hits=error ;; esac
}
[ "$hits" = 1 ] || {
    echo "FAIL: ID ABA expected one 'SHM_ID_ABA_PASS', got $hits" >&2
    exit 1
}
