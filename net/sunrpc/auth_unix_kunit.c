// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the AUTH_UNIX per-CPU rpc_cred reuse (auth_unix.c).
 *
 * unx_lookup_cred() hands back the rpc_cred this CPU last built when
 * unx_match() holds.  The tests drive the real flavor through
 * authunix_ops->lookup_cred() with struct creds of their own and marshal
 * through the cred's own crmarshal(), so they exercise the production
 * lookup, match and marshal.  Every case pins the test thread to its CPU
 * (the slot is per CPU; auk_two_cpu moves between two) and evicts the slot
 * first with an identity no case uses.  They expect no other AUTH_UNIX client
 * traffic on that CPU while they run; run-kunit.sh refuses to load the suite
 * while an NFS client mount exists.  Not covered here: the lookup that finds a
 * slot cred that has been killed (percpu_ref_tryget_live_rcu() fails) needs
 * a test hook and is covered by review; the two caller-only paths (a
 * mempool-reserve cred, and a cred whose GFP_NOWAIT per-CPU count could not
 * be allocated, both cr_count 1 and never slotted) need allocation failure
 * injection and are covered by review; slot draining at unload is covered by
 * a module unload with kmemleak/KASAN in QA.  A case that needs a slotted
 * cred skips if the per-CPU count could not be allocated.
 *
 * Why each freshness case fails without the unx_match() gate: the
 * cache-hit test in unx_lookup_cred() is "ret && unx_match() &&
 * percpu_ref_tryget_live_rcu()".  With unx_match() removed a non-empty slot
 * always hits, so the lookup for the second identity returns the first
 * identity's rpc_cred.  Then (a), (b) and (c) see the same rpc_cred
 * pointer where they require a different one, and (a) and (b) also
 * marshal the first identity's bytes where they compare against the
 * second's.  (d) ends with a lookup that must miss, which fails the same
 * way.
 */

#include <kunit/test.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/module.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/sunrpc/auth.h>
#include <linux/sunrpc/clnt.h>
#include <linux/sunrpc/msg_prot.h>
#include <linux/sunrpc/sched.h>
#include <linux/sunrpc/xdr.h>
#include <linux/sunrpc/xprt.h>
#include <linux/user_namespace.h>

#define AUK_BUF		512
#define AUK_NODENAME	"auth-unix-kunit-host"
#define AUK_EVICT_UID	4242	/* no case marshals this identity */

struct auk {
	struct rpc_clnt		*clnt;
	struct rpc_task		*task;
	struct rpc_rqst		*rqst;
	struct rpc_auth		*auth;
	/* wire buffers, kmalloc-aligned and off the stack */
	u8			*got, *want, *cached, *fresh;
};

static void auk_put_cred(void *cred)
{
	put_cred(cred);
}

static void auk_release_auth(void *auth)
{
	/*
	 * rpcauth_create() took a reference on the static unix_auth, which
	 * never reaches zero; rpcauth_release() is not exported.
	 */
	refcount_dec(&((struct rpc_auth *)auth)->au_count);
}

static int auk_init(struct kunit *test)
{
	struct rpc_auth_create_args args = { .pseudoflavor = RPC_AUTH_UNIX };
	struct auk *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	struct rpc_auth *auth;
	int cpu;

	KUNIT_ASSERT_NOT_NULL(test, f);
	f->clnt = kunit_kzalloc(test, sizeof(*f->clnt), GFP_KERNEL);
	f->task = kunit_kzalloc(test, sizeof(*f->task), GFP_KERNEL);
	f->rqst = kunit_kzalloc(test, sizeof(*f->rqst), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f->clnt);
	KUNIT_ASSERT_NOT_NULL(test, f->task);
	KUNIT_ASSERT_NOT_NULL(test, f->rqst);
	f->got = kunit_kzalloc(test, 4 * AUK_BUF, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f->got);
	f->want = f->got + AUK_BUF;
	f->cached = f->want + AUK_BUF;
	f->fresh = f->cached + AUK_BUF;
	f->clnt->cl_nodelen = strlen(AUK_NODENAME);
	memcpy(f->clnt->cl_nodename, AUK_NODENAME, f->clnt->cl_nodelen);
	f->task->tk_client = f->clnt;
	f->task->tk_rqstp = f->rqst;

	auth = rpcauth_create(&args, f->clnt);
	KUNIT_ASSERT_FALSE(test, IS_ERR(auth));
	f->auth = auth;
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, auk_release_auth, auth));

	/*
	 * The test thread is this case's alone; init and the case share it.
	 * The affinity is not restored: KUnit gives each case its own kthread.
	 */
	cpu = get_cpu();
	put_cpu();
	KUNIT_ASSERT_EQ(test, 0,
			set_cpus_allowed_ptr(current, cpumask_of(cpu)));
	test->priv = f;
	return 0;
}

