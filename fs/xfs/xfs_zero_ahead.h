/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __XFS_ZERO_AHEAD_H__
#define __XFS_ZERO_AHEAD_H__

struct xfs_inode;

int xfs_zero_ahead_enter(struct xfs_inode *ip, loff_t end, bool nowait);
void xfs_zero_ahead_free(struct xfs_inode *ip);

#endif /* __XFS_ZERO_AHEAD_H__ */
