#!/bin/sh
# Build and check the gated fixture library; never load it or run probes.
set -eu
if [ "$#" -ne 2 ]; then
    echo 'usage: build-native-ci-verified.sh /absolute/source-copy /absolute/metadata-evidence' >&2
    exit 2
fi
for path do
    case "$path" in /*) ;; *) echo 'FAIL: absolute evidence paths required' >&2; exit 2 ;; esac
done
ROOT=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
snapshot=$1
evidence=$2
# The evidence belongs to a fresh run and must not overwrite another file.
if [ -e "$evidence" ] || [ -L "$evidence" ]; then
    echo 'FAIL: metadata evidence path already exists' >&2
    exit 2
fi
if ! mkdir -m 700 -- "$snapshot"; then
    echo 'FAIL: cannot create fresh source snapshot' >&2
    exit 1
fi
cp -R -- "$ROOT/BUILD_RUNTIME.sh" "$ROOT/src" "$snapshot/"
(
    cd "$snapshot"
    BXROOT_PROC_DIR=src/proc BXROOT_BUILD_PROFILE=verified \
        BXROOT_BUILD_SHM_COPYOUT_VERIFIED=1 BXROOT_BUILD_SHM_CLAIM_VERIFIED=1 \
        sh BUILD_RUNTIME.sh -O1
)
verified="$snapshot/build/verified"
python3 "$ROOT/tools/check-runtime-metadata.py" --profile verified "$verified"
python3 "$ROOT/tools/check-arm64-elf.py" "$verified/libbxroot-runtime.so"
sh "$ROOT/tools/check-l2s-runtime-exports.sh" "$verified/libbxroot-runtime.so"
# Link the already validated file without opening the destination; unlike
# shell noclobber, this also refuses FIFOs and directory targets.
if ! ln -T -- "$verified/BUILD-METADATA" "$evidence"; then
    echo 'FAIL: cannot create fresh metadata evidence' >&2
    exit 1
fi
echo NATIVE_RUNTIME_BUILD_PASS
