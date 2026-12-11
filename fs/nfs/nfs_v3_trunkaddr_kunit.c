// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the NFSv3 trunkaddr= address set:
 *  (a) the parse of trunkaddr= and nfs_validate_trunk_addrs(): NFSv3 over TCP
 *      only, one address family, no address twice or repeating addr=, nconnect
 *      not below the set size, an unset nconnect becoming one per address, the
 *      cap on the set;
 *  (b) the server address of each transport (nfs_trunk_member()): the spread
 *      of nconnect over the set and the index of each address;
 *  (c) the order and stepping of the MOUNT loop in nfs_request_mount(), with
 *      nfs_mount() stubbed: which errnos step to the next address, a MOUNT
 *      status being final, the address that answered becoming address 0, and
 *      the timeout and retries of each try;
 *  (d) which nfs_client an address set may share (nfs_trunk_same_set() and
 *      nfs_client_addr_match());
 *  (e) a remount may not change the set (nfs_compare_remount_data()).
 * No server, no network: addresses are literals and nothing connects.
 */
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/fs_context.h>
#include <linux/module.h>
#include <linux/nfs_fs.h>
#include <linux/nfs_mount.h>
#include <linux/sunrpc/addr.h>

#include "internal.h"

static void put_fc_action(void *fc)
{
	put_fs_context(fc);
}

static struct nfs_fs_context *ctx_of(struct fs_context *fc)
{
	return fc->fs_private;
}

/* A real nfs fs_context (nfs_init_fs_context), NFSv3, TCP, addr= parsed. */
static struct fs_context *new_fc(struct kunit *test, const char *addr)
{
	struct fs_context *fc = fs_context_for_mount(&nfs_fs_type, 0);

	KUNIT_ASSERT_FALSE(test, IS_ERR(fc));
	KUNIT_ASSERT_EQ(test, 0, kunit_add_action_or_reset(test, put_fc_action, fc));
	ctx_of(fc)->version = 3;
	ctx_of(fc)->nfs_server.protocol = XPRT_TRANSPORT_TCP;
	KUNIT_ASSERT_EQ(test, 0, vfs_parse_fs_string(fc, "addr", addr));
	return fc;
}

static int add_trunk(struct fs_context *fc, const char *addr)
{
	return vfs_parse_fs_string(fc, "trunkaddr", addr);
}

static __be32 ip4(struct sockaddr_storage *ss)
{
	return ((struct sockaddr_in *)ss)->sin_addr.s_addr;
}

#define IP(d) htonl(0x0a000000 | (d))

/* (a) ------------------------------------------------------------------ */

static void validate_accepts_a_set_and_sets_nconnect(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "10.0.0.1");
	struct nfs_fs_context *ctx = ctx_of(fc);

	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "10.0.0.2"));
	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "10.0.0.3"));
	KUNIT_EXPECT_EQ(test, 2, ctx->nfs_server.ntrunk);
	ctx->nfs_server.port = 2049;
	KUNIT_EXPECT_EQ(test, 0, nfs_validate_trunk_addrs(fc, ctx));
	/* unset nconnect= becomes n + 1: one transport per address */
	KUNIT_EXPECT_EQ(test, 3, ctx->nfs_server.nconnect);
	/* every member uses the mount's port */
	KUNIT_EXPECT_EQ(test, 2049, rpc_get_port((struct sockaddr *)&ctx->nfs_server.trunk[0]));
	KUNIT_EXPECT_EQ(test, 2049, rpc_get_port((struct sockaddr *)&ctx->nfs_server.trunk[1]));
}

static void validate_without_trunk_changes_nothing(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "10.0.0.1");
	struct nfs_fs_context *ctx = ctx_of(fc);

	ctx->version = 4;		/* not checked: no trunkaddr= */
	KUNIT_EXPECT_EQ(test, 0, nfs_validate_trunk_addrs(fc, ctx));
	KUNIT_EXPECT_EQ(test, 0, ctx->nfs_server.nconnect);
}

static void validate_rejects_v4(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "10.0.0.1");

	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "10.0.0.2"));
	ctx_of(fc)->version = 4;
	KUNIT_EXPECT_EQ(test, -EINVAL, nfs_validate_trunk_addrs(fc, ctx_of(fc)));
}

static void validate_rejects_udp(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "10.0.0.1");

	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "10.0.0.2"));
	ctx_of(fc)->nfs_server.protocol = XPRT_TRANSPORT_UDP;
	KUNIT_EXPECT_EQ(test, -EINVAL, nfs_validate_trunk_addrs(fc, ctx_of(fc)));
}

