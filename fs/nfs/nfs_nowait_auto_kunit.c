// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the nfs.nowait_writable auto path choice: a writable NFSv3
 * or non-pNFS NFSv4 open under auto, like Y, gets FMODE_NOWAIT, and a NOWAIT
 * direct write on such a file is refused with -EAGAIN (io-wq) exactly while
 * LOCALIO may serve it; Y never refuses and N never sets FMODE_NOWAIT on a
 * writable open.  (e) pins nfs_nowait_write_capable() only; its callers (the
 * open sites and nfs_file_direct_write()) are covered by a live run.
 *
 * The suite calls the helpers of internal.h with a fabricated client, server
 * and open context, so LOCALIO is "enabled" and "disabled" by the two fields
 * nfs_localio_disable_client() clears (cl_uuid.net, nfl.nfs_uuid). The
 * localio_enabled parameter must be at its default (Y); writing it N does not
 * call nfs_localio_disable_client(), so it never clears nfl.nfs_uuid. The set and get
 * callbacks of the parameter in file.c are one-line wrappers of the parse
 * and name helpers tested here.
 */
#include <kunit/test.h>
#include <linux/module.h>
#include <linux/net_namespace.h>
#include <linux/nfs_fs.h>
#include <linux/nfs_fs_sb.h>

#include "internal.h"

struct nowait_fx {
	struct nfs_client clp;
	struct nfs_server server;
	struct nfs_open_context ctx;
};

static struct nowait_fx *fx_alloc(struct kunit *test)
{
	struct nowait_fx *fx = kunit_kzalloc(test, sizeof(*fx), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, fx);
	fx->server.nfs_client = &fx->clp;
	return fx;
}

static void fx_set_local(struct nowait_fx *fx, bool client_local, bool file_local)
{
	RCU_INIT_POINTER(fx->clp.cl_uuid.net, client_local ? &init_net : NULL);
	RCU_INIT_POINTER(fx->ctx.nfl.nfs_uuid, file_local ? (void *)fx : NULL);
}

/* What nfs_file_direct_write() decides for a NOWAIT write on @fx's file. */
static bool refused(struct nowait_fx *fx, bool opened_auto)
{
	if (opened_auto)
		set_bit(NFS_CONTEXT_NOWAIT_AUTO, &fx->ctx.flags);
	else
		clear_bit(NFS_CONTEXT_NOWAIT_AUTO, &fx->ctx.flags);
	return nfs_nowait_write_refuse_local(&fx->ctx, &fx->server);
}

/* (a) auto over RPC: FMODE_NOWAIT is set and the write is not refused. */
static void auto_rpc_stays_inline_test(struct kunit *test)
{
	struct nowait_fx *fx = fx_alloc(test);

	fx_set_local(fx, false, false);
	KUNIT_EXPECT_TRUE(test, nfs_nowait_open_sets_fmode(NFS_NOWAIT_WRITABLE_AUTO,
							   true, true));
	KUNIT_EXPECT_FALSE(test, refused(fx, true));
}

/* (b) auto over LOCALIO, by client or by the file's registration: -EAGAIN. */
static void auto_localio_punts_test(struct kunit *test)
{
	struct nowait_fx *fx = fx_alloc(test);

	fx_set_local(fx, true, false);
	KUNIT_EXPECT_TRUE(test, refused(fx, true));
	fx_set_local(fx, true, true);
	KUNIT_EXPECT_TRUE(test, refused(fx, true));
	fx_set_local(fx, false, true);
	KUNIT_EXPECT_TRUE(test, refused(fx, true));
}

/*
 * (c) one open file: the refusal follows nfs_localio_disable_client() (server
 * restart, net teardown) and re-registration.
 */
static void auto_follows_localio_per_write_test(struct kunit *test)
{
	struct nowait_fx *fx = fx_alloc(test);

	fx_set_local(fx, false, false);
	KUNIT_EXPECT_FALSE(test, refused(fx, true));
	fx_set_local(fx, true, true);
	KUNIT_EXPECT_TRUE(test, refused(fx, true));
	/* nfs_localio_disable_client() (not localio_enabled=N): net and the file's nfs_uuid cleared. */
	fx_set_local(fx, false, false);
	KUNIT_EXPECT_FALSE(test, refused(fx, true));
	fx_set_local(fx, true, true);
	KUNIT_EXPECT_TRUE(test, refused(fx, true));
}

/* (d) Y: FMODE_NOWAIT on writable v3, never refused. N: no FMODE_NOWAIT. */
static void y_and_n_keep_their_meaning_test(struct kunit *test)
{
	struct nowait_fx *fx = fx_alloc(test);
	int mode;

	/* Y and N opens do not carry the auto bit, so the write path never refuses. */
	fx_set_local(fx, true, true);
	KUNIT_EXPECT_FALSE(test, refused(fx, false));
	fx_set_local(fx, false, false);
	KUNIT_EXPECT_FALSE(test, refused(fx, false));

	for (mode = NFS_NOWAIT_WRITABLE_N; mode <= NFS_NOWAIT_WRITABLE_AUTO; mode++) {
		bool on = mode != NFS_NOWAIT_WRITABLE_N;

		KUNIT_EXPECT_EQ(test, nfs_nowait_open_sets_fmode(mode, true, true), on);
		/* A server that cannot take NOWAIT writes: no; read-only opens always are. */
		KUNIT_EXPECT_FALSE(test, nfs_nowait_open_sets_fmode(mode, false, true));
		KUNIT_EXPECT_TRUE(test, nfs_nowait_open_sets_fmode(mode, true, false));
		KUNIT_EXPECT_TRUE(test, nfs_nowait_open_sets_fmode(mode, false, false));
	}
}

