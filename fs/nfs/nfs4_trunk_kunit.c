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

#include "nfs.h"
#include "internal.h"
#include "nfs4_fs.h"
#include "nfs4session.h"
#include "iostat.h"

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
			     unsigned int len, unsigned short port, bool mount)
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
	nfs4_trunk_add_async(&t->clp, name, strlen(name), port, false);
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

/*
 * Fixture F2: a loopback v4.1 client with a real rpc_clnt (NOPING) whose
 * extra addresses are added with rpc_clnt_add_xprt(..., NULL, NULL), so no
 * connection is made.  nfs4_trunk_setup() is a stub that admits or refuses.
 */
#define F2_PORT		9	/* discard */

static const struct nfs_rpc_ops f2_ops = { .version = 4 };
static struct nfs_subversion f2_mod = { .owner = THIS_MODULE, .rpc_ops = &f2_ops };
static const struct rpc_procinfo f2_procs[1];
static unsigned int f2_counts[ARRAY_SIZE(f2_procs)];
static const struct rpc_version f2_version = {
	.number = 4, .nrprocs = ARRAY_SIZE(f2_procs),
	.procs = f2_procs, .counts = f2_counts,
};
static const struct rpc_version *f2_versions[] = { [4] = &f2_version };
static const struct rpc_program f2_program;
static struct rpc_stat f2_stats = { .program = &f2_program };
static const struct rpc_program f2_program = {
	.name = "kunit-trunk", .number = 0x20000997,
	.nrvers = ARRAY_SIZE(f2_versions), .version = f2_versions,
	.stats = &f2_stats,
};

struct f2_state {
	struct kunit	*test;
	unsigned int	setup_calls;
	bool		admit;
	char		servername[4][20];
	unsigned int	loc_calls;
	bool		loc_delay_first;
	unsigned int	aa_calls;
	char		aa_name[20];
	unsigned short	aa_port;
	bool		aa_mount;
};
static struct f2_state *f2_cur;

static int f2_get_locations(struct nfs_server *server, struct nfs_fh *fh,
			    struct nfs4_fs_locations *loc, struct page *page,
			    const struct cred *cred)
{
	struct f2_state *st = f2_cur;

	st->loc_calls++;
	if (st->loc_delay_first && st->loc_calls == 1)
		return -NFS4ERR_DELAY;
	loc->nlocations = 0;
	return 0;
}

static const struct cred *f2_get_cred(struct nfs_client *clp)
{
	return get_cred(current_cred());
}

static const struct nfs4_mig_recovery_ops f2_mig_ops = {
	.get_locations = f2_get_locations,
};
static const struct nfs4_state_maintenance_ops f2_renew_ops = {
	.get_state_renewal_cred = f2_get_cred,
};
static const struct nfs4_minor_version_ops f2_mvops = {
	.state_renewal_ops = &f2_renew_ops,
	.mig_recovery_ops = &f2_mig_ops,
};

static void f2_add_async_stub(struct nfs_client *clp, const char *name,
			      unsigned int len, unsigned short port, bool mount)
{
	struct f2_state *st = f2_cur;

	if (!st->aa_calls) {
		strscpy(st->aa_name, name, min_t(size_t, len + 1, sizeof(st->aa_name)));
		st->aa_port = port;
		st->aa_mount = mount;
	}
	st->aa_calls++;
}

static void f2_free(void *data)
{
	nfs_free_client(data);
}

static void f2_work(struct work_struct *work)
{
	current->kunit_test = f2_cur->test;
	nfs4_trunk_work(work);
	current->kunit_test = NULL;
}

static int f2_setup_stub(struct nfs_client *clp, struct xprt_create *args,
			 struct rpc_add_xprt_test *rpcdata)
{
	struct f2_state *st = f2_cur;

	if (st->setup_calls < ARRAY_SIZE(st->servername))
		strscpy(st->servername[st->setup_calls], args->servername,
			sizeof(st->servername[0]));
	st->setup_calls++;
	if (!st->admit)
		return 0;
	rpc_clnt_add_xprt(clp->cl_rpcclient, args, NULL, NULL);
	return 1;
}