static void validate_rejects_mixed_family(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "10.0.0.1");

	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "fd00::2"));
	KUNIT_EXPECT_EQ(test, -EINVAL, nfs_validate_trunk_addrs(fc, ctx_of(fc)));
}

static void validate_accepts_an_ipv6_set(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "fd00::1");
	struct nfs_fs_context *ctx = ctx_of(fc);

	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "fd00::2"));
	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "fd00::3"));
	KUNIT_EXPECT_EQ(test, 0, nfs_validate_trunk_addrs(fc, ctx));
	KUNIT_EXPECT_EQ(test, 3, ctx->nfs_server.nconnect);
}

static void validate_rejects_ipv6_duplicate(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "fd00::1");

	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "fd00::2"));
	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "fd00::2"));
	KUNIT_EXPECT_EQ(test, -EINVAL, nfs_validate_trunk_addrs(fc, ctx_of(fc)));
}

static void validate_rejects_duplicate_trunk(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "10.0.0.1");

	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "10.0.0.2"));
	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "10.0.0.3"));
	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "10.0.0.2"));
	KUNIT_EXPECT_EQ(test, -EINVAL, nfs_validate_trunk_addrs(fc, ctx_of(fc)));
}

static void validate_rejects_repeat_of_addr(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "10.0.0.1");

	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "10.0.0.1"));
	KUNIT_EXPECT_EQ(test, -EINVAL, nfs_validate_trunk_addrs(fc, ctx_of(fc)));
}

static void validate_rejects_unspecified_address(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "10.0.0.1");

	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "0.0.0.0"));
	KUNIT_EXPECT_EQ(test, -EINVAL, nfs_validate_trunk_addrs(fc, ctx_of(fc)));
}

static void validate_nconnect_vs_set_size(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "10.0.0.1");
	struct nfs_fs_context *ctx = ctx_of(fc);

	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "10.0.0.2"));
	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "10.0.0.3"));
	ctx->nfs_server.nconnect = 2;		/* below the 3 addresses */
	KUNIT_EXPECT_EQ(test, -EINVAL, nfs_validate_trunk_addrs(fc, ctx));
	ctx->nfs_server.nconnect = 3;		/* one per address: allowed, kept */
	KUNIT_EXPECT_EQ(test, 0, nfs_validate_trunk_addrs(fc, ctx));
	KUNIT_EXPECT_EQ(test, 3, ctx->nfs_server.nconnect);
	ctx->nfs_server.nconnect = 8;		/* above: kept */
	KUNIT_EXPECT_EQ(test, 0, nfs_validate_trunk_addrs(fc, ctx));
	KUNIT_EXPECT_EQ(test, 8, ctx->nfs_server.nconnect);
}

static void parse_caps_the_set(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "10.0.0.1");
	struct nfs_fs_context *ctx = ctx_of(fc);
	char a[16];
	int i;

	/* addr= plus NFS_MAX_TRUNK_ADDRS - 1 trunkaddr= fill the set */
	for (i = 0; i < NFS_MAX_TRUNK_ADDRS - 1; i++) {
		snprintf(a, sizeof(a), "10.0.1.%d", i + 1);
		KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, a));
	}
	KUNIT_EXPECT_EQ(test, NFS_MAX_TRUNK_ADDRS - 1, ctx->nfs_server.ntrunk);
	KUNIT_EXPECT_EQ(test, 0, nfs_validate_trunk_addrs(fc, ctx));
	KUNIT_EXPECT_EQ(test, NFS_MAX_TRUNK_ADDRS, ctx->nfs_server.nconnect);
	/* one more is refused and does not enter the set */
	KUNIT_EXPECT_EQ(test, -EINVAL, add_trunk(fc, "10.0.2.1"));
	KUNIT_EXPECT_EQ(test, NFS_MAX_TRUNK_ADDRS - 1, ctx->nfs_server.ntrunk);
}

static void parse_rejects_a_bad_literal(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "10.0.0.1");

	KUNIT_EXPECT_NE(test, 0, add_trunk(fc, "not-an-address"));
	KUNIT_EXPECT_EQ(test, 0, ctx_of(fc)->nfs_server.ntrunk);
}

/* (b) ------------------------------------------------------------------ */

static void set_addr(struct sockaddr_storage *ss, unsigned int d, unsigned short port)
{
	struct sockaddr_in *sin = (struct sockaddr_in *)ss;

	memset(ss, 0, sizeof(*ss));
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = IP(d);
	sin->sin_port = htons(port);
}

