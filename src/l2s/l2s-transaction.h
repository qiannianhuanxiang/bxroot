/* SPDX-License-Identifier: MIT */
#ifndef BXROOT_L2S_TRANSACTION_H
#define BXROOT_L2S_TRANSACTION_H

/* Process-shared serialization for cooperating l2s preload hooks.
 * A non-NULL canonical directory enables the lock. The directory and
 * .bxroot-l2s-transactions.lock inode must remain stable and must not be
 * unlinked/replaced while cooperating runtimes are alive. A NULL directory is
 * an unconditional no-op (it neither enables nor resets/disables a prior state);
 * when never configured it leaves the cross-process guarantee disabled. The
 * hooks are not async-signal-safe; fork from the same thread while a transaction
 * is held fails closed in the child.
 *
 * A failed absolute-directory configuration is fail-closed for this process;
 * callers must initialize before enabling l2s and must not expect retry after
 * partial setup. */
int bxroot_l2s_transaction_configure(const char *canonical_dir);
/* 0 = no lock required; 1 = acquired; negative = fail closed. */
int bxroot_l2s_transaction_lock(void);
/* Release a successful lock; returns 0 or -errno. */
int bxroot_l2s_transaction_unlock(void);
/* In-process exec keeps verified runtime-owned directory/identity descriptors.
 * Real kernel exec still closes them via FD_CLOEXEC. */
int bxroot_l2s_transaction_preserve_fd(int fd);

#endif