static void f2_addr_port(struct sockaddr_in *sin, unsigned int last, unsigned int port)
{
	memset(sin, 0, sizeof(*sin));
	sin->sin_family = AF_INET;
	sin->sin_port = htons(port);
	sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK + last - 1);
}

static void f2_addr(struct sockaddr_in *sin, unsigned int last)
{
	f2_addr_port(sin, last, F2_PORT);
}

/* Add 127.0.0.@last:@port to the switch without a connection. */
static void f2_add_addr_port(struct nfs_client *clp, unsigned int last,
			     unsigned int port)
{
	struct sockaddr_in sin;
	char name[20];
	struct xprt_create args = {
		.ident = XPRT_TRANSPORT_TCP, .net = &init_net,
		.dstaddr = (struct sockaddr *)&sin, .addrlen = sizeof(sin),
		.servername = name,
	};

	f2_addr_port(&sin, last, port);
	snprintf(name, sizeof(name), "127.0.0.%u", last);
	rpc_clnt_add_xprt(clp->cl_rpcclient, &args, NULL, NULL);
}

static void f2_add_addr(struct nfs_client *clp, unsigned int last)
{
	f2_add_addr_port(clp, last, F2_PORT);
}

static struct nfs_client *f2_client_at(struct kunit *test, unsigned int max_connect,
				       unsigned int minor, int proto,
				       unsigned int last)
{
	struct sockaddr_storage addr = { };
	struct nfs_client_initdata cl_init = {
		.hostname = "kunit-trunk", .addr = &addr,
		.addrlen = sizeof(struct sockaddr_in), .nfs_mod = &f2_mod,
		.proto = XPRT_TRANSPORT_TCP, .minorversion = minor,
		.max_connect = max_connect, .net = &init_net,
		.xprtsec = { .policy = RPC_XPRTSEC_NONE },
	};
	struct rpc_create_args args = {
		.net = &init_net, .protocol = XPRT_TRANSPORT_TCP, .nconnect = 1,
		.address = (struct sockaddr *)&addr,
		.addrsize = sizeof(struct sockaddr_in),
		.servername = "kunit-trunk", .program = &f2_program,
		.version = 4, .authflavor = RPC_AUTH_NULL, .cred = current_cred(),
		.flags = RPC_CLNT_CREATE_NOPING | RPC_CLNT_CREATE_NONPRIVPORT,
	};
	struct nfs_client *clp;
	struct rpc_clnt *clnt;

	f2_addr((struct sockaddr_in *)&addr, last);
	clp = nfs_alloc_client(&cl_init);
	KUNIT_ASSERT_FALSE(test, IS_ERR(clp));
	clnt = rpc_create(&args);
	if (IS_ERR(clnt))
		nfs_free_client(clp);
	KUNIT_ASSERT_FALSE(test, IS_ERR(clnt));
	clp->cl_rpcclient = clnt;
	clp->cl_mvops = &f2_mvops;
	clp->cl_max_connect = max_connect;	/* stored as given: 0 = unset */
	clp->cl_proto = proto;
	INIT_WORK(&clp->cl_trunk_work, f2_work);
	spin_lock_init(&clp->cl_trunk_lock);
	INIT_LIST_HEAD(&clp->cl_trunk_addrs);
	clp->cl_session = kunit_kzalloc(test, sizeof(*clp->cl_session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clp->cl_session);
	KUNIT_ASSERT_EQ(test, 0, kunit_add_action_or_reset(test, f2_free, clp));
	return clp;
}

static struct nfs_client *f2_client(struct kunit *test, unsigned int max_connect,
				    unsigned int minor, int proto)
{
	return f2_client_at(test, max_connect, minor, proto, 1);
}

static int f2_init(struct kunit *test)
{
	struct f2_state *st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, st);
	st->test = test;
	st->admit = true;
	f2_cur = st;
	kunit_activate_static_stub(test, nfs4_trunk_setup, f2_setup_stub);
	test->priv = st;
	return 0;
}

struct f2_tally {
	struct sockaddr_storage	addr[NFS_MAX_TRANSPORTS + 2];
	unsigned int		n;
};