/* A struct cred with the identity fsuid:fsgid and groups g0 .. g0+n-1 */
static const struct cred *auk_cred(struct kunit *test, unsigned int uid,
				   unsigned int gid, unsigned int n,
				   unsigned int g0)
{
	struct cred *c = prepare_creds();
	struct group_info *gi;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, auk_put_cred, c));
	gi = groups_alloc(n);
	KUNIT_ASSERT_NOT_NULL(test, gi);
	for (i = 0; i < n; i++)
		gi->gid[i] = KGIDT_INIT(g0 + i);
	set_groups(c, gi);
	put_group_info(gi);
	c->fsuid = KUIDT_INIT(uid);
	c->fsgid = KGIDT_INIT(gid);
	return c;
}

static struct rpc_cred *auk_lookup(struct kunit *test, const struct cred *c)
{
	struct auk *f = test->priv;
	struct auth_cred ac = { .cred = c };
	struct rpc_cred *r = f->auth->au_ops->lookup_cred(f->auth, &ac, 0);

	KUNIT_ASSERT_FALSE(test, IS_ERR(r));
	return r;
}

/* Replace whatever this CPU's slot holds with an identity of no case's */
static void auk_evict(struct kunit *test)
{
	const struct cred *c = auk_cred(test, AUK_EVICT_UID, 1, 0, 0);

	put_rpccred(auk_lookup(test, c));
}

/*
 * What the RFC 5531 s8.2 AUTH_SYS cred and AUTH_NONE verifier look like,
 * with the ids mapped into ns as unx_marshal() maps them for a client
 */
static unsigned int auk_golden(struct user_namespace *ns, const struct cred *c,
			       u8 *out)
{
	__be32 *p = (__be32 *)out;
	unsigned int n = c->group_info->ngroups, i, len;
	__be32 *body_len;

	if (n > 16)
		n = 16;
	*p++ = cpu_to_be32(RPC_AUTH_UNIX);
	body_len = p++;
	*p++ = cpu_to_be32(0);				/* stamp */
	len = strlen(AUK_NODENAME);
	*p++ = cpu_to_be32(len);
	memset(p, 0, round_up(len, 4));
	memcpy(p, AUK_NODENAME, len);
	p += round_up(len, 4) / 4;
	*p++ = cpu_to_be32(from_kuid_munged(ns, c->fsuid));
	*p++ = cpu_to_be32(from_kgid_munged(ns, c->fsgid));
	*p++ = cpu_to_be32(n);
	for (i = 0; i < n; i++)
		*p++ = cpu_to_be32(from_kgid_munged(ns,
						    c->group_info->gid[i]));
	*body_len = cpu_to_be32((u8 *)p - (u8 *)(body_len + 1));
	*p++ = cpu_to_be32(RPC_AUTH_NULL);		/* verifier */
	*p++ = cpu_to_be32(0);
	return (u8 *)p - out;
}

static unsigned int auk_marshal(struct kunit *test, struct rpc_cred *r, u8 *out)
{
	struct auk *f = test->priv;
	struct xdr_stream xdr;
	struct xdr_buf buf;

	f->rqst->rq_cred = r;
	memset(out, 0, AUK_BUF);
	xdr_buf_init(&buf, out, AUK_BUF);
	buf.head[0].iov_len = 0;
	xdr_init_encode(&xdr, &buf, (__be32 *)out, NULL);
	KUNIT_ASSERT_EQ(test, 0, r->cr_ops->crmarshal(f->task, &xdr));
	return (u8 *)xdr.p - out;
}

