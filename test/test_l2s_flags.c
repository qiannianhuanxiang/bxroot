#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <linux/fs.h>
#include <stdio.h>
#include "../src/runtime/l2s-flags.h"

/* Check the private constants against the platform UAPI at build time. */
_Static_assert(BXROOT_AT_REMOVEDIR == AT_REMOVEDIR, "AT_REMOVEDIR ABI");
_Static_assert(BXROOT_AT_SYMLINK_FOLLOW == AT_SYMLINK_FOLLOW, "AT_SYMLINK_FOLLOW ABI");
_Static_assert(BXROOT_AT_EMPTY_PATH == AT_EMPTY_PATH, "AT_EMPTY_PATH ABI");
_Static_assert(BXROOT_RENAME_NOREPLACE == RENAME_NOREPLACE, "RENAME_NOREPLACE ABI");
_Static_assert(BXROOT_RENAME_EXCHANGE == RENAME_EXCHANGE, "RENAME_EXCHANGE ABI");
_Static_assert(BXROOT_RENAME_WHITEOUT == RENAME_WHITEOUT, "RENAME_WHITEOUT ABI");

static int cases, failures;

#define CHECK(name, expr) do { \
    cases++; \
    if (!(expr)) { \
        failures++; \
        fprintf(stderr, "FAIL: %s\n", name); \
    } \
} while (0)

int main(void)
{
    CHECK("unlinkat flags=0 is l2s-compatible",
          bxroot_unlinkat_flags_valid(0) && bxroot_unlinkat_l2s_supported(0));
    CHECK("unlinkat AT_REMOVEDIR is valid but not l2s file unlink",
          bxroot_unlinkat_flags_valid(BXROOT_AT_REMOVEDIR) &&
          !bxroot_unlinkat_l2s_supported(BXROOT_AT_REMOVEDIR));
    CHECK("unlinkat unknown flag is invalid and not intercepted",
          !bxroot_unlinkat_flags_valid(1) && !bxroot_unlinkat_l2s_supported(1));
    CHECK("unlinkat AT_REMOVEDIR plus unknown bit is invalid",
          !bxroot_unlinkat_flags_valid(BXROOT_AT_REMOVEDIR | 1u));

    CHECK("linkat flags=0 is supported by path backend",
          bxroot_linkat_flags_valid(0) && bxroot_linkat_l2s_supported(0));
    CHECK("linkat follow is recognized but not path-backend emulated",
          bxroot_linkat_flags_valid(BXROOT_AT_SYMLINK_FOLLOW) &&
          !bxroot_linkat_l2s_supported(BXROOT_AT_SYMLINK_FOLLOW));
    CHECK("linkat empty path is recognized but not path-backend emulated",
          bxroot_linkat_flags_valid(BXROOT_AT_EMPTY_PATH) &&
          !bxroot_linkat_l2s_supported(BXROOT_AT_EMPTY_PATH));
    CHECK("linkat unsupported flag rejected",
          !bxroot_linkat_flags_valid(BXROOT_AT_EMPTY_PATH | 1u));

    CHECK("renameat2 flags=0 may use replacement accounting",
          bxroot_renameat2_flags_valid(0) && bxroot_renameat2_l2s_replace_supported(0));
    CHECK("renameat2 NOREPLACE does not use same-chain short circuit",
          bxroot_renameat2_flags_valid(BXROOT_RENAME_NOREPLACE) &&
          !bxroot_renameat2_l2s_replace_supported(BXROOT_RENAME_NOREPLACE));
    CHECK("renameat2 EXCHANGE does not use replacement accounting",
          bxroot_renameat2_flags_valid(BXROOT_RENAME_EXCHANGE) &&
          !bxroot_renameat2_l2s_replace_supported(BXROOT_RENAME_EXCHANGE));
    CHECK("renameat2 WHITEOUT is recognized but not replacement-accounted",
          bxroot_renameat2_flags_valid(BXROOT_RENAME_WHITEOUT) &&
          !bxroot_renameat2_l2s_replace_supported(BXROOT_RENAME_WHITEOUT));
    CHECK("renameat2 WHITEOUT alone is unsupported by l2s",
          bxroot_renameat2_l2s_whiteout_unsupported(BXROOT_RENAME_WHITEOUT));
    CHECK("renameat2 WHITEOUT and NOREPLACE are valid but unsupported by l2s",
          bxroot_renameat2_l2s_whiteout_unsupported(BXROOT_RENAME_WHITEOUT | BXROOT_RENAME_NOREPLACE));
    CHECK("renameat2 EXCHANGE and NOREPLACE are incompatible",
          !bxroot_renameat2_flags_valid(BXROOT_RENAME_EXCHANGE | BXROOT_RENAME_NOREPLACE));
    CHECK("renameat2 EXCHANGE and WHITEOUT are incompatible, not a policy rejection",
          !bxroot_renameat2_flags_valid(BXROOT_RENAME_EXCHANGE | BXROOT_RENAME_WHITEOUT) &&
          !bxroot_renameat2_l2s_whiteout_unsupported(BXROOT_RENAME_EXCHANGE | BXROOT_RENAME_WHITEOUT));
    CHECK("renameat2 unknown flag rejected",
          !bxroot_renameat2_flags_valid(BXROOT_RENAME_WHITEOUT | 8u));

    printf("cases: %d failures: %d\n", cases, failures);
    puts(failures ? "RESULT: FAIL l2s syscall flags" : "RESULT: PASS l2s syscall flags");
    return failures ? 1 : 0;
}
