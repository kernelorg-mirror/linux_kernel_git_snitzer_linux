// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the delegated-timestamp push of an NFS fsync: under a write
 * delegation with delegated timestamps, fsync sends the cached mtime to the
 * server only when it differs from the last value pushed; fdatasync and a file
 * without that delegation never push.
 *
 * The suite drives the pure decision helper nfs_fsync_deleg_time_push() in
 * delegation.h. The call sites and the wire behavior (SETATTR on fsync) are
 * gated by the QA wire trace, not by this suite.
 */
#include <kunit/test.h>
#include <linux/module.h>
#include <linux/nfs_fs.h>
#include <linux/nfs_xdr.h>

#include "internal.h"
#include "delegation.h"

/* (a) Full fsync, time-delegated write, mtime not yet pushed: push. */
static void deleg_time_full_fsync_pushes_test(struct kunit *test)
{
	struct timespec64 mtime = { .tv_sec = 100, .tv_nsec = 5 };
	struct timespec64 pushed = { .tv_sec = 90, .tv_nsec = 5 };

	KUNIT_EXPECT_TRUE(test, nfs_fsync_deleg_time_push(false, true, &mtime, &pushed));
}

/* (b) fdatasync never pushes timestamps. */
static void deleg_time_fdatasync_does_not_push_test(struct kunit *test)
{
	struct timespec64 mtime = { .tv_sec = 100, .tv_nsec = 5 };
	struct timespec64 pushed = { .tv_sec = 90, .tv_nsec = 5 };

	KUNIT_EXPECT_FALSE(test, nfs_fsync_deleg_time_push(true, true, &mtime, &pushed));
}

/* (c) mtime already pushed: nothing to send. */
static void deleg_time_already_pushed_does_not_push_test(struct kunit *test)
{
	struct timespec64 mtime = { .tv_sec = 100, .tv_nsec = 5 };
	struct timespec64 pushed = mtime;

	KUNIT_EXPECT_FALSE(test, nfs_fsync_deleg_time_push(false, true, &mtime, &pushed));
}

/* (d) No write delegation with delegated timestamps: no push. */
static void deleg_time_no_delegation_does_not_push_test(struct kunit *test)
{
	struct timespec64 mtime = { .tv_sec = 100, .tv_nsec = 5 };
	struct timespec64 pushed = { .tv_sec = 90, .tv_nsec = 5 };

	KUNIT_EXPECT_FALSE(test, nfs_fsync_deleg_time_push(false, false, &mtime, &pushed));
}

/* (e) Record pushed = mtime: no push; mtime advanced by 1 ns: push again. */
static void deleg_time_push_then_advance_test(struct kunit *test)
{
	struct timespec64 mtime = { .tv_sec = 100, .tv_nsec = 5 };
	struct timespec64 pushed = { 0 };

	KUNIT_EXPECT_TRUE(test, nfs_fsync_deleg_time_push(false, true, &mtime, &pushed));
	pushed = mtime;
	KUNIT_EXPECT_FALSE(test, nfs_fsync_deleg_time_push(false, true, &mtime, &pushed));
	mtime.tv_nsec++;
	KUNIT_EXPECT_TRUE(test, nfs_fsync_deleg_time_push(false, true, &mtime, &pushed));
}

/* (f) Same seconds, different nanoseconds: push (no seconds-only compare). */
static void deleg_time_same_second_other_nsec_pushes_test(struct kunit *test)
{
	struct timespec64 mtime = { .tv_sec = 100, .tv_nsec = 999999999 };
	struct timespec64 pushed = { .tv_sec = 100, .tv_nsec = 0 };

	KUNIT_EXPECT_TRUE(test, nfs_fsync_deleg_time_push(false, true, &mtime, &pushed));
}

static struct kunit_case nfs_fsync_deleg_time_cases[] = {
	KUNIT_CASE(deleg_time_full_fsync_pushes_test),
	KUNIT_CASE(deleg_time_fdatasync_does_not_push_test),
	KUNIT_CASE(deleg_time_already_pushed_does_not_push_test),
	KUNIT_CASE(deleg_time_no_delegation_does_not_push_test),
	KUNIT_CASE(deleg_time_push_then_advance_test),
	KUNIT_CASE(deleg_time_same_second_other_nsec_pushes_test),
	{}
};

static struct kunit_suite nfs_fsync_deleg_time_suite = {
	.name = "nfs-fsync-deleg-time",
	.test_cases = nfs_fsync_deleg_time_cases,
};

kunit_test_suite(nfs_fsync_deleg_time_suite);

MODULE_DESCRIPTION("KUnit tests: delegated-timestamp push of an NFS fsync");
MODULE_LICENSE("GPL");
