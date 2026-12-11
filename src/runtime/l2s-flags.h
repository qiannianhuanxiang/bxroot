/* Pure syscall-flag policy shared by l2s dispatch and its unit tests. */
#ifndef BXROOT_L2S_FLAGS_H
#define BXROOT_L2S_FLAGS_H

#define BXROOT_AT_REMOVEDIR       0x0200u
#define BXROOT_AT_SYMLINK_FOLLOW  0x0400u
#define BXROOT_AT_EMPTY_PATH      0x1000u
#define BXROOT_RENAME_NOREPLACE   0x0001u
#define BXROOT_RENAME_EXCHANGE    0x0002u
#define BXROOT_RENAME_WHITEOUT    0x0004u

static inline int bxroot_unlinkat_flags_valid(unsigned int flags)
{
    return (flags & ~BXROOT_AT_REMOVEDIR) == 0;
}

/* The l2s refcount backend models file unlink, not directory removal. */
static inline int bxroot_unlinkat_l2s_supported(unsigned int flags)
{
    return flags == 0;
}

static inline int bxroot_linkat_flags_valid(unsigned int flags)
{
    return (flags & ~(BXROOT_AT_SYMLINK_FOLLOW | BXROOT_AT_EMPTY_PATH)) == 0;
}

/* The backend accepts path names only; fd/leaf-follow forms need separate ABI. */
static inline int bxroot_linkat_l2s_supported(unsigned int flags)
{
    return flags == 0;
}

static inline int bxroot_renameat2_flags_valid(unsigned int flags)
{
    return (flags & ~(BXROOT_RENAME_NOREPLACE | BXROOT_RENAME_EXCHANGE |
                      BXROOT_RENAME_WHITEOUT)) == 0 &&
           (!(flags & BXROOT_RENAME_EXCHANGE) || flags == BXROOT_RENAME_EXCHANGE);
}

static inline int bxroot_renameat2_l2s_whiteout_unsupported(unsigned int flags)
{
    return bxroot_renameat2_flags_valid(flags) && (flags & BXROOT_RENAME_WHITEOUT) != 0;
}

/* Replacement accounting and same-chain no-op detection are flags==0 only. */
static inline int bxroot_renameat2_l2s_replace_supported(unsigned int flags)
{
    return flags == 0;
}

#endif
