#!/bin/sh
# Compare a runtime with a control runtime using the same explicit glibc loader.
# Usage: sh run_workdir_constructor.sh LOADER BASH DASH RUNTIME_SO
# These warning-based assertions also work in a nested compatibility container
# that cannot access the isolated rootfs using raw paths; no claim of guest
# end-to-end validation is made by this fixture.
set -eu
[ "$#" -eq 4 ] || exit 2
loader=$1 bash_bin=$2 dash_bin=$3 runtime=$4
for input in "$loader" "$bash_bin" "$dash_bin" "$runtime"; do
    case "$input" in /*) ;; *) exit 2;; esac
    [ -r "$input" ] || exit 2
done
scratch=$(mktemp -d /tmp/bxroot-workdir-constructor.XXXXXXXX)
trap 'rmdir -- "$scratch"' EXIT
missing=/__bxlab_nonexistent_workdir_70bb032c__
[ ! -e "$missing" ] && [ ! -L "$missing" ] || exit 2
probe() {
    shell=$1
    mode=$2
    if [ "$shell" = "$bash_bin" ]; then
        set -- --noprofile --norc -c ':'
    else
        set -- -c ':'
    fi
    case "$mode" in
        absent) set -- -u BXROOT_WORKDIR_DONE BXROOT_ROOTFS="$scratch" BXROOT_WORKDIR="$missing" "$loader" --preload "$runtime" "$shell" "$@" ;;
        present) set -- BXROOT_WORKDIR_DONE=1 BXROOT_ROOTFS="$scratch" BXROOT_WORKDIR="$missing" "$loader" --preload "$runtime" "$shell" "$@" ;;
        empty) set -- BXROOT_WORKDIR_DONE= BXROOT_ROOTFS="$scratch" BXROOT_WORKDIR="$missing" "$loader" --preload "$runtime" "$shell" "$@" ;;
    esac
    result=$(env -u ENV -u BASH_ENV "$@" 2>&1) || { printf '%s\n' "$result" >&2; return 1; }
    warned=0
    case "$result" in *"bxroot warning: can't chdir to $missing ("*) warned=1 ;; esac
    printf 'shell=%s incoming=%s attempted_initial_chdir=%s\n' "${shell##*/}" "$mode" "$warned"
    case "$mode:$warned" in absent:1|present:0|empty:0) return 0;; esac
    printf '%s\n' "$result" >&2
    return 1
}
failed=0
for shell in "$bash_bin" "$dash_bin"; do
    for mode in absent present empty; do
        probe "$shell" "$mode" || failed=1
    done
done
exit "$failed"
