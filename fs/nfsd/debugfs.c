// SPDX-License-Identifier: GPL-2.0

#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/sunrpc/svc_xprt.h>

#include "nfsd.h"
#include "export.h"

static struct dentry *nfsd_top_dir __read_mostly;

/*
 * /sys/kernel/debug/nfsd/disable-splice-read
 *
 * Contents:
 *   %0: NFS READ is allowed to use page splicing
 *   %1: NFS READ uses only iov iter read
 *
 * The default value of this setting is zero (page splicing is
 * allowed). This setting takes immediate effect for all NFS
 * versions, all exports, and in all NFSD net namespaces.
 *
 * Splice is used only on exports whose effective read I/O mode is
 * buffered, so this setting is independent of io_cache_read and
 * read_io=; with the %2 io_cache_read default no READ splices.
 */

static int nfsd_dsr_get(void *data, u64 *val)
{
	*val = nfsd_disable_splice_read ? 1 : 0;
	return 0;
}

static int nfsd_dsr_set(void *data, u64 val)
{
	nfsd_disable_splice_read = (val > 0);
	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(nfsd_dsr_fops, nfsd_dsr_get, nfsd_dsr_set, "%llu\n");

/*
 * /sys/kernel/debug/nfsd/io_cache_read
 *
 * Contents:
 *   %0: NFS READ will use buffered IO
 *   %1: NFS READ will use dontcache (buffered IO w/ dropbehind)
 *   %2: NFS READ will use direct IO
 *
 * The default is %2.  The NFSv3 READ run-to-completion fast path serves only
 * direct; any other mode's READ runs on a thread, from the next op.
 * This setting takes immediate effect for all NFS versions,
 * all exports without an explicit read_io= setting, and in all
 * NFSD net namespaces.
 */

static int nfsd_io_cache_read_get(void *data, u64 *val)
{
	*val = nfsd_io_cache_read;
	return 0;
}

static int nfsd_io_cache_read_set(void *data, u64 val)
{
	int ret = 0;

	switch (val) {
	case NFSD_IO_BUFFERED:
	case NFSD_IO_DONTCACHE:
	case NFSD_IO_DIRECT:
		nfsd_io_cache_read = val;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

DEFINE_DEBUGFS_ATTRIBUTE(nfsd_io_cache_read_fops, nfsd_io_cache_read_get,
			 nfsd_io_cache_read_set, "%llu\n");

/*
 * /sys/kernel/debug/nfsd/io_cache_write
 *
 * Contents:
 *   %0: NFS WRITE will use buffered IO
 *   %1: NFS WRITE will use dontcache (buffered IO w/ dropbehind)
 *
 * This setting takes immediate effect for all NFS versions,
 * all exports without an explicit write_io= setting, and in all
 * NFSD net namespaces.
 */

static int nfsd_io_cache_write_get(void *data, u64 *val)
{
	*val = nfsd_io_cache_write;
	return 0;
}

static int nfsd_io_cache_write_set(void *data, u64 val)
{
	int ret = 0;

	switch (val) {
	case NFSD_IO_BUFFERED:
	case NFSD_IO_DONTCACHE:
	case NFSD_IO_DIRECT:
		nfsd_io_cache_write = val;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

DEFINE_DEBUGFS_ATTRIBUTE(nfsd_io_cache_write_fops, nfsd_io_cache_write_get,
			 nfsd_io_cache_write_set, "%llu\n");

void nfsd_debugfs_exit(void)
{
	debugfs_remove_recursive(nfsd_top_dir);
	nfsd_top_dir = NULL;
}

/* Run-to-completion hit and fallback counters, summed over CPUs. */
static int nfsd_rtc_stats_show(struct seq_file *m, void *v)
{
	svc_rtc_stats_show(m);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nfsd_rtc_stats);

/*
 * /sys/kernel/debug/nfsd/export_borrow
 *
 * Per-thread export borrow counters, summed over CPUs: NFSv3 file handles
 * served from one of the thread's cached exports (hit), lookups whose key
 * was the entry used last (mru, stale ones included), entries filled on
 * a miss (fill), fills that dropped a live entry to make room (evict),
 * requests that took the plain lookup (skip), slot drains, and returns
 * without a borrow; then the file handle borrow's: dentries lent (fh_hit),
 * eligible handles not kept (fh_miss), decoded handles kept (fh_fill),
 * fills that dropped a kept one (fh_evict), kept handles found unlinked
 * (fh_stale), kept handles the sweep dropped (fh_aged) and, of those,
 * unlinked files' handed to the nfsd threads (fh_handed).  Read-only.
 */
static int nfsd_export_borrow_show(struct seq_file *m, void *v)
{
	struct nfsd_exp_borrow_counts c;

	nfsd_exp_borrow_read_counts(&c);
	seq_printf(m, "hit %lu mru %lu fill %lu evict %lu skip %lu drain %lu bad_return %lu fh_hit %lu fh_miss %lu fh_fill %lu fh_evict %lu fh_stale %lu fh_aged %lu fh_handed %lu\n",
		   c.hit, c.mru, c.fill, c.evict, c.skip, c.drain, c.bad_return,
		   c.fh_hit, c.fh_miss, c.fh_fill, c.fh_evict, c.fh_stale,
		   c.fh_aged, c.fh_handed);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nfsd_export_borrow);

void nfsd_debugfs_init(void)
{
	nfsd_top_dir = debugfs_create_dir("nfsd", NULL);

	debugfs_create_file("rtc_stats", 0444, nfsd_top_dir, NULL,
			    &nfsd_rtc_stats_fops);

	debugfs_create_file("export_borrow", 0444, nfsd_top_dir, NULL,
			    &nfsd_export_borrow_fops);

	debugfs_create_file("disable-splice-read", S_IWUSR | S_IRUGO,
			    nfsd_top_dir, NULL, &nfsd_dsr_fops);

	debugfs_create_file("io_cache_read", 0644, nfsd_top_dir, NULL,
			    &nfsd_io_cache_read_fops);

	debugfs_create_file("io_cache_write", 0644, nfsd_top_dir, NULL,
			    &nfsd_io_cache_write_fops);

	/*
	 * /sys/kernel/debug/nfsd/rtc_read
	 * /sys/kernel/debug/nfsd/rtc_write
	 *
	 * Y: an NFSv3 READ (WRITE) whose io_cache_read (io_cache_write) mode
	 * is direct runs to completion on a work item.  N: it runs on an nfsd
	 * thread with its mode unchanged.  rtc_read defaults to Y and
	 * rtc_write to N.  Each takes effect from the next receive and the
	 * next op.
	 */
	debugfs_create_bool("rtc_read", 0644, nfsd_top_dir,
			    &nfsd_rtc_read_on);
	debugfs_create_bool("rtc_write", 0644, nfsd_top_dir,
			    &nfsd_rtc_write_on);

	debugfs_create_u32("direct_misaligned_min_bytes", 0644, nfsd_top_dir,
			   &nfsd_direct_misaligned_min_bytes);

	debugfs_create_bool("direct_misaligned_dontcache", 0644, nfsd_top_dir,
			    &nfsd_direct_misaligned_dontcache);
#ifdef CONFIG_NFSD_V4
	debugfs_create_bool("delegated_timestamps", 0644, nfsd_top_dir,
			    &nfsd_delegts_enabled);
#endif
}