static int f2_tally_one(struct rpc_clnt *clnt, struct rpc_xprt *xprt, void *data)
{
	struct f2_tally *t = data;
	unsigned int i;

	for (i = 0; i < t->n; i++)
		if (rpc_cmp_addr((struct sockaddr *)&t->addr[i],
				 (struct sockaddr *)&xprt->addr))
			return 0;
	if (t->n < ARRAY_SIZE(t->addr))
		memcpy(&t->addr[t->n++], &xprt->addr, sizeof(xprt->addr));
	return 0;
}

static unsigned int f2_naddrs(struct nfs_client *clp)
{
	struct f2_tally *t = kzalloc(sizeof(*t), GFP_KERNEL);
	unsigned int n;

	if (!t)
		return 0;
	rpc_clnt_iterate_for_each_xprt(clp->cl_rpcclient, f2_tally_one, t);
	n = t->n;
	kfree(t);
	return n;
}

/* What nfs_alloc_client() stores for @max_connect (0 = unset, not 1). */
static unsigned int f2_stored_max_connect(struct kunit *test, unsigned int max_connect)
{
	struct sockaddr_storage addr = { };
	struct nfs_client_initdata cl_init = {
		.hostname = "kunit-trunk", .addr = &addr,
		.addrlen = sizeof(struct sockaddr_in), .nfs_mod = &f2_mod,
		.proto = XPRT_TRANSPORT_TCP, .minorversion = 1,
		.max_connect = max_connect, .net = &init_net,
		.xprtsec = { .policy = RPC_XPRTSEC_NONE },
	};
	struct nfs_client *clp;
	unsigned int stored;

	f2_addr((struct sockaddr_in *)&addr, 1);
	clp = nfs_alloc_client(&cl_init);
	KUNIT_ASSERT_FALSE(test, IS_ERR(clp));
	stored = clp->cl_max_connect;
	nfs_free_client(clp);
	return stored;
}

/* 1: nfs_client_max_connect() default and explicit values. */
static void f2_max_connect_test(struct kunit *test)
{
	static const int protos[] = {
		XPRT_TRANSPORT_TCP, XPRT_TRANSPORT_TCP_TLS, XPRT_TRANSPORT_RDMA,
	};
	struct nfs_client *clp = kunit_kzalloc(test, sizeof(*clp), GFP_KERNEL);
	struct nfs_rpc_ops v3 = { .version = 3 };
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, clp);
	for (i = 0; i < ARRAY_SIZE(protos); i++) {
		clp->rpc_ops = &f2_ops;
		clp->cl_minorversion = 1;
		clp->cl_proto = protos[i];
		clp->cl_max_connect = 0;
		KUNIT_EXPECT_EQ(test, nfs_client_max_connect(clp),
				(unsigned int)NFS_MAX_TRANSPORTS);
	}
	clp->cl_minorversion = 0;			/* v4.0 */
	KUNIT_EXPECT_EQ(test, nfs_client_max_connect(clp), 1U);
	clp->rpc_ops = &v3;				/* v3 */
	KUNIT_EXPECT_EQ(test, nfs_client_max_connect(clp), 1U);
	clp->rpc_ops = &f2_ops;
	clp->cl_minorversion = 1;
	clp->cl_max_connect = 5;			/* explicit */
	KUNIT_EXPECT_EQ(test, nfs_client_max_connect(clp), 5U);
	clp->cl_max_connect = 0;			/* referral/migration copy */
	KUNIT_EXPECT_EQ(test, nfs_client_max_connect(clp),
			(unsigned int)NFS_MAX_TRANSPORTS);
	KUNIT_EXPECT_EQ(test, clp->cl_max_connect, 0U);	/* show line prints nothing */
	/* nfs_alloc_client() stores the mount's value as given */
	KUNIT_EXPECT_EQ(test, f2_stored_max_connect(test, 0), 0U);
	KUNIT_EXPECT_EQ(test, f2_stored_max_connect(test, 5), 5U);
}

/* 2: max_connect=2, primary plus A, B, C queued: 2 distinct addresses. */
static void f2_cap_test(struct kunit *test)
{
	struct nfs_client *clp = f2_client(test, 2, 1, XPRT_TRANSPORT_TCP);

	nfs4_trunk_add_async(clp, "127.0.0.2", 9, F2_PORT, false);
	nfs4_trunk_add_async(clp, "127.0.0.3", 9, F2_PORT, false);
	nfs4_trunk_add_async(clp, "127.0.0.4", 9, F2_PORT, false);
	flush_work(&clp->cl_trunk_work);
	KUNIT_EXPECT_EQ(test, f2_naddrs(clp), 2U);
}