/*
 * (e) Which servers take NOWAIT direct writes: NFSv3 and NFSv4 without a
 * layout driver; never NFSv2 or pNFS, whose writes io_uring sends to io-wq.
 */
static void write_capable_by_version_test(struct kunit *test)
{
	struct nowait_fx *fx = fx_alloc(test);

	KUNIT_EXPECT_TRUE(test, nfs_nowait_write_capable(&fx->server, 3));
	KUNIT_EXPECT_FALSE(test, nfs_nowait_write_capable(&fx->server, 2));
	KUNIT_EXPECT_EQ(test, nfs_nowait_write_capable(&fx->server, 4),
			IS_ENABLED(CONFIG_NFS_V4));
	/* A writable NFSv4 open under Y or auto now gets FMODE_NOWAIT. */
	KUNIT_EXPECT_EQ(test, nfs_nowait_open_sets_fmode(NFS_NOWAIT_WRITABLE_Y,
			nfs_nowait_write_capable(&fx->server, 4), true),
			IS_ENABLED(CONFIG_NFS_V4));
#if IS_ENABLED(CONFIG_NFS_V4)
	fx->server.pnfs_curr_ld = (struct pnfs_layoutdriver_type *)fx;
	KUNIT_EXPECT_FALSE(test, nfs_nowait_write_capable(&fx->server, 4));
	KUNIT_EXPECT_TRUE(test, nfs_nowait_write_capable(&fx->server, 3));
	KUNIT_EXPECT_FALSE(test, nfs_nowait_open_sets_fmode(NFS_NOWAIT_WRITABLE_Y,
			nfs_nowait_write_capable(&fx->server, 4), true));
#endif
}

/* (f) auto, Y/y/1, N/n/0 and a bare name parse; anything else is -EINVAL. */
static void parameter_parse_and_print_test(struct kunit *test)
{
	static const struct { const char *val; int mode; } good[] = {
		{ "auto", NFS_NOWAIT_WRITABLE_AUTO }, { "auto\n", NFS_NOWAIT_WRITABLE_AUTO },
		{ "Y", NFS_NOWAIT_WRITABLE_Y }, { "y", NFS_NOWAIT_WRITABLE_Y },
		{ "1", NFS_NOWAIT_WRITABLE_Y }, { "Y\n", NFS_NOWAIT_WRITABLE_Y },
		{ NULL, NFS_NOWAIT_WRITABLE_Y },
		{ "N", NFS_NOWAIT_WRITABLE_N }, { "n", NFS_NOWAIT_WRITABLE_N },
		{ "0", NFS_NOWAIT_WRITABLE_N }, { "N\n", NFS_NOWAIT_WRITABLE_N },
	};
	static const char *const junk[] = { "", "2", "Auto", "autox", "-1", "a", "x" };
	int i, mode;

	for (i = 0; i < ARRAY_SIZE(good); i++) {
		mode = -1;
		KUNIT_EXPECT_EQ(test, nfs_nowait_writable_parse(good[i].val, &mode), 0);
		KUNIT_EXPECT_EQ(test, mode, good[i].mode);
	}
	for (i = 0; i < ARRAY_SIZE(junk); i++) {
		mode = NFS_NOWAIT_WRITABLE_N;
		KUNIT_EXPECT_EQ(test, nfs_nowait_writable_parse(junk[i], &mode), -EINVAL);
		KUNIT_EXPECT_EQ(test, mode, NFS_NOWAIT_WRITABLE_N);
	}
	KUNIT_EXPECT_STREQ(test, nfs_nowait_writable_name(NFS_NOWAIT_WRITABLE_AUTO), "auto");
	KUNIT_EXPECT_STREQ(test, nfs_nowait_writable_name(NFS_NOWAIT_WRITABLE_Y), "Y");
	KUNIT_EXPECT_STREQ(test, nfs_nowait_writable_name(NFS_NOWAIT_WRITABLE_N), "N");
}

static struct kunit_case nfs_nowait_auto_cases[] = {
	KUNIT_CASE(auto_rpc_stays_inline_test),
	KUNIT_CASE(auto_localio_punts_test),
	KUNIT_CASE(auto_follows_localio_per_write_test),
	KUNIT_CASE(y_and_n_keep_their_meaning_test),
	KUNIT_CASE(write_capable_by_version_test),
	KUNIT_CASE(parameter_parse_and_print_test),
	{}
};

static struct kunit_suite nfs_nowait_auto_suite = {
	.name = "nfs-nowait-auto",
	.test_cases = nfs_nowait_auto_cases,
};

kunit_test_suite(nfs_nowait_auto_suite);

MODULE_DESCRIPTION("KUnit tests: nfs.nowait_writable auto path choice");
MODULE_LICENSE("GPL");