/* A client whose set is the addresses 10.0.0.@d[0..n), d[0] being cl_addr. */
static struct nfs_client *new_client(struct kunit *test, const unsigned int *d, unsigned int n)
{
	struct nfs_client *clp = kunit_kzalloc(test, sizeof(*clp), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, clp);
	set_addr(&clp->cl_addr, d[0], 2049);
	clp->cl_addrlen = sizeof(struct sockaddr_in);
	for (i = 1; i < n; i++)
		set_addr(&clp->cl_trunk[i - 1], d[i], 2049);
	clp->cl_ntrunk = n - 1;
	clp->cl_rpcclient = ERR_PTR(-EINVAL);	/* no xprt_switch to search */
	return clp;
}

/* Which address of @clp's set is @sap: 0 for cl_addr, a for cl_trunk[a - 1], else -1. */
static int member_index(const struct nfs_client *clp, const struct sockaddr *sap)
{
	unsigned int j;

	if (sap == (const struct sockaddr *)&clp->cl_addr)
		return 0;
	for (j = 0; j < clp->cl_ntrunk; j++)
		if (sap == (const struct sockaddr *)&clp->cl_trunk[j])
			return j + 1;
	return -1;
}

/*
 * Address i of k gets floor(N/k) + (i < N mod k) of the N transports.  Transport
 * 0 is rpc_create()'s on cl_addr; nfs_add_trunk_xprts() adds 1..N-1.
 */
static void spread_counts_per_address(struct kunit *test)
{
	static const unsigned int d[NFS_MAX_TRUNK_ADDRS] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	unsigned int k, n, i, cnt[NFS_MAX_TRUNK_ADDRS];

	for (k = 1; k <= NFS_MAX_TRUNK_ADDRS; k++) {
		struct nfs_client *clp = new_client(test, d, k);

		for (n = k; n <= NFS_MAX_CONNECTIONS; n++) {
			memset(cnt, 0, sizeof(cnt));
			for (i = 0; i < n; i++) {
				int a = member_index(clp, nfs_trunk_member(clp, i));

				KUNIT_ASSERT_GE_MSG(test, a, 0, "N=%u k=%u transport %u", n, k, i);
				cnt[a]++;
			}
			for (i = 0; i < k; i++)
				KUNIT_ASSERT_EQ_MSG(test, n / k + (i < n % k), cnt[i],
						    "N=%u k=%u address %u", n, k, i);
		}
	}
}

static void member_maps_transport_to_address(struct kunit *test)
{
	static const unsigned int d[NFS_MAX_TRUNK_ADDRS] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	struct nfs_client *c3 = new_client(test, d, 3);
	struct nfs_client *c8 = new_client(test, d, NFS_MAX_TRUNK_ADDRS);
	struct nfs_client *c1 = new_client(test, d, 1);

	/* transport 0 is cl_addr; transport a of k is cl_trunk[a - 1]; then it wraps */
	KUNIT_EXPECT_PTR_EQ(test, nfs_trunk_member(c3, 0), (struct sockaddr *)&c3->cl_addr);
	KUNIT_EXPECT_PTR_EQ(test, nfs_trunk_member(c3, 1), (struct sockaddr *)&c3->cl_trunk[0]);
	KUNIT_EXPECT_PTR_EQ(test, nfs_trunk_member(c3, 2), (struct sockaddr *)&c3->cl_trunk[1]);
	KUNIT_EXPECT_PTR_EQ(test, nfs_trunk_member(c3, 3), (struct sockaddr *)&c3->cl_addr);
	KUNIT_EXPECT_PTR_EQ(test, nfs_trunk_member(c3, 4), (struct sockaddr *)&c3->cl_trunk[0]);
	KUNIT_EXPECT_EQ(test, IP(2), ((struct sockaddr_in *)nfs_trunk_member(c3, 1))->sin_addr.s_addr);
	/* the last member of a full set */
	KUNIT_EXPECT_PTR_EQ(test, nfs_trunk_member(c8, NFS_MAX_TRUNK_ADDRS - 1),
			    (struct sockaddr *)&c8->cl_trunk[NFS_MAX_TRUNK_ADDRS - 2]);
	KUNIT_EXPECT_PTR_EQ(test, nfs_trunk_member(c8, NFS_MAX_TRUNK_ADDRS),
			    (struct sockaddr *)&c8->cl_addr);
	/* a plain client: every transport on cl_addr */
	KUNIT_EXPECT_PTR_EQ(test, nfs_trunk_member(c1, 0), (struct sockaddr *)&c1->cl_addr);
	KUNIT_EXPECT_PTR_EQ(test, nfs_trunk_member(c1, 5), (struct sockaddr *)&c1->cl_addr);
}

/* (c) ------------------------------------------------------------------ */

#define MAXTRY 8
static struct {
	__be32 seen[MAXTRY];
	int timeo[MAXTRY];
	int retrans[MAXTRY];
	int ret[MAXTRY];
	unsigned int n;
} ms;

