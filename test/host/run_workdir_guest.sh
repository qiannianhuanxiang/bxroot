#!/bin/sh
# Usage: sh run_workdir_guest.sh /absolute/libbxroot.so /absolute/ubuntu-rootfs
# Provide a disposable guest rootfs containing Bash, Dash, coreutils and /tmp.
set -eu
[ "$#" -eq 2 ] || exit 2
launcher=$1 rootfs=$2
case "$launcher" in /*) ;; *) exit 2;; esac
case "$rootfs" in /*) ;; *) exit 2;; esac
[ -x "$launcher" ] && [ -d "$rootfs" ] || exit 2
# Deliberately inherit DONE; a new explicit launch must nevertheless honor -w.
for dir in /root /tmp; do
    BXROOT_WORKDIR_DONE=1 "$launcher" -r "$rootfs" -w "$dir" /bin/bash --noprofile --norc -c '
        set -eu
        [ "$(pwd -P)" = "$1" ] && [ "$(/bin/pwd -P)" = "$1" ] || exit 1
        printf "LAUNCHER_WORKDIR_PASS %s\n" "$1"
    ' workdir-check "$dir"
done
for shell in /bin/bash /bin/dash; do
    "$launcher" -r "$rootfs" -w /root "$shell" -c '
        set -eu
        scratch=$(mktemp -d /tmp/bxroot-workdir.XXXXXXXX)
        case "$scratch" in /tmp/bxroot-workdir.????????) ;; *) exit 2;; esac
        [ -d "$scratch" ] && [ ! -L "$scratch" ] || exit 2
        cleanup() { cd /; rm -f -- "$scratch/relative.sh"; rmdir -- "$scratch"; }
        trap cleanup EXIT
        cd "$scratch"
        printf "%s\n" "printf relative_ok" > relative.sh
        for child in /bin/bash /bin/dash; do
            if [ "$child" = /bin/bash ]; then set -- --noprofile --norc; else set --; fi
            [ "$(env -u BASH_ENV -u ENV "$child" "$@" -c "pwd -P")" = "$scratch" ]
            [ "$(env -u BASH_ENV -u ENV "$child" "$@" -c "/bin/pwd -P")" = "$scratch" ]
            [ "$(env -u BASH_ENV -u ENV "$child" "$@" relative.sh)" = relative_ok ]
            printf "CHILD_WORKDIR_PASS %s -> %s\n" "$0" "$child"
        done
    ' "$shell"
done
