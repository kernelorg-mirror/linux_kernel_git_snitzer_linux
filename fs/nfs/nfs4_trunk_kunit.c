// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for asynchronous NFSv4.1 session trunk discovery:
 * nfs4_trunk_add_async() and nfs4_trunk_work() in nfs4proc.c.
 *
 * Each case owns an nfs_client with one reference of its own.  The
 * per-address probe is redirected to a stub that blocks until the case
 * releases it, so a case decides when the work is in the middle of a probe.
 */
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/module.h>
#include <linux/nfs.h>
#include <linux/nfs_fs.h>
#include <linux/sched.h>
#include <linux/workqueue.h>
#include <net/net_namespace.h>

#include "internal.h"
#include "nfs4_fs.h"

/* Bound on every wait, so a failing case ends instead of hanging. */
#define TRUNK_TEST_WAIT		(10 * HZ)
#define TRUNK_TEST_NAMES	4
/* A port other than NFS_PORT, as from a second mount's port= option. */
#define TRUNK_TEST_PORT		(NFS_PORT + 1)

struct trunk_test {
	struct nfs_client	clp;
	struct kunit		*test;
	struct completion	entered;	/* a stub call started */
	struct completion	release;	/* stub calls may return */
	struct completion	freed;		/* free_client ran */
	unsigned int		calls;
	unsigned int		returned;
	char			names[TRUNK_TEST_NAMES][8];
	unsigned short		ports[TRUNK_TEST_NAMES];
};

static void trunk_test_free_client(struct nfs_client *clp)
{
	complete(&container_of(clp, struct trunk_test, clp)->freed);
}

static const struct nfs_rpc_ops trunk_test_ops = {
	.free_client	= trunk_test_free_client,
};

static void trunk_test_probe(struct nfs_client *clp, char *name,
			     unsigned int len, unsigned short port)
{
	struct trunk_test *t = container_of(clp, struct trunk_test, clp);

	if (t->calls < TRUNK_TEST_NAMES) {
		strscpy(t->names[t->calls], name);
		t->ports[t->calls] = port;
	}
	t->calls++;
	complete(&t->entered);
	wait_for_completion_timeout(&t->release, TRUNK_TEST_WAIT);
	t->returned++;
}

/* Runs nfs4_trunk_work() on a kworker that the stub redirect can see. */
static void trunk_test_work(struct work_struct *work)
{
	struct trunk_test *t = container_of(work, struct trunk_test,
					    clp.cl_trunk_work);

	current->kunit_test = t->test;
	nfs4_trunk_work(work);
	current->kunit_test = NULL;
}

static int trunk_test_init(struct kunit *test)
{
	struct trunk_test *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	struct nfs_client *clp;

	KUNIT_ASSERT_NOT_NULL(test, t);
	t->test = test;
	init_completion(&t->entered);
	init_completion(&t->release);
	init_completion(&t->freed);
	clp = &t->clp;
	refcount_set(&clp->cl_count, 1);
	clp->cl_net = &init_net;
	clp->rpc_ops = &trunk_test_ops;
	INIT_LIST_HEAD(&clp->cl_share_link);
	INIT_LIST_HEAD(&clp->cl_superblocks);
	INIT_WORK(&clp->cl_trunk_work, trunk_test_work);
	spin_lock_init(&clp->cl_trunk_lock);
	INIT_LIST_HEAD(&clp->cl_trunk_addrs);
	kunit_activate_static_stub(test, nfs4_trunk_probe, trunk_test_probe);
	test->priv = t;
	return 0;
}

static void trunk_add_port(struct trunk_test *t, const char *name,
			   unsigned short port)
{
	nfs4_trunk_add_async(&t->clp, name, strlen(name), port);
}

static void trunk_add(struct trunk_test *t, const char *name)
{
	trunk_add_port(t, name, NFS_PORT);
}

static bool trunk_entered(struct trunk_test *t)
{
	return wait_for_completion_timeout(&t->entered, TRUNK_TEST_WAIT);
}

static void trunk_finish(struct trunk_test *t)
{
	complete_all(&t->release);
	flush_work(&t->clp.cl_trunk_work);
}

static void trunk_test_exit(struct kunit *test)
{
	trunk_finish(test->priv);
}