/* 3: a default client admits a second address, max_connect=1 refuses it. */
static void f2_default_vs_one_test(struct kunit *test)
{
	struct nfs_client *dflt = f2_client(test, 0, 1, XPRT_TRANSPORT_TCP);
	struct nfs_client *one = f2_client(test, 1, 1, XPRT_TRANSPORT_TCP);
	struct sockaddr_in sin;

	f2_addr(&sin, 2);
	KUNIT_EXPECT_EQ(test, nfs_client_trunk_room(dflt, (struct sockaddr *)&sin), 0);
	KUNIT_EXPECT_EQ(test, nfs_client_trunk_room(one, (struct sockaddr *)&sin), -ENOSPC);
	KUNIT_EXPECT_EQ(test, f2_naddrs(one), 1U);
}

/* 4: an address already in the switch: -EEXIST, no setup call. */
static void f2_exists_test(struct kunit *test)
{
	struct f2_state *st = test->priv;
	struct nfs_client *clp = f2_client(test, 4, 1, XPRT_TRANSPORT_TCP);
	struct sockaddr_in sin;

	f2_add_addr(clp, 2);
	f2_addr(&sin, 2);
	KUNIT_EXPECT_EQ(test, nfs_client_trunk_room(clp, (struct sockaddr *)&sin), -EEXIST);
	nfs4_trunk_add_async(clp, "127.0.0.2", 9, F2_PORT, false);
	flush_work(&clp->cl_trunk_work);
	KUNIT_EXPECT_EQ(test, st->setup_calls, 0U);
	KUNIT_EXPECT_EQ(test, f2_naddrs(clp), 2U);
}

/* 5 (room part): 17 addresses, explicit cap 16: -ENOSPC. The grow tally
 * leg is nfs_grow_tally_full_test (localio_cpu_kunit.c).
 */
static void f2_saturation_test(struct kunit *test)
{
	struct nfs_client *clp = f2_client(test, NFS_MAX_TRANSPORTS, 1,
					   XPRT_TRANSPORT_TCP);
	struct sockaddr_in sin;
	unsigned int i;

	for (i = 2; i <= NFS_MAX_TRANSPORTS + 1; i++)
		f2_add_addr(clp, i);
	f2_addr(&sin, NFS_MAX_TRANSPORTS + 2);
	KUNIT_EXPECT_EQ(test, nfs_client_trunk_room(clp, (struct sockaddr *)&sin), -ENOSPC);
}

struct f2_cnt {
	struct sockaddr_storage	addr;
	unsigned int		n, total;
};

static int f2_cnt_one(struct rpc_clnt *clnt, struct rpc_xprt *xprt, void *data)
{
	struct f2_cnt *c = data;

	c->total++;
	if (rpc_cmp_addr((struct sockaddr *)&c->addr, (struct sockaddr *)&xprt->addr))
		c->n++;
	return 0;
}

/* Transports to 127.0.0.@last (@total false) or in the whole switch. */
static unsigned int f2_count(struct nfs_client *clp, unsigned int last, bool total)
{
	struct f2_cnt c = { };

	f2_addr((struct sockaddr_in *)&c.addr, last);
	rpc_clnt_iterate_for_each_xprt(clp->cl_rpcclient, f2_cnt_one, &c);
	return total ? c.total : c.n;
}

static void f2_fill(struct nfs_client *clp, unsigned int n)
{
	while (f2_count(clp, 1, true) < n)
		f2_add_addr(clp, 1);
}

/* Another port on the primary IP is an admitted address: max_connect=2 refuses
 * a third (review r2 M1).
 */
static void f2_port_alias_cap_test(struct kunit *test)
{
	struct nfs_client *clp = f2_client(test, 2, 1, XPRT_TRANSPORT_TCP);
	struct sockaddr_in sin;

	f2_addr_port(&sin, 1, F2_PORT + 1);
	KUNIT_EXPECT_EQ(test, nfs_client_trunk_room(clp, (struct sockaddr *)&sin), 0);
	f2_add_addr_port(clp, 1, F2_PORT + 1);
	f2_addr(&sin, 2);
	KUNIT_EXPECT_EQ(test, nfs_client_trunk_room(clp, (struct sockaddr *)&sin), -ENOSPC);
	KUNIT_EXPECT_EQ(test, f2_count(clp, 1, true), 2U);
}