static int stub_nfs_mount(struct nfs_mount_request *info, int timeo, int retrans)
{
	unsigned int i = ms.n++;

	if (i >= MAXTRY)
		return -EIO;
	ms.seen[i] = ((struct sockaddr_in *)info->sap)->sin_addr.s_addr;
	ms.timeo[i] = timeo;
	ms.retrans[i] = retrans;
	return ms.ret[i];
}

/* The mount's own MOUNT timeout and retries: TCP for NFS and MOUNT, so used as given. */
#define MNT_TIMEO	600
#define MNT_RETRANS	2

static struct fs_context *plain_mount_fc(struct kunit *test)
{
	struct fs_context *fc = new_fc(test, "10.0.0.1");
	struct nfs_fs_context *ctx = ctx_of(fc);

	ctx->flags |= NFS_MOUNT_TCP;
	ctx->mount_server.protocol = XPRT_TRANSPORT_TCP;
	ctx->timeo = MNT_TIMEO;
	ctx->retrans = MNT_RETRANS;
	return fc;
}

/* addr= 10.0.0.1, trunkaddr= 10.0.0.2 (and 10.0.0.3 when @n3), stub scripted by @r. */
static struct fs_context *mount_fc(struct kunit *test, bool n3, int r0, int r1, int r2)
{
	struct fs_context *fc = plain_mount_fc(test);

	KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "10.0.0.2"));
	if (n3)
		KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, "10.0.0.3"));
	memset(&ms, 0, sizeof(ms));
	ms.ret[0] = r0;
	ms.ret[1] = r1;
	ms.ret[2] = r2;
	kunit_activate_static_stub(test, nfs_mount, stub_nfs_mount);
	return fc;
}

static int mount_once(struct fs_context *fc)
{
	struct nfs_fh fh = { };
	rpc_authflavor_t flavs[4];
	unsigned int len = ARRAY_SIZE(flavs);

	return nfs_request_mount(fc, &fh, flavs, &len);
}

static void mount_first_address_answers(struct kunit *test)
{
	struct fs_context *fc = mount_fc(test, true, 0, 0, 0);
	struct nfs_fs_context *ctx = ctx_of(fc);

	KUNIT_EXPECT_EQ(test, 0, mount_once(fc));
	KUNIT_EXPECT_EQ(test, 1, ms.n);
	KUNIT_EXPECT_EQ(test, IP(1), ms.seen[0]);
	/* a try with a further address is bounded: 5 s, no retry */
	KUNIT_EXPECT_EQ(test, 50, ms.timeo[0]);
	KUNIT_EXPECT_EQ(test, 0, ms.retrans[0]);
	KUNIT_EXPECT_EQ(test, IP(1), ip4(&ctx->nfs_server._address));
	KUNIT_EXPECT_EQ(test, IP(2), ip4(&ctx->nfs_server.trunk[0]));
	KUNIT_EXPECT_EQ(test, IP(3), ip4(&ctx->nfs_server.trunk[1]));
}

static void mount_steps_on_connect_class_errnos(struct kunit *test)
{
	static const int step[] = { -ETIMEDOUT, -ECONNREFUSED, -EHOSTUNREACH, -ENETUNREACH };
	int i;

	for (i = 0; i < ARRAY_SIZE(step); i++) {
		struct fs_context *fc = mount_fc(test, false, step[i], 0, 0);
		struct nfs_fs_context *ctx = ctx_of(fc);

		KUNIT_EXPECT_EQ_MSG(test, 0, mount_once(fc), "errno %d", step[i]);
		KUNIT_EXPECT_EQ(test, 2, ms.n);
		KUNIT_EXPECT_EQ(test, IP(1), ms.seen[0]);
		KUNIT_EXPECT_EQ(test, IP(2), ms.seen[1]);
		/* the answering address is address 0; the set keeps its members */
		KUNIT_EXPECT_EQ(test, IP(2), ip4(&ctx->nfs_server._address));
		KUNIT_EXPECT_EQ(test, IP(1), ip4(&ctx->nfs_server.trunk[0]));
		kunit_deactivate_static_stub(test, nfs_mount);
	}
}

