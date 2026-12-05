#!/bin/sh
# Deterministically reproduce the l2s name-generation windows on a real filesystem.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
BASE=$(CDPATH= cd -- "${TMPDIR:-/tmp}" && pwd -P)
W=$(mktemp -d "${BASE%/}/bxroot-l2s-mp-XXXXXX")
case "$W" in "${BASE%/}"/bxroot-l2s-mp-??????) ;; *) exit 2 ;; esac
[ "$(CDPATH= cd -- "$W" && pwd -P)" = "$W" ] || exit 2
cleanup() {
    if [ ! -L "$W" ] && [ -d "$W" ] && [ "$(CDPATH= cd -- "$W" && pwd -P)" = "$W" ]; then
        rm -rf -- "${W:?}"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
export LC_ALL=C
"${CC:-gcc}" -std=c11 -O0 -Wall -Wextra -Wformat=2 -Werror -D_GNU_SOURCE= \
    -I"$ROOT/src/l2s" -o "$W/probe" \
    "$ROOT/test/test_l2s_rt.c" "$ROOT/src/l2s/l2s.c" "$ROOT/src/l2s/l2s-runtime.c"
L2S_MP_ONLY=1 timeout --kill-after=5 60 "$W/probe"
echo 'RESULT: L2S real-FS multiprocess window witnesses PASS'