/* Same, when cl_addr has port 0 and the transport is bound to F2_PORT (review r3 M1). */
static void f2_port0_alias_cap_test(struct kunit *test)
{
	struct nfs_client *clp = f2_client(test, 2, 1, XPRT_TRANSPORT_TCP);
	struct sockaddr_in sin;

	rpc_set_port((struct sockaddr *)&clp->cl_addr, 0);
	f2_addr_port(&sin, 1, F2_PORT + 1);
	KUNIT_EXPECT_EQ(test, nfs_client_trunk_room(clp, (struct sockaddr *)&sin), 0);
	f2_add_addr_port(clp, 1, F2_PORT + 1);
	f2_addr(&sin, 2);
	KUNIT_EXPECT_EQ(test, nfs_client_trunk_room(clp, (struct sockaddr *)&sin), -ENOSPC);
	KUNIT_EXPECT_EQ(test, f2_count(clp, 1, true), 2U);
}

static void f2_free_stats(void *data)
{
	struct nfs_server *server = data;

	nfs_free_iostats(server->io_stats);
}

static struct nfs_server *f2_server(struct kunit *test, struct nfs_client *clp,
				    unsigned int flags)
{
	struct nfs_server *server = kunit_kzalloc(test, sizeof(*server), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, server);
	server->nfs_client = clp;
	server->flags = flags;
	server->port = F2_PORT;
	server->io_stats = nfs_alloc_iostats();
	if (!server->io_stats)
		KUNIT_FAIL_AND_ABORT(test, "nfs_alloc_iostats() failed");
	KUNIT_ASSERT_EQ(test, 0, kunit_add_action_or_reset(test, f2_free_stats, server));
	return server;
}

/* 6: mount-time routing, one row per cl_proto. */
static void f2_mount_route_test(struct kunit *test)
{
	static const int protos[] = { XPRT_TRANSPORT_TCP, XPRT_TRANSPORT_TCP_TLS,
				      XPRT_TRANSPORT_RDMA };
	struct f2_state *st = test->priv;
	unsigned int i;

	kunit_activate_static_stub(test, nfs4_trunk_add_async, f2_add_async_stub);
	for (i = 0; i < ARRAY_SIZE(protos); i++) {
		struct nfs_client *old = f2_client(test, 2, 1, protos[i]);
		struct nfs_client *clp = f2_client_at(test, 0, 1, protos[i], 2);

		st->aa_calls = 0;
		nfs4_add_trunk(clp, old);
		KUNIT_EXPECT_EQ_MSG(test, st->aa_calls, 1, "proto row %u", i);
		KUNIT_EXPECT_STREQ(test, st->aa_name, "127.0.0.2");
		KUNIT_EXPECT_EQ(test, st->aa_port, F2_PORT);
		KUNIT_EXPECT_TRUE(test, st->aa_mount);
		KUNIT_EXPECT_EQ(test, f2_naddrs(old), 1);

		set_bit(NFS_CS_PNFS, &clp->cl_flags);
		st->aa_calls = 0;
		nfs4_add_trunk(clp, old);
		KUNIT_EXPECT_EQ_MSG(test, st->aa_calls, 0, "pnfs row %u", i);
	}
}