static void mount_status_is_final(struct kunit *test)
{
	static const int fin[] = { -EACCES, -EPERM, -ENOENT, -EIO, -EPROTONOSUPPORT, -EINVAL,
				   -ERESTARTSYS, -EINTR };
	int i;

	for (i = 0; i < ARRAY_SIZE(fin); i++) {
		struct fs_context *fc = mount_fc(test, false, fin[i], 0, 0);
		struct nfs_fs_context *ctx = ctx_of(fc);

		KUNIT_EXPECT_EQ_MSG(test, fin[i], mount_once(fc), "errno %d", fin[i]);
		KUNIT_EXPECT_EQ_MSG(test, 1, ms.n, "errno %d", fin[i]);
		KUNIT_EXPECT_EQ(test, IP(1), ip4(&ctx->nfs_server._address));
		kunit_deactivate_static_stub(test, nfs_mount);
	}
}

static void mount_status_after_a_step_is_final(struct kunit *test)
{
	struct fs_context *fc = mount_fc(test, true, -ETIMEDOUT, -EACCES, 0);
	struct nfs_fs_context *ctx = ctx_of(fc);

	KUNIT_EXPECT_EQ(test, -EACCES, mount_once(fc));
	KUNIT_EXPECT_EQ(test, 2, ms.n);
	/* no answer: the order is unchanged */
	KUNIT_EXPECT_EQ(test, IP(1), ip4(&ctx->nfs_server._address));
	KUNIT_EXPECT_EQ(test, IP(2), ip4(&ctx->nfs_server.trunk[0]));
}

static void mount_third_address_becomes_address0(struct kunit *test)
{
	struct fs_context *fc = mount_fc(test, true, -ECONNREFUSED, -EHOSTUNREACH, 0);
	struct nfs_fs_context *ctx = ctx_of(fc);

	KUNIT_EXPECT_EQ(test, 0, mount_once(fc));
	KUNIT_EXPECT_EQ(test, 3, ms.n);
	KUNIT_EXPECT_EQ(test, IP(1), ms.seen[0]);	/* written order */
	KUNIT_EXPECT_EQ(test, IP(2), ms.seen[1]);
	KUNIT_EXPECT_EQ(test, IP(3), ms.seen[2]);
	KUNIT_EXPECT_EQ(test, IP(3), ip4(&ctx->nfs_server._address));
	KUNIT_EXPECT_EQ(test, IP(2), ip4(&ctx->nfs_server.trunk[0]));
	KUNIT_EXPECT_EQ(test, IP(1), ip4(&ctx->nfs_server.trunk[1]));
}

static void mount_all_dead_returns_last_error_and_bounds_each_try(struct kunit *test)
{
	struct fs_context *fc = mount_fc(test, true, -ETIMEDOUT, -ECONNREFUSED, -ETIMEDOUT);
	struct nfs_fs_context *ctx = ctx_of(fc);

	KUNIT_EXPECT_EQ(test, -ETIMEDOUT, mount_once(fc));
	KUNIT_EXPECT_EQ(test, 3, ms.n);
	/* each try but the last is bounded to 5 s (50 ds) without retry; the last uses the mount's */
	KUNIT_EXPECT_EQ(test, 50, ms.timeo[0]);
	KUNIT_EXPECT_EQ(test, 0, ms.retrans[0]);
	KUNIT_EXPECT_EQ(test, 50, ms.timeo[1]);
	KUNIT_EXPECT_EQ(test, 0, ms.retrans[1]);
	KUNIT_EXPECT_EQ(test, MNT_TIMEO, ms.timeo[2]);
	KUNIT_EXPECT_EQ(test, MNT_RETRANS, ms.retrans[2]);
	KUNIT_EXPECT_EQ(test, IP(1), ip4(&ctx->nfs_server._address));
}

static void mount_without_a_set_does_not_step(struct kunit *test)
{
	struct fs_context *fc = plain_mount_fc(test);

	memset(&ms, 0, sizeof(ms));
	ms.ret[0] = -ETIMEDOUT;
	kunit_activate_static_stub(test, nfs_mount, stub_nfs_mount);
	KUNIT_EXPECT_EQ(test, -ETIMEDOUT, mount_once(fc));
	KUNIT_EXPECT_EQ(test, 1, ms.n);
	KUNIT_EXPECT_EQ(test, MNT_TIMEO, ms.timeo[0]);
	KUNIT_EXPECT_EQ(test, MNT_RETRANS, ms.retrans[0]);
}

static void mount_pinned_mountaddr_does_not_step(struct kunit *test)
{
	struct fs_context *fc = mount_fc(test, false, -ETIMEDOUT, 0, 0);

	KUNIT_ASSERT_EQ(test, 0, vfs_parse_fs_string(fc, "mountaddr", "10.0.0.9"));
	KUNIT_EXPECT_EQ(test, -ETIMEDOUT, mount_once(fc));
	KUNIT_EXPECT_EQ(test, 1, ms.n);
	KUNIT_EXPECT_EQ(test, IP(9), ms.seen[0]);
	KUNIT_EXPECT_EQ(test, MNT_TIMEO, ms.timeo[0]);
	KUNIT_EXPECT_EQ(test, MNT_RETRANS, ms.retrans[0]);
}

