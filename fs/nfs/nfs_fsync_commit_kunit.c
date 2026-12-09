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
 *
 * The FILE_SYNC cases drive nfs_fsync_metadata_commit(), the decision
 * nfs_file_fsync_commit() switches on, with the reply, send and completion
 * helpers nfs_writeback_done(), nfs_submit_commit() and
 * nfs_commit_release_pages() call: nfs_write_note_reply(),
 * nfs_commit_note_unstable_seq() and nfs_commit_note_done().  A full fsync
 * sends the page-less COMMIT only while a reply below FILE_SYNC is not
 * covered by a successful whole-file COMMIT sent after it; a fresh inode
 * (nfs_inode_init_unstable()) starts with one such reply.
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

/* One inode, two open files on it, a WRITE reply and two COMMITs. */
struct unstable_fixture {
	struct nfs_inode *nfsi;
	struct nfs_open_context *ctx[2];
	struct nfs_pgio_header *hdr;
	struct nfs_commit_data *data[2];
};

static struct unstable_fixture unstable_fixture(struct kunit *test)
{
	struct unstable_fixture f = {
		.nfsi = kunit_kzalloc(test, sizeof(*f.nfsi), GFP_KERNEL),
		.hdr = kunit_kzalloc(test, sizeof(*f.hdr), GFP_KERNEL),
	};
	int i;

	KUNIT_ASSERT_NOT_NULL(test, f.nfsi);
	KUNIT_ASSERT_NOT_NULL(test, f.hdr);
	/* As nfs_fhget() instantiates it: one reply of unknown history. */
	nfs_inode_init_unstable(f.nfsi);
	f.hdr->inode = &f.nfsi->vfs_inode;
	f.hdr->res.verf = &f.hdr->verf;
	for (i = 0; i < 2; i++) {
		f.ctx[i] = kunit_kzalloc(test, sizeof(*f.ctx[i]), GFP_KERNEL);
		f.data[i] = kunit_kzalloc(test, sizeof(*f.data[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, f.ctx[i]);
		KUNIT_ASSERT_NOT_NULL(test, f.data[i]);
		f.data[i]->inode = &f.nfsi->vfs_inode;
		f.data[i]->context = f.ctx[i];
	}
	return f;
}

/* A WRITE reply: what was asked for and what the server answered. */
static void reply(struct unstable_fixture *f, enum nfs3_stable_how asked,
		  enum nfs3_stable_how answered)
{
	f->hdr->args.stable = asked;
	f->hdr->verf.committed = answered;
	nfs_write_note_reply(f->hdr);
}

/* COMMIT i is sent (whole-file, not direct I/O). */
static void commit_sent(struct unstable_fixture *f, int i)
{
	nfs_commit_note_sent(f->data[i]);
	nfs_commit_note_unstable_seq(f->data[i]);
}

/* COMMIT i completes with status, and the verifiers matched or not. */
static void commit_done(struct unstable_fixture *f, int i, int status,
			bool mismatch)
{
	f->data[i]->task.tk_status = status;
	nfs_commit_note_done(f->data[i], mismatch);
}

/* A successful whole-file COMMIT through open file 0 covers all replies so far. */
static void settle(struct unstable_fixture *f)
{
	commit_sent(f, 0);
	commit_done(f, 0, 0, false);
}

/* The decision of a full fsync on open file i with the dsync policy on. */
static enum nfs_fsync_metadata_commit fsync_on(struct unstable_fixture *f,
					       int i)
{
	nfs_fsync_pass_begin(f->ctx[i]);
	return nfs_fsync_metadata_commit(0, true, f->ctx[i], f->nfsi);
}

/* (f) O_SYNC direct write: one FILE_SYNC reply, then a full fsync sends no COMMIT. */
static void fsync_after_file_sync_sends_none_test(struct kunit *test)
{
	struct unstable_fixture f = unstable_fixture(test);

	settle(&f);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_NONE);
	reply(&f, NFS_FILE_SYNC, NFS_FILE_SYNC);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_NONE);
}

