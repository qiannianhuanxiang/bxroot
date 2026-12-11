#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
cd "$ROOT"
[ "$(uname -m)" = aarch64 ] || { echo 'SKIP: AArch64 required'; exit 2; }
uid=$(id -u)
umask 077
W=$(mktemp -d ./.bxroot-static-shm-syscall-XXXXXX) || exit 1
case "$W" in ./.bxroot-static-shm-syscall-??????) ;; *) echo 'invalid fixture path' >&2; exit 2;; esac
private_workdir() {
    [ ! -L "$W" ] && [ -d "$W" ] &&
        [ "$(CDPATH= cd -- "$W" && pwd -P)" = "$ROOT/${W#./}" ] &&
        [ "$(stat -c '%a:%u' -- "$W")" = "700:$uid" ]
}
private_workdir || { echo 'FAIL: invalid private fixture directory' >&2; exit 2; }
cleanup(){ if private_workdir; then rm -rf -- "${W:?}"; fi; }
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
unavailable=0
for mode in 0 1; do
 for claim in 0 1; do
  probe="$W/p-$mode-$claim"
  timeout --kill-after=2s 60s "${CC:-gcc}" -std=c11 -O1 -Wall -Wextra -Werror \
   -DBXROOT_SHM_COPYOUT_VERIFIED="$mode" -DBXROOT_SHM_CLAIM_VERIFIED="$claim" \
   -o "$probe" "$ROOT/test/shm/probe_static_shm_syscall.c"
  if [ -L "$probe" ] || [ ! -f "$probe" ] || [ ! -s "$probe" ] || [ ! -x "$probe" ]; then
   echo "FAIL: static SHM mode=$mode claim=$claim compiler did not produce an executable file" >&2
   exit 1
  fi
  rc=0; TMPDIR="$W" timeout --kill-after=5 30 "$probe" >"$W/o-$mode-$claim" 2>&1 || rc=$?; cat "$W/o-$mode-$claim"
  trap_hits=$(grep -c '^TRAP_UNREACHED ' "$W/o-$mode-$claim") || {
   case $? in 1) trap_hits=0 ;; *) trap_hits=error ;; esac
  }
  pass_hits=$(grep -Fxc -- STATIC_SHM_SYSCALL_PASS "$W/o-$mode-$claim") || {
   case $? in 1) pass_hits=0 ;; *) pass_hits=error ;; esac
  }
  case "$rc:$trap_hits:$pass_hits" in
   124:*:*|137:*:*) echo "FAIL: static SHM mode=$mode claim=$claim timed out or was killed (rc=$rc)" >&2; exit "$rc" ;;
   0:0:1) ;;
   2:1:0) unavailable=$((unavailable+1)) ;;
   *) echo "FAIL: static SHM mode=$mode claim=$claim rc=$rc trap_unreached=$trap_hits pass_hits=$pass_hits" >&2; exit 1 ;;
  esac
 done
done
[ "$unavailable" -eq 0 ] || { echo "SKIP: $unavailable configurations cannot reach SHM TRAP"; exit 2; }
echo 'RESULT: static SHM syscall PASS'