/* (d) ------------------------------------------------------------------ */

/* Initdata of a mount whose set is 10.0.0.@d[0..n), d[0] being addr=. */
static struct nfs_client_initdata *new_data(struct kunit *test, const unsigned int *d,
					    unsigned int n)
{
	struct nfs_client_initdata *data = kunit_kzalloc(test, sizeof(*data), GFP_KERNEL);
	struct sockaddr_storage *t = kunit_kcalloc(test, NFS_MAX_TRUNK_ADDRS, sizeof(*t),
						   GFP_KERNEL);
	struct sockaddr_storage *a = kunit_kzalloc(test, sizeof(*a), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, data);
	KUNIT_ASSERT_NOT_NULL(test, t);
	KUNIT_ASSERT_NOT_NULL(test, a);
	set_addr(a, d[0], 2049);
	for (i = 1; i < n; i++)
		set_addr(&t[i - 1], d[i], 2049);
	data->addr = a;
	data->trunk = t;
	data->ntrunk = n - 1;
	return data;
}

static bool same(struct kunit *test, const struct nfs_client *clp, const unsigned int *d,
		 unsigned int n)
{
	return nfs_trunk_same_set(clp, new_data(test, d, n));
}

static bool match(struct kunit *test, const struct nfs_client *clp, const unsigned int *d,
		  unsigned int n)
{
	return nfs_client_addr_match(clp, new_data(test, d, n));
}

static void same_set_identical(struct kunit *test)
{
	static const unsigned int s[] = { 1, 2, 3 };

	KUNIT_EXPECT_TRUE(test, same(test, new_client(test, s, 3), s, 3));
}

static void same_set_is_order_independent(struct kunit *test)
{
	static const unsigned int c[] = { 1, 2, 3 }, p1[] = { 3, 2, 1 }, p2[] = { 2, 3, 1 },
				  p3[] = { 2, 1, 3 };
	struct nfs_client *clp = new_client(test, c, 3);

	KUNIT_EXPECT_TRUE(test, same(test, clp, p1, 3));
	KUNIT_EXPECT_TRUE(test, same(test, clp, p2, 3));
	KUNIT_EXPECT_TRUE(test, same(test, clp, p3, 3));
}

static void same_set_rejects_a_different_member(struct kunit *test)
{
	static const unsigned int c[] = { 1, 2, 3 }, o[] = { 1, 2, 4 };

	KUNIT_EXPECT_FALSE(test, same(test, new_client(test, c, 3), o, 3));
}

static void same_set_rejects_a_size_mismatch(struct kunit *test)
{
	static const unsigned int c[] = { 1, 2, 3 }, small[] = { 1, 2 }, big[] = { 1, 2, 3, 4 };
	struct nfs_client *clp = new_client(test, c, 3);

	/* a subset or a superset is not the set */
	KUNIT_EXPECT_FALSE(test, same(test, clp, big, 4));
	KUNIT_EXPECT_FALSE(test, same(test, clp, small, 2));
}

static void same_set_plain_vs_set(struct kunit *test)
{
	static const unsigned int plain[] = { 1 }, set[] = { 1, 2 };

	/* a plain mount never joins a set client, nor a set mount a plain one */
	KUNIT_EXPECT_FALSE(test, same(test, new_client(test, set, 2), plain, 1));
	KUNIT_EXPECT_FALSE(test, same(test, new_client(test, plain, 1), set, 2));
}

/* nfs_match_client()'s address test: the set-vs-plain decision is made here. */
static void match_plain_vs_set(struct kunit *test)
{
	static const unsigned int plain[] = { 1 }, set[] = { 1, 2 };

	/* same addr= both ways: a plain mount never joins a set client, nor the reverse */
	KUNIT_EXPECT_FALSE(test, match(test, new_client(test, set, 2), plain, 1));
	KUNIT_EXPECT_FALSE(test, match(test, new_client(test, plain, 1), set, 2));
}

static void match_plain_vs_plain(struct kunit *test)
{
	static const unsigned int a[] = { 1 }, b[] = { 2 };
	struct nfs_client *clp = new_client(test, a, 1);

	KUNIT_EXPECT_TRUE(test, match(test, clp, a, 1));
	KUNIT_EXPECT_FALSE(test, match(test, clp, b, 1));
}

