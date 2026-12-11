// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the stable_how of an NFS O_DIRECT WRITE: O_DSYNC without
 * __O_SYNC asks for NFS_DATA_SYNC, O_SYNC and the rest of the stable writes
 * for NFS_FILE_SYNC, and an unstable write stays NFS_UNSTABLE (RFC 1813
 * 3.3.7, RFC 8881 18.32).
 *
 * The stable_how cases test the two helpers only, nfs_direct_iocb_datasync()
 * and nfs_pgio_stable_how(). The latch in nfs_file_direct_write() and the call
 * in nfs_pgio_rpcsetup() are gated by the QA wire check (nfs:nfs_initiate_write).
 *
 * The pNFS datasync cases drive pnfs_nfs_generic_sync() and an aio write's
 * completion, nfs_direct_write_complete(), with a fake layout driver.
 * The sync cases drive a synchronous write's result, nfs_direct_write_wait(),
 * with a fake fsync.
 */
#include <kunit/test.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/nfs_fs.h>
#include <linux/nfs_xdr.h>
#include <linux/sizes.h>

#include "internal.h"
#include "pnfs.h"

/* The header and request are large: heap, so the frame stays small. */
static enum nfs3_stable_how how_of(struct kunit *test, bool has_dreq,
				   int ki_flags, int how, long ncommit)
{
	struct nfs_mds_commit_info mds = { };
	struct nfs_commit_info cinfo = { .mds = &mds };
	struct nfs_pgio_header *hdr = kunit_kzalloc(test, sizeof(*hdr), GFP_KERNEL);
	struct nfs_direct_req *dreq = kunit_kzalloc(test, sizeof(*dreq), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, hdr);
	KUNIT_ASSERT_NOT_NULL(test, dreq);
	if (has_dreq) {
		hdr->dreq = dreq;
		dreq->datasync = nfs_direct_iocb_datasync(ki_flags);
	}
	atomic_long_set(&mds.ncommit, ncommit);
	return nfs_pgio_stable_how(hdr, how, &cinfo);
}

static void direct_odsync_is_data_sync_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, how_of(test, true, IOCB_DSYNC, FLUSH_COND_STABLE, 0),
			NFS_DATA_SYNC);
	KUNIT_EXPECT_EQ(test, how_of(test, true, IOCB_DSYNC, FLUSH_STABLE, 0),
			NFS_DATA_SYNC);
}

static void direct_osync_is_file_sync_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test,
			how_of(test, true, IOCB_DSYNC | IOCB_SYNC, FLUSH_COND_STABLE, 0),
			NFS_FILE_SYNC);
	KUNIT_EXPECT_EQ(test, how_of(test, true, IOCB_SYNC, FLUSH_COND_STABLE, 0),
			NFS_FILE_SYNC);
}

static void direct_no_sync_flag_is_file_sync_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, how_of(test, true, 0, FLUSH_COND_STABLE, 0),
			NFS_FILE_SYNC);
	KUNIT_EXPECT_EQ(test, how_of(test, true, 0, FLUSH_STABLE, 0), NFS_FILE_SYNC);
}

/* More than one request: the write is unstable and a COMMIT follows. */
static void direct_multi_request_stays_unstable_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, how_of(test, true, IOCB_DSYNC, 0, 0), NFS_UNSTABLE);
	KUNIT_EXPECT_EQ(test, how_of(test, true, IOCB_DSYNC, FLUSH_COND_STABLE, 2),
			NFS_UNSTABLE);
	KUNIT_EXPECT_EQ(test, how_of(test, true, 0, 0, 0), NFS_UNSTABLE);
}

/* Buffered writeback has no direct request (swap has one, with neither flag). */
static void no_dreq_stays_file_sync_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, how_of(test, false, 0, FLUSH_COND_STABLE, 0),
			NFS_FILE_SYNC);
	KUNIT_EXPECT_EQ(test, how_of(test, false, 0, FLUSH_STABLE, 0), NFS_FILE_SYNC);
	KUNIT_EXPECT_EQ(test, how_of(test, false, 0, 0, 0), NFS_UNSTABLE);
}

/*
 * A pNFS data-server write keeps NFS_FILE_SYNC: a files-layout DS's DATA_SYNC
 * reply needs a LAYOUTCOMMIT for the size that the O_DSYNC path never sends.
 * nfs_pgio_stable_how() only tests hdr->lseg for NULL.
 */