/* r marshals exactly the AUTH_SYS bytes of identity c */
static void auk_expect_wire(struct kunit *test, struct rpc_cred *r,
			    const struct cred *c)
{
	struct auk *f = test->priv;
	unsigned int glen = auk_marshal(test, r, f->got);
	unsigned int wlen = auk_golden(&init_user_ns, c, f->want);

	KUNIT_EXPECT_EQ(test, glen, wlen);
	KUNIT_EXPECT_MEMEQ(test, f->got, f->want, min(glen, wlen));
}

/*
 * Wire: the cached rpc_cred, a freshly built one and the RFC encoding of
 * the same identity are the same bytes, at 0, 1, 16 and 17 groups (17 puts
 * 16 on the wire).
 */
static void auk_wire(struct kunit *test)
{
	static const unsigned int ngroups[] = { 0, 1, 16, 17 };
	struct auk *f = test->priv;
	unsigned int i, clen, flen;

	for (i = 0; i < ARRAY_SIZE(ngroups); i++) {
		const struct cred *c1 = auk_cred(test, 1000, 1001, ngroups[i], 2000);
		/* more than 16 groups matches only the same struct cred */
		const struct cred *c2 = ngroups[i] > 16 ? c1 :
			auk_cred(test, 1000, 1001, ngroups[i], 2000);
		struct rpc_cred *r1, *hit, *built;

		auk_evict(test);
		r1 = auk_lookup(test, c1);
		hit = auk_lookup(test, c2);
		KUNIT_EXPECT_PTR_EQ(test, hit, r1);
		clen = auk_marshal(test, hit, f->cached);
		auk_expect_wire(test, hit, c2);
		put_rpccred(hit);

		/* r1 stays held: its address cannot be reused by built */
		auk_evict(test);
		built = auk_lookup(test, c2);
		KUNIT_EXPECT_PTR_NE(test, built, r1);
		flen = auk_marshal(test, built, f->fresh);
		KUNIT_EXPECT_EQ(test, clen, flen);
		KUNIT_EXPECT_MEMEQ(test, f->cached, f->fresh, min(clen, flen));
		put_rpccred(built);
		put_rpccred(r1);
	}
}

/* (a) A different fsuid on the same CPU gets its own identity marshalled */
static void auk_fresh_uid(struct kunit *test)
{
	const struct cred *a = auk_cred(test, 1000, 1001, 3, 2000);
	const struct cred *b = auk_cred(test, 2000, 1001, 3, 2000);
	struct auk *f = test->priv;
	struct rpc_cred *ra, *rb;
	unsigned int la, lb;

	auk_evict(test);
	ra = auk_lookup(test, a);
	rb = auk_lookup(test, b);
	KUNIT_EXPECT_PTR_NE(test, rb, ra);
	auk_expect_wire(test, rb, b);
	la = auk_marshal(test, ra, f->cached);
	lb = auk_marshal(test, rb, f->fresh);
	KUNIT_EXPECT_EQ(test, la, lb);
	KUNIT_EXPECT_NE(test, 0, memcmp(f->cached, f->fresh, min(la, lb)));
	put_rpccred(rb);
	put_rpccred(ra);
}

/* (b) A different gid or group list is not served the cached identity */
static void auk_fresh_groups(struct kunit *test)
{
	const struct cred *a = auk_cred(test, 1000, 1001, 2, 2000);
	const struct cred *same_len = auk_cred(test, 1000, 1001, 2, 3000);
	const struct cred *longer = auk_cred(test, 1000, 1001, 3, 2000);
	const struct cred *gid = auk_cred(test, 1000, 1002, 2, 2000);
	const struct cred *next[] = { same_len, longer, gid };
	struct rpc_cred *ra, *rn;
	unsigned int i;

	auk_evict(test);
	ra = auk_lookup(test, a);
	for (i = 0; i < ARRAY_SIZE(next); i++) {
		rn = auk_lookup(test, next[i]);
		KUNIT_EXPECT_PTR_NE(test, rn, ra);
		auk_expect_wire(test, rn, next[i]);
		/* the slot now holds rn; return to a, which must miss again */
		put_rpccred(rn);
		put_rpccred(ra);
		ra = auk_lookup(test, a);
		KUNIT_EXPECT_PTR_NE(test, ra, rn);
		auk_expect_wire(test, ra, a);
	}
	put_rpccred(ra);
}

