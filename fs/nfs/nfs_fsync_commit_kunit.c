// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the COMMIT count of an NFS fsync: with the LOCALIO dsync
 * policy on, fsync sends the page-less metadata COMMIT only when no
 * whole-file COMMIT was sent since its pass began; when one was, it waits
 * for that COMMIT instead.
 *
 * The suite drives the four helpers in internal.h that nfs_submit_commit(),
 * nfs_file_fsync() and nfs_file_fsync_commit() call, nfs_commit_note_sent(),
 * nfs_fsync_pass_begin(), nfs_fsync_dsync_applies() and
 * nfs_fsync_commit_counted(): a pass is pass_begin, then zero or more COMMITs
 * noted, then the decision. The call sites and the wire count (one COMMIT per
 * fsync, also on one fd after DATA_SYNC-only writes) are gated by the QA wire
 * check (nfs:nfs_initiate_commit), not by this suite.
 */
#include <kunit/test.h>
#include <linux/module.h>
#include <linux/nfs_fs.h>
#include <linux/nfs_xdr.h>

#include "internal.h"

struct fsync_fixture {
	struct nfs_open_context *ctx;
	struct nfs_commit_data *data;
};

/* The context and the commit data are large: heap, so the frame stays small. */
static struct fsync_fixture fixture(struct kunit *test, bool direct)
{
	struct fsync_fixture f = {
		.ctx = kunit_kzalloc(test, sizeof(*f.ctx), GFP_KERNEL),
		.data = kunit_kzalloc(test, sizeof(*f.data), GFP_KERNEL),
	};

	KUNIT_ASSERT_NOT_NULL(test, f.ctx);
	KUNIT_ASSERT_NOT_NULL(test, f.data);
	f.data->context = f.ctx;
	if (direct) {
		f.data->dreq = kunit_kzalloc(test, sizeof(*f.data->dreq), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, f.data->dreq);
	}
	return f;
}

/* (a) A whole-file COMMIT in the pass (unstable pages): wait for it, send no second. */
static void fsync_commit_in_pass_sends_no_second_test(struct kunit *test)
{
	struct fsync_fixture f = fixture(test, false);

	nfs_fsync_pass_begin(f.ctx);
	nfs_commit_note_sent(f.data);
	KUNIT_EXPECT_TRUE(test, nfs_fsync_dsync_applies(0, true));
	KUNIT_EXPECT_TRUE(test, nfs_fsync_commit_counted(f.ctx));
}

/* (b) Nothing committed in the pass (DATA_SYNC direct writes only): metadata COMMIT. */
static void fsync_no_pending_pages_sends_metadata_commit_test(struct kunit *test)
{
	struct fsync_fixture f = fixture(test, false);

	nfs_fsync_pass_begin(f.ctx);
	KUNIT_EXPECT_TRUE(test, nfs_fsync_dsync_applies(0, true));
	KUNIT_EXPECT_FALSE(test, nfs_fsync_commit_counted(f.ctx));
	/* Without the dsync policy there is no metadata COMMIT at all. */
	KUNIT_EXPECT_FALSE(test, nfs_fsync_dsync_applies(0, false));
}

/* (c) A COMMIT sent before the pass began is not counted. */
static void fsync_stale_commit_is_not_counted_test(struct kunit *test)
{
	struct fsync_fixture f = fixture(test, false);

	nfs_commit_note_sent(f.data);
	KUNIT_EXPECT_TRUE(test, test_bit(NFS_CONTEXT_COMMIT_SENT, &f.ctx->flags));
	nfs_fsync_pass_begin(f.ctx);
	KUNIT_EXPECT_FALSE(test, test_bit(NFS_CONTEXT_COMMIT_SENT, &f.ctx->flags));
	KUNIT_EXPECT_FALSE(test, nfs_fsync_commit_counted(f.ctx));
	KUNIT_EXPECT_TRUE(test, nfs_fsync_dsync_applies(0, true));
}

/* (d) A direct-I/O COMMIT never sets the bit. */
static void fsync_dreq_commit_is_never_counted_test(struct kunit *test)
{
	struct fsync_fixture f = fixture(test, true);

	nfs_fsync_pass_begin(f.ctx);
	nfs_commit_note_sent(f.data);
	KUNIT_EXPECT_FALSE(test, test_bit(NFS_CONTEXT_COMMIT_SENT, &f.ctx->flags));
	KUNIT_EXPECT_FALSE(test, nfs_fsync_commit_counted(f.ctx));
	KUNIT_EXPECT_TRUE(test, nfs_fsync_dsync_applies(0, true));
}

/* (e) fdatasync owes no metadata COMMIT, with or without a counted COMMIT. */
static void fdatasync_sends_no_metadata_commit_test(struct kunit *test)
{
	struct fsync_fixture f = fixture(test, false);

	nfs_fsync_pass_begin(f.ctx);
	KUNIT_EXPECT_FALSE(test, nfs_fsync_dsync_applies(1, true));
	nfs_commit_note_sent(f.data);
	KUNIT_EXPECT_FALSE(test, nfs_fsync_dsync_applies(1, true));
}

/* The bit shares nfs_open_context.flags with the public bits and leaves them alone. */
static void fsync_bit_leaves_public_context_bits_test(struct kunit *test)
{
	struct fsync_fixture f = fixture(test, false);

	f.ctx->flags = BIT(NFS_CONTEXT_BAD) | BIT(NFS_CONTEXT_FILE_OPEN) |
		       BIT(NFS_CONTEXT_O_DIRECT);
	nfs_commit_note_sent(f.data);
	nfs_fsync_pass_begin(f.ctx);
	KUNIT_EXPECT_EQ(test, f.ctx->flags,
			BIT(NFS_CONTEXT_BAD) | BIT(NFS_CONTEXT_FILE_OPEN) |
			BIT(NFS_CONTEXT_O_DIRECT));
	KUNIT_EXPECT_GT(test, NFS_CONTEXT_COMMIT_SENT, NFS_CONTEXT_O_DIRECT);
}

static struct kunit_case nfs_fsync_commit_cases[] = {
	KUNIT_CASE(fsync_commit_in_pass_sends_no_second_test),
	KUNIT_CASE(fsync_no_pending_pages_sends_metadata_commit_test),
	KUNIT_CASE(fsync_stale_commit_is_not_counted_test),
	KUNIT_CASE(fsync_dreq_commit_is_never_counted_test),
	KUNIT_CASE(fdatasync_sends_no_metadata_commit_test),
	KUNIT_CASE(fsync_bit_leaves_public_context_bits_test),
	{}
};

static struct kunit_suite nfs_fsync_commit_suite = {
	.name = "nfs-fsync-commit",
	.test_cases = nfs_fsync_commit_cases,
};

kunit_test_suite(nfs_fsync_commit_suite);

MODULE_DESCRIPTION("KUnit tests: COMMIT count of an NFS fsync");
MODULE_LICENSE("GPL");