static void pnfs_ds_odsync_stays_file_sync_test(struct kunit *test)
{
	struct nfs_mds_commit_info mds = { };
	struct nfs_commit_info cinfo = { .mds = &mds };
	struct nfs_pgio_header *hdr = kunit_kzalloc(test, sizeof(*hdr), GFP_KERNEL);
	struct nfs_direct_req *dreq = kunit_kzalloc(test, sizeof(*dreq), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, hdr);
	KUNIT_ASSERT_NOT_NULL(test, dreq);
	hdr->dreq = dreq;
	dreq->datasync = nfs_direct_iocb_datasync(IOCB_DSYNC);
	KUNIT_ASSERT_TRUE(test, dreq->datasync);
	hdr->lseg = kunit_kzalloc(test, 64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hdr->lseg);
	KUNIT_EXPECT_EQ(test, nfs_pgio_stable_how(hdr, FLUSH_COND_STABLE, &cinfo),
			NFS_FILE_SYNC);
	KUNIT_EXPECT_EQ(test, nfs_pgio_stable_how(hdr, FLUSH_STABLE, &cinfo),
			NFS_FILE_SYNC);
	KUNIT_EXPECT_EQ(test, nfs_pgio_stable_how(hdr, 0, &cinfo), NFS_UNSTABLE);
}

/*
 * pnfs_nfs_generic_sync() on a datasync.  The fake layout driver's
 * prepare_layoutcommit() counts the LAYOUTCOMMITs the sync starts and fails,
 * so none reaches the wire; the failure leaves the commit pending, as before
 * the sync.  ncommit is 0, so no COMMIT is sent.
 */
static int lc_prepared;

static int fake_prepare_layoutcommit(struct nfs4_layoutcommit_args *args)
{
	lc_prepared++;
	return -EIO;
}

static struct inode *lc_inode(struct kunit *test, unsigned int ld_flags,
			      bool pending, loff_t lwb, loff_t size)
{
	struct pnfs_layoutdriver_type *ld = kunit_kzalloc(test, sizeof(*ld), GFP_KERNEL);
	struct super_operations *sops = kunit_kzalloc(test, sizeof(*sops), GFP_KERNEL);
	struct nfs_server *server = kunit_kzalloc(test, sizeof(*server), GFP_KERNEL);
	struct super_block *sb = kunit_kzalloc(test, sizeof(*sb), GFP_KERNEL);
	struct pnfs_layout_hdr *lo = kunit_kzalloc(test, sizeof(*lo), GFP_KERNEL);
	struct nfs_inode *nfsi = kunit_kzalloc(test, sizeof(*nfsi), GFP_KERNEL);
	struct inode *inode;

	KUNIT_ASSERT_NOT_NULL(test, ld);
	KUNIT_ASSERT_NOT_NULL(test, sops);
	KUNIT_ASSERT_NOT_NULL(test, server);
	KUNIT_ASSERT_NOT_NULL(test, sb);
	KUNIT_ASSERT_NOT_NULL(test, lo);
	KUNIT_ASSERT_NOT_NULL(test, nfsi);
	ld->flags = ld_flags;
	ld->sync = pnfs_nfs_generic_sync;
	ld->prepare_layoutcommit = fake_prepare_layoutcommit;
	server->pnfs_curr_ld = ld;
	sb->s_op = sops;
	sb->s_fs_info = server;
	INIT_LIST_HEAD(&lo->plh_segs);
	lo->plh_lwb = lwb;
	nfsi->layout = lo;
	inode = &nfsi->vfs_inode;
	inode->i_sb = sb;
	inode->i_mapping = &inode->i_data;	/* no pages: nothing to zap */
	spin_lock_init(&inode->i_lock);
	i_size_write(inode, size);
	/* Already dirty: mark_inode_dirty_sync() after the failure is a no-op. */
	spin_lock(&inode->i_lock);
	inode_state_set(inode, I_DIRTY_SYNC);
	spin_unlock(&inode->i_lock);
	if (pending)
		set_bit(NFS_INO_LAYOUTCOMMIT, &nfsi->flags);
	lc_prepared = 0;
	return inode;
}

static void lc_sync(struct kunit *test, struct inode *inode, bool datasync,
		    int prepared)
{
	bool pending = test_bit(NFS_INO_LAYOUTCOMMIT, &NFS_I(inode)->flags);

	KUNIT_EXPECT_EQ(test, pnfs_nfs_generic_sync(inode, datasync),
			prepared ? -EIO : 0);
	KUNIT_EXPECT_EQ(test, lc_prepared, prepared);
	KUNIT_EXPECT_EQ(test,
			test_bit(NFS_INO_LAYOUTCOMMIT, &NFS_I(inode)->flags),
			pending);
	KUNIT_EXPECT_FALSE(test,
			   test_bit(NFS_INO_LAYOUTCOMMITTING, &NFS_I(inode)->flags));
}

/*
 * A flexfiles DS write that extended the file left a LAYOUTCOMMIT pending:
 * only LAYOUTCOMMIT gives the MDS the size, so an O_DSYNC write or fdatasync
 * sends it.
 */