/* (g) A DATA_SYNC or UNSTABLE reply: the full fsync sends one COMMIT. */
static void fsync_after_data_sync_sends_one_test(struct kunit *test)
{
	struct unstable_fixture f = unstable_fixture(test);

	settle(&f);
	reply(&f, NFS_DATA_SYNC, NFS_DATA_SYNC);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_SEND);
	commit_sent(&f, 0);
	commit_done(&f, 0, 0, false);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_NONE);

	reply(&f, NFS_UNSTABLE, NFS_UNSTABLE);
	/* A later FILE_SYNC reply does not cover the UNSTABLE one. */
	reply(&f, NFS_FILE_SYNC, NFS_FILE_SYNC);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_SEND);
	/* fdatasync and the policy off owe none. */
	KUNIT_EXPECT_EQ(test, nfs_fsync_metadata_commit(1, true, f.ctx[0], f.nfsi),
			NFS_FSYNC_METADATA_NONE);
	KUNIT_EXPECT_EQ(test, nfs_fsync_metadata_commit(0, false, f.ctx[0], f.nfsi),
			NFS_FSYNC_METADATA_NONE);
}

/* (h) Judged by the reply: FILE_SYNC to a DATA_SYNC request needs none, and the reverse one. */
static void fsync_judges_the_reply_not_the_request_test(struct kunit *test)
{
	struct unstable_fixture f = unstable_fixture(test);

	settle(&f);
	reply(&f, NFS_DATA_SYNC, NFS_FILE_SYNC);
	reply(&f, NFS_UNSTABLE, NFS_FILE_SYNC);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_NONE);
	reply(&f, NFS_FILE_SYNC, NFS_DATA_SYNC);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_SEND);
}

/* (i) A failed or mismatched COMMIT leaves the reply outstanding. */
static void fsync_failed_commit_keeps_the_mark_test(struct kunit *test)
{
	struct unstable_fixture f = unstable_fixture(test);

	settle(&f);
	reply(&f, NFS_DATA_SYNC, NFS_DATA_SYNC);
	commit_sent(&f, 0);
	commit_done(&f, 0, -EIO, false);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_SEND);
	commit_sent(&f, 1);
	commit_done(&f, 1, 0, true);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_SEND);
}

/* (j) A COMMIT sent before the reply, or a direct-I/O COMMIT, does not cover it. */
static void fsync_commit_before_the_reply_does_not_cover_it_test(struct kunit *test)
{
	struct unstable_fixture f = unstable_fixture(test);

	settle(&f);
	commit_sent(&f, 0);
	reply(&f, NFS_DATA_SYNC, NFS_DATA_SYNC);
	commit_done(&f, 0, 0, false);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_SEND);

	f.data[1]->dreq = kunit_kzalloc(test, sizeof(*f.data[1]->dreq), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f.data[1]->dreq);
	commit_sent(&f, 1);
	commit_done(&f, 1, 0, false);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_SEND);
}

/* (k) Two open files on one inode: a COMMIT from either covers both. */
static void fsync_two_files_share_the_mark_test(struct kunit *test)
{
	struct unstable_fixture f = unstable_fixture(test);

	settle(&f);
	reply(&f, NFS_DATA_SYNC, NFS_DATA_SYNC);
	/* The write was through file 0; an fsync on file 1 owes the COMMIT. */
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 1), NFS_FSYNC_METADATA_SEND);
	commit_sent(&f, 1);
	commit_done(&f, 1, 0, false);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_NONE);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 1), NFS_FSYNC_METADATA_NONE);
}

/* (l) Concurrent COMMITs complete out of order: each covers only what it read. */
static void fsync_concurrent_commits_cover_what_they_read_test(struct kunit *test)
{
	struct unstable_fixture f = unstable_fixture(test);

	settle(&f);
	/* COMMIT 0 covers reply 1, COMMIT 1 covers replies 1-2; 1 finishes first. */
	reply(&f, NFS_DATA_SYNC, NFS_DATA_SYNC);
	commit_sent(&f, 0);
	reply(&f, NFS_DATA_SYNC, NFS_DATA_SYNC);
	commit_sent(&f, 1);
	commit_done(&f, 1, 0, false);
	commit_done(&f, 0, 0, false);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_NONE);

	/* Now the later COMMIT fails and the earlier succeeds: reply 4 is open. */
	reply(&f, NFS_DATA_SYNC, NFS_DATA_SYNC);
	commit_sent(&f, 0);
	reply(&f, NFS_DATA_SYNC, NFS_DATA_SYNC);
	commit_sent(&f, 1);
	commit_done(&f, 1, -EIO, false);
	commit_done(&f, 0, 0, false);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 1), NFS_FSYNC_METADATA_SEND);
}