/* (c) More than 16 groups hit only on the same struct cred */
static void auk_fresh_many_groups(struct kunit *test)
{
	const struct cred *a = auk_cred(test, 1000, 1001, 17, 2000);
	const struct cred *equal = auk_cred(test, 1000, 1001, 17, 2000);
	struct rpc_cred *r1, *r2, *r3;

	auk_evict(test);
	r1 = auk_lookup(test, a);
	r2 = auk_lookup(test, a);
	KUNIT_EXPECT_PTR_EQ(test, r2, r1);
	r3 = auk_lookup(test, equal);
	KUNIT_EXPECT_PTR_NE(test, r3, r1);
	auk_expect_wire(test, r3, equal);
	put_rpccred(r3);
	put_rpccred(r2);
	put_rpccred(r1);
}

/* (d) An equal identity in a distinct struct cred hits; an unequal one misses */
/*
 * The per-CPU count is allocated GFP_NOWAIT; without it the cred is the
 * caller's alone and is not slotted, which is correct but not what the
 * calling case tests.
 */
static void auk_need_slotted(struct kunit *test, struct rpc_cred *r)
{
	if (test_bit(RPCAUTH_CRED_PERCPU, &r->cr_flags))
		return;
	put_rpccred(r);
	kunit_skip(test, "per-CPU count not allocated (GFP_NOWAIT)");
}

static void auk_equal_cred_hits(struct kunit *test)
{
	const struct cred *a = auk_cred(test, 1000, 1001, 3, 2000);
	const struct cred *equal = auk_cred(test, 1000, 1001, 3, 2000);
	const struct cred *last_gid = auk_cred(test, 1000, 1001, 3, 2001);
	struct rpc_cred *r1, *r2, *r3;

	auk_evict(test);
	r1 = auk_lookup(test, a);
	auk_need_slotted(test, r1);
	r2 = auk_lookup(test, equal);
	KUNIT_EXPECT_PTR_EQ(test, r2, r1);
	auk_expect_wire(test, r2, equal);
	r3 = auk_lookup(test, last_gid);
	KUNIT_EXPECT_PTR_NE(test, r3, r1);
	auk_expect_wire(test, r3, last_gid);
	put_rpccred(r3);
	put_rpccred(r2);
	put_rpccred(r1);
}

/* Kill's switch to atomic, then the free its final put queued */
static void auk_rcu_drain(void)
{
	rcu_barrier();
	rcu_barrier();
}

/*
 * Lifetime: the slot owns one reference; the one it replaces is killed,
 * and its RCU callback drops the struct cred it held.
 */
static void auk_lifetime(struct kunit *test)
{
	const struct cred *a = auk_cred(test, 1000, 1001, 2, 2000);
	const struct cred *b = auk_cred(test, 2000, 1001, 2, 2000);
	struct rpc_cred *r, *r2;
	long before;

	auk_evict(test);
	before = atomic_long_read(&a->usage);
	r = auk_lookup(test, a);
	KUNIT_EXPECT_EQ(test, before + 1, atomic_long_read(&a->usage));
	put_rpccred(r);		/* the slot's reference stays */
	auk_rcu_drain();
	KUNIT_EXPECT_EQ(test, before + 1, atomic_long_read(&a->usage));
	r2 = auk_lookup(test, b);	/* replaces r, which is freed by RCU */
	auk_rcu_drain();
	KUNIT_EXPECT_EQ(test, before, atomic_long_read(&a->usage));
	put_rpccred(r2);
}

/*
 * (h) The hit path borrows the slot cred through its per-CPU count: the
 * same cred every time, cr_count never written, and once the cred leaves
 * the slot every borrow, and a get_rpccred() of one, has been put, so it
 * is freed and drops its struct cred.
 */