/* 7: mount-time on a default old: sp4 gate and explicit max_connect=1. */
static void f2_mount_default_test(struct kunit *test)
{
	struct f2_state *st = test->priv;
	struct nfs_client *old, *clp;

	old = f2_client(test, 0, 1, XPRT_TRANSPORT_TCP);
	clp = f2_client_at(test, 0, 1, XPRT_TRANSPORT_TCP, 2);
	old->cl_sp4_flags = 1;
	nfs4_add_trunk(clp, old);
	flush_work(&old->cl_trunk_work);
	KUNIT_EXPECT_EQ_MSG(test, st->setup_calls, 1, "sp4 != 0 queues");
	KUNIT_EXPECT_EQ_MSG(test, f2_naddrs(old), 2, "sp4 != 0 admits");

	old = f2_client(test, 0, 1, XPRT_TRANSPORT_TCP);
	clp = f2_client_at(test, 0, 1, XPRT_TRANSPORT_TCP, 3);
	st->setup_calls = 0;
	nfs4_add_trunk(clp, old);
	flush_work(&old->cl_trunk_work);
	KUNIT_EXPECT_EQ_MSG(test, st->setup_calls, 0, "sp4 = 0 queues nothing");
	KUNIT_EXPECT_EQ_MSG(test, f2_naddrs(old), 1, "sp4 = 0 adds nothing");

	old = f2_client(test, 1, 1, XPRT_TRANSPORT_TCP);
	clp = f2_client_at(test, 0, 1, XPRT_TRANSPORT_TCP, 4);
	old->cl_sp4_flags = 1;
	st->setup_calls = 0;
	nfs4_add_trunk(clp, old);
	flush_work(&old->cl_trunk_work);
	KUNIT_EXPECT_EQ_MSG(test, st->setup_calls, 0,
			    "max_connect=1: room -ENOSPC refuses before setup (design 5.2)");
	KUNIT_EXPECT_EQ_MSG(test, f2_naddrs(old), 1, "max_connect=1 refuses");
}

/* 8: one mount-time add and two discovery adds against max_connect=2. */
static void f2_mount_plus_discovery_test(struct kunit *test)
{
	struct nfs_client *old = f2_client(test, 2, 1, XPRT_TRANSPORT_TCP);
	struct nfs_client *clp = f2_client_at(test, 0, 1, XPRT_TRANSPORT_TCP, 2);

	nfs4_add_trunk(clp, old);
	nfs4_trunk_add_async(old, "127.0.0.5", 9, F2_PORT, false);
	nfs4_trunk_add_async(old, "127.0.0.6", 9, F2_PORT, false);
	flush_work(&old->cl_trunk_work);
	KUNIT_EXPECT_EQ(test, f2_naddrs(old), 2);
}

/* 9: nconnect extras. */
static void f2_nconnect_extras_test(struct kunit *test)
{
	struct f2_state *st = test->priv;
	struct nfs_client *old;

	old = f2_client(test, 0, 1, XPRT_TRANSPORT_TCP);
	old->cl_nconnect = 4;
	nfs4_trunk_add_async(old, "127.0.0.2", 9, F2_PORT, false);
	flush_work(&old->cl_trunk_work);
	KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 2, false), 4, "(a)");

	st->admit = false;
	old = f2_client(test, 0, 1, XPRT_TRANSPORT_TCP);
	old->cl_nconnect = 4;
	nfs4_trunk_add_async(old, "127.0.0.2", 9, F2_PORT, false);
	flush_work(&old->cl_trunk_work);
	KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 2, false), 0, "(b)");

	st->admit = true;
	old = f2_client(test, 2, 1, XPRT_TRANSPORT_TCP);
	old->cl_nconnect = 4;
	nfs4_trunk_add_async(old, "127.0.0.2", 9, F2_PORT, false);
	flush_work(&old->cl_trunk_work);
	KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 2, false), 4, "(c)");

	old = f2_client(test, 0, 1, XPRT_TRANSPORT_TCP);
	old->cl_nconnect = 16;
	f2_fill(old, NFS_MAX_CONNECTIONS - 8);
	nfs4_trunk_add_async(old, "127.0.0.2", 9, F2_PORT, false);
	flush_work(&old->cl_trunk_work);
	KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 2, false), 0, "(d) refused");
	KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 1, true), NFS_MAX_CONNECTIONS - 8,
			    "(d) refused total");

	old = f2_client(test, 0, 1, XPRT_TRANSPORT_TCP);
	old->cl_nconnect = 16;
	f2_fill(old, NFS_MAX_CONNECTIONS - 16);
	nfs4_trunk_add_async(old, "127.0.0.2", 9, F2_PORT, false);
	flush_work(&old->cl_trunk_work);
	KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 2, false), 16, "(d) admitted");
	KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 1, true), NFS_MAX_CONNECTIONS,
			    "(d) admitted total");
}