/* (m) A COMMIT already sent in the pass is waited for, not repeated. */
static void fsync_counted_commit_is_waited_for_test(struct kunit *test)
{
	struct unstable_fixture f = unstable_fixture(test);

	reply(&f, NFS_UNSTABLE, NFS_UNSTABLE);
	nfs_fsync_pass_begin(f.ctx[0]);
	commit_sent(&f, 0);
	KUNIT_EXPECT_EQ(test, nfs_fsync_metadata_commit(0, true, f.ctx[0], f.nfsi),
			NFS_FSYNC_METADATA_WAIT);
}

/* (n) A fresh inode owes one COMMIT (unknown history), none once it succeeded. */
static void fsync_fresh_inode_sends_one_test(struct kunit *test)
{
	struct unstable_fixture f = unstable_fixture(test);

	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_SEND);
	/* An O_SYNC direct write first: still owed, then covered. */
	reply(&f, NFS_FILE_SYNC, NFS_FILE_SYNC);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_SEND);
	commit_sent(&f, 0);
	commit_done(&f, 0, -EIO, false);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_SEND);
	commit_sent(&f, 0);
	commit_done(&f, 0, 0, false);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_NONE);
	reply(&f, NFS_FILE_SYNC, NFS_FILE_SYNC);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_NONE);
}

/* Both counters at v, one reply below FILE_SYNC, a COMMIT covers it. */
static void wrap_once(struct kunit *test, long v)
{
	struct unstable_fixture f = unstable_fixture(test);

	atomic_long_set(&f.nfsi->unstable_replies, v);
	atomic_long_set(&f.nfsi->unstable_committed, v);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_NONE);
	reply(&f, NFS_DATA_SYNC, NFS_DATA_SYNC);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_SEND);
	settle(&f);
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_NONE);

	/* Out of order across the next wrap point: the older one never wins. */
	atomic_long_set(&f.nfsi->unstable_replies, v);
	atomic_long_set(&f.nfsi->unstable_committed, v);
	commit_sent(&f, 0);
	reply(&f, NFS_DATA_SYNC, NFS_DATA_SYNC);
	commit_sent(&f, 1);
	commit_done(&f, 1, 0, false);
	commit_done(&f, 0, 0, false);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&f.nfsi->unstable_committed),
			atomic_long_read(&f.nfsi->unstable_replies));
	KUNIT_EXPECT_EQ(test, fsync_on(&f, 0), NFS_FSYNC_METADATA_NONE);
}

/*
 * (o) The counters wrap: LONG_MAX to LONG_MIN (a signed seq <= old misses
 * it) and ULONG_MAX to 0 (an unsigned one does).
 */
static void fsync_counters_wrap_test(struct kunit *test)
{
	wrap_once(test, LONG_MAX);
	wrap_once(test, -1L);
}

static struct kunit_case nfs_fsync_commit_cases[] = {
	KUNIT_CASE(fsync_commit_in_pass_sends_no_second_test),
	KUNIT_CASE(fsync_no_pending_pages_sends_metadata_commit_test),
	KUNIT_CASE(fsync_stale_commit_is_not_counted_test),
	KUNIT_CASE(fsync_dreq_commit_is_never_counted_test),
	KUNIT_CASE(fdatasync_sends_no_metadata_commit_test),
	KUNIT_CASE(fsync_bit_leaves_public_context_bits_test),
	KUNIT_CASE(fsync_after_file_sync_sends_none_test),
	KUNIT_CASE(fsync_after_data_sync_sends_one_test),
	KUNIT_CASE(fsync_judges_the_reply_not_the_request_test),
	KUNIT_CASE(fsync_failed_commit_keeps_the_mark_test),
	KUNIT_CASE(fsync_commit_before_the_reply_does_not_cover_it_test),
	KUNIT_CASE(fsync_two_files_share_the_mark_test),
	KUNIT_CASE(fsync_concurrent_commits_cover_what_they_read_test),
	KUNIT_CASE(fsync_counted_commit_is_waited_for_test),
	KUNIT_CASE(fsync_fresh_inode_sends_one_test),
	KUNIT_CASE(fsync_counters_wrap_test),
	{}
};

static struct kunit_suite nfs_fsync_commit_suite = {
	.name = "nfs-fsync-commit",
	.test_cases = nfs_fsync_commit_cases,
};

kunit_test_suite(nfs_fsync_commit_suite);

MODULE_DESCRIPTION("KUnit tests: COMMIT count of an NFS fsync");
MODULE_LICENSE("GPL");
