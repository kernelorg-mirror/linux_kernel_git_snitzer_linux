// SPDX-License-Identifier: GPL-2.0
/*
 * TEST: zero ahead of the writes to a file with an extent size hint.
 *
 * Under extsz_zero_alloc (see xfs_iomap_write_direct()) a direct write
 * into a hole allocates the hint-aligned extent written, zeroing what the
 * write does not cover on the device, all under the exclusive ILOCK, which
 * every mapping lookup on the file then waits for.  When many writers
 * extend one file at once that allocation sits at the front of the file
 * for every write.
 *
 * With xfs.zero_ahead_mb set, a work item per inode keeps that many MiB
 * past the highest write allocated, zeroed and written ahead of time, one
 * extent size hint at a time: allocated unwritten, zeroed on the device
 * with no ILOCK held, then converted to written.  Writes at the front of
 * the file then find written extents and allocate nothing.
 *
 * What keeps a unit free of data:
 *  - every write records its end in xfs_file_write_iter() before it runs
 *    (xfs_zero_ahead_enter()), and a unit starts past the highest end
 *    recorded, so no write that entered before the unit was chosen can
 *    reach it;
 *  - a write that would reach the unit being zeroed, or beyond it, waits
 *    for the unit, so no later write reaches it while it is unwritten or
 *    being zeroed;
 *  - the work holds the IOLOCK shared across a unit, which keeps truncate,
 *    hole punching, remapping and post-EOF block trimming out.
 * A unit that fails stays unwritten, which reads as zeroes, and stops the
 * zeroing ahead on that inode.  The zeroed blocks beyond EOF are post-EOF
 * blocks like any other, and may be trimmed.
 */
#include "xfs_platform.h"
#include "xfs_fs.h"
#include "xfs_shared.h"
#include "xfs_format.h"
#include "xfs_log_format.h"
#include "xfs_trans_resv.h"
#include "xfs_mount.h"
#include "xfs_inode.h"
#include "xfs_bmap.h"
#include "xfs_bmap_util.h"
#include "xfs_iomap.h"
#include "xfs_zero_ahead.h"

#include <linux/sched/mm.h>

static unsigned int xfs_zero_ahead_mb;
module_param_named(zero_ahead_mb, xfs_zero_ahead_mb, uint, 0644);
MODULE_PARM_DESC(zero_ahead_mb,
	"TEST: MiB past the highest write to keep zeroed and written (0: off)");

struct xfs_zero_ahead {
	spinlock_t		lock;
	struct xfs_inode	*ip;
	loff_t			entered;	/* highest end of a write */
	loff_t			done;		/* zeroed and written below */
	loff_t			ustart;		/* the unit being zeroed */
	bool			busy;		/* ustart is valid */
	bool			queued;		/* work queued or running */
	bool			stop;		/* the inode is going away */
	struct work_struct	work;
};

static loff_t
xfs_zero_ahead_len(void)
{
	return (loff_t)READ_ONCE(xfs_zero_ahead_mb) << 20;
}

/* The next unit to zero, or -1 when far enough ahead.  Under za->lock. */
static loff_t
xfs_zero_ahead_next(
	struct xfs_zero_ahead	*za,
	loff_t			unit)
{
	loff_t			from;
	loff_t			start;

	from = max(za->entered, i_size_read(VFS_I(za->ip)));
	if (za->stop || from > LLONG_MAX / 2)
		return -1;
	start = max(za->done, round_up(from, unit));
	return start < za->entered + xfs_zero_ahead_len() ? start : -1;
}

/* Allocate [start, start + len) unwritten, zero it, convert it. */
static int
xfs_zero_ahead_unit(
	struct xfs_inode	*ip,
	loff_t			start,
	loff_t			len)
{
	struct xfs_mount	*mp = ip->i_mount;
	xfs_fileoff_t		off = XFS_B_TO_FSBT(mp, start);
	xfs_fileoff_t		end_fsb = XFS_B_TO_FSB(mp, start + len);
	int			error;

	error = xfs_alloc_file_space(ip, start, len,
			XFS_ALLOC_FILE_SPACE_PREALLOC);
	while (!error && off < end_fsb) {
		struct xfs_bmbt_irec	imap;
		int			nimaps = 1;
		unsigned int		lockmode;

		lockmode = xfs_ilock_data_map_shared(ip);
		error = xfs_bmapi_read(ip, off, end_fsb - off, &imap,
				&nimaps, 0);
		xfs_iunlock(ip, lockmode);
		if (error || !nimaps)
			break;
		if (xfs_bmap_is_real_extent(&imap) &&
		    imap.br_state == XFS_EXT_UNWRITTEN)
			error = xfs_zero_extent(ip, imap.br_startblock,
					imap.br_blockcount);
		off = imap.br_startoff + imap.br_blockcount;
	}
	if (error)
		return error;
	return xfs_iomap_write_unwritten(ip, start, len, false, 0);
}