/* 18: mount-time and discovery adds together, TLS and RDMA fields, plus the total leg. */
static void f2_mount_discovery_order_test(struct kunit *test)
{
	static const int protos[] = { XPRT_TRANSPORT_TCP_TLS, XPRT_TRANSPORT_RDMA };
	struct f2_state *st = test->priv;
	struct nfs_client *old, *clp;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(protos); i++) {
		/* Leg A: mount-time first */
		st->setup_calls = 0;
		old = f2_client(test, 2, 1, protos[i]);
		old->cl_nconnect = 4;
		clp = f2_client_at(test, 0, 1, protos[i], 2);
		nfs4_add_trunk(clp, old);
		nfs4_trunk_add_async(old, "127.0.0.5", 9, F2_PORT, false);
		nfs4_trunk_add_async(old, "127.0.0.6", 9, F2_PORT, false);
		flush_work(&old->cl_trunk_work);
		KUNIT_EXPECT_EQ_MSG(test, f2_naddrs(old), 2, "A naddrs row %u", i);
		KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 2, false), 4, "A holds row %u", i);
		KUNIT_EXPECT_EQ_MSG(test, st->setup_calls, 1, "A calls row %u", i);
		KUNIT_EXPECT_STREQ_MSG(test, st->servername[0], "kunit-trunk", "A name row %u", i);
		KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 5, false) + f2_count(old, 6, false), 0,
				    "A no discovery row %u", i);

		/* Leg B: discovery first, fresh client */
		st->setup_calls = 0;
		old = f2_client(test, 2, 1, protos[i]);
		old->cl_nconnect = 4;
		nfs4_trunk_add_async(old, "127.0.0.5", 9, F2_PORT, false);
		clp = f2_client_at(test, 0, 1, protos[i], 2);
		nfs4_add_trunk(clp, old);
		clp = f2_client_at(test, 0, 1, protos[i], 3);
		nfs4_add_trunk(clp, old);
		flush_work(&old->cl_trunk_work);
		KUNIT_EXPECT_EQ_MSG(test, f2_naddrs(old), 2, "B naddrs row %u", i);
		KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 5, false), 4, "B holds row %u", i);
		KUNIT_EXPECT_EQ_MSG(test, st->setup_calls, 1, "B calls row %u", i);
		KUNIT_EXPECT_STREQ_MSG(test, st->servername[0], "127.0.0.5", "B name row %u", i);
		KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 2, false) + f2_count(old, 3, false), 0,
				    "B no mount row %u", i);

		/* Total leg: admitted side, then refused side */
		st->setup_calls = 0;
		old = f2_client(test, 0, 1, protos[i]);
		old->cl_sp4_flags = 1;
		old->cl_nconnect = 16;
		f2_fill(old, NFS_MAX_CONNECTIONS - 16);
		clp = f2_client_at(test, 0, 1, protos[i], 2);
		nfs4_add_trunk(clp, old);
		flush_work(&old->cl_trunk_work);
		KUNIT_EXPECT_EQ_MSG(test, st->setup_calls, 1, "total admitted calls row %u", i);
		KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 2, false), 16, "total holds row %u", i);
		KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 1, true), NFS_MAX_CONNECTIONS,
				    "total switch row %u", i);

		st->setup_calls = 0;
		old = f2_client(test, 0, 1, protos[i]);
		old->cl_sp4_flags = 1;
		old->cl_nconnect = 16;
		f2_fill(old, NFS_MAX_CONNECTIONS - 8);
		clp = f2_client_at(test, 0, 1, protos[i], 2);
		nfs4_add_trunk(clp, old);
		flush_work(&old->cl_trunk_work);
		KUNIT_EXPECT_EQ_MSG(test, st->setup_calls, 0, "total refused calls row %u", i);
		KUNIT_EXPECT_EQ_MSG(test, f2_count(old, 1, true), NFS_MAX_CONNECTIONS - 8,
				    "total refused switch row %u", i);
	}
}

