// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests: I/O on a pNFS server never opts in to RPC_TASK_INLINE_OK.
 */
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/module.h>
#include <linux/nfs_fs.h>
#include <linux/nfs_page.h>
#include <linux/sunrpc/clnt.h>
#include <linux/sunrpc/sched.h>
#include <net/net_namespace.h>

#include "internal.h"
#include "nfs.h"
#include "pnfs.h"

/* A rpc_clnt on a loopback TCP port nobody listens on; it never sends. */
static const struct rpc_procinfo n1_procs[1];
static unsigned int n1_counts[ARRAY_SIZE(n1_procs)];

static const struct rpc_version n1_version = {
	.number = 3,
	.nrprocs = ARRAY_SIZE(n1_procs),
	.procs = n1_procs,
	.counts = n1_counts,
};

static const struct rpc_version *n1_versions[] = {
	[3] = &n1_version,
};

static const struct rpc_program n1_program;
static struct rpc_stat n1_stats = {
	.program = &n1_program,
};

static const struct rpc_program n1_program = {
	.name = "kunit-ds-inline",
	.number = 0x20000999,
	.nrvers = ARRAY_SIZE(n1_versions),
	.version = n1_versions,
	.stats = &n1_stats,
};

static struct rpc_clnt *n1_clnt(struct kunit *test)
{
	struct sockaddr_in sin = {
		.sin_family = AF_INET,
		.sin_port = htons(9),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	struct rpc_create_args args = {
		.net = &init_net,
		.protocol = XPRT_TRANSPORT_TCP,
		.address = (struct sockaddr *)&sin,
		.addrsize = sizeof(sin),
		.servername = "kunit-ds-inline",
		.program = &n1_program,
		.version = 3,
		.authflavor = RPC_AUTH_NULL,
		.cred = current_cred(),
		.flags = RPC_CLNT_CREATE_NOPING | RPC_CLNT_CREATE_NONPRIVPORT,
	};
	struct rpc_clnt *clnt = rpc_create(&args);

	KUNIT_ASSERT_FALSE(test, IS_ERR(clnt));
	return clnt;
}

/*
 * I/O on a server with a layout driver never opts in to RPC_TASK_INLINE_OK,
 * whether it is submitted on a data server's client or on NFS_CLIENT(inode)
 * itself (an MDS read or write whose error handler can destroy the layout
 * and call nfs_commit_inode()).  The task's rpc_call_prepare reads the flags
 * it was run with and stops the task there with rpc_exit().
 */
static DECLARE_COMPLETION(n1_done);
static unsigned short n1_flags;

static void n1_prepare(struct rpc_task *task, void *calldata)
{
	n1_flags = task->tk_flags;
	rpc_exit(task, -EIO);
}

static void n1_count_stats(struct rpc_task *task, void *calldata)
{
}

static void n1_release(void *calldata)
{
	complete(&n1_done);
}

static const struct rpc_call_ops n1_call_ops = {
	.rpc_call_prepare = n1_prepare,
	.rpc_count_stats = n1_count_stats,
	.rpc_release = n1_release,
};

static void n1_commit_setup(struct nfs_commit_data *data,
			    struct rpc_message *msg, struct rpc_clnt **clnt)
{
}

static const struct nfs_rpc_ops n1_ops = {
	.version = 3,
	.commit_setup = n1_commit_setup,
};

static void n1_rw_initiate(struct nfs_pgio_header *hdr, struct rpc_message *msg,
			   const struct nfs_rpc_ops *rpc_ops,
			   struct rpc_task_setup *setup, int how)
{
}

static const struct nfs_rw_ops n1_rw_ops = {
	.rw_initiate = n1_rw_initiate,
};

/*
 * A layout driver for the "server has one" rows.  Nothing is called through
 * it: nfs_initiate_pgio() and nfs_initiate_commit() only test the pointer.
 */
static struct pnfs_layoutdriver_type n1_ld;

/* An inode of a fake superblock whose nfs_server uses @clnt, and @ld if set. */
static struct inode *n1_inode(struct kunit *test, struct rpc_clnt *clnt,
			      bool ld)
{
	struct nfs_server *server = kunit_kzalloc(test, sizeof(*server),
						  GFP_KERNEL);
	struct super_block *sb = kunit_kzalloc(test, sizeof(*sb), GFP_KERNEL);
	struct nfs_inode *nfsi = kunit_kzalloc(test, sizeof(*nfsi), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, server);
	KUNIT_ASSERT_NOT_NULL(test, sb);
	KUNIT_ASSERT_NOT_NULL(test, nfsi);
	server->client = clnt;
	if (ld)
		server->pnfs_curr_ld = &n1_ld;
	sb->s_fs_info = server;
	nfsi->vfs_inode.i_sb = sb;
	nfsi->vfs_inode.i_mapping = &nfsi->vfs_inode.i_data;
	init_rwsem(&nfsi->vfs_inode.i_data.invalidate_lock);
	return &nfsi->vfs_inode;
}

/* Run one pgio or commit on @clnt for @inode; the flags its task had. */
static unsigned short n1_run(struct kunit *test, struct inode *inode,
			     struct rpc_clnt *clnt, bool commit)
{
	struct nfs_commit_data *data;
	struct nfs_pgio_header *hdr;
	int ret;