static void auk_borrow_no_leak(struct kunit *test)
{
	const struct cred *a = auk_cred(test, 1000, 1001, 2, 2000);
	struct rpc_cred *r1, *r, *g;
	long before;
	int i;

	auk_evict(test);
	auk_rcu_drain();
	before = atomic_long_read(&a->usage);
	r1 = auk_lookup(test, a);
	auk_need_slotted(test, r1);
	for (i = 0; i < 64; i++) {
		r = auk_lookup(test, a);
		KUNIT_EXPECT_PTR_EQ(test, r, r1);
		put_rpccred(r);
	}
	g = get_rpccred(r1);
	KUNIT_EXPECT_PTR_EQ(test, g, r1);
	put_rpccred(g);
	KUNIT_EXPECT_EQ(test, 1, refcount_read(&r1->cr_count));
	auk_expect_wire(test, r1, a);
	put_rpccred(r1);
	auk_rcu_drain();
	KUNIT_EXPECT_EQ(test, before + 1, atomic_long_read(&a->usage));
	auk_evict(test);		/* r1 leaves the slot: freed */
	auk_rcu_drain();
	KUNIT_EXPECT_EQ(test, before, atomic_long_read(&a->usage));
}

/*
 * (i) A different identity replaces the slot while a borrower still holds
 * the old cred: the old cred stays whole (and gettable) until that
 * borrower's put, then is freed exactly once.
 */
static void auk_borrow_outlives_slot(struct kunit *test)
{
	const struct cred *a = auk_cred(test, 1000, 1001, 2, 2000);
	const struct cred *b = auk_cred(test, 2000, 1001, 2, 2000);
	struct rpc_cred *ra, *rb, *g;
	long before;

	auk_evict(test);
	auk_rcu_drain();
	before = atomic_long_read(&a->usage);
	ra = auk_lookup(test, a);
	rb = auk_lookup(test, b);	/* the slot now holds b; ra is killed */
	KUNIT_EXPECT_PTR_NE(test, rb, ra);
	auk_rcu_drain();
	KUNIT_EXPECT_EQ(test, before + 1, atomic_long_read(&a->usage));
	auk_expect_wire(test, ra, a);
	g = get_rpccred(ra);		/* atomic mode, still counted */
	KUNIT_EXPECT_PTR_EQ(test, g, ra);
	put_rpccred(g);
	auk_rcu_drain();
	KUNIT_EXPECT_EQ(test, before + 1, atomic_long_read(&a->usage));
	put_rpccred(ra);		/* the last reference: freed once */
	auk_rcu_drain();
	KUNIT_EXPECT_EQ(test, before, atomic_long_read(&a->usage));
	put_rpccred(rb);
}

/*
 * A call's major timeout invalidates its cred (rpc_check_timeout()).  The
 * AUTH_UNIX rpc_cred is shared by every call of the identity and its refresh
 * is a no-op, so another call holding it must still find it up to date.
 * Without the AUTH_UNIX exemption in rpcauth_invalcred() the bit is cleared
 * and both the shared holder and the next lookup see a stale cred.
 */
static void auk_invalcred_shared(struct kunit *test)
{
	struct auk *f = test->priv;
	const struct cred *a = auk_cred(test, 1000, 1001, 2, 2000);
	const struct cred *equal = auk_cred(test, 1000, 1001, 2, 2000);
	struct rpc_cred *r1, *r2, *r3;

	auk_evict(test);
	r1 = auk_lookup(test, a);
	r2 = auk_lookup(test, equal);
	KUNIT_ASSERT_PTR_EQ(test, r2, r1);
	f->rqst->rq_cred = r1;			/* the timed-out call */
	rpcauth_invalcred(f->task);
	KUNIT_EXPECT_TRUE(test, test_bit(RPCAUTH_CRED_UPTODATE, &r2->cr_flags));
	r3 = auk_lookup(test, a);
	KUNIT_EXPECT_PTR_EQ(test, r3, r1);
	KUNIT_EXPECT_TRUE(test, test_bit(RPCAUTH_CRED_UPTODATE, &r3->cr_flags));
	put_rpccred(r3);
	put_rpccred(r2);
	put_rpccred(r1);
}