/* The add returns while the probe it queued is still blocked. */
static void trunk_order_test(struct kunit *test)
{
	struct trunk_test *t = test->priv;

	trunk_add(t, "a");
	KUNIT_ASSERT_TRUE(test, trunk_entered(t));
	KUNIT_EXPECT_EQ(test, t->returned, 0);
	trunk_finish(t);
	KUNIT_EXPECT_EQ(test, t->returned, 1);
}

/* An address queued or being probed is not queued again. */
static void trunk_dedup_test(struct kunit *test)
{
	struct trunk_test *t = test->priv;

	trunk_add(t, "a");
	KUNIT_ASSERT_TRUE(test, trunk_entered(t));
	trunk_add(t, "a");
	trunk_add(t, "a");
	trunk_add(t, "b");
	trunk_add(t, "b");
	trunk_finish(t);
	KUNIT_ASSERT_EQ(test, t->calls, 2);
	KUNIT_EXPECT_STREQ(test, t->names[0], "a");
	KUNIT_EXPECT_STREQ(test, t->names[1], "b");
}

/* The work holds one reference while it has addresses, none after. */
static void trunk_reference_test(struct kunit *test)
{
	struct trunk_test *t = test->priv;

	trunk_add(t, "a");
	KUNIT_EXPECT_EQ(test, refcount_read(&t->clp.cl_count), 2);
	KUNIT_ASSERT_TRUE(test, trunk_entered(t));
	trunk_add(t, "b");
	KUNIT_EXPECT_EQ(test, refcount_read(&t->clp.cl_count), 2);
	trunk_finish(t);
	KUNIT_EXPECT_EQ(test, t->calls, 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&t->clp.cl_count), 1);

	/* Drained: the next add takes a new reference and queues the work. */
	reinit_completion(&t->entered);
	reinit_completion(&t->release);
	trunk_add(t, "a");
	KUNIT_EXPECT_EQ(test, refcount_read(&t->clp.cl_count), 2);
	KUNIT_ASSERT_TRUE(test, trunk_entered(t));
	trunk_finish(t);
	KUNIT_EXPECT_EQ(test, t->calls, 3);
	KUNIT_EXPECT_EQ(test, refcount_read(&t->clp.cl_count), 1);
}

/* The same address with another port is a separate entry. */
static void trunk_port_test(struct kunit *test)
{
	struct trunk_test *t = test->priv;

	trunk_add(t, "a");
	KUNIT_ASSERT_TRUE(test, trunk_entered(t));
	trunk_add_port(t, "a", TRUNK_TEST_PORT);
	trunk_finish(t);
	KUNIT_ASSERT_EQ(test, t->calls, 2);
	KUNIT_EXPECT_EQ(test, t->ports[0], NFS_PORT);
	KUNIT_EXPECT_EQ(test, t->ports[1], TRUNK_TEST_PORT);
}

/* With only the work's reference left, queued addresses are not probed. */
static void trunk_stop_test(struct kunit *test)
{
	struct trunk_test *t = test->priv;

	trunk_add(t, "a");
	KUNIT_ASSERT_TRUE(test, trunk_entered(t));
	trunk_add(t, "b");
	nfs_put_client(&t->clp);
	KUNIT_EXPECT_EQ(test, refcount_read(&t->clp.cl_count), 1);
	complete_all(&t->release);
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&t->freed,
							    TRUNK_TEST_WAIT));
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	KUNIT_EXPECT_TRUE(test, list_empty(&t->clp.cl_trunk_addrs));
}

static struct kunit_case trunk_test_cases[] = {
	KUNIT_CASE(trunk_order_test),
	KUNIT_CASE(trunk_dedup_test),
	KUNIT_CASE(trunk_reference_test),
	KUNIT_CASE(trunk_port_test),
	KUNIT_CASE(trunk_stop_test),
	{}
};

static struct kunit_suite trunk_test_suite = {
	.name		= "nfs4-trunk-discovery",
	.init		= trunk_test_init,
	.exit		= trunk_test_exit,
	.test_cases	= trunk_test_cases,
};

kunit_test_suite(trunk_test_suite);

MODULE_DESCRIPTION("KUnit tests for NFSv4.1 asynchronous trunk discovery");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