static void match_set_vs_set(struct kunit *test)
{
	static const unsigned int c[] = { 1, 2, 3 }, p[] = { 3, 1, 2 }, o[] = { 1, 2, 4 },
				  small[] = { 1, 2 };
	struct nfs_client *clp = new_client(test, c, 3);

	KUNIT_EXPECT_TRUE(test, match(test, clp, p, 3));
	KUNIT_EXPECT_FALSE(test, match(test, clp, o, 3));
	KUNIT_EXPECT_FALSE(test, match(test, clp, small, 2));
}

static void same_set_compares_the_port(struct kunit *test)
{
	static const unsigned int s[] = { 1, 2 };
	struct nfs_client *clp = new_client(test, s, 2);

	set_addr(&clp->cl_trunk[0], 2, 2050);
	KUNIT_EXPECT_FALSE(test, same(test, clp, s, 2));
}

/* (e) ------------------------------------------------------------------ */

/*
 * Remount of a mount whose client set is 10.0.0.@cd[0..cn) (cd[0] = cl_addr),
 * with @fc as the remount's options; everything but the addresses equal.
 */
static int remount(struct kunit *test, const unsigned int *cd, unsigned int cn,
		   struct fs_context *fc)
{
	struct nfs_fs_context *ctx = ctx_of(fc);
	struct nfs_server *nfss = kunit_kzalloc(test, sizeof(*nfss), GFP_KERNEL);
	struct rpc_clnt *clnt = kunit_kzalloc(test, sizeof(*clnt), GFP_KERNEL);
	struct rpc_timeout *to = kunit_kzalloc(test, sizeof(*to), GFP_KERNEL);
	struct rpc_auth *auth = kunit_kzalloc(test, sizeof(*auth), GFP_KERNEL);
	struct nfs_rpc_ops *ops = kunit_kzalloc(test, sizeof(*ops), GFP_KERNEL);
	struct nfs_client *clp = new_client(test, cd, cn);

	KUNIT_ASSERT_NOT_NULL(test, nfss);
	KUNIT_ASSERT_NOT_NULL(test, clnt);
	KUNIT_ASSERT_NOT_NULL(test, to);
	KUNIT_ASSERT_NOT_NULL(test, auth);
	KUNIT_ASSERT_NOT_NULL(test, ops);
	ctx->timeo = MNT_TIMEO;
	ctx->retrans = MNT_RETRANS;
	ctx->nfs_server.port = 2049;
	ops->version = ctx->version;
	clp->rpc_ops = ops;
	clp->cl_minorversion = ctx->minorversion;
	clp->cl_addrlen = ctx->nfs_server.addrlen;
	to->to_retries = ctx->retrans;
	to->to_initval = ctx->timeo * HZ / 10;
	auth->au_flavor = RPC_AUTH_UNIX;
	clnt->cl_timeout = to;
	clnt->cl_auth = auth;
	nfss->nfs_client = clp;
	nfss->client = clnt;
	nfss->flags = ctx->flags;
	nfss->rsize = ctx->rsize;
	nfss->wsize = ctx->wsize;
	nfss->acregmin = ctx->acregmin * HZ;
	nfss->acregmax = ctx->acregmax * HZ;
	nfss->acdirmin = ctx->acdirmin * HZ;
	nfss->acdirmax = ctx->acdirmax * HZ;
	nfss->options = ctx->options;
	nfss->port = ctx->nfs_server.port;
	return nfs_compare_remount_data(nfss, ctx);
}

/* Remount options addr= 10.0.0.@d[0], trunkaddr= 10.0.0.@d[1..n). */
static struct fs_context *remount_fc(struct kunit *test, const unsigned int *d, unsigned int n)
{
	char a[16];
	struct fs_context *fc;
	unsigned int i;

	snprintf(a, sizeof(a), "10.0.0.%u", d[0]);
	fc = new_fc(test, a);
	for (i = 1; i < n; i++) {
		snprintf(a, sizeof(a), "10.0.0.%u", d[i]);
		KUNIT_ASSERT_EQ(test, 0, add_trunk(fc, a));
	}
	return fc;
}

static void remount_same_set_any_order(struct kunit *test)
{
	static const unsigned int c[] = { 1, 2, 3 }, r[] = { 3, 1, 2 };

	KUNIT_EXPECT_EQ(test, 0, remount(test, c, 3, remount_fc(test, c, 3)));
	/* the set is unordered: a reordered set is the same set */
	KUNIT_EXPECT_EQ(test, 0, remount(test, c, 3, remount_fc(test, r, 3)));
}

static void remount_after_the_mount_swap(struct kunit *test)
{
	/* the MOUNT loop made 10.0.0.2 address 0; the remount gives the written order */
	static const unsigned int c[] = { 2, 1, 3 }, w[] = { 1, 2, 3 }, o[] = { 1, 2, 4 };

	KUNIT_EXPECT_EQ(test, 0, remount(test, c, 3, remount_fc(test, w, 3)));
	KUNIT_EXPECT_EQ(test, -EINVAL, remount(test, c, 3, remount_fc(test, o, 3)));
}