static void
xfs_zero_ahead_work(
	struct work_struct	*work)
{
	struct xfs_zero_ahead	*za =
		container_of(work, struct xfs_zero_ahead, work);
	struct xfs_inode	*ip = za->ip;
	struct xfs_mount	*mp = ip->i_mount;
	loff_t			unit = XFS_FSB_TO_B(mp, xfs_get_extsz_hint(ip));
	unsigned int		nofs = memalloc_nofs_save();

	while (unit && !xfs_is_shutdown(mp)) {
		loff_t		start;
		int		error;

		xfs_ilock(ip, XFS_IOLOCK_SHARED);
		spin_lock(&za->lock);
		start = xfs_zero_ahead_next(za, unit);
		if (start >= 0) {
			za->busy = true;
			za->ustart = start;
		}
		spin_unlock(&za->lock);
		if (start < 0) {
			xfs_iunlock(ip, XFS_IOLOCK_SHARED);
			break;
		}

		error = xfs_zero_ahead_unit(ip, start, unit);

		spin_lock(&za->lock);
		za->busy = false;
		za->done = error ? LLONG_MAX : start + unit;
		spin_unlock(&za->lock);
		wake_up_var(&za->busy);
		xfs_iunlock(ip, XFS_IOLOCK_SHARED);
		if (error)
			break;
		cond_resched();
	}
	memalloc_nofs_restore(nofs);

	spin_lock(&za->lock);
	za->queued = false;
	spin_unlock(&za->lock);
}

static struct xfs_zero_ahead *
xfs_zero_ahead_get(
	struct xfs_inode	*ip)
{
	struct xfs_zero_ahead	*za = READ_ONCE(ip->i_zero_ahead);

	if (za || !READ_ONCE(xfs_zero_ahead_mb))
		return za;
	za = kzalloc_obj(*za, GFP_NOFS);
	if (!za)
		return NULL;
	spin_lock_init(&za->lock);
	za->ip = ip;
	za->entered = i_size_read(VFS_I(ip));
	INIT_WORK(&za->work, xfs_zero_ahead_work);
	if (cmpxchg(&ip->i_zero_ahead, NULL, za)) {
		kfree(za);
		za = READ_ONCE(ip->i_zero_ahead);
	}
	return za;
}

/*
 * A write ending at @end is about to run: wait while it would reach the
 * unit being zeroed, record its end, and start the work if the zeroed
 * range past it runs short.  An appending write passes LLONG_MAX, which
 * ends the zeroing ahead on the inode.
 */
int
xfs_zero_ahead_enter(
	struct xfs_inode	*ip,
	loff_t			end,
	bool			nowait)
{
	struct xfs_zero_ahead	*za;
	loff_t			unit;

	if (XFS_IS_REALTIME_INODE(ip) || xfs_is_zoned_inode(ip) ||
	    xfs_is_cow_inode(ip) || !xfs_get_extsz_hint(ip))
		return 0;
	za = xfs_zero_ahead_get(ip);
	if (!za)
		return 0;
	unit = XFS_FSB_TO_B(ip->i_mount, xfs_get_extsz_hint(ip));

	spin_lock(&za->lock);
	while (za->busy && end > za->ustart) {
		spin_unlock(&za->lock);
		if (nowait)
			return -EAGAIN;
		wait_var_event(&za->busy, !READ_ONCE(za->busy));
		spin_lock(&za->lock);
	}
	za->entered = max(za->entered, end);
	if (READ_ONCE(xfs_zero_ahead_mb) && !za->queued &&
	    za->done < za->entered + xfs_zero_ahead_len() / 2 &&
	    xfs_zero_ahead_next(za, unit) >= 0) {
		za->queued = true;
		queue_work(system_dfl_wq, &za->work);
	}
	spin_unlock(&za->lock);
	return 0;
}

/* The inode is going away: stop and wait for the work, then free it. */
void
xfs_zero_ahead_free(
	struct xfs_inode	*ip)
{
	struct xfs_zero_ahead	*za = ip->i_zero_ahead;

	if (!za)
		return;
	spin_lock(&za->lock);
	za->stop = true;
	spin_unlock(&za->lock);
	cancel_work_sync(&za->work);
	ip->i_zero_ahead = NULL;
	kfree(za);
}
