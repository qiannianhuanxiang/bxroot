#!/bin/sh
# This dlopen fixture calls runtime-owned hook symbols directly. It does not
# claim standard PLT interposition: this container's outer PRoot can suppress it.
set -eu
compile_only=${BXROOT_COMPILE_ONLY:-0}
if [ "$compile_only" != 1 ]; then
    python3 - <<'PY'
import pathlib, re, os, sys


def skip(reason):
    print('SKIP: ' + reason, file=sys.stderr)
    sys.exit(2)


for key in ('DSH_HOME', 'DSH_PERMISSION_MODE', 'DSHA_WORKSPACE_DOCUMENTS',
            'PROROOT_ROOTFS', 'BXROOT_ROOTFS'):
    if key in os.environ:
        skip('device/guest marker ' + key + '; native l2s hook evidence unavailable')
for marker in ('/root/.dsh/.bridge_headers', '/apex'):
    try:
        os.stat(marker)
    except (FileNotFoundError, NotADirectoryError):
        continue
    except OSError as exc:
        skip('cannot validate filesystem marker ' + marker + ': ' + str(exc))
    skip('DSHA/Android filesystem detected; native l2s hook evidence unavailable')

pid = os.getpid(); seen = set()
while pid > 0 and pid not in seen:
    seen.add(pid); base = pathlib.Path('/proc') / str(pid)
    try:
        status = (base / 'status').read_text()
        cmd = (base / 'cmdline').read_bytes()
        m = re.search(r'^PPid:\s*(\d+)', status, re.M)
        t = re.search(r'^TracerPid:\s*(\d+)', status, re.M)
        if m is None or t is None: raise RuntimeError('status fields unavailable')
        if int(t.group(1)) or re.search(rb'libproot|libproroot|proroot|deepseek-ai/dsh|/data/app/|/system/bin/', cmd):
            skip('traced/PRoot ancestor; native l2s hook evidence unavailable')
        pid = int(m.group(1))
    except (OSError, ValueError, RuntimeError) as exc:
        skip('cannot validate native test ancestry: ' + str(exc))
PY
    [ "$#" -eq 1 ] || { echo 'usage: RUN_L2S_PRELOAD_LOCK.sh /absolute/runtime.so' >&2; exit 2; }
    LIB=$1
    case "$LIB" in /*) ;; *) echo 'runtime path must be absolute' >&2; exit 2;; esac
    [ -f "$LIB" ] && [ -r "$LIB" ] || { echo 'runtime library unreadable' >&2; exit 2; }
fi
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
if [ "$compile_only" = 1 ]; then
    BASE=$(CDPATH= cd -P -- "${TMPDIR:-/tmp}" && pwd -P)
    prefix=bxroot-l2s-preload-compile-
else
    BASE=$ROOT
    prefix=.bxroot-l2s-preload-
fi
uid=$(id -u)
umask 077
W=
private_workdir() {
    case "$W" in "${BASE%/}/$prefix"??????) ;; *) return 1 ;; esac
    [ ! -L "$W" ] && [ -d "$W" ] &&
        [ "$(CDPATH= cd -- "$W" && pwd -P)" = "$W" ] &&
        [ "$(stat -c '%a:%u' -- "$W")" = "700:$uid" ]
}
cleanup() { if private_workdir; then rm -rf -- "${W:?}"; fi; }
trap cleanup EXIT
interrupted=0
trap 'interrupted=130' INT
trap 'interrupted=143' TERM
W=$(trap '' INT TERM; mktemp -d "${BASE%/}/${prefix}XXXXXX")
trap 'exit 130' INT
trap 'exit 143' TERM
[ "$interrupted" -eq 0 ] || exit "$interrupted"
private_workdir || { echo 'FAIL: invalid private fixture directory' >&2; exit 2; }
opt=-O1
# The fixture does not rely on optimization; compile-only can avoid the
# verified GCC 13 IRA instability without changing native execution flags.
if [ "$compile_only" = 1 ]; then opt=-O0; fi
timeout --kill-after=2s 60s "${CC:-gcc}" -std=c11 "$opt" -Wall -Wextra -Werror \
    -o "$W/probe" "$ROOT/test/host/probe_l2s_preload.c" -ldl
if [ -L "$W/probe" ] || [ ! -f "$W/probe" ] || [ ! -s "$W/probe" ] || [ ! -x "$W/probe" ]; then
    echo 'FAIL: l2s preload compiler did not produce an executable file' >&2
    exit 1
fi
if [ "$compile_only" = 1 ]; then
    echo 'COMPILE PASS'
    exit 0
fi
cd "$ROOT"
mkdir -m 700 "$W/store" "$W/work"
store=$(CDPATH= cd -- "$W/store" && pwd -P)
work=$(CDPATH= cd -- "$W/work" && pwd -P)
# The fixture forks, so the timeout must cover the child as well as the parent.
env -i PATH="$PATH" LC_ALL=C BXROOT_ROOTFS=/ BXROOT_TMP_DIR="$W" \
    BXROOT_VERBOSE=1 \
    timeout --kill-after=2s 20s "$W/probe" "$work" "$store" \
    "$store/.bxroot-l2s-transactions.lock" "$LIB"