static void pnfs_datasync_extending_sends_layoutcommit_test(struct kunit *test)
{
	lc_sync(test, lc_inode(test, PNFS_LAYOUTCOMMIT_ON_DATASYNC, true,
			       8192, 8192), true, 1);
}

/*
 * i_size is past the pending commit's last byte (an unflushed buffered
 * extension): the MDS may still hold a size below this write, so it sends.
 */
static void pnfs_datasync_unflushed_extension_sends_layoutcommit_test(struct kunit *test)
{
	lc_sync(test, lc_inode(test, PNFS_LAYOUTCOMMIT_ON_DATASYNC, true,
			       8192, SZ_1M), true, 1);
}

/* Nothing pending: no RPC. */
static void pnfs_datasync_nothing_pending_skips_layoutcommit_test(struct kunit *test)
{
	lc_sync(test, lc_inode(test, PNFS_LAYOUTCOMMIT_ON_DATASYNC, false,
			       8192, 8192), true, 0);
}

/* fsync sends it with or without the flag. */
static void pnfs_fsync_sends_layoutcommit_test(struct kunit *test)
{
	lc_sync(test, lc_inode(test, PNFS_LAYOUTCOMMIT_ON_DATASYNC, true,
			       8192, 8192), false, 1);
	lc_sync(test, lc_inode(test, 0, true, 8192, 8192), false, 1);
}

/* A layout driver without the flag (files layout) keeps the old datasync. */
static void pnfs_datasync_without_flag_skips_layoutcommit_test(struct kunit *test)
{
	lc_sync(test, lc_inode(test, 0, true, 8192, 8192), true, 0);
}

/*
 * An aio write's completion, as the last I/O reference drops it: every WRITE
 * came back stable (ncommit 0).  The dreq holds the two references
 * nfs_direct_req_alloc() takes, so nfs_direct_complete() drops one and the
 * fake is never freed to the dreq cache.
 */
static long aio_res;

static void fake_ki_complete(struct kiocb *iocb, long res)
{
	aio_res = res;
}

static struct nfs_direct_req *aio_write_done(struct kunit *test,
					     struct inode *inode, int ki_flags)
{
	struct kiocb *iocb = kunit_kzalloc(test, sizeof(*iocb), GFP_KERNEL);
	struct file *filp = kunit_kzalloc(test, sizeof(*filp), GFP_KERNEL);
	struct nfs_direct_req *dreq = kunit_kzalloc(test, sizeof(*dreq), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, iocb);
	KUNIT_ASSERT_NOT_NULL(test, filp);
	KUNIT_ASSERT_NOT_NULL(test, dreq);
	inode->i_data.host = inode;		/* iocb_is_dsync(): IS_SYNC(host) */
	filp->f_mapping = inode->i_mapping;
	iocb->ki_filp = filp;
	iocb->ki_flags = ki_flags;
	iocb->ki_complete = fake_ki_complete;
	kref_init(&dreq->kref);
	kref_get(&dreq->kref);
	dreq->max_good_end = -1;
	init_completion(&dreq->completion);
	INIT_LIST_HEAD(&dreq->mds_cinfo.list);
	INIT_LIST_HEAD(&dreq->write_batches);
	INIT_WORK(&dreq->work, nfs_direct_write_schedule_work);
	spin_lock_init(&dreq->lock);
	dreq->iocb = iocb;
	dreq->inode = inode;
	dreq->count = 8192;
	atomic_set(&inode->i_dio_count, 1);	/* inode_dio_begin() */
	aio_res = 0;

	nfs_direct_write_complete(dreq);
	KUNIT_ASSERT_GT(test, wait_for_completion_timeout(&dreq->completion,
							  10 * HZ), 0UL);
	flush_work(&dreq->work);
	return dreq;
}

/*
 * The aio O_DSYNC write gets no generic_write_sync(): its completion sends
 * the LAYOUTCOMMIT before ki_complete, and the failed LAYOUTCOMMIT fails the
 * write.
 */
static void direct_aio_odsync_sends_layoutcommit_test(struct kunit *test)
{
	struct inode *inode = lc_inode(test, PNFS_LAYOUTCOMMIT_ON_DATASYNC,
				       true, 8192, 8192);

	aio_write_done(test, inode, IOCB_DSYNC);
	KUNIT_EXPECT_EQ(test, lc_prepared, 1);
	KUNIT_EXPECT_EQ(test, aio_res, -EIO);
}

