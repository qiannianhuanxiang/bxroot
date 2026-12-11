#!/bin/sh
# Usage: sh run_workdir_preload.sh /physical-rootfs LOADER BASH DASH RUNTIME_SO
# Rootfs may be nested but must be usable by raw chdir. Explicit loader isolates
# this constructor regression from launcher/trampoline behavior on the host.
set -eu
[ "$#" -eq 5 ] || exit 2
rootfs=$1 loader=$2 bash_bin=$3 dash_bin=$4 runtime=$5
for path in "$@"; do case "$path" in /*) ;; *) exit 2;; esac; done
for path in "$loader" "$bash_bin" "$dash_bin" "$runtime"; do [ -r "$path" ] || exit 2; done
[ -d "$rootfs/root" ] && [ -d "$rootfs/tmp" ] || exit 2
scratch=$(mktemp -d "$rootfs/tmp/bxroot-workdir.XXXXXXXX")
[ -d "$scratch" ] && [ ! -L "$scratch" ] || exit 2
cleanup() { cd /; rm -f -- "$scratch/relative.sh"; rmdir -- "$scratch"; }
trap cleanup EXIT
printf '%s\n' 'printf relative_ok' > "$scratch/relative.sh"
expected=${scratch#"$rootfs"}
cd "$scratch"
status=0
for shell in "$bash_bin" "$dash_bin"; do
    if [ "$shell" = "$bash_bin" ]; then set -- --noprofile --norc; else set --; fi
    for wd in /root /tmp; do
        if output=$(env -u BASH_ENV -u ENV -u BXROOT_WORKDIR_DONE BXROOT_ROOTFS="$rootfs" BXROOT_WORKDIR="$wd" PWD="$wd" "$loader" --preload "$runtime" "$shell" "$@" -c 'pwd -P') && [ "$output" = "$wd" ]; then
            printf 'INITIAL_CWD_PASS %s %s\n' "${shell##*/}" "$wd"
        else
            printf 'INITIAL_CWD_FAIL %s wanted=%s actual=%s\n' "${shell##*/}" "$wd" "$output"
            status=1
        fi
    done
    if output=$(env -u BASH_ENV -u ENV BXROOT_WORKDIR_DONE=1 BXROOT_ROOTFS="$rootfs" BXROOT_WORKDIR=/root PWD="$expected" "$loader" --preload "$runtime" "$shell" "$@" -c 'pwd -P') && [ "$output" = "$expected" ]; then
        printf 'INHERITED_CWD_PASS %s\n' "${shell##*/}"
    else
        printf 'INHERITED_CWD_FAIL %s wanted=%s actual=%s\n' "${shell##*/}" "$expected" "$output"
        status=1
    fi
    if output=$(env -u BASH_ENV -u ENV BXROOT_WORKDIR_DONE=1 BXROOT_ROOTFS="$rootfs" BXROOT_WORKDIR=/root PWD="$expected" "$loader" --preload "$runtime" "$shell" "$@" relative.sh) && [ "$output" = relative_ok ]; then
        printf 'RELATIVE_SCRIPT_PASS %s\n' "${shell##*/}"
    else
        printf 'RELATIVE_SCRIPT_FAIL %s actual=%s\n' "${shell##*/}" "$output"
        status=1
    fi
done
exit "$status"