/*
 * A user namespace whose maps are not the identity.  create_user_ns() is not
 * exported, so build the struct by hand: unx_marshal() reads only
 * clnt->cl_cred->user_ns and from_kuid_munged()/from_kgid_munged() read only
 * its uid_map and gid_map (one base extent), so no reference is taken or
 * dropped: the namespace and the cred that names it are kunit allocations
 * that are never put_cred()'d.  kuid/kgid AUK_NS_LOWER.. appear as AUK_NS_FIRST..
 */
#define AUK_NS_FIRST	70000
#define AUK_NS_LOWER	500
#define AUK_NS_COUNT	3000	/* covers every id the cases use */

static struct rpc_clnt *auk_userns_clnt(struct kunit *test)
{
	struct auk *f = test->priv;
	struct user_namespace *ns = kunit_kzalloc(test, sizeof(*ns), GFP_KERNEL);
	struct cred *cl_cred = kunit_kzalloc(test, sizeof(*cl_cred), GFP_KERNEL);
	struct rpc_clnt *clnt = kunit_kzalloc(test, sizeof(*clnt), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ns);
	KUNIT_ASSERT_NOT_NULL(test, cl_cred);
	KUNIT_ASSERT_NOT_NULL(test, clnt);
	ns->parent = &init_user_ns;
	ns->level = 1;
	ns->uid_map.extent[0] = (struct uid_gid_extent){
		.first = AUK_NS_FIRST, .lower_first = AUK_NS_LOWER,
		.count = AUK_NS_COUNT };
	ns->uid_map.nr_extents = 1;
	ns->gid_map.extent[0] = ns->uid_map.extent[0];
	ns->gid_map.nr_extents = 1;
	cl_cred->user_ns = ns;
	clnt->cl_cred = cl_cred;
	clnt->cl_nodelen = f->clnt->cl_nodelen;
	memcpy(clnt->cl_nodename, f->clnt->cl_nodename, clnt->cl_nodelen);
	return clnt;
}

/* r marshalled through clnt is the AUTH_SYS bytes of c mapped into clnt's ns */
static void auk_expect_wire_clnt(struct kunit *test, struct rpc_clnt *clnt,
				 struct rpc_cred *r, const struct cred *c,
				 u8 *got)
{
	struct auk *f = test->priv;
	struct user_namespace *ns = clnt->cl_cred ?
		clnt->cl_cred->user_ns : &init_user_ns;
	unsigned int glen, wlen = auk_golden(ns, c, f->want);

	f->task->tk_client = clnt;
	glen = auk_marshal(test, r, got);
	f->task->tk_client = f->clnt;
	KUNIT_EXPECT_EQ(test, glen, wlen);
	KUNIT_EXPECT_MEMEQ(test, got, f->want, min(glen, wlen));
}

/*
 * The kuid/kgid to wire mapping happens in unx_marshal() through the calling
 * clnt's user namespace, not when the rpc_cred is cached: the same cached
 * rpc_cred marshalled through a client in a namespace with a non-identity map
 * carries that namespace's ids, and through the init-namespace client the
 * kernel ids.  A mapping moved to cache time would send one client's ids on
 * the other.
 */
static void auk_userns_wire(struct kunit *test)
{
	struct auk *f = test->priv;
	struct rpc_clnt *nsclnt = auk_userns_clnt(test);
	const struct cred *c = auk_cred(test, 1000, 1001, 3, 2000);
	struct rpc_cred *r, *hit;
	unsigned int ilen, nlen;

	auk_evict(test);
	r = auk_lookup(test, c);
	hit = auk_lookup(test, c);
	KUNIT_EXPECT_PTR_EQ(test, hit, r);
	/* the ns map must be a real remap for the case to prove anything */
	KUNIT_ASSERT_NE(test, from_kuid_munged(nsclnt->cl_cred->user_ns,
					       KUIDT_INIT(1000)), 1000u);

	auk_expect_wire_clnt(test, f->clnt, hit, c, f->cached);
	auk_expect_wire_clnt(test, nsclnt, hit, c, f->fresh);
	ilen = auk_golden(&init_user_ns, c, f->got);
	nlen = auk_golden(nsclnt->cl_cred->user_ns, c, f->want);
	KUNIT_EXPECT_EQ(test, ilen, nlen);
	KUNIT_EXPECT_NE(test, 0, memcmp(f->got, f->want, min(ilen, nlen)));

	/* and again in the other order, on the first cached cred */
	auk_expect_wire_clnt(test, nsclnt, r, c, f->fresh);
	auk_expect_wire_clnt(test, f->clnt, r, c, f->cached);
	put_rpccred(hit);
	put_rpccred(r);
}