	reinit_completion(&n1_done);
	n1_flags = 0;
	if (commit) {
		data = kunit_kzalloc(test, sizeof(*data), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, data);
		data->inode = inode;
		ret = nfs_initiate_commit(clnt, data, &n1_ops, &n1_call_ops,
					  0, 0, NULL);
	} else {
		hdr = kunit_kzalloc(test, sizeof(*hdr), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, hdr);
		hdr->inode = inode;
		hdr->rw_ops = &n1_rw_ops;
		ret = nfs_initiate_pgio(clnt, hdr, NULL, &n1_ops, &n1_call_ops,
					0, 0, NULL);
	}
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_GT(test, wait_for_completion_timeout(&n1_done, 30 * HZ), 0);
	return n1_flags;
}

static void n1_inline_test(struct kunit *test, bool commit)
{
	struct rpc_clnt *mds = n1_clnt(test);
	struct rpc_clnt *ds = n1_clnt(test);
	struct inode *pnfs = n1_inode(test, mds, true);
	struct inode *plain = n1_inode(test, mds, false);

	/* N1: a data server's client on a pNFS server: never inline */
	KUNIT_EXPECT_FALSE(test, n1_run(test, pnfs, ds, commit) &
				 RPC_TASK_INLINE_OK);
	/* N2: the MDS client on a server with a layout driver: never inline */
	KUNIT_EXPECT_FALSE(test, n1_run(test, pnfs, mds, commit) &
				 RPC_TASK_INLINE_OK);
	/* The control: the mount's own client, no layout driver, is eligible */
	KUNIT_EXPECT_TRUE(test, n1_run(test, plain, mds, commit) &
				RPC_TASK_INLINE_OK);
	rpc_shutdown_client(ds);
	rpc_shutdown_client(mds);
}

static void n1_pgio_ds_not_inline_test(struct kunit *test)
{
	if (!IS_ENABLED(CONFIG_PREEMPT_COUNT))
		kunit_skip(test, "rpc_inline_ok() needs CONFIG_PREEMPT_COUNT");
	n1_inline_test(test, false);
}

static void n1_commit_ds_not_inline_test(struct kunit *test)
{
	if (!IS_ENABLED(CONFIG_PREEMPT_COUNT))
		kunit_skip(test, "rpc_inline_ok() needs CONFIG_PREEMPT_COUNT");
	n1_inline_test(test, true);
}

static struct kunit_case n1_inline_cases[] = {
	KUNIT_CASE(n1_pgio_ds_not_inline_test),
	KUNIT_CASE(n1_commit_ds_not_inline_test),
	{}
};

static struct kunit_suite n1_inline_suite = {
	.name = "nfs-ds-no-inline",
	.test_cases = n1_inline_cases,
};

kunit_test_suite(n1_inline_suite);

MODULE_DESCRIPTION("KUnit tests: I/O on a server with a layout driver is never RPC_TASK_INLINE_OK");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