/* 10: discovery makes one attempt. */
static void f2_discover_one_attempt_test(struct kunit *test)
{
	struct f2_state *st = test->priv;
	struct nfs_client *old = f2_client(test, 0, 1, XPRT_TRANSPORT_TCP);
	struct nfs_server *server = f2_server(test, old, NFS_MOUNT_TRUNK_DISCOVERY);
	struct nfs_fh fh = { };
	unsigned long start = jiffies;

	st->loc_delay_first = true;
	nfs4_discover_trunking(server, &fh);
	KUNIT_EXPECT_EQ(test, st->loc_calls, 1);
	KUNIT_EXPECT_LT(test, jiffies - start, HZ / 20);
}

/* 11: SP4 gate. */
static void f2_discover_sp4_test(struct kunit *test)
{
	struct f2_state *st = test->priv;
	struct nfs_client *old = f2_client(test, 0, 1, XPRT_TRANSPORT_TCP);
	struct nfs_server *server;
	struct nfs_fh fh = { };

	server = f2_server(test, old, NFS_MOUNT_TRUNK_DISCOVERY |
				      NFS_MOUNT_TRUNK_DISCOVERY_DEFAULT);
	nfs4_discover_trunking(server, &fh);
	KUNIT_EXPECT_EQ_MSG(test, st->loc_calls, 0, "DEFAULT, sp4 = 0");
	old->cl_sp4_flags = 1;
	nfs4_discover_trunking(server, &fh);
	KUNIT_EXPECT_EQ_MSG(test, st->loc_calls, 1, "DEFAULT, sp4 != 0");
	old->cl_sp4_flags = 0;
	server->flags = NFS_MOUNT_TRUNK_DISCOVERY;
	nfs4_discover_trunking(server, &fh);
	KUNIT_EXPECT_EQ_MSG(test, st->loc_calls, 2, "explicit, sp4 = 0");
}

/* 12: /proc/mounts of a default v4.1 mount shows no max_connect= or nconnect=. */
static void f2_show_default_test(struct kunit *test)
{
	struct nfs_client *clp = f2_client(test, 0, 1, XPRT_TRANSPORT_TCP);
	struct nfs_server *server = f2_server(test, clp, 0);
	struct super_block *sb = kunit_kzalloc(test, sizeof(*sb), GFP_KERNEL);
	struct dentry *root = kunit_kzalloc(test, sizeof(*root), GFP_KERNEL);
	struct seq_file m = { .size = PAGE_SIZE };

	KUNIT_ASSERT_NOT_NULL(test, sb);
	KUNIT_ASSERT_NOT_NULL(test, root);
	m.buf = kunit_kzalloc(test, m.size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, m.buf);
	server->client = clp->cl_rpcclient;
	sb->s_fs_info = server;
	root->d_sb = sb;
	KUNIT_ASSERT_EQ(test, nfs_show_options(&m, root), 0);
	KUNIT_ASSERT_LT(test, m.count, m.size);
	KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(m.buf, ",vers=4.1"), "%s", m.buf);
	KUNIT_EXPECT_NULL_MSG(test, strstr(m.buf, "max_connect="), "%s", m.buf);
	KUNIT_EXPECT_NULL_MSG(test, strstr(m.buf, "nconnect="), "%s", m.buf);
}

static struct kunit_case f2_cases[] = {
	KUNIT_CASE(f2_max_connect_test),
	KUNIT_CASE(f2_cap_test),
	KUNIT_CASE(f2_default_vs_one_test),
	KUNIT_CASE(f2_exists_test),
	KUNIT_CASE(f2_saturation_test),
	KUNIT_CASE(f2_port_alias_cap_test),
	KUNIT_CASE(f2_port0_alias_cap_test),
	KUNIT_CASE(f2_mount_route_test),
	KUNIT_CASE(f2_mount_default_test),
	KUNIT_CASE(f2_mount_plus_discovery_test),
	KUNIT_CASE(f2_nconnect_extras_test),
	KUNIT_CASE(f2_discover_one_attempt_test),
	KUNIT_CASE(f2_discover_sp4_test),
	KUNIT_CASE(f2_show_default_test),
	KUNIT_CASE(f2_mount_discovery_order_test),
	{}
};

static struct kunit_suite f2_suite = {
	.name = "nfs4-trunk-cap",
	.init = f2_init,
	.test_cases = f2_cases,
};

kunit_test_suites(&trunk_test_suite, &f2_suite);

MODULE_DESCRIPTION("KUnit tests for NFSv4.1 asynchronous trunk discovery");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