static void auk_pin(struct kunit *test, unsigned int cpu)
{
	KUNIT_ASSERT_EQ(test, 0, set_cpus_allowed_ptr(current, cpumask_of(cpu)));
	KUNIT_ASSERT_EQ(test, cpu, (unsigned int)raw_smp_processor_id());
}

/*
 * Each CPU's slot holds its own cred: a lookup on CPU A, another identity on
 * CPU B, and back on A hits A's cred, while B's lookup hits B's.  A change of
 * identity on one CPU does not evict or taint the other's slot.
 */
static void auk_two_cpu(struct kunit *test)
{
	const struct cred *a = auk_cred(test, 1000, 1001, 3, 2000);
	const struct cred *b = auk_cred(test, 2000, 1001, 3, 2000);
	unsigned int cpu_a, cpu_b;
	struct rpc_cred *ra, *rb, *rb_a, *ra2, *rb2;

	cpu_a = get_cpu();
	put_cpu();
	cpu_b = cpumask_any_but(cpu_online_mask, cpu_a);
	if (cpu_b >= nr_cpu_ids)
		kunit_skip(test, "needs two online CPUs");

	auk_evict(test);
	ra = auk_lookup(test, a);		/* A's slot: a */
	auk_expect_wire(test, ra, a);

	auk_pin(test, cpu_b);
	auk_evict(test);
	rb = auk_lookup(test, b);		/* B's slot: b */
	KUNIT_EXPECT_PTR_NE(test, rb, ra);
	auk_expect_wire(test, rb, b);
	/* a on B must miss: B's slot holds b, not A's cred */
	rb_a = auk_lookup(test, a);		/* B's slot: its own cred for a */
	KUNIT_EXPECT_PTR_NE(test, rb_a, ra);
	KUNIT_EXPECT_PTR_NE(test, rb_a, rb);
	auk_expect_wire(test, rb_a, a);

	auk_pin(test, cpu_a);
	ra2 = auk_lookup(test, a);		/* A's slot still holds ra */
	KUNIT_EXPECT_PTR_EQ(test, ra2, ra);
	auk_expect_wire(test, ra2, a);
	put_rpccred(ra2);
	ra2 = auk_lookup(test, b);		/* b on A misses; A's slot: b */
	KUNIT_EXPECT_PTR_NE(test, ra2, rb);
	KUNIT_EXPECT_PTR_NE(test, ra2, ra);
	auk_expect_wire(test, ra2, b);
	put_rpccred(ra2);

	auk_pin(test, cpu_b);
	rb2 = auk_lookup(test, a);		/* B's slot still holds rb_a */
	KUNIT_EXPECT_PTR_EQ(test, rb2, rb_a);
	auk_expect_wire(test, rb2, a);
	put_rpccred(rb2);
	put_rpccred(rb_a);
	put_rpccred(rb);
	auk_pin(test, cpu_a);
	put_rpccred(ra);
}

static struct kunit_case auk_cases[] = {
	KUNIT_CASE(auk_wire),
	KUNIT_CASE(auk_fresh_uid),
	KUNIT_CASE(auk_fresh_groups),
	KUNIT_CASE(auk_fresh_many_groups),
	KUNIT_CASE(auk_equal_cred_hits),
	KUNIT_CASE(auk_lifetime),
	KUNIT_CASE(auk_invalcred_shared),
	KUNIT_CASE(auk_userns_wire),
	KUNIT_CASE(auk_two_cpu),
	KUNIT_CASE(auk_borrow_no_leak),
	KUNIT_CASE(auk_borrow_outlives_slot),
	{}
};

static struct kunit_suite auk_suite = {
	.name = "sunrpc_auth_unix",
	.init = auk_init,
	.test_cases = auk_cases,
};

kunit_test_suite(auk_suite);

MODULE_DESCRIPTION("KUnit tests for the SUNRPC AUTH_UNIX per-CPU rpc_cred");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