static void remount_rejects_a_changed_set(struct kunit *test)
{
	static const unsigned int c[] = { 1, 2, 3 }, o[] = { 1, 2, 4 }, o0[] = { 4, 2, 3 },
				  small[] = { 1, 2 }, big[] = { 1, 2, 3, 4 };

	KUNIT_EXPECT_EQ(test, -EINVAL, remount(test, c, 3, remount_fc(test, o, 3)));
	KUNIT_EXPECT_EQ(test, -EINVAL, remount(test, c, 3, remount_fc(test, o0, 3)));
	KUNIT_EXPECT_EQ(test, -EINVAL, remount(test, c, 3, remount_fc(test, small, 2)));
	KUNIT_EXPECT_EQ(test, -EINVAL, remount(test, c, 3, remount_fc(test, big, 4)));
}

static void remount_plain_and_set(struct kunit *test)
{
	static const unsigned int c[] = { 1, 2, 3 }, member[] = { 2 }, other[] = { 5 },
				  plain[] = { 1 }, set[] = { 1, 2 };

	/* without trunkaddr= the set is kept: addr= must be a member */
	KUNIT_EXPECT_EQ(test, 0, remount(test, c, 3, remount_fc(test, member, 1)));
	KUNIT_EXPECT_EQ(test, -EINVAL, remount(test, c, 3, remount_fc(test, other, 1)));
	/* a plain mount may not gain a set */
	KUNIT_EXPECT_EQ(test, -EINVAL, remount(test, plain, 1, remount_fc(test, set, 2)));
	KUNIT_EXPECT_EQ(test, 0, remount(test, plain, 1, remount_fc(test, plain, 1)));
}

static struct kunit_case nfs_v3_trunkaddr_cases[] = {
	KUNIT_CASE(validate_accepts_a_set_and_sets_nconnect),
	KUNIT_CASE(validate_without_trunk_changes_nothing),
	KUNIT_CASE(validate_rejects_v4),
	KUNIT_CASE(validate_rejects_udp),
	KUNIT_CASE(validate_rejects_mixed_family),
	KUNIT_CASE(validate_accepts_an_ipv6_set),
	KUNIT_CASE(validate_rejects_ipv6_duplicate),
	KUNIT_CASE(validate_rejects_duplicate_trunk),
	KUNIT_CASE(validate_rejects_repeat_of_addr),
	KUNIT_CASE(validate_rejects_unspecified_address),
	KUNIT_CASE(validate_nconnect_vs_set_size),
	KUNIT_CASE(parse_caps_the_set),
	KUNIT_CASE(parse_rejects_a_bad_literal),
	KUNIT_CASE(spread_counts_per_address),
	KUNIT_CASE(member_maps_transport_to_address),
	KUNIT_CASE(mount_first_address_answers),
	KUNIT_CASE(mount_steps_on_connect_class_errnos),
	KUNIT_CASE(mount_status_is_final),
	KUNIT_CASE(mount_status_after_a_step_is_final),
	KUNIT_CASE(mount_third_address_becomes_address0),
	KUNIT_CASE(mount_all_dead_returns_last_error_and_bounds_each_try),
	KUNIT_CASE(mount_without_a_set_does_not_step),
	KUNIT_CASE(mount_pinned_mountaddr_does_not_step),
	KUNIT_CASE(same_set_identical),
	KUNIT_CASE(same_set_is_order_independent),
	KUNIT_CASE(same_set_rejects_a_different_member),
	KUNIT_CASE(same_set_rejects_a_size_mismatch),
	KUNIT_CASE(same_set_plain_vs_set),
	KUNIT_CASE(same_set_compares_the_port),
	KUNIT_CASE(match_plain_vs_set),
	KUNIT_CASE(match_plain_vs_plain),
	KUNIT_CASE(match_set_vs_set),
	KUNIT_CASE(remount_same_set_any_order),
	KUNIT_CASE(remount_after_the_mount_swap),
	KUNIT_CASE(remount_rejects_a_changed_set),
	KUNIT_CASE(remount_plain_and_set),
	{}
};

static struct kunit_suite nfs_v3_trunkaddr_suite = {
	.name = "nfs_v3_trunkaddr",
	.test_cases = nfs_v3_trunkaddr_cases,
};
kunit_test_suite(nfs_v3_trunkaddr_suite);

MODULE_DESCRIPTION("KUnit tests for the NFSv3 trunkaddr= address set");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