/* Without O_DSYNC or the flag, the write completes with its count, no RPC. */
static void direct_aio_no_dsync_skips_layoutcommit_test(struct kunit *test)
{
	aio_write_done(test, lc_inode(test, PNFS_LAYOUTCOMMIT_ON_DATASYNC,
				      true, 8192, 8192), 0);
	KUNIT_EXPECT_EQ(test, lc_prepared, 0);
	KUNIT_EXPECT_EQ(test, aio_res, 8192L);
	aio_write_done(test, lc_inode(test, 0, true, 8192, 8192), IOCB_DSYNC);
	KUNIT_EXPECT_EQ(test, lc_prepared, 0);
	KUNIT_EXPECT_EQ(test, aio_res, 8192L);
}

/*
 * A synchronous O_DSYNC direct write, once its WRITEs complete: the result
 * nfs_file_direct_write() returns is generic_write_sync()'s, so a failed
 * sync fails the write (POSIX O_DSYNC; generic_file_write_iter() does the
 * same), and a good sync returns the count.
 */
static int sync_ret;
static loff_t sync_start, sync_end;
static int sync_datasync;

static int fake_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	sync_start = start;
	sync_end = end;
	sync_datasync = datasync;
	return sync_ret;
}

static const struct file_operations fake_fops = { .fsync = fake_fsync };

static ssize_t sync_write_done(struct kunit *test, int fsync_ret)
{
	struct inode *inode = kunit_kzalloc(test, sizeof(*inode), GFP_KERNEL);
	struct kiocb *iocb = kunit_kzalloc(test, sizeof(*iocb), GFP_KERNEL);
	struct file *filp = kunit_kzalloc(test, sizeof(*filp), GFP_KERNEL);
	struct nfs_direct_req *dreq = kunit_kzalloc(test, sizeof(*dreq), GFP_KERNEL);
	ssize_t res;

	KUNIT_ASSERT_NOT_NULL(test, inode);
	KUNIT_ASSERT_NOT_NULL(test, iocb);
	KUNIT_ASSERT_NOT_NULL(test, filp);
	KUNIT_ASSERT_NOT_NULL(test, dreq);
	inode->i_mapping = &inode->i_data;
	inode->i_data.host = inode;
	filp->f_mapping = inode->i_mapping;
	filp->f_op = &fake_fops;
	iocb->ki_filp = filp;
	iocb->ki_flags = IOCB_DSYNC;
	init_completion(&dreq->completion);
	complete_all(&dreq->completion);	/* every WRITE has completed */
	dreq->count = 8192;
	sync_ret = fsync_ret;
	sync_start = sync_end = -1;
	sync_datasync = -1;

	res = nfs_direct_write_wait(dreq, iocb, 4096);
	KUNIT_EXPECT_EQ(test, iocb->ki_pos, 4096 + 8192);
	KUNIT_EXPECT_EQ(test, sync_start, 4096);
	KUNIT_EXPECT_EQ(test, sync_end, 4096 + 8192 - 1);
	KUNIT_EXPECT_EQ(test, sync_datasync, 1);
	return res;
}

static void direct_sync_dsync_failed_sync_fails_write_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, sync_write_done(test, -EIO), (ssize_t)-EIO);
}

static void direct_sync_dsync_returns_count_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, sync_write_done(test, 0), (ssize_t)8192);
}

static struct kunit_case nfs_direct_dsync_cases[] = {
	KUNIT_CASE(direct_odsync_is_data_sync_test),
	KUNIT_CASE(direct_osync_is_file_sync_test),
	KUNIT_CASE(direct_no_sync_flag_is_file_sync_test),
	KUNIT_CASE(direct_multi_request_stays_unstable_test),
	KUNIT_CASE(no_dreq_stays_file_sync_test),
	KUNIT_CASE(pnfs_ds_odsync_stays_file_sync_test),
	KUNIT_CASE(pnfs_datasync_extending_sends_layoutcommit_test),
	KUNIT_CASE(pnfs_datasync_unflushed_extension_sends_layoutcommit_test),
	KUNIT_CASE(pnfs_datasync_nothing_pending_skips_layoutcommit_test),
	KUNIT_CASE(pnfs_fsync_sends_layoutcommit_test),
	KUNIT_CASE(pnfs_datasync_without_flag_skips_layoutcommit_test),
	KUNIT_CASE(direct_aio_odsync_sends_layoutcommit_test),
	KUNIT_CASE(direct_aio_no_dsync_skips_layoutcommit_test),
	KUNIT_CASE(direct_sync_dsync_failed_sync_fails_write_test),
	KUNIT_CASE(direct_sync_dsync_returns_count_test),
	{}
};

static struct kunit_suite nfs_direct_dsync_suite = {
	.name = "nfs-direct-dsync",
	.test_cases = nfs_direct_dsync_cases,
};

kunit_test_suite(nfs_direct_dsync_suite);

MODULE_DESCRIPTION("KUnit tests: stable_how and pNFS datasync of an NFS O_DSYNC write");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
