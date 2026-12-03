// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the stable_how of an NFS O_DIRECT WRITE: O_DSYNC without
 * __O_SYNC asks for NFS_DATA_SYNC, O_SYNC and the rest of the stable writes
 * for NFS_FILE_SYNC, and an unstable write stays NFS_UNSTABLE (RFC 1813
 * 3.3.7, RFC 8881 18.32).
 *
 * The suite tests the two helpers only, nfs_direct_iocb_datasync() and
 * nfs_pgio_stable_how(). The latch in nfs_file_direct_write() and the call in
 * nfs_pgio_rpcsetup() are gated by the QA wire check (nfs:nfs_initiate_write).
 */
#include <kunit/test.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/nfs_fs.h>
#include <linux/nfs_xdr.h>

#include "internal.h"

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

static struct kunit_case nfs_direct_dsync_cases[] = {
	KUNIT_CASE(direct_odsync_is_data_sync_test),
	KUNIT_CASE(direct_osync_is_file_sync_test),
	KUNIT_CASE(direct_no_sync_flag_is_file_sync_test),
	KUNIT_CASE(direct_multi_request_stays_unstable_test),
	KUNIT_CASE(no_dreq_stays_file_sync_test),
	KUNIT_CASE(pnfs_ds_odsync_stays_file_sync_test),
	{}
};

static struct kunit_suite nfs_direct_dsync_suite = {
	.name = "nfs-direct-dsync",
	.test_cases = nfs_direct_dsync_cases,
};

kunit_test_suite(nfs_direct_dsync_suite);

MODULE_DESCRIPTION("KUnit tests: stable_how of an NFS O_DIRECT write");
MODULE_LICENSE("GPL");
