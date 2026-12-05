/* SPDX-License-Identifier: MIT */
#ifndef L2S_COUNT_H
#define L2S_COUNT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* All system calls use this callback with six explicit arguments. The callback
 * must forward dirfd-relative names as such and use libc's -1/errno on error. */
typedef long (*l2s_count_syscall_fn)(long nr, long a0, long a1, long a2,
                                    long a3, long a4, long a5);

/* Return 0 on success and -errno on failure. Only regular sidecars are
 * accepted. Counts are one run of ASCII decimal digits in [0, L2S_NLINK_MAX],
 * with optional old-format spaces/newlines at the edges. Text on disk is
 * limited to 31 bytes (including any whitespace). Missing is -ENOENT,
 * malformed/empty/overlong is -EIO, and an out-of-range stored value is -ERANGE. */

/* Return the NUL-terminated digit token, including leading zeros, without edge
 * whitespace. cap must be nonzero and includes the NUL; insufficient space
 * gives -ENOSPC. len is optional and excludes the NUL. buf and len are written
 * only on success. */
int l2s_count_read_small(l2s_count_syscall_fn call, const char *path, char *buf,
                         size_t cap, size_t *len);

/* Publish valid text byte for byte, including padding. Can create a missing
 * sidecar. Both writers require read/write access to an existing regular
 * sidecar, and publish a new private (0600 before umask) inode. */
int l2s_count_write_small(l2s_count_syscall_fn call, const char *path,
                          const char *buf, size_t len);

/* Apply delta to an existing count. Underflow returns -ERANGE and overflow
 * returns -EMLINK. Reaching zero commits a tombstone: subsequent negative
 * deltas return -ERANGE, other deltas return -ENOENT. out_value is required
 * and unchanged on failure. A nonzero delta publishes canonical decimal. */
int l2s_count_update_small(l2s_count_syscall_fn call, const char *path, int delta,
                           unsigned int *out_value);

/* Both writers serialize on an exclusive flock on the parent inode and fail
 * rather than fall back if it is unavailable. Other code that writes or
 * removes the sidecar without cooperating is outside this guarantee. Rename
 * is the commit point; cleanup cannot undo it. Unpublished temps can remain
 * after cleanup failure or process death. This is atomic visibility, not a
 * crash- or power-loss-durable transaction. */

#ifdef __cplusplus
}
#endif

#endif /* L2S_COUNT_H */
