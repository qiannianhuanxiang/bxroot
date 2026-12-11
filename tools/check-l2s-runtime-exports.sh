#!/bin/sh
# Inspect the actual artifact without loading or executing it.
set -eu
if [ "$#" -ne 1 ]; then
    echo 'usage: check-l2s-runtime-exports.sh runtime.so' >&2
    exit 2
fi
# Require ELF function exports; a data symbol with the same name is not
# callable. Accept unversioned symbols and default versions (name@@VERSION).
exports=$(LC_ALL=C readelf --wide --dyn-syms -- "$1")
names=$(printf '%s\n' "$exports" | awk '
    $1 ~ /^[0-9]+:$/ && $4 == "FUNC" && ($5 == "GLOBAL" || $5 == "WEAK") &&
    ($6 == "DEFAULT" || $6 == "PROTECTED") && $7 != "UND" {
        name = $8
        sub(/@@[^@]+$/, "", name)
        print name
    }
')
for symbol in link unlink remove stat renameat l2s_rt_enabled \
              bxroot_l2s_transaction_lock bxroot_l2s_transaction_unlock \
              bxroot_l2s_transaction_preserve_fd; do
    if ! printf '%s\n' "$names" | grep -Fqx -- "$symbol"; then
        echo "FAIL: runtime export missing probe symbol $symbol" >&2
        exit 1
    fi
done
echo L2S_PRELOAD_RUNTIME_EXPORTS_PASS
