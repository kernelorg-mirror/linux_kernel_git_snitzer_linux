// SPDX-License-Identifier: GPL-2.0-only

#include <kunit/device.h>
#include <kunit/test.h>
#include <kunit/static_stub.h>
#include <kunit/skbuff.h>

#include <linux/bitmap.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/highmem.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/workqueue.h>
#include <linux/sched.h>
#include <linux/net.h>
#include <linux/panic.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <net/sock.h>
#include <linux/percpu_counter.h>
#include <linux/skbuff.h>
#include <linux/sunrpc/clnt.h>
#include <linux/sunrpc/msg_prot.h>
#include <linux/sunrpc/svcauth.h>
#include <linux/sunrpc/svcsock.h>
#include <linux/unaligned.h>

#include <net/hotdata.h>
#include <net/net_namespace.h>
#include <net/page_pool/cfg.h>
#include <net/page_pool/helpers.h>
#include <net/rx_loan.h>
#include <net/tcp.h>
#include <net/xdp.h>

#include "netns.h"

#define SVCSOCK_RX_TEST_PROGRAM	100003
#define SVCSOCK_RX_TEST_VERSION	3
#define SVCSOCK_RX_TEST_PROCEDURE	7
/* The default budget each test starts with, so that its records loan. */
#define SVCSOCK_RX_LOAN_BUDGET	1024

/*
 * A WARN_ON_ONCE() site is spent at its first hit, and on an architecture
 * without a bug table (no __WARN_FLAGS, e.g. UML) DO_ONCE_LITE_IF() spends it
 * even when the warning is suppressed, so an earlier test that reached the
 * same site leaves nothing to count.  With a bug table, report_bug() checks
 * suppression before the once flag and the site stays armed.  Count exactly
 * one warning where the site cannot already be spent, and at most one
 * elsewhere; callers assert the result and state of the warning path either
 * way.
 */
#ifdef __WARN_FLAGS
#define SVCSOCK_EXPECT_ONCE_WARNING(test) \
	KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1)
#else
#define SVCSOCK_EXPECT_ONCE_WARNING(test) \
	KUNIT_EXPECT_LE(test, KUNIT_SUPPRESSED_WARNING_COUNT(), 1)
#endif

/* The listener and TLS holds, visible to KUnit only (svcsock.c). */
void svc_tcp_rx_hold_listener(struct svc_sock *svsk);
void svc_tcp_rx_hold_drop(struct svc_sock *svsk);
void svc_tcp_rx_hold_conn(struct svc_sock *svsk);
/* SVC_TCP_RX_RCVBUF_MIN, the clamp below which write budgets are off. */
unsigned int svc_tcp_rx_kunit_rcvbuf_min(void);

struct svcsock_rx_fixture {
	struct svc_sock *svsk;
	struct svc_rqst *rqstp;
};

struct svcsock_rx_actor_state {
	unsigned int frags;
	bool complete;
};

static void svcsock_rx_free_state(void *data);
static void svcsock_rx_write(struct page *page, unsigned int offset,
			     const void *source, unsigned int len);

static const struct svc_procedure svcsock_rx_test_procedures[] = {
	[SVCSOCK_RX_TEST_PROCEDURE] = {
		.pc_xdr_bvec = 1,
	},
};

static const struct svc_version svcsock_rx_test_version = {
	.vs_vers = SVCSOCK_RX_TEST_VERSION,
	.vs_nproc = ARRAY_SIZE(svcsock_rx_test_procedures),
	.vs_proc = svcsock_rx_test_procedures,
};

static const struct svc_version *svcsock_rx_test_versions[] = {
	[SVCSOCK_RX_TEST_VERSION] = &svcsock_rx_test_version,
};

static struct svc_program svcsock_rx_test_program = {
	.pg_prog = SVCSOCK_RX_TEST_PROGRAM,
	.pg_lovers = SVCSOCK_RX_TEST_VERSION,
	.pg_hivers = SVCSOCK_RX_TEST_VERSION,
	.pg_nvers = ARRAY_SIZE(svcsock_rx_test_versions),
	.pg_vers = svcsock_rx_test_versions,
	.pg_name = "svcsock-rx-kunit",
};

static void svcsock_rx_free_page(void *data)
{
	put_page(data);
}

static struct page *svcsock_rx_alloc_page(struct kunit *test)
{
	struct page *page = alloc_page(GFP_KERNEL);

	if (!page)
		return NULL;
	if (kunit_add_action_or_reset(test, svcsock_rx_free_page, page))
		return NULL;
	return page;
}

struct svcsock_rx_pp {
	struct page_pool *pool;
	struct page *page;
};

static void svcsock_rx_pp_release(void *data)
{
	struct svcsock_rx_pp *pp = data;

	if (pp->page)
		page_pool_put_full_page(pp->pool, pp->page, false);
	page_pool_destroy(pp->pool);
}

/* One page from a private page pool, returned and destroyed with the test. */
static struct page *svcsock_rx_alloc_pp_page(struct kunit *test,
					     struct svcsock_rx_pp **out)
{
	struct page_pool_params params = {
		.order = 0,
		.pool_size = 16,
		.nid = NUMA_NO_NODE,
	};
	struct svcsock_rx_pp *pp;

	if (!IS_ENABLED(CONFIG_PAGE_POOL))
		kunit_skip(test, "CONFIG_PAGE_POOL is not set");
	pp = kunit_kzalloc(test, sizeof(*pp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pp);
	pp->pool = page_pool_create(&params);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pp->pool));
	pp->page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	if (!pp->page)
		page_pool_destroy(pp->pool);
	KUNIT_ASSERT_NOT_NULL(test, pp->page);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, svcsock_rx_pp_release, pp),
			0);
	if (out)
		*out = pp;
	return pp->page;
}

static long svcsock_rx_pp_refs(struct page *page)
{
	return atomic_long_read(netmem_get_pp_ref_count_ref(page_to_netmem(page)));
}

static struct svc_rqst *
svcsock_rx_alloc_request_sized(struct kunit *test,
			       struct svcsock_rx_fixture *fixture,
			       unsigned int entries, unsigned int capacity)
{
	struct svc_rqst *rqstp;
	unsigned int i;

	rqstp = kunit_kzalloc(test, sizeof(*rqstp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rqstp);
	rqstp->rq_pages = kunit_kcalloc(test, capacity,
					sizeof(*rqstp->rq_pages), GFP_KERNEL);
	rqstp->rq_bvec = kunit_kcalloc(test, entries,
				       sizeof(*rqstp->rq_bvec), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rqstp->rq_pages);
	KUNIT_ASSERT_NOT_NULL(test, rqstp->rq_bvec);
	for (i = 0; i < capacity; i++) {
		rqstp->rq_pages[i] = svcsock_rx_alloc_page(test);
		KUNIT_ASSERT_NOT_NULL(test, rqstp->rq_pages[i]);
	}

	rqstp->rq_tcp_rx = svc_tcp_rx_state_alloc_entries(entries, capacity,
							  GFP_KERNEL,
							  NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, rqstp->rq_tcp_rx);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							svcsock_rx_free_state,
						      rqstp->rq_tcp_rx), 0);
	rqstp->rq_xprt = &fixture->svsk->sk_xprt;
	rqstp->rq_server = fixture->svsk->sk_xprt.xpt_server;
	rqstp->rq_maxpages = capacity;
	rqstp->rq_maxbvecs = entries;
	rqstp->rq_arg.head[0].iov_base = page_address(rqstp->rq_pages[0]);
	rqstp->rq_arg.head[0].iov_len = PAGE_SIZE;
	rqstp->rq_arg.pages = rqstp->rq_pages;
	return rqstp;
}

/* Defined with the credit tests below. */
static void svcsock_rx_credit_forget_action(void *svsk);

static struct svcsock_rx_fixture *
svcsock_rx_alloc_fixture_sized(struct kunit *test, unsigned int entries,
			       unsigned int capacity)
{
	struct svcsock_rx_fixture *fixture;
	struct svc_serv *serv;

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	fixture->svsk = kunit_kzalloc(test,
				      struct_size(fixture->svsk, sk_pages, capacity),
			GFP_KERNEL);
	if (fixture->svsk)
		svc_tcp_rx_wait_init(fixture->svsk);
	serv = kunit_kzalloc(test, sizeof(*serv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture->svsk);
	KUNIT_ASSERT_NOT_NULL(test, serv);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  svcsock_rx_credit_forget_action,
						  fixture->svsk), 0);

	fixture->svsk->sk_rx = svc_tcp_rx_state_alloc_entries(entries, capacity,
							      GFP_KERNEL,
							      NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, fixture->svsk->sk_rx);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							svcsock_rx_free_state,
						      fixture->svsk->sk_rx), 0);

	serv->sv_max_mesg = capacity * PAGE_SIZE;
	serv->sv_nprogs = 1;
	serv->sv_programs = &svcsock_rx_test_program;
	fixture->svsk->sk_maxpages = capacity;
	fixture->svsk->sk_xprt.xpt_server = serv;
	/* Classification looks up the budget of the transport's namespace. */
	fixture->svsk->sk_xprt.xpt_net = &init_net;
	fixture->rqstp = svcsock_rx_alloc_request_sized(test, fixture, entries,
							capacity);
	return fixture;
}

static struct svcsock_rx_fixture *
svcsock_rx_alloc_fixture(struct kunit *test, unsigned int capacity)
{
	return svcsock_rx_alloc_fixture_sized(test, svc_pages_to_bvecs(capacity),
					      capacity);
}

static int svcsock_rx_real_thread(void *data)
{
	return 0;
}

static void svcsock_rx_real_destroy(void *data)
{
	struct svc_serv *serv = data;

	svc_destroy(&serv);
}

/*
 * Saves and restores swap the connection's receive state with a request's,
 * and svc_rqst_free() frees whichever state its request holds at the end:
 * free the state the connection holds then, not the one it started with.
 */
static void svcsock_rx_real_sk_rx_free(void *data)
{
	struct svc_sock *svsk = data;

	svcsock_rx_free_state(svsk->sk_rx);
	svsk->sk_rx = NULL;
}

static void svcsock_rx_real_rqst_free(void *data)
{
	struct svc_rqst *rqstp = data;
	struct svc_tcp_rx_state *state = rqstp->rq_tcp_rx;

	/*
	 * A case that stops partway leaves a record in the state: release it
	 * as svcsock_rx_free_state() does, so that svc_rqst_free() frees an
	 * empty state.  A state whose references cannot be released is left.
	 */
	if (state->mode != SVC_TCP_RX_EMPTY && !state->terminal &&
	    svc_tcp_rx_release_refs(state))
		rqstp->rq_tcp_rx = NULL;
	else if (state->mode != SVC_TCP_RX_EMPTY || state->terminal)
		svc_tcp_rx_reset(state);
	svc_rqst_free(rqstp);
}

/*
 * A request on @serv, as a server thread holds one: from svc_rqst_alloc(),
 * its pages and rq_arg set by svc_alloc_arg(), on the connection of @svsk.
 */
static struct svc_rqst *svcsock_rx_real_request(struct kunit *test,
						struct svc_serv *serv,
						struct svc_sock *svsk)
{
	struct svc_rqst *rqstp;

	rqstp = svc_rqst_alloc(serv, &serv->sv_pools[0], NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, rqstp);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				svcsock_rx_real_rqst_free, rqstp), 0);
	KUNIT_ASSERT_TRUE(test, svc_alloc_arg(rqstp));
	rqstp->rq_xprt = &svsk->sk_xprt;
	return rqstp;
}

/*
 * A real service of @bufsize, a request from svc_rqst_alloc() whose rq_arg
 * svc_alloc_arg() sets, as for a server thread, and a connection's receive
 * state sized as svc_setup_socket() sizes it.  The svc_sock holds no socket.
 */
static struct svcsock_rx_fixture *
svcsock_rx_real_fixture(struct kunit *test, unsigned int bufsize)
{
	struct svcsock_rx_fixture *fixture;
	struct svc_serv *serv;
	unsigned long pages;

	serv = svc_create(&svcsock_rx_test_program, bufsize,
			  svcsock_rx_real_thread);
	KUNIT_ASSERT_NOT_NULL(test, serv);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				svcsock_rx_real_destroy, serv), 0);
	pages = svc_serv_maxpages(serv);

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	fixture->svsk = kunit_kzalloc(test,
				      struct_size(fixture->svsk, sk_pages, pages),
				      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture->svsk);
	svc_tcp_rx_wait_init(fixture->svsk);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				svcsock_rx_credit_forget_action,
				fixture->svsk), 0);
	fixture->svsk->sk_rx =
		svc_tcp_rx_state_alloc_entries(svc_serv_maxbvecs(serv), pages,
					       GFP_KERNEL, NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, fixture->svsk->sk_rx);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				svcsock_rx_real_sk_rx_free,
				fixture->svsk), 0);
	fixture->svsk->sk_maxpages = pages;
	fixture->svsk->sk_xprt.xpt_server = serv;
	/* Classification looks up the budget of the transport's namespace. */
	fixture->svsk->sk_xprt.xpt_net = &init_net;

	fixture->rqstp = svcsock_rx_real_request(test, serv, fixture->svsk);
	return fixture;
}

/*
 * svcsock_rx_real_fixture() whose request holds @pages pages: a service's
 * requests hold sv_max_mesg in pages plus three, and sv_max_mesg is the
 * payload plus a page.  The smallest real request holds five.
 */
static struct svcsock_rx_fixture *
svcsock_rx_real_fixture_pages(struct kunit *test, unsigned int pages)
{
	struct svcsock_rx_fixture *fixture;

	KUNIT_ASSERT_GE(test, pages, 5U);
	fixture = svcsock_rx_real_fixture(test, (pages - 4) * PAGE_SIZE);
	KUNIT_ASSERT_EQ(test, fixture->rqstp->rq_maxpages, (unsigned long)pages);
	return fixture;
}

static void svcsock_rx_fill_body(u8 *body, unsigned int len, u32 direction,
				 u32 auth)
{
	unsigned int i;

	for (i = 0; i < len; i++)
		body[i] = (u8)(0x31 + i * 17);
	put_unaligned_be32(0x10203040, body);
	put_unaligned_be32(direction, body + XDR_UNIT);
	put_unaligned_be32(RPC_VERSION, body + 2 * XDR_UNIT);
	put_unaligned_be32(SVCSOCK_RX_TEST_PROGRAM, body + 3 * XDR_UNIT);
	put_unaligned_be32(SVCSOCK_RX_TEST_VERSION, body + 4 * XDR_UNIT);
	put_unaligned_be32(SVCSOCK_RX_TEST_PROCEDURE, body + 5 * XDR_UNIT);
	put_unaligned_be32(auth, body + 6 * XDR_UNIT);
}

static void svcsock_rx_fill_record(u8 *record, unsigned int body_len,
				   bool final, u32 direction, u32 auth)
{
	u32 marker = body_len;

	if (final)
		marker |= RPC_LAST_STREAM_FRAGMENT;
	put_unaligned_be32(marker, record);
	svcsock_rx_fill_body(record + sizeof(rpc_fraghdr), body_len,
			     direction, auth);
}

static void svcsock_rx_fill_fragment(u8 *fragment, const u8 *body,
				     unsigned int body_offset,
				     unsigned int fragment_len, bool final)
{
	u32 marker = fragment_len;

	if (final)
		marker |= RPC_LAST_STREAM_FRAGMENT;
	put_unaligned_be32(marker, fragment);
	memcpy(fragment + sizeof(rpc_fraghdr), body + body_offset, fragment_len);
}

static struct sk_buff *
svcsock_rx_build_page_skb(struct kunit *test, const void *bytes,
			  unsigned int len, struct page **head_page,
			  unsigned int *head_refs)
{
	struct sk_buff *skb;
	struct page *page;

	KUNIT_ASSERT_LE(test, len, (unsigned int)SKB_WITH_OVERHEAD(PAGE_SIZE));
	page = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	get_page(page);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							svcsock_rx_free_page, page), 0);
	skb = build_skb(page_address(page), PAGE_SIZE);
	if (!skb) {
		put_page(page);
		KUNIT_FAIL(test, "build_skb failed");
		return NULL;
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							kunit_action_kfree_skb, skb), 0);
	__skb_put_data(skb, bytes, len);
	*head_page = page;
	*head_refs = page_ref_count(page);
	return skb;
}

static struct sk_buff *
svcsock_rx_build_linear_skb(struct kunit *test, const void *bytes,
			    unsigned int len)
{
	struct sk_buff *skb = alloc_skb(len, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, skb);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							kunit_action_kfree_skb, skb), 0);
	__skb_put_data(skb, bytes, len);
	return skb;
}

static struct page *
svcsock_rx_add_frag(struct kunit *test, struct sk_buff *skb,
		    unsigned int index, const void *bytes, unsigned int len,
		    unsigned int offset, unsigned int *refs)
{
	struct page *page = alloc_page(GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_LE(test, offset + len, (unsigned int)PAGE_SIZE);
	get_page(page);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							svcsock_rx_free_page, page), 0);
	svcsock_rx_write(page, offset, bytes, len);
	skb_add_rx_frag(skb, index, page, offset, len, PAGE_SIZE);
	*refs = page_ref_count(page);
	return page;
}

static struct page *
svcsock_rx_add_compound_frag(struct kunit *test, struct sk_buff *skb,
			     unsigned int index, const void *bytes,
			     unsigned int len, unsigned int offset,
			     unsigned int *refs)
{
	struct page *page;
	unsigned int first;

	KUNIT_ASSERT_GT(test, offset + len, (unsigned int)PAGE_SIZE);
	KUNIT_ASSERT_LE(test, offset + len, 2U * PAGE_SIZE);
	page = alloc_pages(GFP_KERNEL | __GFP_COMP, 1);
	KUNIT_ASSERT_NOT_NULL(test, page);
	get_page(page);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							svcsock_rx_free_page, page), 0);
	first = PAGE_SIZE - offset;
	svcsock_rx_write(page, offset, bytes, first);
	svcsock_rx_write(page + 1, 0, bytes + first, len - first);
	skb_add_rx_frag(skb, index, page, offset, len, 2 * PAGE_SIZE);
	*refs = page_ref_count(page);
	return page;
}

static void svcsock_rx_attach_frag_list(struct kunit *test,
					struct sk_buff *parent,
					struct sk_buff *child)
{
	KUNIT_ASSERT_PTR_EQ(test, skb_shinfo(parent)->frag_list, NULL);
	skb_shinfo(parent)->frag_list = child;
	parent->len += child->len;
	parent->data_len += child->len;
	parent->truesize += child->truesize;
	kunit_remove_action(test, kunit_action_kfree_skb, child);
}

static void svcsock_rx_expect_bvec_bytes(struct kunit *test,
					 struct svc_tcp_rx_state *state,
					const u8 *expected, unsigned int len)
{
	unsigned int index, cursor = 0;

	for (index = 0; index < state->lt.count; index++) {
		const struct bio_vec *bvec = &state->lt.bvec[index];
		void *address;

		KUNIT_ASSERT_LE(test, cursor + bvec->bv_len, len);
		address = kmap_local_page(bvec->bv_page);
		KUNIT_EXPECT_MEMEQ(test, address + bvec->bv_offset,
				   expected + cursor, bvec->bv_len);
		kunmap_local(address);
		cursor += bvec->bv_len;
	}
	KUNIT_EXPECT_EQ(test, cursor, len);
}

static void svcsock_rx_expect_unpublished(struct kunit *test,
					  const struct svc_rqst *rqstp)
{
	KUNIT_EXPECT_NE(test, rqstp->rq_tcp_rx->mode,
			(u8)SVC_TCP_RX_PUBLISHED);
	KUNIT_EXPECT_PTR_EQ(test, rqstp->rq_xprt_ctxt, NULL);
	KUNIT_EXPECT_PTR_EQ(test, rqstp->rq_arg.bvec, NULL);
	KUNIT_EXPECT_EQ(test, rqstp->rq_arg.bvec_count, 0U);
}

static int svcsock_rx_run_actor(struct svc_rqst *rqstp,
				struct svcsock_rx_actor_state *ctx,
				read_descriptor_t *desc,
				struct sk_buff *skb, unsigned int offset,
				unsigned int len)
{
	return svc_tcp_recv_actor_kunit(rqstp, &ctx->frags,
					 &ctx->complete, desc, skb, offset, len);
}

struct svcsock_rx_read_sock_io {
	struct sk_buff *skb;
	unsigned int offset;
	unsigned int len;
};

struct svcsock_rx_socket_owner {
	struct socket *sock;
	const struct proto_ops *ops;
};

static int svcsock_rx_test_read_sock(struct sock *sk, read_descriptor_t *desc,
				     sk_read_actor_t actor)
{
	struct svcsock_rx_read_sock_io *io = sk->sk_user_data;

	return actor(desc, io->skb, io->offset, io->len);
}

static const struct proto_ops svcsock_rx_test_proto_ops = {
	.read_sock = svcsock_rx_test_read_sock,
};

static void svcsock_rx_release_socket(void *data)
{
	struct svcsock_rx_socket_owner *owner = data;

	owner->sock->ops = owner->ops;
	sock_release(owner->sock);
}

/*
 * svc_xprt_received() asks a transport left with XPT_DATA whether it has
 * write space.  The outer-receive tests expect XPT_CLOSE, which is queued
 * without asking; answering "no" here makes a record that was delivered
 * instead fail those expectations rather than call through a NULL
 * xpt_ops.
 */
static int svcsock_rx_test_has_wspace(struct svc_xprt *xprt)
{
	return 0;
}

static const struct svc_xprt_ops svcsock_rx_test_xprt_ops = {
	.xpo_has_wspace	= svcsock_rx_test_has_wspace,
};

/*
 * The one pool the transport enqueues on, empty: the service's own, the
 * one svc_xprt_enqueue() picks for it.
 */
static struct svc_pool *svcsock_rx_test_pool(struct kunit *test,
					     struct svcsock_rx_fixture *fixture)
{
	struct svc_pool *pool = &fixture->rqstp->rq_server->sv_pools[0];

	KUNIT_ASSERT_TRUE(test, lwq_empty(&pool->sp_xprts));
	return pool;
}

static struct svc_pool *
svcsock_rx_prepare_outer_receive(struct kunit *test,
				 struct svcsock_rx_fixture *fixture,
				 struct sk_buff *skb)
{
	struct svcsock_rx_read_sock_io *io;
	struct svcsock_rx_socket_owner *owner;
	struct svc_pool *pool;
	struct socket *sock;
	int ret;

	ret = sock_create_kern(&init_net, AF_INET, SOCK_STREAM, IPPROTO_TCP,
			       &sock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	owner = kunit_kmalloc(test, sizeof(*owner), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, owner);
	owner->sock = sock;
	owner->ops = sock->ops;
	sock->ops = &svcsock_rx_test_proto_ops;
	ret = kunit_add_action_or_reset(test, svcsock_rx_release_socket, owner);
	KUNIT_ASSERT_EQ(test, ret, 0);

	io = kunit_kzalloc(test, sizeof(*io), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, io);
	io->skb = skb;
	io->len = skb->len;
	sock->sk->sk_user_data = io;
	fixture->svsk->sk_sock = sock;
	fixture->svsk->sk_sk = sock->sk;

	pool = svcsock_rx_test_pool(test, fixture);

	fixture->svsk->sk_xprt.xpt_ops = &svcsock_rx_test_xprt_ops;
	kref_init(&fixture->svsk->sk_xprt.xpt_ref);
	INIT_LIST_HEAD(&fixture->svsk->sk_xprt.xpt_list);
	INIT_LIST_HEAD(&fixture->svsk->sk_xprt.xpt_deferred);
	INIT_LIST_HEAD(&fixture->svsk->sk_xprt.xpt_users);
	set_bit(XPT_BUSY, &fixture->svsk->sk_xprt.xpt_flags);
	return pool;
}

static void svcsock_rx_expect_outer_close(struct kunit *test,
					  struct svcsock_rx_fixture *fixture,
					  struct svc_pool *pool)
{
	struct svc_xprt *queued;

	KUNIT_EXPECT_TRUE(test,
			  test_bit(XPT_CLOSE,
				   &fixture->svsk->sk_xprt.xpt_flags));
	queued = lwq_dequeue(&pool->sp_xprts, struct svc_xprt, xpt_ready);
	KUNIT_EXPECT_PTR_EQ(test, queued, &fixture->svsk->sk_xprt);
	if (queued)
		percpu_counter_dec(&pool->sp_sockets_queued);
	KUNIT_EXPECT_TRUE(test, lwq_empty(&pool->sp_xprts));
	clear_bit(XPT_BUSY, &fixture->svsk->sk_xprt.xpt_flags);
}

static void svcsock_rx_clear_fault(void *unused)
{
	(void)unused;
	svc_tcp_rx_kunit_fault_set(SVC_TCP_RX_KUNIT_FAULT_NONE, 0);
}

enum svcsock_rx_split_kind {
	SVCSOCK_RX_SPLIT_CLASSIFIER,
	SVCSOCK_RX_SPLIT_MARKER,
};

struct svcsock_rx_split_param {
	enum svcsock_rx_split_kind kind;
	unsigned int split;
	u32 auth;
};

#define SVCSOCK_RX_CLASSIFIER_SPLIT(_split, _auth) \
	{ SVCSOCK_RX_SPLIT_CLASSIFIER, (_split), (_auth) }
#define SVCSOCK_RX_MARKER_SPLIT(_split, _auth) \
	{ SVCSOCK_RX_SPLIT_MARKER, (_split), (_auth) }

static const struct svcsock_rx_split_param svcsock_rx_split_params[] = {
	SVCSOCK_RX_CLASSIFIER_SPLIT(0, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(1, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(2, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(3, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(4, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(5, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(6, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(7, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(8, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(9, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(10, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(11, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(12, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(13, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(14, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(15, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(16, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(17, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(18, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(19, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(20, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(21, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(22, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(23, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(24, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(25, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(26, RPC_AUTH_NULL),
	SVCSOCK_RX_CLASSIFIER_SPLIT(27, RPC_AUTH_UNIX),
	SVCSOCK_RX_CLASSIFIER_SPLIT(28, RPC_AUTH_NULL),
	SVCSOCK_RX_MARKER_SPLIT(1, RPC_AUTH_NULL),
	SVCSOCK_RX_MARKER_SPLIT(2, RPC_AUTH_UNIX),
	SVCSOCK_RX_MARKER_SPLIT(3, RPC_AUTH_NULL),
};

static void
svcsock_rx_split_param_desc(const struct svcsock_rx_split_param *param,
			    char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "%s-%u-auth-%s",
		 param->kind == SVCSOCK_RX_SPLIT_CLASSIFIER ?
			"classifier" : "marker",
		 param->split,
		 param->auth == RPC_AUTH_NULL ? "null" : "sys");
}

KUNIT_ARRAY_PARAM(svcsock_rx_split, svcsock_rx_split_params,
		  svcsock_rx_split_param_desc);

static void svcsock_rx_actor_split_test(struct kunit *test)
{
	const struct svcsock_rx_split_param *param = test->param_value;
	enum { BODY_LEN = 7 * XDR_UNIT + 19 };
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = sizeof(record) };
	struct page *page;
	unsigned int refs;
	struct sk_buff *skb;
	unsigned int first_len;
	int ret;

	svcsock_rx_fill_record(record, BODY_LEN, true, RPC_CALL, param->auth);
	skb = svcsock_rx_build_page_skb(test, record, sizeof(record), &page,
					&refs);
	first_len = param->kind == SVCSOCK_RX_SPLIT_CLASSIFIER ?
			sizeof(rpc_fraghdr) + param->split : param->split;

	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb, 0,
				   first_len);
	KUNIT_ASSERT_EQ(test, ret, (int)first_len);
	KUNIT_EXPECT_FALSE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, desc.error, 0);
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 0U);
	svcsock_rx_expect_unpublished(test, fixture->rqstp);
	if (param->kind == SVCSOCK_RX_SPLIT_CLASSIFIER) {
		KUNIT_EXPECT_EQ(test, state->lt.body_bytes, (u32)param->split);
		KUNIT_EXPECT_EQ(test, state->fixed_bytes, (u32)param->split);
	} else {
		KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
		KUNIT_EXPECT_EQ(test, fixture->svsk->sk_tcplen,
				(u32)param->split);
	}
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);

	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb,
				   first_len, sizeof(record) - first_len);
	KUNIT_ASSERT_EQ(test, ret, (int)(sizeof(record) - first_len));
	KUNIT_EXPECT_TRUE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, desc.error, 0);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_MIXED);
	KUNIT_EXPECT_EQ(test, state->reason, (u8)SVC_TCP_RX_REASON_NONE);
	KUNIT_EXPECT_EQ(test, state->lt.body_bytes, (u32)BODY_LEN);
	KUNIT_EXPECT_EQ(test, state->fixed_bytes, 7U * XDR_UNIT);
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 1U);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs + 1);
	svcsock_rx_expect_unpublished(test, fixture->rqstp);

	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_publish(fixture->svsk, fixture->rqstp), 0);
	/* What was validated at publish is not walked again. */
	KUNIT_EXPECT_TRUE(test, fixture->rqstp->rq_arg.flags &
				XDRBUF_BVECS_CHECKED);
	kunit_kfree_skb(test, skb);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
	KUNIT_EXPECT_MEMEQ(test, page_address(fixture->rqstp->rq_pages[0]),
			   record + sizeof(rpc_fraghdr), 7 * XDR_UNIT);
	svcsock_rx_expect_bvec_bytes(test, state,
				     record + sizeof(rpc_fraghdr) + 7 * XDR_UNIT,
				     BODY_LEN - 7 * XDR_UNIT);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
	KUNIT_EXPECT_FALSE(test, fixture->rqstp->rq_arg.flags &
				 XDRBUF_BVECS_CHECKED);
}

/* A whole record at or below svc_tcp_rx_copy_below is copied, not loaned. */
static void svcsock_rx_small_record_copied_test(struct kunit *test)
{
	enum { BODY_LEN = 7 * XDR_UNIT + 19 };
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = sizeof(record) };
	struct page *page;
	unsigned int refs;
	struct sk_buff *skb;
	int ret;

	svc_tcp_rx_copy_below = BODY_LEN;
	svcsock_rx_fill_record(record, BODY_LEN, true, RPC_CALL, RPC_AUTH_UNIX);
	skb = svcsock_rx_build_page_skb(test, record, sizeof(record), &page,
					&refs);
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb, 0,
				   sizeof(record));
	KUNIT_ASSERT_EQ(test, ret, (int)sizeof(record));
	KUNIT_EXPECT_TRUE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_COPY);
	KUNIT_EXPECT_EQ(test, state->reason, (u8)SVC_TCP_RX_REASON_SMALL);
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 0U);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
	kunit_kfree_skb(test, skb);
}

/*
 * The placement case's hook, standing in for nfs3svc_rx_target() (sunrpc
 * cannot link nfsd; nfsd_bvec_kunit.c runs the real hook and decoder): its
 * record's data is at 64 + the handle's length (AUTH_UNIX with an empty
 * credential, a null verifier), offset3's low word at 48 + that, and it
 * names nothing before the data length word (at 60 + that) is readable.  It
 * reports any offset, sector aligned or not, so that the transport's own
 * guards are what decline.
 */
static u32 svcsock_rx_place_hook(u32 vers, u32 proc, const __be32 *head,
				 unsigned int len, struct svc_rx_place *place)
{
	unsigned int fh, count_end;

	/* as nfs3svc_rx_target(): nothing is named until the data length is */
	if (!place || len < 44)
		return 0;
	fh = be32_to_cpu(head[40 / XDR_UNIT]);
	count_end = 64 + fh;
	if (fh > 64 || len < count_end)
		return 0;
	place->payload = 64 + fh;
	place->align = offset_in_page(be32_to_cpu(head[(48 + fh) / XDR_UNIT]));
	return 0;
}

static void svcsock_rx_place_unhook(void *unused)
{
	svc_rx_target_unregister(SVCSOCK_RX_TEST_PROGRAM);
}

struct svcsock_rx_place_case {
	const char	*name;
	u32		offset;		/* offset3's low word */
	u32		data;		/* count3 and the data's length */
	u32		auth;
	bool		two_frags;	/* the header in a first fragment */
	bool		save_restore;	/* save+restore after the first skb */
	unsigned int	pad;		/* expected; 0: not placed */
	unsigned int	fh;		/* file handle length (0: 32) */
	unsigned int	first;		/* wire bytes of the first skb (0: 1024) */
	unsigned int	second;		/* wire bytes of the second skb (0: 1024) */
};

/*
 * The table holds at 4, 16 and 64 KiB pages: PS is a page of data, and a
 * pad that depends on the page size is offset3's offset in a page less P
 * (P96: P = 96, the 32-byte handle; P128: the 64-byte one), mod PAGE_SIZE.
 * Pads that do not depend on it (offset3 512 or 1536) stay literal.
 */
#define PS		PAGE_SIZE
#define P96(off)	((unsigned int)(((off) - 96) & ~PAGE_MASK))
#define P128(off)	((unsigned int)(((off) - 128) & ~PAGE_MASK))

static const struct svcsock_rx_place_case svcsock_rx_place_cases[] = {
	{ "align-0", 0, PS, RPC_AUTH_UNIX, false, false, P96(0) },
	{ "align-512", 512, PS, RPC_AUTH_UNIX, false, false, 416 },
	{ "align-1536", 1536, PS, RPC_AUTH_UNIX, false, false, 1440 },
	{ "auth-null", PS, PS, RPC_AUTH_NULL, false, false, P96(PS) },
	/* the transport's guards, whatever the hook says */
	{ "pad-not-xdr", 1, PS, RPC_AUTH_UNIX, false, false, 0 },
	{ "header-past-head", 4, PS, RPC_AUTH_UNIX, false, false, 0 },
	{ "gss", 0, PS, RPC_AUTH_GSS, false, false, 0 },
	{ "two-fragments", 0, PS, RPC_AUTH_UNIX, true, false, 0 },
	/* pad pushes the 3680-byte record onto a second page */
	{ "save-restore", 0, 3584, RPC_AUTH_UNIX, false, true, P96(0) },
	/* the header split by a segment: the first skb ends N past the prefix */
	{ "split-28", 0, PS, RPC_AUTH_UNIX, false, false, P96(0), 0,
	  sizeof(rpc_fraghdr) + 28 + 28 },
	/* the first skb ends exactly at the end of the call prefix */
	{ "split-0", 0, PS, RPC_AUTH_UNIX, false, false, P96(0), 0,
	  sizeof(rpc_fraghdr) + 28 },
	/* a split that is not a whole number of words */
	{ "split-30", 0, PS, RPC_AUTH_UNIX, false, false, P96(0), 0,
	  sizeof(rpc_fraghdr) + 28 + 30 },
	/* three skbs: two pending rounds (body 56, then 76 of 96 needed) */
	{ "split-3way", 0, PS, RPC_AUTH_UNIX, false, false, P96(0), 0,
	  sizeof(rpc_fraghdr) + 28 + 28, 20 },
	/* the head fills 512 bytes with no payload named (fh > 64): baseline */
	{ "split-no-payload", 0, PS, RPC_AUTH_UNIX, false, false, 0, 80,
	  sizeof(rpc_fraghdr) + 28 + 28, 600 },
	{ "split-84", 0, PS, RPC_AUTH_UNIX, false, false, P128(0), 64,
	  sizeof(rpc_fraghdr) + 28 + 84 },
	{ "split-1448", 512, PS, RPC_AUTH_UNIX, false, false, 416, 0, 1448 },
	{ "split-28-save-restore", 0, 3584, RPC_AUTH_UNIX, false, true,
	  P96(0), 0, sizeof(rpc_fraghdr) + 28 + 28 },
	/* a control: GSS declines at the first call, never pending (as base) */
	{ "split-gss", 0, PS, RPC_AUTH_GSS, false, false, 0, 0,
	  sizeof(rpc_fraghdr) + 28 + 28 },
};

#undef P128
#undef P96
#undef PS

static void svcsock_rx_place_desc(const struct svcsock_rx_place_case *c,
				  char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(svcsock_rx_place, svcsock_rx_place_cases,
		  svcsock_rx_place_desc);

/*
 * A copied NFSv3 WRITE is placed so that its payload starts at offset3's
 * offset in a page (pad = align - P, mod PAGE_SIZE), and only where the
 * published head stays XDR aligned, holds the whole header and the record
 * fits the arena; else it keeps the baseline layout.  Either way the
 * published xdr_buf decodes: the header inline in the head, then the data.
 * COPY mode only: no fixture leaves a WRITE payload in MIXED arena holes.
 */
static void svcsock_rx_write_placement_copy_test(struct kunit *test)
{
	enum { FRAG1 = 512 };
	const struct svcsock_rx_place_case *c = test->param_value;
	const unsigned int FH = c->fh ? c->fh : 32;
	const unsigned int P = 28 + 12 + 4 + FH + 20;
	unsigned int body_len = P + c->data;
	unsigned int frags = c->two_frags ? 2 : 1;
	unsigned int wire = frags * sizeof(rpc_fraghdr) + body_len;
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture(test, 4096);
	struct svc_rqst *rqstp = fixture->rqstp;
	struct svc_tcp_rx_state *state = rqstp->rq_tcp_rx;
	u8 *record = kunit_kzalloc(test, wire, GFP_KERNEL);
	u8 *body = kunit_kzalloc(test, body_len, GFP_KERNEL);
	u8 *out = kunit_kzalloc(test, body_len, GFP_KERNEL);
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = wire };
	struct xdr_buf payload;
	struct xdr_stream xdr;
	unsigned int i, pad, at, nskb = 0;
	struct sk_buff *skb;
	bool tainted = test_taint(TAINT_WARN);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, record);
	KUNIT_ASSERT_NOT_NULL(test, body);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_ASSERT_EQ(test, svc_rx_target_register(SVCSOCK_RX_TEST_PROGRAM,
						     svcsock_rx_place_hook), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				svcsock_rx_place_unhook, NULL), 0);
	svc_tcp_rx_copy_below = body_len;
	svcsock_rx_fill_body(body, body_len, RPC_CALL, c->auth);
	put_unaligned_be32(0, body + 28);		/* cred length */
	put_unaligned_be32(RPC_AUTH_NULL, body + 32);	/* verf flavor */
	put_unaligned_be32(0, body + 36);		/* verf length */
	put_unaligned_be32(FH, body + 40);		/* fh length */
	memset(body + 44, 0x5a, FH);
	put_unaligned_be32(0, body + 44 + FH);		/* offset3 hi */
	put_unaligned_be32(c->offset, body + 48 + FH);	/* offset3 lo */
	put_unaligned_be32(c->data, body + 52 + FH);	/* count3 */
	put_unaligned_be32(2, body + 56 + FH);		/* FILE_SYNC */
	put_unaligned_be32(c->data, body + 60 + FH);	/* data length */
	for (i = P; i < body_len; i++)
		body[i] = (u8)(i * 7 + 1);
	if (c->two_frags) {
		svcsock_rx_fill_fragment(record, body, 0, FRAG1, false);
		svcsock_rx_fill_fragment(record + sizeof(rpc_fraghdr) + FRAG1,
					 body, FRAG1, body_len - FRAG1, true);
	} else {
		svcsock_rx_fill_fragment(record, body, 0, body_len, true);
	}

	/* Feed the record in 1 KiB skbs, the first fragment in its own. */
	for (i = 0; i < wire; ) {
		unsigned int n = min_t(unsigned int, wire - i,
				       c->two_frags && !i ?
				       sizeof(rpc_fraghdr) + FRAG1 :
				       !i && c->first ? c->first :
				       nskb == 1 && c->second ? c->second :
				       1024);
		struct page *page;
		unsigned int refs;

		skb = svcsock_rx_build_page_skb(test, record + i, n, &page,
						&refs);
		ret = svcsock_rx_run_actor(rqstp, &actor, &desc, skb, 0, n);
		KUNIT_ASSERT_EQ(test, ret, (int)n);
		kunit_kfree_skb(test, skb);
		if (!i && c->save_restore) {
			KUNIT_ASSERT_FALSE(test, actor.complete);
			KUNIT_EXPECT_EQ(test, (unsigned int)state->pad,
					c->first ? 0 : c->pad);
			KUNIT_ASSERT_EQ(test,
					svc_tcp_save_pages(fixture->svsk, rqstp),
					0);
			KUNIT_ASSERT_EQ(test,
					svc_tcp_restore_pages(fixture->svsk,
							      rqstp), 0);
			KUNIT_ASSERT_PTR_EQ(test, rqstp->rq_tcp_rx, state);
			KUNIT_EXPECT_EQ(test, (unsigned int)state->pad,
					c->first ? 0 : c->pad);
		}
		i += n;
		nskb++;
	}
	KUNIT_ASSERT_TRUE(test, actor.complete);
	/* a record that ends without a named payload is not left pending */
	KUNIT_EXPECT_FALSE(test, state->place_pending);
	if (!c->two_frags)
		KUNIT_ASSERT_EQ(test, state->mode, (u8)SVC_TCP_RX_COPY);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_publish(fixture->svsk, rqstp), 0);
	/* as svc_alloc_arg() sets it: the pages after the head's page */
	rqstp->rq_arg.pages = rqstp->rq_pages + 1;

	pad = (u8 *)rqstp->rq_arg.head[0].iov_base -
	      (u8 *)page_address(rqstp->rq_pages[0]);
	kunit_info(test, "pad %u head %zu page_len %u", pad,
		   rqstp->rq_arg.head[0].iov_len, rqstp->rq_arg.page_len);
	KUNIT_EXPECT_EQ(test, pad, c->pad);
	KUNIT_EXPECT_TRUE(test, IS_ALIGNED(pad, XDR_UNIT));
	KUNIT_EXPECT_TRUE(test, IS_ALIGNED(rqstp->rq_arg.head[0].iov_len,
					   XDR_UNIT));
	KUNIT_ASSERT_EQ(test, rqstp->rq_arg.len, body_len);
	KUNIT_ASSERT_EQ(test, read_bytes_from_xdr_buf(&rqstp->rq_arg, 0, out,
						      body_len), 0);
	for (i = 0; i < body_len && out[i] == body[i]; i++)
		;
	if (i < body_len)
		kunit_info(test, "first difference at %u: %02x, want %02x",
			   i, out[i], body[i]);
	KUNIT_EXPECT_EQ(test, i, body_len);
	/*
	 * As a decoder reads it: the header inline, then the data.  A
	 * two-fragment record may take the loan layout (head = the call
	 * prefix), depending on the skb count against the bvec table, so its
	 * header may cross into the pages; nfsd's decoder has a scratch page
	 * for that (svcxdr_init_decode()), and so does this stream.
	 */
	xdr_init_decode(&xdr, &rqstp->rq_arg, rqstp->rq_arg.head[0].iov_base,
			NULL);
	if (c->two_frags) {
		void *scratch = kunit_kzalloc(test, P, GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, scratch);
		xdr_set_scratch_buffer(&xdr, scratch, P);
	}
	KUNIT_EXPECT_NOT_NULL(test, xdr_inline_decode(&xdr, P));
	KUNIT_EXPECT_TRUE(test, xdr_stream_subsegment(&xdr, &payload,
						      c->data));
	if (pad) {
		/* the data starts at offset3's offset in a page */
		at = pad + P;
		KUNIT_EXPECT_EQ(test, offset_in_page(at),
				offset_in_page(c->offset));
		KUNIT_EXPECT_MEMEQ(test,
				   (u8 *)page_address(rqstp->rq_pages[at / PAGE_SIZE]) +
					offset_in_page(at),
				   body + P,
				   min_t(size_t, c->data,
					 PAGE_SIZE - offset_in_page(at)));
	}
	/* a WARN from an earlier suite in this boot is not this test's */
	if (!tainted)
		KUNIT_EXPECT_FALSE(test, test_taint(TAINT_WARN));
	else
		kunit_info(test, "TAINT_WARN set at entry: WARN check vacuous");
}

/*
 * A small record is copied wherever its marker or call prefix splits across
 * skbs: loaned, it would publish argument pages, and an NFSv4 READ with
 * argument pages is served unconfined.
 */
static void svcsock_rx_small_record_split_test(struct kunit *test)
{
	const struct svcsock_rx_split_param *param = test->param_value;
	enum { BODY_LEN = 7 * XDR_UNIT + 19 };
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = sizeof(record) };
	struct page *page;
	unsigned int refs;
	struct sk_buff *skb;
	unsigned int first_len;
	int ret;

	svc_tcp_rx_copy_below = BODY_LEN;
	svcsock_rx_fill_record(record, BODY_LEN, true, RPC_CALL, param->auth);
	skb = svcsock_rx_build_page_skb(test, record, sizeof(record), &page,
					&refs);
	first_len = param->kind == SVCSOCK_RX_SPLIT_CLASSIFIER ?
			sizeof(rpc_fraghdr) + param->split : param->split;

	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb, 0,
				   first_len);
	KUNIT_ASSERT_EQ(test, ret, (int)first_len);
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb,
				   first_len, sizeof(record) - first_len);
	KUNIT_ASSERT_EQ(test, ret, (int)(sizeof(record) - first_len));
	KUNIT_EXPECT_TRUE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_COPY);
	KUNIT_EXPECT_EQ(test, state->reason, (u8)SVC_TCP_RX_REASON_SMALL);
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 0U);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);

	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_publish(fixture->svsk, fixture->rqstp), 0);
	KUNIT_EXPECT_EQ(test, fixture->rqstp->rq_arg.page_len, 0U);
	KUNIT_EXPECT_EQ(test, fixture->rqstp->rq_arg.len, (u32)BODY_LEN);
	KUNIT_EXPECT_MEMEQ(test, page_address(fixture->rqstp->rq_pages[0]),
			   record + sizeof(rpc_fraghdr), BODY_LEN);
	kunit_kfree_skb(test, skb);
}

/*
 * A caller that has consumed the payload returns the loan early; the
 * end-of-RPC release then finds nothing borrowed and puts nothing twice.
 */
static void svcsock_rx_release_payload_test(struct kunit *test)
{
	enum { BODY_LEN = 7 * XDR_UNIT + 19 };
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = sizeof(record) };
	struct page *page;
	unsigned int refs;
	struct sk_buff *skb;
	int ret;

	svcsock_rx_fill_record(record, BODY_LEN, true, RPC_CALL, RPC_AUTH_UNIX);
	skb = svcsock_rx_build_page_skb(test, record, sizeof(record), &page,
					&refs);
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb, 0,
				   sizeof(record));
	KUNIT_ASSERT_EQ(test, ret, (int)sizeof(record));
	KUNIT_ASSERT_TRUE(test, actor.complete);
	KUNIT_ASSERT_EQ(test, state->lt.refs_acquired, 1U);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_publish(fixture->svsk, fixture->rqstp), 0);
	kunit_kfree_skb(test, skb);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);

	svc_tcp_rx_release_payload(fixture->svsk, fixture->rqstp);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);
	KUNIT_EXPECT_EQ(test, state->lt.refs_released, 1U);
	KUNIT_EXPECT_TRUE(test, state->terminal);
	KUNIT_EXPECT_EQ(test, fixture->rqstp->rq_arg.page_len, 0U);
	/* A second early release is a no-op. */
	svc_tcp_rx_release_payload(fixture->svsk, fixture->rqstp);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);

	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
}

static void svcsock_rx_multifragment_fresh_request_test(struct kunit *test)
{
	enum {
		BODY_LEN = 7 * XDR_UNIT + 23,
		FIRST_FRAGMENT_LEN = 7 * XDR_UNIT + 7,
		SECOND_FRAGMENT_LEN = BODY_LEN - FIRST_FRAGMENT_LEN,
	};
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_rqst *first_rqstp = fixture->rqstp;
	struct svc_rqst *fresh_rqstp =
		svcsock_rx_real_request(test, first_rqstp->rq_server,
					fixture->svsk);
	struct svc_tcp_rx_state *active = first_rqstp->rq_tcp_rx;
	u8 first_fragment[sizeof(rpc_fraghdr) + FIRST_FRAGMENT_LEN];
	u8 second_fragment[sizeof(rpc_fraghdr) + SECOND_FRAGMENT_LEN];
	u8 body[BODY_LEN];
	struct svcsock_rx_actor_state first_actor = {};
	struct svcsock_rx_actor_state second_actor = {};
	read_descriptor_t first_desc = { .count = sizeof(first_fragment) };
	read_descriptor_t second_desc = { .count = sizeof(second_fragment) };
	struct page *first_page, *second_page;
	unsigned int first_refs, second_refs;
	struct sk_buff *first_skb, *second_skb;
	int ret;

	svcsock_rx_fill_body(body, sizeof(body), RPC_CALL, RPC_AUTH_UNIX);
	svcsock_rx_fill_fragment(first_fragment, body, 0,
				 FIRST_FRAGMENT_LEN, false);
	svcsock_rx_fill_fragment(second_fragment, body, FIRST_FRAGMENT_LEN,
				 SECOND_FRAGMENT_LEN, true);
	first_skb = svcsock_rx_build_page_skb(test, first_fragment,
					      sizeof(first_fragment), &first_page,
					      &first_refs);
	second_skb = svcsock_rx_build_page_skb(test, second_fragment,
					       sizeof(second_fragment), &second_page,
					       &second_refs);

	ret = svcsock_rx_run_actor(first_rqstp, &first_actor, &first_desc,
				   first_skb, 0, first_skb->len);
	KUNIT_ASSERT_EQ(test, ret, (int)first_skb->len);
	KUNIT_EXPECT_FALSE(test, first_actor.complete);
	KUNIT_EXPECT_EQ(test, first_actor.frags, 1U);
	KUNIT_EXPECT_EQ(test, active->mode, (u8)SVC_TCP_RX_MIXED);
	KUNIT_EXPECT_EQ(test, active->lt.body_bytes, (u32)FIRST_FRAGMENT_LEN);
	KUNIT_EXPECT_EQ(test, active->lt.refs_acquired, 1U);
	svcsock_rx_expect_unpublished(test, first_rqstp);
	KUNIT_EXPECT_EQ(test, page_ref_count(first_page), first_refs + 1);

	ret = svc_tcp_save_pages(fixture->svsk, first_rqstp);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, fixture->svsk->sk_rx, active);
	KUNIT_EXPECT_EQ(test, page_ref_count(first_page), first_refs + 1);
	svcsock_rx_expect_unpublished(test, first_rqstp);

	ret = svc_tcp_restore_pages(fixture->svsk, fresh_rqstp);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, fresh_rqstp->rq_tcp_rx, active);
	KUNIT_EXPECT_EQ(test, active->lt.body_bytes, (u32)FIRST_FRAGMENT_LEN);
	svcsock_rx_expect_unpublished(test, fresh_rqstp);

	ret = svcsock_rx_run_actor(fresh_rqstp, &second_actor, &second_desc,
				   second_skb, 0, second_skb->len);
	KUNIT_ASSERT_EQ(test, ret, (int)second_skb->len);
	KUNIT_EXPECT_TRUE(test, second_actor.complete);
	KUNIT_EXPECT_EQ(test, active->lt.body_bytes, (u32)BODY_LEN);
	KUNIT_EXPECT_EQ(test, active->lt.refs_acquired, 2U);
	KUNIT_EXPECT_EQ(test, page_ref_count(second_page), second_refs + 1);
	svcsock_rx_expect_unpublished(test, fresh_rqstp);
	ret = svc_tcp_rx_publish(fixture->svsk, fresh_rqstp);
	KUNIT_ASSERT_EQ(test, ret, 0);

	kunit_kfree_skb(test, first_skb);
	kunit_kfree_skb(test, second_skb);
	KUNIT_EXPECT_EQ(test, page_ref_count(first_page), first_refs);
	KUNIT_EXPECT_EQ(test, page_ref_count(second_page), second_refs);
	KUNIT_EXPECT_MEMEQ(test, page_address(fresh_rqstp->rq_pages[0]), body,
			   7 * XDR_UNIT);
	svcsock_rx_expect_bvec_bytes(test, active, body + 7 * XDR_UNIT,
				     BODY_LEN - 7 * XDR_UNIT);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, active);
	KUNIT_EXPECT_EQ(test, page_ref_count(first_page), first_refs - 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(second_page), second_refs - 1);
	KUNIT_EXPECT_EQ(test, active->mode, (u8)SVC_TCP_RX_EMPTY);
	svc_tcp_recv_record_done(fixture->svsk);
	svc_tcp_clear_pages(fixture->svsk);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_datalen, 0U);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_tcplen, 0U);
}

static void svcsock_rx_two_records_one_skb_test(struct kunit *test)
{
	enum {
		FIRST_BODY_LEN = 7 * XDR_UNIT + 11,
		SECOND_BODY_LEN = 7 * XDR_UNIT + 17,
		FIRST_RECORD_LEN = sizeof(rpc_fraghdr) + FIRST_BODY_LEN,
		SECOND_RECORD_LEN = sizeof(rpc_fraghdr) + SECOND_BODY_LEN,
		STREAM_LEN = FIRST_RECORD_LEN + SECOND_RECORD_LEN,
	};
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_rqst *first_rqstp = fixture->rqstp;
	struct svc_rqst *second_rqstp =
		svcsock_rx_real_request(test, first_rqstp->rq_server,
					fixture->svsk);
	u8 stream[STREAM_LEN];
	struct svcsock_rx_actor_state first_actor = {};
	struct svcsock_rx_actor_state second_actor = {};
	read_descriptor_t first_desc = { .count = sizeof(stream) };
	read_descriptor_t second_desc = { .count = SECOND_RECORD_LEN };
	struct page *page;
	unsigned int refs;
	struct sk_buff *skb;
	int consumed;

	svcsock_rx_fill_record(stream, FIRST_BODY_LEN, true, RPC_CALL,
			       RPC_AUTH_NULL);
	svcsock_rx_fill_record(stream + FIRST_RECORD_LEN, SECOND_BODY_LEN,
			       true, RPC_CALL, RPC_AUTH_UNIX);
	skb = svcsock_rx_build_page_skb(test, stream, sizeof(stream), &page,
					&refs);

	consumed = svcsock_rx_run_actor(first_rqstp, &first_actor, &first_desc,
					skb, 0, skb->len);
	KUNIT_ASSERT_EQ(test, consumed, (int)FIRST_RECORD_LEN);
	KUNIT_EXPECT_TRUE(test, first_actor.complete);
	KUNIT_EXPECT_EQ(test, first_rqstp->rq_tcp_rx->lt.refs_acquired, 1U);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs + 1);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_publish(fixture->svsk, first_rqstp), 0);
	KUNIT_EXPECT_MEMEQ(test, page_address(first_rqstp->rq_pages[0]),
			   stream + sizeof(rpc_fraghdr), 7 * XDR_UNIT);
	svcsock_rx_expect_bvec_bytes(test, first_rqstp->rq_tcp_rx,
				     stream + sizeof(rpc_fraghdr) + 7 * XDR_UNIT,
				     FIRST_BODY_LEN - 7 * XDR_UNIT);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt,
			     first_rqstp->rq_tcp_rx);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
	svc_tcp_recv_record_done(fixture->svsk);

	consumed = svcsock_rx_run_actor(second_rqstp, &second_actor,
					&second_desc, skb, FIRST_RECORD_LEN,
					SECOND_RECORD_LEN);
	KUNIT_ASSERT_EQ(test, consumed, (int)SECOND_RECORD_LEN);
	KUNIT_EXPECT_TRUE(test, second_actor.complete);
	KUNIT_EXPECT_EQ(test, second_rqstp->rq_tcp_rx->lt.refs_acquired, 1U);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_rx_sequence, 2ULL);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_publish(fixture->svsk, second_rqstp), 0);

	kunit_kfree_skb(test, skb);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
	KUNIT_EXPECT_MEMEQ(test, page_address(second_rqstp->rq_pages[0]),
			   stream + FIRST_RECORD_LEN + sizeof(rpc_fraghdr),
			   7 * XDR_UNIT);
	svcsock_rx_expect_bvec_bytes(test, second_rqstp->rq_tcp_rx,
				     stream + FIRST_RECORD_LEN + sizeof(rpc_fraghdr) + 7 * XDR_UNIT,
		SECOND_BODY_LEN - 7 * XDR_UNIT);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt,
			     second_rqstp->rq_tcp_rx);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);
	KUNIT_EXPECT_EQ(test, second_rqstp->rq_tcp_rx->mode,
			(u8)SVC_TCP_RX_EMPTY);
}

static void svcsock_rx_prefix_only_then_loan_test(struct kunit *test)
{
	enum {
		FIRST_BODY_LEN = 7 * XDR_UNIT,
		SECOND_BODY_LEN = FIRST_BODY_LEN + 11,
		FIRST_RECORD_LEN = sizeof(rpc_fraghdr) + FIRST_BODY_LEN,
		SECOND_RECORD_LEN = sizeof(rpc_fraghdr) + SECOND_BODY_LEN,
	};
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_rqst *rqstp = fixture->rqstp;
	struct svc_tcp_rx_state *state = rqstp->rq_tcp_rx;
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = FIRST_RECORD_LEN + SECOND_RECORD_LEN };
	u8 stream[FIRST_RECORD_LEN + SECOND_RECORD_LEN];
	struct page *page;
	unsigned int refs;
	struct sk_buff *skb;
	int consumed;

	svcsock_rx_fill_record(stream, FIRST_BODY_LEN, true, RPC_CALL,
			       RPC_AUTH_NULL);
	svcsock_rx_fill_record(stream + FIRST_RECORD_LEN, SECOND_BODY_LEN,
			       true, RPC_CALL, RPC_AUTH_NULL);
	skb = svcsock_rx_build_page_skb(test, stream, sizeof(stream), &page,
					&refs);
	consumed = svcsock_rx_run_actor(rqstp, &actor, &desc, skb, 0,
					 skb->len);
	KUNIT_ASSERT_EQ(test, consumed, (int)FIRST_RECORD_LEN);
	KUNIT_ASSERT_TRUE(test, actor.complete);
	KUNIT_ASSERT_EQ(test, state->mode, (u8)SVC_TCP_RX_MIXED);
	KUNIT_EXPECT_EQ(test, state->lt.count, 0U);
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 0U);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_publish(fixture->svsk, rqstp), 0);
	KUNIT_EXPECT_EQ(test, rqstp->rq_arg.page_mode, XDRBUF_PAGE_ARRAY);
	KUNIT_EXPECT_FALSE(test, rqstp->rq_arg.flags & XDRBUF_BVECS_CHECKED);
	KUNIT_EXPECT_EQ(test, rqstp->rq_arg.page_len, 0U);
	KUNIT_EXPECT_EQ(test, rqstp->rq_arg.head[0].iov_len,
			FIRST_BODY_LEN);
	KUNIT_EXPECT_PTR_EQ(test, rqstp->rq_xprt_ctxt, NULL);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);

	/* A deferral has no context to transfer; this request can receive again. */
	svc_tcp_recv_record_done(fixture->svsk);
	actor.complete = false;
	desc.count = SECOND_RECORD_LEN;
	consumed = svcsock_rx_run_actor(rqstp, &actor, &desc, skb,
					 FIRST_RECORD_LEN, SECOND_RECORD_LEN);
	KUNIT_ASSERT_EQ(test, consumed, (int)SECOND_RECORD_LEN);
	KUNIT_ASSERT_TRUE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 1U);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_publish(fixture->svsk, rqstp), 0);
	KUNIT_EXPECT_PTR_EQ(test, rqstp->rq_xprt_ctxt, state);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
	kunit_kfree_skb(test, skb);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);
}

struct svcsock_rx_clear_param {
	const char *event;
};

static const struct svcsock_rx_clear_param svcsock_rx_clear_params[] = {
	{ .event = "disconnect" },
	{ .event = "shutdown" },
};

static void
svcsock_rx_clear_param_desc(const struct svcsock_rx_clear_param *param,
			    char *desc)
{
	strscpy(desc, param->event, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(svcsock_rx_clear, svcsock_rx_clear_params,
		  svcsock_rx_clear_param_desc);

static void svcsock_rx_socket_owned_clear_test(struct kunit *test)
{
	const struct svcsock_rx_clear_param *param = test->param_value;
	enum { BODY_LEN = 7 * XDR_UNIT + 12 };
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *active = fixture->rqstp->rq_tcp_rx;
	u8 fragment[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = sizeof(fragment) };
	struct page *source_page;
	unsigned int source_refs;
	struct sk_buff *skb;
	unsigned int i;
	unsigned int npages;
	int ret;

	kunit_info(test, "socket-owned clear event: %s\n", param->event);
	svc_tcp_clear_pages(fixture->svsk);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_datalen, 0U);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_tcplen, 0U);

	svcsock_rx_fill_record(fragment, BODY_LEN, false, RPC_CALL,
			       RPC_AUTH_UNIX);
	skb = svcsock_rx_build_page_skb(test, fragment, sizeof(fragment),
					&source_page, &source_refs);
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb, 0,
				   skb->len);
	KUNIT_ASSERT_EQ(test, ret, (int)skb->len);
	KUNIT_EXPECT_FALSE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, active->lt.refs_acquired, 1U);
	svcsock_rx_expect_unpublished(test, fixture->rqstp);
	ret = svc_tcp_save_pages(fixture->svsk, fixture->rqstp);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, fixture->svsk->sk_rx, active);
	KUNIT_EXPECT_EQ(test, page_ref_count(source_page), source_refs + 1);

	/* The request's pages went to the connection, which releases them. */
	npages = DIV_ROUND_UP(fixture->svsk->sk_datalen, PAGE_SIZE);
	svc_tcp_clear_pages(fixture->svsk);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_datalen, 0U);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_tcplen, 0U);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_rx->mode,
			(u8)SVC_TCP_RX_EMPTY);
	KUNIT_EXPECT_EQ(test, page_ref_count(source_page), source_refs);
	for (i = 0; i < npages; i++)
		KUNIT_EXPECT_PTR_EQ(test, fixture->svsk->sk_pages[i], NULL);
	svcsock_rx_expect_unpublished(test, fixture->rqstp);
	kunit_kfree_skb(test, skb);
	KUNIT_EXPECT_EQ(test, page_ref_count(source_page), source_refs - 1);
}

struct svcsock_rx_fault_param {
	unsigned int fail_after;
};

static const struct svcsock_rx_fault_param svcsock_rx_fault_params[] = {
	{ .fail_after = 0 },
	{ .fail_after = 1 },
	{ .fail_after = 2 },
};

static void
svcsock_rx_fault_param_desc(const struct svcsock_rx_fault_param *param,
			    char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "after-%u", param->fail_after);
}

KUNIT_ARRAY_PARAM(svcsock_rx_fault, svcsock_rx_fault_params,
		  svcsock_rx_fault_param_desc);

static void svcsock_rx_append_fault_outer_close_test(struct kunit *test)
{
	const struct svcsock_rx_fault_param *param = test->param_value;
	enum { FRAG_LEN = 8, BODY_LEN = 7 * XDR_UNIT + 3 * FRAG_LEN };
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct page *pages[3];
	unsigned int refs[3];
	struct svc_pool *pool;
	struct sk_buff *skb;
	const u8 *payload;
	unsigned int i;
	u32 acquired;
	u32 released;
	int ret;

	svcsock_rx_fill_record(record, BODY_LEN, true, RPC_CALL, RPC_AUTH_UNIX);
	skb = svcsock_rx_build_linear_skb(test, record,
					  sizeof(rpc_fraghdr) + 7 * XDR_UNIT);
	payload = record + sizeof(rpc_fraghdr) + 7 * XDR_UNIT;
	for (i = 0; i < ARRAY_SIZE(pages); i++) {
		pages[i] = svcsock_rx_add_frag(test, skb, i,
					       payload + i * FRAG_LEN, FRAG_LEN,
					       37 + i * 23, &refs[i]);
	}
	pool = svcsock_rx_prepare_outer_receive(test, fixture, skb);
	ret = kunit_add_action_or_reset(test, svcsock_rx_clear_fault, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	svc_tcp_rx_kunit_fault_set(SVC_TCP_RX_KUNIT_FAULT_APPEND,
				   param->fail_after);

	ret = svc_tcp_recvfrom(fixture->rqstp);
	KUNIT_EXPECT_EQ(test, ret, 0);
	svc_tcp_rx_kunit_fault_observed(&acquired, &released);
	KUNIT_EXPECT_EQ(test, acquired, (u32)param->fail_after);
	KUNIT_EXPECT_EQ(test, released, 0U);
	KUNIT_EXPECT_EQ(test, acquired - released,
			(u32)param->fail_after);
	svcsock_rx_expect_outer_close(test, fixture, pool);
	KUNIT_EXPECT_EQ(test, fixture->rqstp->rq_tcp_rx->mode,
			(u8)SVC_TCP_RX_EMPTY);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_datalen, 0U);
	svcsock_rx_expect_unpublished(test, fixture->rqstp);
	for (i = 0; i < ARRAY_SIZE(pages); i++)
		KUNIT_EXPECT_EQ(test, page_ref_count(pages[i]), refs[i]);
	kunit_kfree_skb(test, skb);
	for (i = 0; i < ARRAY_SIZE(pages); i++)
		KUNIT_EXPECT_EQ(test, page_ref_count(pages[i]), refs[i] - 1);
}

static void svcsock_rx_materialize_fault_outer_close_test(struct kunit *test)
{
	const struct svcsock_rx_fault_param *param = test->param_value;
	enum { FRAG_LEN = 8 };
	/*
	 * The smallest real request's loan table holds the three loans the
	 * fault parameters release: overflow it by one fragment to force
	 * the materialize fallback.
	 */
	struct svcsock_rx_fixture *fixture =
		svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	unsigned int nfrags = state->lt.capacity + 1;
	unsigned int body_len = 7 * XDR_UNIT + nfrags * FRAG_LEN;
	struct page **pages;
	unsigned int *refs;
	struct svc_pool *pool;
	struct sk_buff *skb;
	const u8 *payload;
	unsigned int i;
	u32 acquired;
	u32 released;
	u8 *record;
	int ret;

	KUNIT_ASSERT_GE(test, state->lt.capacity, 3U);
	if (nfrags > MAX_SKB_FRAGS)
		kunit_skip(test, "needs %u fragments in one skb, MAX_SKB_FRAGS is %u",
			   nfrags, (unsigned int)MAX_SKB_FRAGS);
	record = kunit_kzalloc(test, sizeof(rpc_fraghdr) + body_len, GFP_KERNEL);
	pages = kunit_kcalloc(test, nfrags, sizeof(*pages), GFP_KERNEL);
	refs = kunit_kcalloc(test, nfrags, sizeof(*refs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, record);
	KUNIT_ASSERT_NOT_NULL(test, pages);
	KUNIT_ASSERT_NOT_NULL(test, refs);

	svcsock_rx_fill_record(record, body_len, true, RPC_CALL, RPC_AUTH_UNIX);
	skb = svcsock_rx_build_linear_skb(test, record,
					  sizeof(rpc_fraghdr) + 7 * XDR_UNIT);
	payload = record + sizeof(rpc_fraghdr) + 7 * XDR_UNIT;
	for (i = 0; i < nfrags; i++) {
		pages[i] = svcsock_rx_add_frag(test, skb, i,
					       payload + i * FRAG_LEN, FRAG_LEN,
					       29 + i * 17, &refs[i]);
	}
	pool = svcsock_rx_prepare_outer_receive(test, fixture, skb);
	ret = kunit_add_action_or_reset(test, svcsock_rx_clear_fault, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	svc_tcp_rx_kunit_fault_set(SVC_TCP_RX_KUNIT_FAULT_MATERIALIZE,
				   param->fail_after);

	ret = svc_tcp_recvfrom(fixture->rqstp);
	KUNIT_EXPECT_EQ(test, ret, 0);
	svc_tcp_rx_kunit_fault_observed(&acquired, &released);
	KUNIT_EXPECT_EQ(test, acquired, state->lt.capacity);
	KUNIT_EXPECT_EQ(test, released, (u32)param->fail_after);
	KUNIT_EXPECT_EQ(test, acquired - released,
			state->lt.capacity - (u32)param->fail_after);
	svcsock_rx_expect_outer_close(test, fixture, pool);
	KUNIT_EXPECT_EQ(test, fixture->rqstp->rq_tcp_rx->mode,
			(u8)SVC_TCP_RX_EMPTY);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_datalen, 0U);
	svcsock_rx_expect_unpublished(test, fixture->rqstp);
	for (i = 0; i < param->fail_after; i++) {
		void *arena = page_address(fixture->rqstp->rq_pages[0]);

		KUNIT_EXPECT_MEMEQ(test,
				   arena + 7 * XDR_UNIT + i * FRAG_LEN,
				   payload + i * FRAG_LEN, FRAG_LEN);
	}
	for (i = 0; i < nfrags; i++)
		KUNIT_EXPECT_EQ(test, page_ref_count(pages[i]), refs[i]);
	kunit_kfree_skb(test, skb);
	for (i = 0; i < nfrags; i++)
		KUNIT_EXPECT_EQ(test, page_ref_count(pages[i]), refs[i] - 1);
}

static void svcsock_rx_mixed_geometry_lifetime_test(struct kunit *test)
{
	enum {
		HEAD_SUFFIX = 9,
		COMPOUND_LEN = 19,
		CHILD_LEN = 11,
		GRANDCHILD_LEN = 13,
		BODY_LEN = 7 * XDR_UNIT + HEAD_SUFFIX + COMPOUND_LEN +
			   CHILD_LEN + GRANDCHILD_LEN,
	};
	struct svcsock_rx_fixture *fixture =
		svcsock_rx_real_fixture_pages(test, 16);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = sizeof(record) };
	struct sk_buff *root, *clone, *child, *grandchild;
	struct page *root_page, *compound_page, *child_page, *grandchild_page;
	unsigned int root_refs, compound_refs, child_refs, grandchild_refs;
	unsigned int cursor = 7 * XDR_UNIT + HEAD_SUFFIX;
	int ret;

	svcsock_rx_fill_record(record, BODY_LEN, true, RPC_CALL, RPC_AUTH_UNIX);
	root = svcsock_rx_build_page_skb(test, record,
					 sizeof(rpc_fraghdr) + cursor,
					 &root_page, &root_refs);
	compound_page = svcsock_rx_add_compound_frag(test, root, 0,
						     record + sizeof(rpc_fraghdr) + cursor,
						     COMPOUND_LEN, PAGE_SIZE - 7,
						     &compound_refs);
	cursor += COMPOUND_LEN;
	child = svcsock_rx_build_page_skb(test,
					  record + sizeof(rpc_fraghdr) + cursor,
					  CHILD_LEN, &child_page, &child_refs);
	cursor += CHILD_LEN;
	grandchild = svcsock_rx_build_page_skb(test,
					       record + sizeof(rpc_fraghdr) + cursor,
					       GRANDCHILD_LEN, &grandchild_page,
					       &grandchild_refs);
	cursor += GRANDCHILD_LEN;
	KUNIT_ASSERT_EQ(test, cursor, (unsigned int)BODY_LEN);
	svcsock_rx_attach_frag_list(test, child, grandchild);
	svcsock_rx_attach_frag_list(test, root, child);
	clone = skb_clone(root, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clone);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							kunit_action_kfree_skb, clone), 0);

	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, clone, 0,
				   clone->len);
	KUNIT_ASSERT_EQ(test, ret, (int)clone->len);
	KUNIT_EXPECT_EQ(test, desc.error, 0);
	KUNIT_EXPECT_TRUE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_MIXED);
	KUNIT_EXPECT_EQ(test, state->lt.body_bytes, (u32)BODY_LEN);
	KUNIT_EXPECT_EQ(test, state->fixed_bytes, 7U * XDR_UNIT);
	/*
	 * Only the locked (cloned) head's suffix is copied; the frags
	 * after it are loaned as they are, each bvec holding a reference
	 * (the compound frag straddles a subpage, so it is two bvecs).
	 */
	KUNIT_EXPECT_EQ(test, state->lt.copied_bytes, (u32)HEAD_SUFFIX);
	KUNIT_EXPECT_EQ(test, state->lt.borrowed_bytes,
			(u32)(COMPOUND_LEN + CHILD_LEN + GRANDCHILD_LEN));
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 4U);
	KUNIT_EXPECT_EQ(test, page_ref_count(root_page), root_refs);
	KUNIT_EXPECT_EQ(test, page_ref_count(compound_page), compound_refs + 2);
	KUNIT_EXPECT_EQ(test, page_ref_count(child_page), child_refs + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(grandchild_page),
			grandchild_refs + 1);

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_publish(fixture->svsk, fixture->rqstp), 0);
	KUNIT_ASSERT_EQ(test, state->mode, (u8)SVC_TCP_RX_PUBLISHED);
	kunit_kfree_skb(test, clone);
	kunit_kfree_skb(test, root);
	/* The published loans keep the frag pages past the skbs. */
	KUNIT_EXPECT_EQ(test, page_ref_count(root_page), root_refs - 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(compound_page), compound_refs + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(child_page), child_refs);
	KUNIT_EXPECT_EQ(test, page_ref_count(grandchild_page), grandchild_refs);
	KUNIT_EXPECT_MEMEQ(test, page_address(fixture->rqstp->rq_pages[0]),
			   record + sizeof(rpc_fraghdr), 7 * XDR_UNIT);
	svcsock_rx_expect_bvec_bytes(test, state,
				     record + sizeof(rpc_fraghdr) + 7 * XDR_UNIT,
				     BODY_LEN - 7 * XDR_UNIT);

	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
	KUNIT_EXPECT_EQ(test, page_ref_count(compound_page), compound_refs - 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(child_page), child_refs - 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(grandchild_page), grandchild_refs - 1);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
}

/*
 * Two locked skb heads back to back, as TCP receive-queue collapse
 * produces, then borrowable data.  Both locked heads are copied into the
 * rq_pages arena, one after the other, and the borrowed bytes that follow
 * are loaned beside them, not copied over the arena bytes already there.
 */
static void svcsock_rx_back_to_back_locked_heads_test(struct kunit *test)
{
	enum {
		FIRST_LEN = 9,
		SECOND_LEN = 11,
		BORROWED_LEN = 64,
		BODY_LEN = 7 * XDR_UNIT + FIRST_LEN + SECOND_LEN + BORROWED_LEN,
	};
	struct svcsock_rx_fixture *fixture =
		svcsock_rx_real_fixture_pages(test, 16);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = sizeof(record) };
	struct sk_buff *root, *second, *borrowed;
	struct page *borrowed_page;
	unsigned int borrowed_refs;
	unsigned int cursor = 7 * XDR_UNIT + FIRST_LEN;
	int ret;

	svcsock_rx_fill_record(record, BODY_LEN, true, RPC_CALL, RPC_AUTH_UNIX);
	/* linear (kmalloc'd) heads are locked: !head_frag */
	root = svcsock_rx_build_linear_skb(test, record,
					   sizeof(rpc_fraghdr) + cursor);
	second = svcsock_rx_build_linear_skb(test,
					     record + sizeof(rpc_fraghdr) + cursor,
					     SECOND_LEN);
	cursor += SECOND_LEN;
	borrowed = svcsock_rx_build_page_skb(test,
					     record + sizeof(rpc_fraghdr) + cursor,
					     BORROWED_LEN, &borrowed_page,
					     &borrowed_refs);
	cursor += BORROWED_LEN;
	KUNIT_ASSERT_EQ(test, cursor, (unsigned int)BODY_LEN);
	KUNIT_ASSERT_TRUE(test, skb_head_is_locked(root));
	KUNIT_ASSERT_TRUE(test, skb_head_is_locked(second));
	KUNIT_ASSERT_FALSE(test, skb_head_is_locked(borrowed));
	svcsock_rx_attach_frag_list(test, second, borrowed);
	svcsock_rx_attach_frag_list(test, root, second);

	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, root, 0,
				   root->len);
	KUNIT_ASSERT_EQ(test, ret, (int)root->len);
	KUNIT_EXPECT_EQ(test, desc.error, 0);
	KUNIT_EXPECT_TRUE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_MIXED);
	KUNIT_EXPECT_EQ(test, state->lt.body_bytes, (u32)BODY_LEN);
	/* the arena copy of both heads, then the loan */
	KUNIT_EXPECT_EQ(test, state->lt.count, 2U);
	KUNIT_EXPECT_EQ(test, state->lt.copied_bytes,
			(u32)(FIRST_LEN + SECOND_LEN));
	KUNIT_EXPECT_EQ(test, state->lt.borrowed_bytes, (u32)BORROWED_LEN);
	KUNIT_EXPECT_EQ(test, page_ref_count(borrowed_page), borrowed_refs + 1);

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_publish(fixture->svsk, fixture->rqstp), 0);
	KUNIT_ASSERT_EQ(test, state->mode, (u8)SVC_TCP_RX_PUBLISHED);
	KUNIT_EXPECT_MEMEQ(test, page_address(fixture->rqstp->rq_pages[0]),
			   record + sizeof(rpc_fraghdr), 7 * XDR_UNIT);
	svcsock_rx_expect_bvec_bytes(test, state,
				     record + sizeof(rpc_fraghdr) + 7 * XDR_UNIT,
				     BODY_LEN - 7 * XDR_UNIT);

	kunit_kfree_skb(test, root);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
	KUNIT_EXPECT_EQ(test, page_ref_count(borrowed_page), borrowed_refs - 1);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
}

static struct svc_sock *svcsock_rx_credit_sock(struct kunit *test)
{
	struct svc_sock *svsk = kunit_kzalloc(test, sizeof(*svsk), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, svsk);
	svc_tcp_rx_wait_init(svsk);
	kref_init(&svsk->sk_xprt.xpt_ref);
	svsk->sk_xprt.xpt_net = &init_net;
	svsk->sk_xprt.xpt_locallen = sizeof(struct sockaddr_in);
	svsk->sk_xprt.xpt_remotelen = sizeof(struct sockaddr_in);
	svsk->sk_xprt.xpt_local.ss_family = AF_INET;
	svsk->sk_xprt.xpt_remote.ss_family = AF_INET;
	/* Busy transport: real enqueue observes DATA without needing a pool. */
	set_bit(XPT_BUSY, &svsk->sk_xprt.xpt_flags);
	return svsk;
}

/* Defined with the loan fixtures below. */
static struct svc_tcp_rx_state *
svcsock_rx_alloc_state(struct kunit *test, unsigned int capacity);

/*
 * No budget and no fixed factor.  A factor left fixed would outlive the
 * suite in the loaded sunrpc: every transport set up afterwards would be
 * held to it and not to what its skbs are measured to occupy.
 */
static void svcsock_rx_budget_off(void *unused)
{
	svc_tcp_rx_budget_kunit_configure(0, 0, 0);
}

/* A test that fails must not leave a freed transport on the wait list. */
static void svcsock_rx_credit_forget_action(void *svsk)
{
	svc_tcp_rx_credit_forget(svsk);
}

static struct svc_sock *svcsock_rx_credit_sock_forget(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_credit_sock(test);

	KUNIT_ASSERT_NOT_NULL(test, svsk);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_credit_forget_action, svsk), 0);
	return svsk;
}

/*
 * Budget 40 pages, reserve 10, factor 100: a 10-page record costs 11.  Only
 * the head waiter is admitted, credit returns on release, and the pool is
 * whole once no record holds credit.
 */
static void svcsock_rx_credit_fifo_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *c = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *d = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock(test);
	struct svc_sock *sb = svcsock_rx_credit_sock(test);
	struct svc_sock *sc = svcsock_rx_credit_sock(test);
	struct svc_sock *sd = svcsock_rx_credit_sock(test);
	const u32 len = 10 * PAGE_SIZE;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(40, 10, 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_EQ(test, a->cr.credit, 11U);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 8L);
	/* 8 < 11: c waits, then d queues behind it even if credit appears. */
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_credit_admit(sc, c, len));
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_credit_admit(sd, d, len));
	svc_tcp_rx_credit_release(a);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 19L);
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_credit_admit(sd, d, len));
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_credit_admit(sc, c, len));
	KUNIT_EXPECT_TRUE(test, list_empty(&sc->sk_rx_wait.node));
	KUNIT_EXPECT_FALSE(test, list_empty(&sd->sk_rx_wait.node));
	/* Reserve is untouched by ordinary admission. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_reserve_avail(), 10L);
	svc_tcp_rx_credit_forget(sd);
	svc_tcp_rx_credit_release(b);
	svc_tcp_rx_credit_release(c);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 30L);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_reserve_avail(), 10L);
	KUNIT_EXPECT_FALSE(test, a->cr.linked);
	svc_tcp_rx_credit_release(a);	/* exactly once: a second call is a no-op */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 30L);
}

/*
 * With no fixed factor a budget learns what its records hold.  Until one
 * has ended a record is charged all it could hold; then the factor is the
 * most pages a record was lent for each 100 of record, less the page every
 * charge adds: taken at once when higher, kept until two windows of
 * records have stayed below it, left alone by a record that was lent none.
 * A fixed factor overrides it.
 */
static void svcsock_rx_credit_learn_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 256);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 256);
	struct svc_sock *sa = svcsock_rx_credit_sock(test);
	struct svc_sock *sb = svcsock_rx_credit_sock(test);
	const u32 len = 10 * PAGE_SIZE;
	unsigned int ended = 0;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(200, 10, 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_cost_factor(), 0U);

	/*
	 * Nothing learned: all the record could hold, which is more than
	 * the budget (256 entries on every page size; 64 pages are 64
	 * entries on 4 KiB pages, less than the budget), so the oldest
	 * record takes the whole of it and its reserve.
	 */
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_EQ(test, a->cr.credit, 200U);
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_credit_admit(sb, b, len));
	svc_tcp_rx_credit_forget(sb);
	a->fixed_bytes = 0;
	a->lt.body_bytes = len;
	b->fixed_bytes = 0;
	b->lt.body_bytes = len;

	/* 16 pages for 10 of record: 150 covers it with the page added. */
	a->lt.region_count = 16;
	svc_tcp_rx_credit_release(a);
	ended++;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_cost_factor(), 150U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_avail(), 190L);

	/* Charged by what that one held. */
	a->lt.region_count = 0;
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_EQ(test, a->cr.credit, 16U);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_EXPECT_EQ(test, b->cr.credit, 16U);

	/* More than was charged for: taken at once. */
	a->lt.region_count = 21;
	svc_tcp_rx_credit_release(a);
	ended++;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_cost_factor(), 200U);

	/* Fewer does not lower it. */
	b->lt.region_count = 11;
	svc_tcp_rx_credit_release(b);
	ended++;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_cost_factor(), 200U);

	/* A record that was lent no region page teaches nothing. */
	a->lt.region_count = 0;
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_EQ(test, a->cr.credit, 21U);
	svc_tcp_rx_credit_release(a);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_cost_factor(), 200U);

	/* A record cut short is measured by what it received: 6 for 2. */
	a->lt.body_bytes = 2 * PAGE_SIZE;
	a->lt.region_count = 6;
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	svc_tcp_rx_credit_release(a);
	ended++;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_cost_factor(), 250U);
	a->lt.body_bytes = len;

	/*
	 * The window that saw 250 ends and the next passes without it: it
	 * still stands.  Only when a window and the one before it stayed
	 * under it does the estimate come down, and never under one region
	 * page to a page of record.
	 */
	a->lt.region_count = 2;
	for (; ended < 2 * RX_LOAN_COST_WINDOW; ended++) {
		KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
		svc_tcp_rx_credit_release(a);
	}
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_cost_factor(), 250U);
	for (; ended < 3 * RX_LOAN_COST_WINDOW; ended++) {
		KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
		svc_tcp_rx_credit_release(a);
	}
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_cost_factor(), 100U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_avail(), 190L);

	/* A fixed factor is used as it is, whatever was learned. */
	svc_tcp_rx_budget_kunit_configure(200, 10, 100);
	a->lt.region_count = 0;
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_EQ(test, a->cr.credit, 11U);
	svc_tcp_rx_credit_release(a);
}

/* Read whole skbs of @len bytes in @truesize until a sample is taken. */
static void svcsock_rx_geometry_window(struct svc_sock *svsk,
				       unsigned int truesize, unsigned int len)
{
	do {
		svc_tcp_rx_geometry_account(svsk, truesize, len, len);
	} while (svsk->sk_rx_geo_pay);
}

/*
 * A transport's receive buffer is held by what its skbs occupy for each
 * 100 bytes of payload: the higher of its last two samples, a sample being
 * a window's worth of skbs that carry data.  Until it has one it is held
 * to what another transport of its budget measured, or to 150.  A fixed
 * factor overrides all of it.
 */
static void svcsock_rx_geometry_test(struct kunit *test)
{
	struct svc_sock *sa = svcsock_rx_credit_sock(test);
	struct svc_sock *sb = svcsock_rx_credit_sock(test);

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(0, 0, 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_hold_factor(sa), 150U);

	/* A few skbs are counted and are not yet a sample. */
	svc_tcp_rx_geometry_account(sa, 8448, 7740, 7740);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_hold_factor(sa), 150U);
	/* Half of an skb read is half of its memory. */
	svc_tcp_rx_geometry_account(sa, 8448, 7740, 3870);
	KUNIT_EXPECT_EQ(test, sa->sk_rx_geo_mem, 8448U + 4224U);
	KUNIT_EXPECT_EQ(test, sa->sk_rx_geo_pay, 7740U + 3870U);
	/* Nothing read of an skb counts for nothing. */
	svc_tcp_rx_geometry_account(sa, 8448, 7740, 0);
	KUNIT_EXPECT_EQ(test, sa->sk_rx_geo_mem, 8448U + 4224U);
	KUNIT_EXPECT_EQ(test, sa->sk_rx_geo_pay, 7740U + 3870U);
	/*
	 * A small skb is measured as it is: a call in a receive buffer of
	 * its own weighs in a sample as it does in the receive queue.
	 */
	svc_tcp_rx_geometry_account(sa, 8448, 100, 100);
	svc_tcp_rx_geometry_account(sa, 8448, 1023, 1023);
	KUNIT_EXPECT_EQ(test, sa->sk_rx_geo_mem, 8448U + 4224U + 2 * 8448U);
	KUNIT_EXPECT_EQ(test, sa->sk_rx_geo_pay, 7740U + 3870U + 100U + 1023U);

	/*
	 * A window of them is a sample: 8448 bytes for 7740 of payload is
	 * 110 to the 100.  The budget's other transports start from it.
	 */
	svcsock_rx_geometry_window(sa, 8448, 7740);
	KUNIT_EXPECT_EQ(test, sa->sk_rx_geo_factor[0], 110U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_hold_factor(sa), 110U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_hold_factor(sb), 110U);

	/* A whole page to a frame: the higher sample is the one in force. */
	svcsock_rx_geometry_window(sa, 16640, 8960);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_hold_factor(sa), 186U);
	svcsock_rx_geometry_window(sa, 8448, 7740);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_hold_factor(sa), 186U);
	svcsock_rx_geometry_window(sa, 8448, 7740);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_hold_factor(sa), 110U);

	/* Small writes, each in a buffer of its own, are measured as they are. */
	svcsock_rx_geometry_window(sb, 8448, 1024);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_hold_factor(sb), 825U);

	/* A fixed factor is used as it is. */
	svc_tcp_rx_budget_kunit_configure(0, 0, 190);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_hold_factor(sa), 190U);
}

/*
 * Only the oldest in-flight record draws on the reserve (and past the
 * budget); a younger record that outgrows its grant pauses.
 */
static void svcsock_rx_credit_reserve_oldest_test(struct kunit *test)
{
	struct svc_tcp_rx_state *old = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *young = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *so = svcsock_rx_credit_sock(test);
	struct svc_sock *sy = svcsock_rx_credit_sock(test);
	const u32 len = 10 * PAGE_SIZE;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(30, 6, 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(so, old, len));
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sy, young, len));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 2L);
	/* The young record needs 14 > 11 + 2: it takes 2 and pauses. */
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_credit_charge(sy, young, 14));
	KUNIT_EXPECT_EQ(test, young->cr.credit, 13U);
	KUNIT_EXPECT_FALSE(test, list_empty(&sy->sk_rx_wait.node));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_reserve_avail(), 6L);
	/* The oldest may take the whole reserve and then run past the budget. */
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_credit_charge(so, old, 20));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_reserve_avail(), 0L);
	KUNIT_EXPECT_EQ(test, old->cr.credit, 20U);
	KUNIT_EXPECT_EQ(test, old->cr.reserve, 6U);
	KUNIT_EXPECT_EQ(test, old->cr.over, 3U);
	/* Release: the reserve refills, overrun is not returned to the pool. */
	svc_tcp_rx_credit_release(old);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_reserve_avail(), 6L);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 11L);
	/* Now oldest, the paused record completes on the reserve if needed. */
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_credit_charge(sy, young, 14));
	KUNIT_EXPECT_TRUE(test, list_empty(&sy->sk_rx_wait.node));
	svc_tcp_rx_credit_release(young);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 24L);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_reserve_avail(), 6L);
}

/* The window never promises more payload than the locked buffer holds. */
/* Last release disables admission, then every queued transport resumes once. */
static void svcsock_rx_credit_disable_waiters_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *c = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock(test);
	struct svc_sock *sb = svcsock_rx_credit_sock(test);
	struct svc_sock *sc = svcsock_rx_credit_sock(test);
	const u32 len = 10 * PAGE_SIZE;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(10, 0, 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_ASSERT_FALSE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_ASSERT_FALSE(test, svc_tcp_rx_credit_admit(sc, c, len));
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_DATA, &sb->sk_xprt.xpt_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_DATA, &sc->sk_xprt.xpt_flags));
	svc_tcp_rx_budget_kunit_configure(0, 0, 150);
	svc_tcp_rx_credit_release(a);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 0L);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &sb->sk_xprt.xpt_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_DATA, &sc->sk_xprt.xpt_flags));
	KUNIT_EXPECT_EQ(test, kref_read(&sb->sk_xprt.xpt_ref), 1U);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_EXPECT_TRUE(test, list_empty(&sb->sk_rx_wait.node));
	KUNIT_EXPECT_EQ(test, sb->sk_rx_wait.ticket, 0ULL);
	KUNIT_EXPECT_FALSE(test, b->cr.linked);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &sc->sk_xprt.xpt_flags));
	KUNIT_EXPECT_EQ(test, kref_read(&sc->sk_xprt.xpt_ref), 1U);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sc, c, len));
	KUNIT_EXPECT_TRUE(test, list_empty(&sc->sk_rx_wait.node));
	KUNIT_EXPECT_EQ(test, sc->sk_rx_wait.ticket, 0ULL);
	KUNIT_EXPECT_FALSE(test, c->cr.linked);
}

/*
 * Budget 10 = reserve 10, factor 100: the first record takes the whole
 * reserve.  When its loans cannot be accounted for, it is abandoned with its
 * credit still spent, but it no longer blocks the next record from being the
 * oldest, which then progresses on an overrun.
 */
static void svcsock_rx_credit_orphan_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sb = svcsock_rx_credit_sock_forget(test);
	const u32 len = 10 * PAGE_SIZE;

	/*
	 * It orphans a record of the initial namespace's budget: under a
	 * carved region that credit stays spent in the live consumer's share.
	 */
	if (page_pool_rx_region_exists())
		kunit_skip(test, "a region is carved already");
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(10, 10, 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_EQ(test, a->cr.credit, 10U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_reserve_avail(), 0L);
	/* A reference with no loan behind it fails the invariants. */
	a->lt.refs_acquired = 1;
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_release_refs(a), -EINVAL);
	}
	a->lt.refs_acquired = 0;
	KUNIT_EXPECT_FALSE(test, a->cr.linked);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 0L);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_reserve_avail(), 0L);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_EXPECT_TRUE(test, b->cr.linked);
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_credit_charge(sb, b, 5));
	KUNIT_EXPECT_EQ(test, b->cr.over, 5U);
	svc_tcp_rx_credit_release(b);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_reserve_avail(), 0L);
	svc_tcp_rx_credit_release(a);	/* abandoned: nothing to return */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_reserve_avail(), 0L);
}

/*
 * Budget 40, reserve 10, factor 100: a 10-page record costs 11.  A change
 * applies with records in flight; they return their credit to the new
 * budget, and turning admission off lets them finish unthrottled.
 */
static void svcsock_rx_credit_reconfigure_inflight_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sb = svcsock_rx_credit_sock_forget(test);
	const u32 len = 10 * PAGE_SIZE;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(40, 10, 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 19L);
	svc_tcp_rx_budget_kunit_configure(80, 10, 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 48L);
	svc_tcp_rx_credit_release(a);
	svc_tcp_rx_credit_release(b);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 70L);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_reserve_avail(), 10L);

	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	svc_tcp_rx_budget_kunit_configure(0, 0, 150);
	svc_tcp_rx_budget_kunit_default(0, 0);
	/* Off: no wait for credit, whatever the record needs. */
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_credit_charge(sa, a, 100));
	KUNIT_EXPECT_TRUE(test, list_empty(&sa->sk_rx_wait.node));
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_EXPECT_FALSE(test, b->cr.linked);
	svc_tcp_rx_credit_release(a);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 0L);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_reserve_avail(), 0L);
}

/*
 * Budget 10, no reserve, factor 100: a 10-page record costs 11, so a second
 * record waits.  The first ends without waking it (as when the pool's
 * last record ends before a change), leaving a waiter and nothing in
 * flight: nothing else will run the pool, so the change itself must wake
 * the waiter, whether it raises the budget or turns admission off.
 */
static void svcsock_rx_credit_reconfigure_wakes_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *c = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sb = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sc = svcsock_rx_credit_sock_forget(test);
	const u32 len = 10 * PAGE_SIZE;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(10, 0, 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_ASSERT_FALSE(test, svc_tcp_rx_credit_admit(sb, b, len));
	svc_tcp_rx_credit_release(a);
	KUNIT_ASSERT_FALSE(test, test_bit(XPT_DATA, &sb->sk_xprt.xpt_flags));

	/* Raised: the waiter is woken and is admitted. */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_set(20), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &sb->sk_xprt.xpt_flags));
	KUNIT_EXPECT_EQ(test, kref_read(&sb->sk_xprt.xpt_ref), 1U);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_EXPECT_TRUE(test, b->cr.linked);

	/* Strand the next waiter the same way, then turn admission off. */
	svc_tcp_rx_budget_kunit_configure(20, 0, 100);
	KUNIT_ASSERT_FALSE(test, svc_tcp_rx_credit_admit(sc, c, len));
	svc_tcp_rx_credit_release(b);
	KUNIT_ASSERT_FALSE(test, test_bit(XPT_DATA, &sc->sk_xprt.xpt_flags));
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_set(0), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &sc->sk_xprt.xpt_flags));
	KUNIT_EXPECT_EQ(test, kref_read(&sc->sk_xprt.xpt_ref), 1U);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sc, c, len));
	KUNIT_EXPECT_FALSE(test, c->cr.linked);
	KUNIT_EXPECT_TRUE(test, list_empty(&sc->sk_rx_wait.node));
}

/*
 * Budget 20, no reserve, factor 100: records of 5 and 10 pages cost 6 and
 * 11, so with both in flight 3 is left and a third 10-page record is
 * refused, asking for 11.  The 5-page record's release leaves 9 while the
 * other is still in flight: the waiter is not woken, since it would only be
 * refused again.  The last release wakes it, and it is admitted.
 */
static void svcsock_rx_credit_wake_need_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *c = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sb = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sc = svcsock_rx_credit_sock_forget(test);
	const u32 len = 10 * PAGE_SIZE;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(20, 0, 100);
	/* From here wakes are real. */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_set(20), 0);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, 5 * PAGE_SIZE));
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_avail(), 3L);
	KUNIT_ASSERT_FALSE(test, svc_tcp_rx_credit_admit(sc, c, len));
	KUNIT_EXPECT_EQ(test, sc->sk_rx_wait.need, 11U);
	KUNIT_ASSERT_FALSE(test, test_bit(XPT_DATA, &sc->sk_xprt.xpt_flags));

	/* Short of what it asked for, with a record in flight: not woken. */
	svc_tcp_rx_credit_release(a);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_avail(), 9L);
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_DATA, &sc->sk_xprt.xpt_flags));
	KUNIT_EXPECT_FALSE(test, list_empty(&sc->sk_rx_wait.node));

	/* Nothing in flight: woken, and admitted. */
	svc_tcp_rx_credit_release(b);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_avail(), 20L);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &sc->sk_xprt.xpt_flags));
	KUNIT_EXPECT_EQ(test, kref_read(&sc->sk_xprt.xpt_ref), 1U);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sc, c, len));
	KUNIT_EXPECT_TRUE(test, list_empty(&sc->sk_rx_wait.node));
	KUNIT_EXPECT_EQ(test, sc->sk_rx_wait.need, 0U);
	svc_tcp_rx_credit_release(c);
}

static void svcsock_rx_noop_data_ready(struct sock *sk)
{
}

/*
 * Budget 10, no reserve, factor 100: a 10-page record costs 11, so a second
 * record waits.  Arriving data does not re-queue the waiting transport (the
 * credit wake does); once it no longer waits, arriving data marks it again.
 */
static void svcsock_rx_credit_data_ready_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sb = svcsock_rx_credit_sock_forget(test);
	struct sock *sk = kunit_kzalloc(test, sizeof(*sk), GFP_KERNEL);
	const u32 len = 10 * PAGE_SIZE;

	KUNIT_ASSERT_NOT_NULL(test, sk);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	sk->sk_user_data = sb;
	sb->sk_sk = sk;
	sb->sk_odata = svcsock_rx_noop_data_ready;
	svc_tcp_rx_budget_kunit_configure(10, 0, 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_ASSERT_FALSE(test, svc_tcp_rx_credit_admit(sb, b, len));
	svc_data_ready(sk);
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_DATA, &sb->sk_xprt.xpt_flags));
	svc_tcp_rx_credit_forget(sb);
	svc_data_ready(sk);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &sb->sk_xprt.xpt_flags));
	svc_tcp_rx_credit_release(a);
}

/*
 * A TCP socket for svc_data_ready(): @queued bytes past the last read, a
 * receive window of @wnd from that read, a 4 MiB receive buffer.
 */
static struct sock *svcsock_rx_want_sk(struct kunit *test,
				       struct svc_sock *svsk, u32 queued,
				       u32 wnd)
{
	struct tcp_sock *tp = kunit_kzalloc(test, sizeof(*tp), GFP_KERNEL);
	struct sock *sk;

	KUNIT_ASSERT_NOT_NULL(test, tp);
	sk = (struct sock *)tp;
	sk->sk_rcvbuf = 4 << 20;
	tp->copied_seq = 1000;
	tp->rcv_wup = 1000;
	tp->rcv_nxt = 1000 + queued;
	tp->rcv_wnd = wnd;
	inet_csk(sk)->icsk_ack.rcv_mss = 7740;
	sk->sk_user_data = svsk;
	svsk->sk_sk = sk;
	svsk->sk_odata = svcsock_rx_noop_data_ready;
	return sk;
}

/*
 * A drained read of a loaned 1 MiB record with 256 KiB of it in: the rest
 * is wanted, capped at half the receive window still open, or at the share
 * svc_tcp_rx_want_eighths gives.  Not drained, no credit, complete, or
 * TLS: nothing is wanted.
 */
static void svcsock_rx_set_want_test(struct kunit *test)
{
	struct svc_tcp_rx_state *state = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *svsk = svcsock_rx_credit_sock(test);
	struct sock *sk = svcsock_rx_want_sk(test, svsk, 0, 2 << 20);
	struct tcp_sock *tp = tcp_sk(sk);
	const u32 reclen = 1 << 20;
	/* The default, half; the running kernel may have been given another. */
	unsigned int eighths = svc_tcp_rx_kunit_want_eighths(4);

	svsk->sk_marker = cpu_to_be32(RPC_LAST_STREAM_FRAGMENT | reclen);
	svsk->sk_tcplen = sizeof(rpc_fraghdr) + reclen / 4;
	state->cr.credit = 65;

	svc_tcp_rx_set_want(svsk, state, true);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_want, reclen - reclen / 4);
	svc_tcp_rx_set_want(svsk, state, false);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_want, 0U);

	tp->rcv_wnd = 1 << 20;
	svc_tcp_rx_set_want(svsk, state, true);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_want, 512U << 10);
	/* Another share; out of range, it is clamped to the whole window. */
	tp->rcv_wnd = 512U << 10;
	svc_tcp_rx_kunit_want_eighths(6);
	svc_tcp_rx_set_want(svsk, state, true);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_want, 384U << 10);
	svc_tcp_rx_kunit_want_eighths(9);
	svc_tcp_rx_set_want(svsk, state, true);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_want, 512U << 10);
	svc_tcp_rx_kunit_want_eighths(4);
	tp->rcv_wnd = 1 << 20;
	/* What the peer may still send is the window less what it sent. */
	tp->rcv_nxt = tp->rcv_wup + (768U << 10);
	svc_tcp_rx_set_want(svsk, state, true);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_want, 128U << 10);
	tp->rcv_nxt = tp->rcv_wup + (2U << 20);
	svc_tcp_rx_set_want(svsk, state, true);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_want, 0U);
	tp->rcv_nxt = tp->rcv_wup;
	svc_tcp_rx_set_want(svsk, NULL, true);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_want, 0U);

	state->cr.credit = 0;
	svc_tcp_rx_set_want(svsk, state, true);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_want, 0U);

	state->cr.credit = 65;
	svsk->sk_tcplen = sizeof(rpc_fraghdr) + reclen;
	svc_tcp_rx_set_want(svsk, state, true);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_want, 0U);

	svsk->sk_tcplen = sizeof(rpc_fraghdr) - 1;
	svc_tcp_rx_set_want(svsk, state, true);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_want, 0U);

	svsk->sk_tcplen = sizeof(rpc_fraghdr) + reclen / 4;
	set_bit(XPT_TLS_SESSION, &svsk->sk_xprt.xpt_flags);
	svc_tcp_rx_set_want(svsk, state, true);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_want, 0U);

	svc_tcp_rx_kunit_want_eighths(eighths);
}

/*
 * 64 KiB wanted, 16 KiB queued: arriving data marks nothing.  It does once
 * the 64 KiB is queued, under receive memory pressure, with the receive
 * window nearly closed, after a FIN, or with nothing wanted.
 */
static void svcsock_rx_want_data_ready_test(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_credit_sock(test);
	struct sock *sk = svcsock_rx_want_sk(test, svsk, 16 << 10, 1 << 20);
	struct tcp_sock *tp = tcp_sk(sk);
	unsigned long *flags = &svsk->sk_xprt.xpt_flags;

	svsk->sk_rx_want = 64 << 10;
	svc_data_ready(sk);
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_DATA, flags));

	tp->rcv_nxt = 1000 + (64 << 10);
	svc_data_ready(sk);
	KUNIT_EXPECT_TRUE(test, test_and_clear_bit(XPT_DATA, flags));

	tp->rcv_nxt = 1000 + (16 << 10);
	atomic_set(&sk->sk_rmem_alloc, sk->sk_rcvbuf);
	svc_data_ready(sk);
	KUNIT_EXPECT_TRUE(test, test_and_clear_bit(XPT_DATA, flags));
	atomic_set(&sk->sk_rmem_alloc, 0);

	tp->rcv_wnd = (16 << 10) + 7740;
	svc_data_ready(sk);
	KUNIT_EXPECT_TRUE(test, test_and_clear_bit(XPT_DATA, flags));
	tp->rcv_wnd = 1 << 20;

	svc_data_ready(sk);
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_DATA, flags));
	sock_set_flag(sk, SOCK_DONE);
	svc_data_ready(sk);
	KUNIT_EXPECT_TRUE(test, test_and_clear_bit(XPT_DATA, flags));
	sock_reset_flag(sk, SOCK_DONE);

	svsk->sk_rx_want = 0;
	svc_data_ready(sk);
	KUNIT_EXPECT_TRUE(test, test_and_clear_bit(XPT_DATA, flags));
}

static void svcsock_rx_budget_default_off(void *unused)
{
	svc_tcp_rx_budget_kunit_default(0, 0);
}

/*
 * No budget in the initial namespace, a default budget of 20 pages, factor
 * 100: a transport there draws on the default budget.  A 10-page record
 * costs 11, so a second waits; credit returns to the default budget, and
 * the initial namespace's budget is never touched.
 */
static void svcsock_rx_credit_default_budget_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sb = svcsock_rx_credit_sock_forget(test);
	const u32 len = 10 * PAGE_SIZE;
	long init_avail;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);
	svc_tcp_rx_budget_kunit_rcvbuf(svc_tcp_rx_kunit_rcvbuf_min());
	svc_tcp_rx_budget_kunit_default(20, 0);
	/* Whatever an earlier user left in force there, nothing changes it. */
	init_avail = svc_tcp_rx_budget_kunit_avail();
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_TRUE(test, a->cr.linked);
	KUNIT_EXPECT_EQ(test, a->cr.credit, 11U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_default_avail(), 9L);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), init_avail);
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_credit_admit(sb, b, len));
	svc_tcp_rx_credit_release(a);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_default_avail(), 20L);
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	svc_tcp_rx_credit_release(b);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_default_avail(), 20L);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), init_avail);
}

/*
 * A default budget of 20 is in use, and the initial namespace's budget of
 * 10 holds two waiters with nothing in flight.  Turning that budget off
 * wakes the head, which then copies its region records rather than being
 * admitted: it must stop waiting and wake the next, or both are stranded
 * (a waiting transport is not re-queued by arriving data).
 */
static void svcsock_rx_credit_copy_unwaits_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *c = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sb = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sc = svcsock_rx_credit_sock_forget(test);
	const u32 len = 10 * PAGE_SIZE;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	svc_tcp_rx_budget_kunit_default(20, 0);
	svc_tcp_rx_budget_kunit_configure(10, 0, 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_ASSERT_FALSE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_ASSERT_FALSE(test, svc_tcp_rx_credit_admit(sc, c, len));
	svc_tcp_rx_credit_release(a);
	KUNIT_ASSERT_FALSE(test, test_bit(XPT_DATA, &sb->sk_xprt.xpt_flags));

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_set(0), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &sb->sk_xprt.xpt_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_DATA, &sc->sk_xprt.xpt_flags));
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_budget_copy(sb));
	KUNIT_EXPECT_TRUE(test, list_empty(&sb->sk_rx_wait.node));
	KUNIT_EXPECT_NULL(test, sb->sk_rx_wait.budget);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &sc->sk_xprt.xpt_flags));
	KUNIT_EXPECT_EQ(test, kref_read(&sc->sk_xprt.xpt_ref), 1U);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_budget_copy(sc));
	KUNIT_EXPECT_TRUE(test, list_empty(&sc->sk_rx_wait.node));
}

/*
 * No region page is loaned without credit.  With no budget set anywhere a
 * transport's region records are copied, exactly as when another budget is
 * set and its own is 0; a budget it can draw on, its namespace's or the
 * default, is what makes them loans.
 */
static void svcsock_rx_credit_copy_no_budget_test(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_credit_sock_forget(test);

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);
	svc_tcp_rx_budget_kunit_default(0, 0);
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_budget_copy(svsk));

	svc_tcp_rx_budget_kunit_default(20, 0);
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_budget_copy(svsk));
	svc_tcp_rx_budget_kunit_default(0, 0);
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_budget_copy(svsk));

	svc_tcp_rx_budget_kunit_configure(10, 0, 100);
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_budget_copy(svsk));
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_budget_copy(svsk));
}

static void svcsock_rx_region_off(void *unused)
{
	svc_tcp_rx_budget_kunit_region(0, 0);
	svc_tcp_rx_budget_kunit_init();
}

static void svcsock_rx_expect_stats(struct kunit *test,
				    struct svc_tcp_rx_budget *c,
				    const char *prefix)
{
	char buf[256];

	svc_tcp_rx_budget_kunit_stats(c, buf, sizeof(buf));
	KUNIT_EXPECT_TRUE_MSG(test, str_has_prefix(buf, prefix), "%s", buf);
}

/*
 * A split region's read partition has its own pool: its budget is the
 * partition, its reserve 0 (no reserve), and neither the receive clamp nor
 * receive admission on a transport moves it.  Unsplit, it holds what the
 * configured budgets leave of the region, a READ on a budgeted transport
 * draws on the budget its receive draws on, and a READ on a transport
 * whose budget is 0 draws on the read pool.
 */
static void svcsock_rx_read_pool_test(struct kunit *test)
{
	struct svc_tcp_rx_budget *read = svc_tcp_rx_budget_kunit_read();
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *svsk = svcsock_rx_credit_sock_forget(test);
	const u32 len = 5 * PAGE_SIZE;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);
	svc_tcp_rx_budget_kunit_default(0, 0);
	/* A clamp below the floor turns receive budgets off, not this one. */
	svc_tcp_rx_budget_kunit_rcvbuf(0);
	svc_tcp_rx_budget_kunit_region(100, 30);
	svc_tcp_rx_budget_kunit_init();
	svcsock_rx_expect_stats(test, read,
		"budget 30 reserve_size 0 avail 30 reserve 0 inflight 0 waiters 0");
	KUNIT_EXPECT_PTR_EQ(test, svc_tcp_rx_budget_read_for(svsk), read);

	svc_tcp_rx_budget_kunit_configure(10, 0, 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(svsk, a, len));
	KUNIT_ASSERT_TRUE(test, a->cr.linked);
	KUNIT_EXPECT_PTR_NE(test, (void *)a->cr.budget, read);
	svcsock_rx_expect_stats(test, read,
		"budget 30 reserve_size 0 avail 30 reserve 0 inflight 0");
	svc_tcp_rx_credit_release(a);

	/* The configured total (10) comes from svc_tcp_rx_budget_set(). */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_set(10), 0);
	svc_tcp_rx_budget_kunit_region(100, 0);
	svc_tcp_rx_budget_kunit_init();
	svcsock_rx_expect_stats(test, read,
		"budget 90 reserve_size 0 avail 90 reserve 0 inflight 0");
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(svsk, a, len));
	KUNIT_ASSERT_TRUE(test, a->cr.linked);
	KUNIT_EXPECT_PTR_EQ(test, svc_tcp_rx_budget_read_for(svsk),
			    (void *)a->cr.budget);
	svc_tcp_rx_credit_release(a);

	/* A transport whose budget is 0 sends its READs to the read pool. */
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);
	KUNIT_EXPECT_PTR_EQ(test, svc_tcp_rx_budget_read_for(svsk), read);
}

/*
 * The read pool needs neither the receive clamp nor an explicit apply: with
 * svc_tcp_rx_rcvbuf at its default 0 it is on as soon as the region is
 * split, and transport class registration (svc_init_xprt_sock()) configures
 * it.
 */
static void svcsock_rx_read_pool_init_test(struct kunit *test)
{
	struct svc_tcp_rx_budget *read = svc_tcp_rx_budget_kunit_read();

	/*
	 * Its first step stands in no region, which is the real one, if any;
	 * a size configured or asked for by a live consumer counts too.
	 */
	if (page_pool_rx_region_size())
		kunit_skip(test, "a region is carved or configured already");
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);
	svc_tcp_rx_budget_kunit_default(0, 0);
	svc_tcp_rx_budget_kunit_rcvbuf(0);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_set(0), 0);
	svc_tcp_rx_budget_kunit_region(0, 0);
	svc_tcp_rx_budget_kunit_init();
	svcsock_rx_expect_stats(test, read, "budget 0 ");

	svc_tcp_rx_budget_kunit_region(100, 30);
	svc_tcp_rx_budget_kunit_init();
	svcsock_rx_expect_stats(test, read,
		"budget 30 reserve_size 0 avail 30 reserve 0 inflight 0 waiters 0");
}

/* Publish one loaned record of @body_len bytes; returns its loaned page. */
static struct page *svcsock_rx_publish_loan(struct kunit *test,
					    struct svcsock_rx_fixture *fixture,
					    u8 *record, unsigned int body_len,
					    unsigned int *refs)
{
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = sizeof(rpc_fraghdr) + body_len };
	struct sk_buff *skb;
	struct page *page;
	int ret;

	/* The bounce looks up the transport's budget. */
	fixture->svsk->sk_xprt.xpt_net = &init_net;
	svcsock_rx_fill_record(record, body_len, true, RPC_CALL, RPC_AUTH_UNIX);
	skb = svcsock_rx_build_page_skb(test, record,
					sizeof(rpc_fraghdr) + body_len, &page,
					refs);
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb, 0,
				   sizeof(rpc_fraghdr) + body_len);
	KUNIT_ASSERT_EQ(test, ret, (int)(sizeof(rpc_fraghdr) + body_len));
	KUNIT_ASSERT_TRUE(test, actor.complete);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_publish(fixture->svsk, fixture->rqstp), 0);
	kunit_kfree_skb(test, skb);
	return page;
}

/* The WRITE payload view nfsd holds: @len bytes at @offset into the loan. */
static void svcsock_rx_payload_view(struct xdr_buf *payload,
				    struct svc_tcp_rx_state *state,
				    unsigned int offset, unsigned int len)
{
	memset(payload, 0, sizeof(*payload));
	payload->page_mode = XDRBUF_PAGE_BVECS;
	payload->bvec = state->lt.bvec;
	payload->bvec_count = 1;
	payload->bvec_offset = offset;
	payload->page_len = len;
	payload->len = len;
}

/*
 * A loan that holds no region credit has its hole filled in the request's
 * own arena at its record-body offset, returns the loaned page once, and
 * detaches the argument pages; there is nothing to give back afterwards.
 * When that layout cannot meet the alignment nfsd asks for it copies
 * nothing and leaves the loan as it was.
 */
static void svcsock_rx_bounce_arena_test(struct kunit *test)
{
	enum { BODY_LEN = 7 * XDR_UNIT + 300, OFFSET = 8, LEN = 200 };
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct bio_vec out[4];
	struct xdr_buf payload;
	unsigned int refs;
	struct page *page;
	int n;

	page = svcsock_rx_publish_loan(test, fixture, record, BODY_LEN, &refs);
	KUNIT_ASSERT_EQ(test, page_ref_count(page), refs);
	KUNIT_ASSERT_FALSE(test, state->cr.linked);
	svcsock_rx_payload_view(&payload, state, OFFSET, LEN);
	/* Memory offset 36 cannot meet a 512-byte alignment at offset 0. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_bounce(fixture->svsk, fixture->rqstp,
						&payload, 0, 512, out,
						ARRAY_SIZE(out)),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
	KUNIT_EXPECT_FALSE(test, state->terminal);
	/*
	 * At file in-page offset 4, body offset 36 meets a 4-byte memory
	 * alignment but not the 512-byte offset alignment nfsd asks for under
	 * a joint boundary above PAGE_SIZE.  The copy's start is checked; a
	 * page-tiled layout puts every later page joint at the same residue.
	 */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_bounce(fixture->svsk, fixture->rqstp,
						&payload, 4, 512, out,
						ARRAY_SIZE(out)),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
	KUNIT_EXPECT_FALSE(test, state->terminal);
	/*
	 * At file in-page offset 36 the same layout lines up with the file
	 * position and meets the 512-byte alignment.
	 */
	n = svc_tcp_rx_bounce(fixture->svsk, fixture->rqstp, &payload,
			      36, 512, out, ARRAY_SIZE(out));
	KUNIT_ASSERT_EQ(test, n, 1);
	KUNIT_EXPECT_PTR_EQ(test, out[0].bv_page, fixture->rqstp->rq_pages[0]);
	KUNIT_EXPECT_EQ(test, out[0].bv_offset, 7U * XDR_UNIT + OFFSET);
	KUNIT_EXPECT_EQ(test, out[0].bv_len, (unsigned int)LEN);
	KUNIT_EXPECT_MEMEQ(test, page_address(out[0].bv_page) + out[0].bv_offset,
			   record + sizeof(rpc_fraghdr) + 7 * XDR_UNIT + OFFSET,
			   LEN);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);
	KUNIT_EXPECT_EQ(test, state->lt.refs_released, state->lt.refs_acquired);
	KUNIT_EXPECT_TRUE(test, state->terminal);
	KUNIT_EXPECT_EQ(test, state->bounce_pages, 0U);
	KUNIT_EXPECT_EQ(test, fixture->rqstp->rq_arg.page_len, 0U);
	/* A second bounce, and early release, find nothing left to do. */
	KUNIT_EXPECT_LT(test, svc_tcp_rx_bounce(fixture->svsk, fixture->rqstp,
						&payload, 0, 1, out,
						ARRAY_SIZE(out)),
			0);
	svc_tcp_rx_release_payload(fixture->svsk, fixture->rqstp);
	svc_tcp_rx_bounce_done(fixture->rqstp, out, n);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
}

#if IS_ENABLED(CONFIG_PAGE_POOL)
/* A fixture region: pages the test owns, published as the rx region. */
#define SVCSOCK_RX_REGION_ORDER	4
#define SVCSOCK_RX_REGION_PAGES	(1UL << SVCSOCK_RX_REGION_ORDER)
#define SVCSOCK_RX_REGION_READ	4UL
#define SVCSOCK_RX_REGION_WRITE	(SVCSOCK_RX_REGION_PAGES - SVCSOCK_RX_REGION_READ)

struct svcsock_rx_region_fixture {
	struct page *base;
	unsigned long pfn;
	unsigned long freed;	/* pages the test already freed */
};

static void svcsock_rx_region_fixture_free(struct svcsock_rx_region_fixture *f)
{
	unsigned long i;

	for (i = 0; i < SVCSOCK_RX_REGION_PAGES; i++)
		if (!test_bit(i, &f->freed))
			__free_page(f->base + i);
}

static void svcsock_rx_region_fixture_remove(void *data)
{
	/* First, or the retire refunds what was set aside, not the test's. */
	page_pool_rx_region_kunit_remove(false);
	rx_loan_kunit_region_set_aside(false);
	svcsock_rx_region_fixture_free(data);
}

static struct svcsock_rx_region_fixture *
svcsock_rx_region_fixture(struct kunit *test, unsigned long nr_read)
{
	struct svcsock_rx_region_fixture *f;
	int ret;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	f->base = alloc_pages(GFP_KERNEL, SVCSOCK_RX_REGION_ORDER);
	KUNIT_ASSERT_NOT_NULL(test, f->base);
	/* Every region page has its own reference, as alloc_contig gives. */
	split_page(f->base, SVCSOCK_RX_REGION_ORDER);
	f->pfn = page_to_pfn(f->base);
	ret = page_pool_rx_region_kunit_install(f->base,
						SVCSOCK_RX_REGION_PAGES,
						nr_read);
	if (ret)
		svcsock_rx_region_fixture_free(f);
	if (ret == -EBUSY)
		kunit_skip(test, "a fixed rx region already exists");
	KUNIT_ASSERT_EQ(test, ret, 0);
	rx_loan_kunit_region_set_aside(true);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_fixture_remove, f), 0);
	return f;
}

/* Abandon @state's admitted record as svc_tcp_rx_release_refs() does. */
static void svcsock_rx_credit_orphan(struct kunit *test,
				     struct svc_tcp_rx_state *state)
{
	state->lt.refs_acquired = 1;
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_release_refs(state), -EINVAL);
	}
	state->lt.refs_acquired = 0;
	KUNIT_EXPECT_FALSE(test, state->cr.linked);
}

/* The budget of the region credit cases: 34 pages, reserve 1, factor 100. */
static void svcsock_rx_credit_region_budget(void)
{
	svc_tcp_rx_budget_kunit_configure(34, 1, 100);
}

/*
 * Budget 34, reserve 1, factor 100: a 10-page record costs 11.  Credit
 * charged with no region holds no region page: the region's total never
 * counts it, so a region carved later does not start with it spent, nor
 * does one carved while it is held.  Credit charged and abandoned while a
 * region is in place stays spent there until the region goes.  Abandoned
 * credit stays spent in the budget, and a later test asking for the same
 * configuration would find it unchanged: only the fallback-page case below
 * asks for it too, and it releases what it charges.
 */
static void svcsock_rx_credit_orphan_region_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *c = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sb = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sc = svcsock_rx_credit_sock_forget(test);
	const u32 len = 10 * PAGE_SIZE;
	struct svcsock_rx_region_fixture *f;
	long out, orphaned;

	if (rx_loan_region_size())
		kunit_skip(test, "a fixed rx region already exists");
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							svcsock_rx_budget_off, NULL), 0);
	svcsock_rx_credit_region_budget();
	out = rx_loan_region_out();
	orphaned = rx_loan_region_orphaned();
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_EQ(test, a->cr.credit, 11U);
	KUNIT_EXPECT_EQ(test, a->cr.region, 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);
	svcsock_rx_credit_orphan(test, a);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), orphaned);

	/* Charged before the region, abandoned under it: still none of its. */
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sc, c, len));
	KUNIT_EXPECT_EQ(test, c->cr.region, 0U);
	f = svcsock_rx_region_fixture(test, 0);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
	svcsock_rx_credit_orphan(test, c);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 0L);

	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_EXPECT_EQ(test, b->cr.credit, 11U);
	KUNIT_EXPECT_EQ(test, b->cr.region, 11U);
	svcsock_rx_credit_orphan(test, b);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 11L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 11L);

	/* The region goes, every page back: what was kept goes with it. */
	kunit_release_action(test, svcsock_rx_region_fixture_remove, f);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), orphaned);
}

/*
 * Keep the test on the CPU it runs on, so the region's per-CPU caches it
 * fills are the ones it takes from.  Each case runs in its own kthread, so
 * the affinity ends with the case.
 */
static int svcsock_rx_region_pin(struct kunit *test)
{
	int cpu = raw_smp_processor_id();

	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(cpu)),
			0);
	return raw_smp_processor_id();
}

static void svcsock_rx_region_expect_part(struct kunit *test, bool read,
					  unsigned long nfree,
					  unsigned long min_free,
					  unsigned long escaped)
{
	unsigned long st[4];

	page_pool_rx_region_kunit_part(read, st);
	KUNIT_EXPECT_EQ(test, st[0], nfree);
	KUNIT_EXPECT_EQ(test, st[1], min_free);
	KUNIT_EXPECT_EQ(test, st[2], 0UL);	/* take never counts alloc_fail */
	KUNIT_EXPECT_EQ(test, st[3], escaped);
}

/*
 * A split region's partitions, taken and given outside the pools: span,
 * all or nothing, most recently freed first, min_free, a page returning to
 * the partition its address lies in, escape and a page from elsewhere.
 */
static void svcsock_rx_region_take_give_test(struct kunit *test)
{
	struct svcsock_rx_region_fixture *f = svcsock_rx_region_fixture(test,
								    SVCSOCK_RX_REGION_READ);
	struct page *pages[SVCSOCK_RX_REGION_PAGES], *stray;
	const unsigned long total = SVCSOCK_RX_REGION_PAGES;
	const unsigned long read = SVCSOCK_RX_REGION_READ;
	const unsigned long write = SVCSOCK_RX_REGION_WRITE;
	unsigned long pfn = 0;

	svcsock_rx_region_pin(test);

	KUNIT_EXPECT_EQ(test, page_pool_rx_region_size(), total);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_read_pages(), read);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_span(false, &pfn), write);
	KUNIT_EXPECT_EQ(test, pfn, f->pfn);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_span(true, &pfn), read);
	KUNIT_EXPECT_EQ(test, pfn, f->pfn + write);

	KUNIT_EXPECT_EQ(test, page_pool_rx_region_take_pages(true, pages, read + 1),
			0U);
	svcsock_rx_region_expect_part(test, true, read, read, 0);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages, read), read);
	KUNIT_EXPECT_EQ(test, page_to_pfn(pages[0]), f->pfn + total - 1);
	KUNIT_EXPECT_EQ(test, page_to_pfn(pages[read - 1]), f->pfn + write);
	KUNIT_EXPECT_EQ(test, page_ref_count(pages[0]), 1);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_take_pages(true, pages + read, 1),
			0U);
	svcsock_rx_region_expect_part(test, true, 0, 0, 0);
	svcsock_rx_region_expect_part(test, false, write, write, 0);

	/*
	 * One call gives back pages of both partitions, each to its own.  The
	 * write take refilled this CPU's cache with the other ten pages, which
	 * counts as taken from the shard: min_free 0.
	 */
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(false, pages + read, 2),
			2U);
	KUNIT_EXPECT_EQ(test, page_to_pfn(pages[5]), f->pfn + 10);
	page_pool_rx_region_give_pages(pages, read + 2);
	svcsock_rx_region_expect_part(test, true, read, 0, 0);
	svcsock_rx_region_expect_part(test, false, write, 0, 0);

	/*
	 * A double give into a full partition warns, is not stored or put.
	 * Fewer than 32 pages go back through this CPU's cache, so the second
	 * give is caught when the cache drains into the full shard.
	 */
	page_pool_rx_region_kunit_drain(true);
	page_pool_rx_region_kunit_drain(false);
	kunit_warning_suppress(test) {
		page_pool_rx_region_give_pages(pages, 1);
		page_pool_rx_region_kunit_drain(true);
		SVCSOCK_EXPECT_ONCE_WARNING(test);
	}
	svcsock_rx_region_expect_part(test, true, read, 0, 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(pages[0]), 1);

	/*
	 * The page given last comes back first.  This take also refills the
	 * cache with the other three, so they still count as free.
	 */
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages, 1), 1U);
	KUNIT_EXPECT_EQ(test, page_to_pfn(pages[0]), f->pfn + write);

	/*
	 * Allocate it before the escaped page is freed, or the allocator may
	 * hand that region page straight back.
	 */
	stray = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, stray);

	/* Still referenced when given: it escapes, and this reference goes. */
	get_page(pages[0]);
	page_pool_rx_region_give_pages(pages, 1);
	svcsock_rx_region_expect_part(test, true, read - 1, 0, 2);
	KUNIT_EXPECT_EQ(test, page_ref_count(pages[0]), 1);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_capacity(true), 2UL);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_span(true, &pfn), read);
	__set_bit(page_to_pfn(pages[0]) - f->pfn, &f->freed);
	put_page(pages[0]);

	/* A page from outside the region warns, is put and counts nowhere. */
	kunit_warning_suppress(test) {
		page_pool_rx_region_give_pages(&stray, 1);
		SVCSOCK_EXPECT_ONCE_WARNING(test);
	}
	svcsock_rx_region_expect_part(test, true, read - 1, 0, 2);
	svcsock_rx_region_expect_part(test, false, write, 0, 0);
}

/*
 * Unsplit, a read consumer draws on the one shared partition, and a request
 * larger than the partition is refused outright.
 */
static void svcsock_rx_region_unsplit_test(struct kunit *test)
{
	struct svcsock_rx_region_fixture *f = svcsock_rx_region_fixture(test, 0);
	struct page *pages[SVCSOCK_RX_REGION_PAGES + 1];
	unsigned long pfn = 0;

	KUNIT_EXPECT_EQ(test, page_pool_rx_region_read_pages(), 0UL);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_span(true, &pfn), 16UL);
	KUNIT_EXPECT_EQ(test, pfn, f->pfn);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_take_pages(true, pages, 17), 0U);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages, 16),
			16U);
	svcsock_rx_region_expect_part(test, false, 0, 0, 0);
	page_pool_rx_region_give_pages(pages, 16);
	svcsock_rx_region_expect_part(test, false, 16, 0, 0);
}

static void svcsock_rx_region_pool_destroy(void *pool)
{
	page_pool_destroy(pool);
}

/*
 * A record on a fallback page, one the region-bound pool took from the page
 * allocator because its write partition was empty, is a region record: its
 * skb counts the page, the record is admitted and charged for it as for a
 * region page, and its release returns that credit to the region's total
 * and the budget.
 */
static void svcsock_rx_credit_fallback_page_test(struct kunit *test)
{
	const unsigned long write = SVCSOCK_RX_REGION_WRITE;
	struct svcsock_rx_region_fixture *f =
		svcsock_rx_region_fixture(test, SVCSOCK_RX_REGION_READ);
	struct page *taken[SVCSOCK_RX_REGION_PAGES], *page;
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *svsk = svcsock_rx_credit_sock_forget(test);
	struct page_pool *pool;
	struct sk_buff *skb;
	long out;
	u32 need;

	svcsock_rx_region_pin(test);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svcsock_rx_credit_region_budget();
	pool = page_pool_rx_region_kunit_pool();
	KUNIT_ASSERT_FALSE(test, IS_ERR(pool));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_pool_destroy, pool), 0);
	/* Empty the write partition: the pool's next page is a fallback page. */
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(false, taken,
							     write), write);
	page = page_pool_alloc_pages(pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_EXPECT_TRUE(test, page_to_pfn(page) - f->pfn >=
				SVCSOCK_RX_REGION_PAGES);

	skb = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_fill_page_desc(skb, 0, page, 0, PAGE_SIZE);
	skb->len = skb->data_len = PAGE_SIZE;
	need = svc_tcp_rx_skb_region_pages(skb, 0, 0, PAGE_SIZE);
	/* The page is not the skb's to put in this test. */
	skb_shinfo(skb)->nr_frags = 0;
	kfree_skb(skb);
	KUNIT_EXPECT_EQ(test, need, 1U);

	/* Admitted and charged as a region page is. */
	out = rx_loan_region_out();
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(svsk, a, PAGE_SIZE));
	KUNIT_EXPECT_TRUE(test, a->cr.linked);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_charge(svsk, a, need));
	KUNIT_EXPECT_GE(test, a->cr.credit, need);
	KUNIT_EXPECT_EQ(test, a->cr.region, a->cr.credit);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out + a->cr.region);

	/* Its release returns the credit. */
	svc_tcp_rx_credit_release(a);
	KUNIT_EXPECT_FALSE(test, a->cr.linked);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);

	page_pool_put_full_page(pool, page, false);
	page_pool_rx_region_give_pages(taken, write);
}

/* The boot region parameters, restored when the test ends. */
struct svcsock_rx_region_params {
	unsigned int pages;
	unsigned int read_pages;
	bool failed;
};

static void svcsock_rx_region_bind_off(void *data)
{
	struct svcsock_rx_region_params *saved = data;

	page_pool_rx_region_kunit_remove(true);
	page_pool_rx_region_kunit_config(saved->pages, saved->read_pages,
					 saved->failed);
}

/* Skip @test unless the page allocator can give @nr contiguous pages now. */
static void svcsock_rx_region_contig_probe(struct kunit *test, unsigned long nr)
{
#ifdef CONFIG_CONTIG_ALLOC
	struct page *base = alloc_contig_pages(nr, GFP_KERNEL, numa_mem_id(),
					       NULL);

	if (!base)
		kunit_skip(test, "no %lu contiguous pages", nr);
	free_contig_range(page_to_pfn(base), nr);
#else
	kunit_skip(test, "needs CONFIG_CONTIG_ALLOC");
#endif
}

/*
 * The read split's floor, and bind_reads() with no device listed: nothing
 * without a size, never retried after a failed allocation, else it
 * allocates the region itself.  That allocation needs the contiguous pages
 * the other contig cases need: on 64K pages a pageblock is 512 MiB, more
 * than a small guest can isolate, so the case skips as they do.
 */
static void svcsock_rx_region_bind_reads_test(struct kunit *test)
{
	struct svcsock_rx_region_params *saved;
	struct page *pages[SVCSOCK_RX_REGION_PAGES];
	struct svcsock_rx_region_params now;
	unsigned long pfn = 0;

	/*
	 * bind_reads() carves whatever size is in force, so a live consumer's
	 * demand would carve the real region here.
	 */
	if (page_pool_rx_region_size())
		kunit_skip(test, "a region is carved or configured already");
	svcsock_rx_region_contig_probe(test, SVCSOCK_RX_REGION_PAGES);
	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	page_pool_rx_region_kunit_params(&saved->pages, &saved->read_pages,
					 &saved->failed);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_bind_off, saved), 0);

	page_pool_rx_region_kunit_config(0, 0, false);
	KUNIT_EXPECT_FALSE(test, page_pool_rx_region_bind_reads());

	/*
	 * A split must hold one maximum READ and fit the unsigned int it is
	 * kept in: -EINVAL, unchanged.
	 */
	page_pool_rx_region_kunit_config(2 * PAGE_POOL_RX_REGION_READ_MIN, 0,
					 false);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_read_param(
				PAGE_POOL_RX_REGION_READ_MIN - 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_read_pages(), 0UL);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_read_param(
				PAGE_POOL_RX_REGION_READ_MIN), 0);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_read_pages(),
			PAGE_POOL_RX_REGION_READ_MIN);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_read_param(
				(u64)UINT_MAX + 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_read_pages(),
			PAGE_POOL_RX_REGION_READ_MIN);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_read_param(0), 0);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_read_pages(), 0UL);

	page_pool_rx_region_kunit_config(SVCSOCK_RX_REGION_PAGES, 0, true);
	KUNIT_EXPECT_FALSE(test, page_pool_rx_region_bind_reads());
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_span(false, &pfn), 0UL);

	page_pool_rx_region_kunit_config(SVCSOCK_RX_REGION_PAGES, 0, false);
	KUNIT_ASSERT_TRUE(test, page_pool_rx_region_bind_reads());
	KUNIT_EXPECT_TRUE(test, page_pool_rx_region_bind_reads());
	/* The split is fixed once carved: -EBUSY, the parameter unchanged. */
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_read_param(
				PAGE_POOL_RX_REGION_READ_MIN), -EBUSY);
	page_pool_rx_region_kunit_params(&now.pages, &now.read_pages,
					 &now.failed);
	KUNIT_EXPECT_EQ(test, now.read_pages, 0U);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_read_pages(), 0UL);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_size(), SVCSOCK_RX_REGION_PAGES);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_span(true, &pfn),
			SVCSOCK_RX_REGION_PAGES);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages, 16),
			16U);
	page_pool_rx_region_give_pages(pages, 16);
	svcsock_rx_region_expect_part(test, false, 16, 0, 0);
}

/* Link region credit to a published record, as receive does for region pages. */
static struct svc_tcp_rx_budget *
svcsock_rx_bounce_admit(struct kunit *test, struct svcsock_rx_fixture *fixture,
			u32 reclen)
{
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;

	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(fixture->svsk, state,
							reclen));
	KUNIT_ASSERT_TRUE(test, state->cr.linked);
	/* the shared budget is the first member of sunrpc's */
	return (void *)state->cr.budget;
}

/* @c's stats value for @key, or LONG_MIN when absent. */
static long svcsock_rx_budget_stat(struct svc_tcp_rx_budget *c,
				   const char *key)
{
	char buf[384], needle[32], *at;
	long value;

	if (svc_tcp_rx_budget_kunit_stats(c, buf, sizeof(buf)) <= 0)
		return LONG_MIN;
	snprintf(needle, sizeof(needle), " %s ", key);
	if (!strncmp(buf, needle + 1, strlen(needle + 1))) {
		at = buf + strlen(needle + 1);
	} else {
		at = strstr(buf, needle);
		if (at)
			at += strlen(needle);
	}
	if (!at || sscanf(at, "%ld", &value) != 1)
		return LONG_MIN;
	return value;
}

/* Is @page one of the fixture region's? */
static bool svcsock_rx_in_fixture(const struct svcsock_rx_region_fixture *f,
				  const struct page *page)
{
	return page_to_pfn(page) - f->pfn < SVCSOCK_RX_REGION_PAGES;
}

/*
 * A record holding region credit is copied into a region page and its
 * credit is converted to cover it: one unit is lent until the device has
 * the data, the rest returns with the loan, and bounce_done gives back the
 * page and the lent unit.
 */
static void svcsock_rx_bounce_region_credit_test(struct kunit *test)
{
	enum { BODY_LEN = 7 * XDR_UNIT + 300, OFFSET = 8, LEN = 200, ALIGN = 512 };
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	struct svcsock_rx_region_fixture *f;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svc_tcp_rx_budget *c;
	struct bio_vec out[4];
	struct xdr_buf payload;
	long bounced;
	unsigned int refs;
	struct page *page;
	int n;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(40, 10, 100);
	f = svcsock_rx_region_fixture(test, 0);
	page = svcsock_rx_publish_loan(test, fixture, record, BODY_LEN, &refs);
	c = svcsock_rx_bounce_admit(test, fixture, sizeof(record));
	KUNIT_ASSERT_EQ(test, state->cr.credit, 2U);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), 28L);
	bounced = svcsock_rx_budget_stat(c, "bounced");
	svcsock_rx_payload_view(&payload, state, OFFSET, LEN);
	/* The region copy starts at the file position's in-page offset. */
	n = svc_tcp_rx_bounce(fixture->svsk, fixture->rqstp, &payload, ALIGN,
			      512, out, ARRAY_SIZE(out));
	KUNIT_ASSERT_EQ(test, n, 1);
	KUNIT_EXPECT_TRUE(test, svcsock_rx_in_fixture(f, out[0].bv_page));
	KUNIT_EXPECT_EQ(test, out[0].bv_offset, (unsigned int)ALIGN);
	KUNIT_EXPECT_EQ(test, out[0].bv_len, (unsigned int)LEN);
	KUNIT_EXPECT_MEMEQ(test, page_address(out[0].bv_page) + ALIGN,
			   record + sizeof(rpc_fraghdr) + 7 * XDR_UNIT + OFFSET,
			   LEN);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);
	KUNIT_EXPECT_EQ(test, state->bounce_pages, 1U);
	KUNIT_EXPECT_EQ(test, state->bounce_credit, 1U);
	KUNIT_EXPECT_FALSE(test, state->cr.linked);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), 29L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "lent"), 1L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "bounced"), bounced + 1);
	svcsock_rx_region_expect_part(test, false, 15, 0, 0);
	svc_tcp_rx_bounce_done(fixture->rqstp, out, n);
	KUNIT_EXPECT_EQ(test, state->bounce_pages, 0U);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), 30L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "lent"), 0L);
	svcsock_rx_region_expect_part(test, false, 16, 0, 0);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
}

static void svcsock_rx_consumer_off(void *unused)
{
	svc_tcp_rx_kunit_consumer_stop();
}

/*
 * A case that takes the initial namespace's consumer skips first while a
 * region is carved or configured: a running server's floor is demand that
 * sizes the region, and re-binding or stopping its consumer would take
 * the floor and its threads from it.
 */
static void svcsock_rx_skip_live_consumer(struct kunit *test)
{
	if (page_pool_rx_region_size())
		kunit_skip(test, "a region is carved or configured already");
}

/*
 * The initial namespace's consumer, as a server of @nrthreads starting
 * registers it, stopped at the case's end so that no demand outlives the
 * case.
 */
static struct rx_loan_consumer *
svcsock_rx_own_consumer(struct kunit *test, unsigned int nrthreads,
			unsigned int max_payload)
{
	struct rx_loan_consumer *rc;

	rc = svc_tcp_rx_kunit_consumer(nrthreads, max_payload);
	if (!rc)
		kunit_skip(test, "no initial namespace consumer");
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_consumer_off, NULL), 0);
	return rc;
}

/*
 * The credit a record lends a bounce stays charged to the record's
 * consumer until bounce_done returns it: the record's return refunds the
 * consumer only the rest.
 */
static void svcsock_rx_bounce_consumer_test(struct kunit *test)
{
	enum { BODY_LEN = 7 * XDR_UNIT + 300, OFFSET = 8, LEN = 200, ALIGN = 512 };
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct rx_loan_consumer *rc;
	struct bio_vec out[4];
	struct xdr_buf payload;
	unsigned int refs;
	int n;

	svcsock_rx_skip_live_consumer(test);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(40, 10, 100);
	svcsock_rx_region_fixture(test, 0);
	svcsock_rx_publish_loan(test, fixture, record, BODY_LEN, &refs);
	rc = svcsock_rx_own_consumer(test, 1, PAGE_SIZE);
	svcsock_rx_bounce_admit(test, fixture, sizeof(record));
	KUNIT_ASSERT_EQ(test, state->cr.credit, 2U);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&rc->out_write), 2L);
	svcsock_rx_payload_view(&payload, state, OFFSET, LEN);
	n = svc_tcp_rx_bounce(fixture->svsk, fixture->rqstp, &payload, ALIGN,
			      512, out, ARRAY_SIZE(out));
	KUNIT_ASSERT_EQ(test, n, 1);
	KUNIT_ASSERT_EQ(test, state->bounce_credit + state->bounce_reserve, 1U);
	KUNIT_EXPECT_FALSE(test, state->cr.linked);
	KUNIT_EXPECT_PTR_EQ(test, state->bounce_consumer, rc);
	/* The record returned; the lent unit is still the consumer's. */
	KUNIT_EXPECT_EQ(test, atomic_long_read(&rc->out_write), 1L);
	svc_tcp_rx_bounce_done(fixture->rqstp, out, n);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&rc->out_write), 0L);
	KUNIT_EXPECT_NULL(test, state->bounce_consumer);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
}

/*
 * A three-entry loan (head page and two frags) whose payload starts inside
 * the first entry and ends inside the last, bounced at an in-page offset
 * (3500 on 4 KiB pages; every size scales with the page) so it spans three
 * region pages: every byte lands in order, the two consumed loaned pages
 * return during the copy and the straddling one with the rest of the loan,
 * the record's three credits are lent and come back on done.
 */
static void svcsock_rx_bounce_region_multi_test(struct kunit *test)
{
	enum {
		S = PAGE_SIZE / SZ_4K,
		HEAD = 1000 * S, FRAG0 = 3000 * S, FRAG1 = 2000 * S,
		BODY_LEN = 7 * XDR_UNIT + HEAD + FRAG0 + FRAG1,
		RECORD_LEN = sizeof(rpc_fraghdr) + BODY_LEN,
		OFFSET = 200 * S, LEN = HEAD - OFFSET + FRAG0 + 1000 * S,
		ALIGN = 3500 * S,
	};
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 8);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 *record = kunit_kzalloc(test, RECORD_LEN, GFP_KERNEL);
	u8 *copy = kunit_kzalloc(test, LEN, GFP_KERNEL);
	const unsigned int head_len = sizeof(rpc_fraghdr) + 7 * XDR_UNIT + HEAD;
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = RECORD_LEN };
	unsigned int refs[3], i, cursor = 0;
	struct svcsock_rx_region_fixture *f;
	struct svc_tcp_rx_budget *c;
	struct page *pages[3];
	struct bio_vec out[8];
	struct xdr_buf payload;
	struct sk_buff *skb;
	long avail, bounced;
	int n, ret;

	KUNIT_ASSERT_NOT_NULL(test, record);
	KUNIT_ASSERT_NOT_NULL(test, copy);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(40, 10, 100);
	f = svcsock_rx_region_fixture(test, 0);
	fixture->svsk->sk_xprt.xpt_net = &init_net;
	svcsock_rx_fill_record(record, BODY_LEN, true, RPC_CALL, RPC_AUTH_UNIX);
	skb = svcsock_rx_build_page_skb(test, record, head_len, &pages[0],
					&refs[0]);
	pages[1] = svcsock_rx_add_frag(test, skb, 0, record + head_len, FRAG0,
				       0, &refs[1]);
	pages[2] = svcsock_rx_add_frag(test, skb, 1, record + head_len + FRAG0,
				       FRAG1, 0, &refs[2]);
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb, 0,
				   RECORD_LEN);
	KUNIT_ASSERT_EQ(test, ret, (int)RECORD_LEN);
	KUNIT_ASSERT_TRUE(test, actor.complete);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_publish(fixture->svsk, fixture->rqstp),
			0);
	kunit_kfree_skb(test, skb);
	KUNIT_ASSERT_EQ(test, state->lt.count, 3U);
	c = svcsock_rx_bounce_admit(test, fixture, RECORD_LEN);
	KUNIT_ASSERT_EQ(test, state->cr.credit, 3U);
	avail = svcsock_rx_budget_stat(c, "avail");
	bounced = svcsock_rx_budget_stat(c, "bounced");

	svcsock_rx_payload_view(&payload, state, OFFSET, LEN);
	payload.bvec_count = state->lt.count;
	n = svc_tcp_rx_bounce(fixture->svsk, fixture->rqstp, &payload, ALIGN,
			      512, out, ARRAY_SIZE(out));
	KUNIT_ASSERT_EQ(test, n, 3);
	for (i = 0; i < 3; i++)
		KUNIT_EXPECT_TRUE(test, svcsock_rx_in_fixture(f, out[i].bv_page));
	KUNIT_EXPECT_EQ(test, out[0].bv_offset, (unsigned int)ALIGN);
	KUNIT_EXPECT_EQ(test, out[0].bv_len, (unsigned int)(PAGE_SIZE - ALIGN));
	KUNIT_EXPECT_EQ(test, out[1].bv_offset, 0U);
	KUNIT_EXPECT_EQ(test, out[1].bv_len, (unsigned int)PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, out[2].bv_len,
			(unsigned int)(ALIGN + LEN - 2 * PAGE_SIZE));
	for (i = 0; i < 3; i++) {
		memcpy_from_page(copy + cursor, out[i].bv_page,
				 out[i].bv_offset, out[i].bv_len);
		cursor += out[i].bv_len;
	}
	KUNIT_EXPECT_EQ(test, cursor, (unsigned int)LEN);
	KUNIT_EXPECT_MEMEQ(test, copy,
			   record + sizeof(rpc_fraghdr) + 7 * XDR_UNIT + OFFSET,
			   LEN);
	for (i = 0; i < 3; i++)
		KUNIT_EXPECT_EQ(test, page_ref_count(pages[i]), refs[i] - 1);
	KUNIT_EXPECT_EQ(test, state->lt.refs_released, state->lt.refs_acquired);
	KUNIT_EXPECT_TRUE(test, state->terminal);
	KUNIT_EXPECT_NE(test, state->reason, (u8)SVC_TCP_RX_REASON_INVARIANT);
	KUNIT_EXPECT_EQ(test, state->bounce_pages, 3U);
	KUNIT_EXPECT_EQ(test, state->bounce_credit, 3U);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), avail);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "lent"), 3L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "bounced"), bounced + 1);
	svcsock_rx_region_expect_part(test, false, 13, 0, 0);
	svc_tcp_rx_bounce_done(fixture->rqstp, out, n);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), avail + 3);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "lent"), 0L);
	svcsock_rx_region_expect_part(test, false, 16, 0, 0);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
}

/*
 * A record whose credit cannot cover the bounce (a one-page budget with no
 * reserve gives the oldest record one credit: with nothing learned it is
 * charged all it could hold, cut to what the budget has; an in-page offset
 * of PAGE_SIZE - 96 puts the 200 bytes on two pages) refuses without
 * touching @out, the loan, the region or the credit.
 */
static void svcsock_rx_bounce_credit_short_test(struct kunit *test)
{
	enum {
		BODY_LEN = 7 * XDR_UNIT + 300, OFFSET = 8, LEN = 200,
		ALIGN = PAGE_SIZE - 96,
	};
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct page *marker = fixture->rqstp->rq_pages[3];
	struct svc_tcp_rx_budget *c;
	struct bio_vec out[4];
	struct xdr_buf payload;
	unsigned int refs, i;
	struct page *page;
	long avail, refused;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(1, 0, 0);
	svcsock_rx_region_fixture(test, 0);
	page = svcsock_rx_publish_loan(test, fixture, record, BODY_LEN, &refs);
	c = svcsock_rx_bounce_admit(test, fixture, sizeof(record));
	KUNIT_ASSERT_EQ(test, state->cr.credit, 1U);
	avail = svcsock_rx_budget_stat(c, "avail");
	refused = svcsock_rx_budget_stat(c, "bounce_refused");
	for (i = 0; i < ARRAY_SIZE(out); i++)
		bvec_set_page(&out[i], marker, 1, 0);
	svcsock_rx_payload_view(&payload, state, OFFSET, LEN);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_bounce(fixture->svsk, fixture->rqstp,
						&payload, ALIGN, 4, out,
						ARRAY_SIZE(out)),
			-ENOSPC);
	for (i = 0; i < ARRAY_SIZE(out); i++)
		KUNIT_EXPECT_PTR_EQ(test, out[i].bv_page, marker);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
	KUNIT_EXPECT_FALSE(test, state->terminal);
	KUNIT_EXPECT_EQ(test, state->cr.credit, 1U);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), avail);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "lent"), 0L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "bounce_refused"),
			refused + 1);
	svcsock_rx_region_expect_part(test, false, 16, 16, 0);
	svc_tcp_rx_release_payload(fixture->svsk, fixture->rqstp);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
}

/*
 * A write partition short of pages (one left, for a bounce straddling two)
 * refuses before any credit is converted: nothing changes.
 */
static void svcsock_rx_bounce_region_short_test(struct kunit *test)
{
	enum {
		BODY_LEN = 7 * XDR_UNIT + 300, OFFSET = 8, LEN = 200,
		ALIGN = PAGE_SIZE - 96,
		HELD = SVCSOCK_RX_REGION_PAGES - 1,
	};
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct page *marker = fixture->rqstp->rq_pages[3];
	struct page *held[SVCSOCK_RX_REGION_PAGES];
	struct svc_tcp_rx_budget *c;
	struct bio_vec out[4];
	struct xdr_buf payload;
	unsigned int refs, i;
	struct page *page;
	long avail, refused;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(40, 10, 100);
	svcsock_rx_region_fixture(test, 0);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(false, held, HELD),
			(unsigned int)HELD);
	page = svcsock_rx_publish_loan(test, fixture, record, BODY_LEN, &refs);
	c = svcsock_rx_bounce_admit(test, fixture, sizeof(record));
	KUNIT_ASSERT_EQ(test, state->cr.credit, 2U);
	avail = svcsock_rx_budget_stat(c, "avail");
	refused = svcsock_rx_budget_stat(c, "bounce_refused");
	for (i = 0; i < ARRAY_SIZE(out); i++)
		bvec_set_page(&out[i], marker, 1, 0);
	svcsock_rx_payload_view(&payload, state, OFFSET, LEN);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_bounce(fixture->svsk, fixture->rqstp,
						&payload, ALIGN, 4, out,
						ARRAY_SIZE(out)),
			-ENOSPC);
	/* take_pages() wrote nothing on failure */
	for (i = 0; i < ARRAY_SIZE(out); i++)
		KUNIT_EXPECT_PTR_EQ(test, out[i].bv_page, marker);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
	KUNIT_EXPECT_EQ(test, state->cr.credit, 2U);
	KUNIT_EXPECT_TRUE(test, state->cr.linked);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), avail);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "lent"), 0L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "bounce_refused"),
			refused + 1);
	svcsock_rx_region_expect_part(test, false, 1, 1, 0);
	page_pool_rx_region_give_pages(held, HELD);
	svc_tcp_rx_release_payload(fixture->svsk, fixture->rqstp);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
}

/*
 * A locked skb head between two loaned pages is copied as its own arena
 * bvec (the sliver), and only its bytes count as copied.  Bouncing over the
 * loan, sliver, loan table must leave the bookkeeping valid: everything
 * released, nothing flagged.
 */
static void svcsock_rx_bounce_locked_head_test(struct kunit *test)
{
	enum {
		HEAD = 200, LOCKED = 100, TAIL = 300,
		BODY_LEN = 7 * XDR_UNIT + HEAD + LOCKED + TAIL,
		RECORD_LEN = sizeof(rpc_fraghdr) + BODY_LEN,
	};
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 8);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	const unsigned int head_len = sizeof(rpc_fraghdr) + 7 * XDR_UNIT + HEAD;
	u8 record[RECORD_LEN];
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = RECORD_LEN };
	struct sk_buff *root, *locked, *tail;
	struct page *root_page, *tail_page;
	unsigned int root_refs, tail_refs;
	struct svcsock_rx_region_fixture *f;
	struct svc_tcp_rx_budget *c;
	struct bio_vec out[8];
	struct xdr_buf payload;
	int n, ret;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(40, 10, 100);
	f = svcsock_rx_region_fixture(test, 0);
	fixture->svsk->sk_xprt.xpt_net = &init_net;
	svcsock_rx_fill_record(record, BODY_LEN, true, RPC_CALL, RPC_AUTH_UNIX);
	root = svcsock_rx_build_page_skb(test, record, head_len, &root_page,
					 &root_refs);
	locked = svcsock_rx_build_linear_skb(test, record + head_len, LOCKED);
	tail = svcsock_rx_build_page_skb(test, record + head_len + LOCKED, TAIL,
					 &tail_page, &tail_refs);
	svcsock_rx_attach_frag_list(test, locked, tail);
	svcsock_rx_attach_frag_list(test, root, locked);
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, root, 0,
				   RECORD_LEN);
	KUNIT_ASSERT_EQ(test, ret, (int)RECORD_LEN);
	KUNIT_ASSERT_TRUE(test, actor.complete);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_publish(fixture->svsk, fixture->rqstp),
			0);
	KUNIT_ASSERT_EQ(test, state->mode, (u8)SVC_TCP_RX_PUBLISHED);
	KUNIT_ASSERT_GT(test, state->lt.count, 0U);
	/* Loan, the locked head's sliver in the arena, loan. */
	KUNIT_ASSERT_EQ(test, state->lt.count, 3U);
	KUNIT_ASSERT_EQ(test, state->lt.copied_bytes, (u32)LOCKED);
	KUNIT_ASSERT_EQ(test, state->lt.borrowed_bytes, (u32)(HEAD + TAIL));
	KUNIT_ASSERT_EQ(test, state->lt.borrowed_count, 2U);
	kunit_kfree_skb(test, root);
	c = svcsock_rx_bounce_admit(test, fixture, RECORD_LEN);

	payload = (struct xdr_buf){
		.page_mode = XDRBUF_PAGE_BVECS, .bvec = state->lt.bvec,
		.bvec_count = state->lt.count, .page_len = HEAD + LOCKED + TAIL,
		.len = HEAD + LOCKED + TAIL,
	};
	n = svc_tcp_rx_bounce(fixture->svsk, fixture->rqstp, &payload, 0, 512,
			      out, ARRAY_SIZE(out));
	KUNIT_ASSERT_EQ(test, n, 1);
	KUNIT_EXPECT_TRUE(test, svcsock_rx_in_fixture(f, out[0].bv_page));
	KUNIT_EXPECT_EQ(test, out[0].bv_offset, 0U);
	KUNIT_EXPECT_EQ(test, out[0].bv_len, (unsigned int)(HEAD + LOCKED + TAIL));
	KUNIT_EXPECT_EQ(test, state->bounce_pages, 1U);
	KUNIT_EXPECT_MEMEQ(test, page_address(out[0].bv_page),
			   record + sizeof(rpc_fraghdr) + 7 * XDR_UNIT,
			   HEAD + LOCKED + TAIL);
	KUNIT_EXPECT_TRUE(test, state->terminal);
	KUNIT_EXPECT_EQ(test, state->lt.refs_released, state->lt.refs_acquired);
	KUNIT_EXPECT_EQ(test, state->lt.borrowed_count, 0U);
	KUNIT_EXPECT_NE(test, state->reason, (u8)SVC_TCP_RX_REASON_INVARIANT);
	KUNIT_EXPECT_EQ(test, page_ref_count(root_page), root_refs - 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(tail_page), tail_refs - 1);
	svc_tcp_rx_bounce_done(fixture->rqstp, out, n);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "lent"), 0L);
	svcsock_rx_region_expect_part(test, false, 16, 0, 0);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
}

/*
 * The oldest record admitted partly from the reserve converts reserve credit
 * too, and gives it back to the reserve.  A budget changed while a bounce
 * holds credit, with no record in flight, applies at once by the change, as
 * a live reconfiguration does for records in flight, and the
 * budget is whole once the bounce is done.
 */
static void svcsock_rx_bounce_reserve_test(struct kunit *test)
{
	/* The bounce straddles two pages at any page size. */
	enum {
		BODY_LEN = 7 * XDR_UNIT + 300, OFFSET = 8, LEN = 200,
		ALIGN = PAGE_SIZE - 96,
	};
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svcsock_rx_fixture *other = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svc_tcp_rx_budget *c;
	struct bio_vec out[4];
	struct xdr_buf payload;
	unsigned int refs;
	int n;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(3, 2, 100);
	svcsock_rx_region_fixture(test, 0);
	svcsock_rx_publish_loan(test, fixture, record, BODY_LEN, &refs);
	c = svcsock_rx_bounce_admit(test, fixture, sizeof(record));
	KUNIT_ASSERT_EQ(test, state->cr.credit, 2U);
	KUNIT_ASSERT_EQ(test, state->cr.reserve, 1U);
	svcsock_rx_payload_view(&payload, state, OFFSET, LEN);
	n = svc_tcp_rx_bounce(fixture->svsk, fixture->rqstp, &payload, ALIGN, 4,
			      out, ARRAY_SIZE(out));
	KUNIT_ASSERT_EQ(test, n, 2);
	KUNIT_EXPECT_EQ(test, state->bounce_credit, 1U);
	KUNIT_EXPECT_EQ(test, state->bounce_reserve, 1U);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), 0L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "reserve"), 1L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "lent"), 2L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "inflight"), 0L);

	/* A new budget and a new admission while the bounce holds credit. */
	svc_tcp_rx_budget_kunit_configure(5, 2, 100);
	svcsock_rx_publish_loan(test, other, record, BODY_LEN, &refs);
	svcsock_rx_bounce_admit(test, other, sizeof(record));
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "budget"), 5L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), 0L);
	svc_tcp_rx_release_payload(other->svsk, other->rqstp);
	svc_tcp_release_ctxt(&other->svsk->sk_xprt, other->rqstp->rq_tcp_rx);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "inflight"), 0L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), 2L);

	svc_tcp_rx_bounce_done(fixture->rqstp, out, n);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "lent"), 0L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "budget"), 5L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), 3L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "reserve"), 2L);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
}

/* Common set-up of the refusal and credit cases: one loan, credit admitted. */
struct svcsock_rx_bounce_env {
	struct svcsock_rx_fixture *fixture;
	struct svc_tcp_rx_state *state;
	struct svc_tcp_rx_budget *c;
	struct xdr_buf payload;
	struct page *page;
	unsigned int refs;
	u8 record[sizeof(rpc_fraghdr) + 7 * XDR_UNIT + 300];
};

enum { BOUNCE_BODY = 7 * XDR_UNIT + 300, BOUNCE_OFFSET = 8, BOUNCE_LEN = 200,
       BOUNCE_ALIGN2 = PAGE_SIZE - 96 };

static struct svcsock_rx_bounce_env *
svcsock_rx_bounce_env(struct kunit *test, long budget, long reserve, long factor)
{
	struct svcsock_rx_bounce_env *env = kunit_kzalloc(test, sizeof(*env),
							  GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, env);
	env->fixture = svcsock_rx_alloc_fixture(test, 4);
	env->state = env->fixture->rqstp->rq_tcp_rx;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(budget, reserve, factor);
	svcsock_rx_region_fixture(test, 0);
	env->page = svcsock_rx_publish_loan(test, env->fixture, env->record,
					    BOUNCE_BODY, &env->refs);
	env->c = svcsock_rx_bounce_admit(test, env->fixture,
					 sizeof(env->record));
	svcsock_rx_payload_view(&env->payload, env->state, BOUNCE_OFFSET,
				BOUNCE_LEN);
	return env;
}

static void svcsock_rx_bounce_env_end(struct svcsock_rx_bounce_env *env)
{
	svc_tcp_rx_release_payload(env->fixture->svsk, env->fixture->rqstp);
	svc_tcp_release_ctxt(&env->fixture->svsk->sk_xprt, env->state);
}

/*
 * More pages than @out holds: a capacity refusal, counted, with the loan,
 * the region and the credit untouched.
 */
static void svcsock_rx_bounce_capacity_test(struct kunit *test)
{
	struct svcsock_rx_bounce_env *env = svcsock_rx_bounce_env(test, 40, 10, 100);
	struct bio_vec out[1];
	long avail = svcsock_rx_budget_stat(env->c, "avail");
	long refused = svcsock_rx_budget_stat(env->c, "bounce_refused");

	/* Two pages are needed at this in-page offset. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_bounce(env->fixture->svsk,
						env->fixture->rqstp,
						&env->payload, BOUNCE_ALIGN2, 4,
						out, ARRAY_SIZE(out)), -ENOSPC);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "bounce_refused"),
			refused + 1);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "avail"), avail);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "lent"), 0L);
	KUNIT_EXPECT_EQ(test, env->state->cr.credit, 2U);
	KUNIT_EXPECT_TRUE(test, env->state->cr.linked);
	KUNIT_EXPECT_EQ(test, page_ref_count(env->page), env->refs);
	svcsock_rx_region_expect_part(test, false, 16, 16, 0);
	svcsock_rx_bounce_env_end(env);
}

/*
 * A payload a later COMPOUND operation may still read, and a deferred
 * request, are not bounced: -EOPNOTSUPP, the loan, the credit and the
 * counters untouched.
 */
static void svcsock_rx_bounce_unsupported_test(struct kunit *test)
{
	struct svcsock_rx_bounce_env *env = svcsock_rx_bounce_env(test, 40, 10, 100);
	struct svc_rqst *rqstp = env->fixture->rqstp;
	struct svc_deferred_req *deferred = kunit_kzalloc(test, sizeof(*deferred),
							  GFP_KERNEL);
	struct bio_vec out[4];
	long refused = svcsock_rx_budget_stat(env->c, "bounce_refused");
	long bounced = svcsock_rx_budget_stat(env->c, "bounced");

	KUNIT_ASSERT_NOT_NULL(test, deferred);
	set_bit(RQ_PAYLOAD_SHARED, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_bounce(env->fixture->svsk, rqstp,
						&env->payload, 512, 512, out,
						ARRAY_SIZE(out)), -EOPNOTSUPP);
	clear_bit(RQ_PAYLOAD_SHARED, &rqstp->rq_flags);
	rqstp->rq_deferred = deferred;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_bounce(env->fixture->svsk, rqstp,
						&env->payload, 512, 512, out,
						ARRAY_SIZE(out)), -EOPNOTSUPP);
	rqstp->rq_deferred = NULL;
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "bounce_refused"),
			refused);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "bounced"), bounced);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "lent"), 0L);
	KUNIT_EXPECT_EQ(test, env->state->cr.credit, 2U);
	KUNIT_EXPECT_TRUE(test, env->state->cr.linked);
	KUNIT_EXPECT_EQ(test, env->state->bounce_pages, 0U);
	KUNIT_EXPECT_EQ(test, page_ref_count(env->page), env->refs);
	svcsock_rx_bounce_env_end(env);
}

/*
 * Credit drawn past the budget (credit_over) is not credit: with one real
 * unit and five past the budget the record holds six, but a two-page
 * bounce refuses "credit" and changes nothing.
 */
static void svcsock_rx_bounce_credit_over_short_test(struct kunit *test)
{
	/* One-page budget, no reserve: the oldest record holds one unit. */
	struct svcsock_rx_bounce_env *env = svcsock_rx_bounce_env(test, 1, 0, 0);
	struct bio_vec out[4];
	long refused = svcsock_rx_budget_stat(env->c, "bounce_refused");

	KUNIT_ASSERT_EQ(test, env->state->cr.credit, 1U);
	/* Admission off: further charges finish unthrottled, as credit_over. */
	svc_tcp_rx_budget_kunit_configure(0, 0, 0);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_charge(env->fixture->svsk,
							 env->state, 6));
	KUNIT_ASSERT_EQ(test, env->state->cr.credit, 6U);
	KUNIT_ASSERT_EQ(test, env->state->cr.over, 5U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_bounce(env->fixture->svsk,
						env->fixture->rqstp,
						&env->payload, BOUNCE_ALIGN2, 4,
						out, ARRAY_SIZE(out)), -ENOSPC);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "bounce_refused"),
			refused + 1);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "lent"), 0L);
	KUNIT_EXPECT_EQ(test, env->state->cr.credit, 6U);
	KUNIT_EXPECT_EQ(test, env->state->cr.over, 5U);
	KUNIT_EXPECT_TRUE(test, env->state->cr.linked);
	svcsock_rx_region_expect_part(test, false, 16, 16, 0);
	svcsock_rx_bounce_env_end(env);
}

/*
 * A record with credit past the budget converts only its real credit
 * (here the record's two units), and the credit past the budget is never
 * returned to the budget: done returns exactly the two lent units.
 */
static void svcsock_rx_bounce_credit_over_test(struct kunit *test)
{
	struct svcsock_rx_bounce_env *env = svcsock_rx_bounce_env(test, 40, 10, 100);
	struct bio_vec out[4];
	long avail;
	int n;

	KUNIT_ASSERT_EQ(test, env->state->cr.credit, 2U);
	svc_tcp_rx_budget_kunit_configure(0, 0, 0);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_charge(env->fixture->svsk,
							 env->state, 5));
	KUNIT_ASSERT_EQ(test, env->state->cr.over, 3U);
	svc_tcp_rx_budget_kunit_configure(40, 10, 100);
	n = svc_tcp_rx_bounce(env->fixture->svsk, env->fixture->rqstp,
			      &env->payload, BOUNCE_ALIGN2, 4, out,
			      ARRAY_SIZE(out));
	KUNIT_ASSERT_EQ(test, n, 2);
	KUNIT_EXPECT_EQ(test, env->state->bounce_credit +
			      env->state->bounce_reserve, 2U);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "lent"), 2L);
	avail = svcsock_rx_budget_stat(env->c, "avail");
	svc_tcp_rx_bounce_done(env->fixture->rqstp, out, n);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "lent"), 0L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "avail"),
			avail + 2);
	svc_tcp_release_ctxt(&env->fixture->svsk->sk_xprt, env->state);
}

/*
 * A budget turned off while credit is lent: done brings the lent credit to
 * zero and leaves nothing available, the budget being off.
 */
static void svcsock_rx_bounce_budget_off_test(struct kunit *test)
{
	struct svcsock_rx_bounce_env *env = svcsock_rx_bounce_env(test, 40, 10, 100);
	struct bio_vec out[4];
	int n;

	n = svc_tcp_rx_bounce(env->fixture->svsk, env->fixture->rqstp,
			      &env->payload, BOUNCE_ALIGN2, 4, out,
			      ARRAY_SIZE(out));
	KUNIT_ASSERT_EQ(test, n, 2);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "lent"), 2L);
	svc_tcp_rx_budget_kunit_configure(0, 0, 0);
	svc_tcp_rx_bounce_done(env->fixture->rqstp, out, n);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "lent"), 0L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "avail"), 0L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(env->c, "budget"), 0L);
	svcsock_rx_region_expect_part(test, false, 16, 0, 0);
	svc_tcp_release_ctxt(&env->fixture->svsk->sk_xprt, env->state);
}

#ifdef CONFIG_CONTIG_ALLOC
static void svcsock_rx_region_contig_off(void *data)
{
	page_pool_rx_region_kunit_remove(true);
}
#endif

/*
 * Publish a region over @nr contiguous pages of the page allocator, @nr_read
 * of them split off for reads; removed (and the pages freed) when the case
 * ends.  Return its first pfn.
 */
static unsigned long svcsock_rx_region_contig(struct kunit *test,
					      unsigned long nr,
					      unsigned long nr_read)
{
#ifdef CONFIG_CONTIG_ALLOC
	unsigned long pfn = 0;
	struct page *base;
	int ret;

	if (page_pool_rx_region_span(false, &pfn))
		kunit_skip(test, "a fixed rx region already exists");
	base = alloc_contig_pages(nr, GFP_KERNEL, numa_mem_id(), NULL);
	if (!base)
		kunit_skip(test, "no %lu contiguous pages", nr);
	ret = page_pool_rx_region_kunit_install(base, nr, nr_read);
	if (ret)
		free_contig_range(page_to_pfn(base), nr);
	if (ret == -EBUSY)
		kunit_skip(test, "a fixed rx region already exists");
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_contig_off, NULL), 0);
	return page_to_pfn(base);
#else
	kunit_skip(test, "needs CONFIG_CONTIG_ALLOC");
	return 0;
#endif
}

/* The shard count a partition of @nr pages gets. */
static unsigned int svcsock_rx_region_nshards(unsigned long nr)
{
	return clamp_t(unsigned long, nr / 1024, 1,
		       min_t(unsigned int, 16, nr_cpu_ids));
}

/* A partition's free pages (shards and caches); its cached pages in @cached. */
static unsigned long svcsock_rx_region_free(bool read, unsigned long *cached,
					    unsigned int *maxcache,
					    unsigned int *nshards)
{
	unsigned long cap;
	unsigned int foreign;

	return page_pool_rx_region_kunit_shards(read, -1, &cap, &foreign,
						cached, maxcache, nshards);
}

/* Every page in each shard is one the shard owns; @full: and none missing. */
static void svcsock_rx_region_shards_own(struct kunit *test, bool read,
					 bool full)
{
	unsigned long cap, cached, nfree;
	unsigned int i, foreign, maxcache, nshards;

	svcsock_rx_region_free(read, &cached, &maxcache, &nshards);
	for (i = 0; i < nshards; i++) {
		nfree = page_pool_rx_region_kunit_shards(read, i, &cap,
							 &foreign, &cached,
							 &maxcache, &nshards);
		KUNIT_EXPECT_EQ(test, foreign, 0U);
		if (full)
			KUNIT_EXPECT_EQ(test, nfree, cap);
	}
}

/* @n distinct pages, filling a pfn range of @n. */
static bool svcsock_rx_region_distinct(struct page **pages, unsigned long n)
{
	unsigned long lo = ULONG_MAX, i, *seen;
	bool ok = true;

	for (i = 0; i < n; i++)
		lo = min(lo, page_to_pfn(pages[i]));
	seen = bitmap_zalloc(n, GFP_KERNEL);
	if (!seen)
		return false;
	for (i = 0; i < n && ok; i++) {
		unsigned long off = page_to_pfn(pages[i]) - lo;

		ok = off < n && !test_and_set_bit(off, seen);
	}
	bitmap_free(seen);
	return ok;
}

struct svcsock_rx_region_give {
	struct page **pages;
	unsigned int n;
};

/* Give pages back one at a time on another CPU, into its cache. */
static long svcsock_rx_region_give_fn(void *arg)
{
	struct svcsock_rx_region_give *g = arg;
	unsigned int i;

	for (i = 0; i < g->n; i++)
		page_pool_rx_region_give_pages(&g->pages[i], 1);
	return 0;
}

#define SVCSOCK_RX_REGION_BIG	2048UL

/*
 * A partition's per-CPU caches: cached pages count as free, a cache refills
 * by a batch of 32 and holds at most 64, spilling a batch when full (or
 * everything when its home shard is below an eighth); it is not refilled
 * when the shards are down to an eighth of the partition; a taker short of
 * pages drains every CPU's cache before it fails, and a device refill (not
 * exact) drains at most once a jiffy.
 */
static void svcsock_rx_region_cache_test(struct kunit *test)
{
	unsigned long nr = SVCSOCK_RX_REGION_BIG, cached, i;
	unsigned int maxcache, nshards, got, tries;
	struct svcsock_rx_region_give g;
	struct page **pages;
	int cpu;

	svcsock_rx_region_contig(test, nr, 0);
	cpu = svcsock_rx_region_pin(test);
	pages = kunit_kcalloc(test, nr + 1, sizeof(*pages), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pages);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards), nr);
	KUNIT_EXPECT_EQ(test, cached, 0UL);
	KUNIT_EXPECT_EQ(test, nshards, svcsock_rx_region_nshards(nr));

	/* Single pages come through this CPU's cache, refilled 32 at a time. */
	for (i = 0; i < 100; i++)
		KUNIT_ASSERT_EQ(test,
				page_pool_rx_region_take_pages(true, &pages[i], 1),
				1U);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards), nr - 100);
	KUNIT_EXPECT_EQ(test, cached, 32UL);
	for (i = 0; i < 100; i++)
		page_pool_rx_region_give_pages(&pages[i], 1);
	/* 32 + 100 given: spilled a batch at 64 three times. */
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards), nr);
	KUNIT_EXPECT_EQ(test, cached, 36UL);
	KUNIT_EXPECT_LE(test, maxcache, 64U);

	/* Beyond the partition: refused outright, nothing drained. */
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_take_pages(true, pages, nr + 1),
			0U);
	svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
	KUNIT_EXPECT_EQ(test, cached, 36UL);

	/* One page too many: none taken, none lost, and the caches drained. */
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages,
							     nr - 100),
			(unsigned int)(nr - 100));
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_take_pages(true, pages + nr - 100,
							     101), 0U);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards), 100UL);
	KUNIT_EXPECT_EQ(test, cached, 0UL);
	page_pool_rx_region_give_pages(pages, nr - 100);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards), nr);
	KUNIT_EXPECT_EQ(test, cached, 0UL);

	/* Pages left in another CPU's cache: a taker short drains it. */
	g.pages = pages;
	g.n = 40;
	if (cpumask_any_but(cpu_online_mask, cpu) < nr_cpu_ids) {
		KUNIT_ASSERT_EQ(test,
				page_pool_rx_region_take_pages(true, pages, 40),
				40U);
		work_on_cpu(cpumask_any_but(cpu_online_mask, cpu),
			    svcsock_rx_region_give_fn, &g);
		svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
		KUNIT_EXPECT_EQ(test, cached, 40UL);
	} else {
		kunit_mark_skipped(test, "one CPU: no other CPU's cache to drain");
	}
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages, nr),
			(unsigned int)nr);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards), 0UL);
	KUNIT_EXPECT_TRUE(test, svcsock_rx_region_distinct(pages, nr));

	/* Full with its home shard empty: the cache spills everything. */
	for (i = 0; i < 64; i++)
		page_pool_rx_region_give_pages(&pages[i], 1);
	svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
	KUNIT_EXPECT_EQ(test, cached, 64UL);
	page_pool_rx_region_give_pages(&pages[64], 1);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards), 65UL);
	KUNIT_EXPECT_EQ(test, cached, 1UL);

	/* With the shards refilled, a full cache spills one batch of 32. */
	page_pool_rx_region_give_pages(&pages[65], nr - 64 - 65);
	for (i = nr - 64; i < nr; i++)
		page_pool_rx_region_give_pages(&pages[i], 1);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards), nr);
	KUNIT_EXPECT_EQ(test, cached, 33UL);
	svcsock_rx_region_shards_own(test, false, false);
	page_pool_rx_region_kunit_drain(false);
	svcsock_rx_region_shards_own(test, false, true);

	/* No refill once the shards are down to an eighth of the partition. */
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages,
							     nr - 200),
			(unsigned int)(nr - 200));
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true,
							     &pages[nr - 1], 1),
			1U);
	svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
	KUNIT_EXPECT_EQ(test, cached, 0UL);
	page_pool_rx_region_give_pages(pages, nr - 200);

	/*
	 * A device refill finding nothing drains once a jiffy.  Leave every
	 * page taken but one, cached here; the first refill in a fresh jiffy
	 * drains and finds it, a second in the same jiffy does not drain.
	 */
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages, nr - 1),
			(unsigned int)(nr - 1));
	for (tries = 0; tries < 5; tries++) {
		unsigned long j;

		schedule_timeout_uninterruptible(1);
		page_pool_rx_region_give_pages(&pages[nr - 1], 1);
		j = jiffies;
		got = page_pool_rx_region_kunit_take(true, &pages[nr - 1], 64,
						     false);
		KUNIT_ASSERT_EQ(test, got, 1U);
		page_pool_rx_region_give_pages(&pages[nr - 1], 1);
		got = page_pool_rx_region_kunit_take(true, &pages[nr - 1], 64,
						     false);
		if (!got)
			break;
		/* A tick passed between the two: try again. */
		KUNIT_EXPECT_NE(test, jiffies, j);
	}
	KUNIT_EXPECT_LT(test, tries, 5U);
	svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
	KUNIT_EXPECT_EQ(test, cached, 1UL);
	page_pool_rx_region_give_pages(pages, nr - 1);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards), nr);
}

/* Shard @want's capacity in a partition of @nr pages over @nshards shards. */
static unsigned long svcsock_rx_region_cap(unsigned long nr,
					   unsigned int nshards,
					   unsigned int want)
{
	unsigned long cap = DIV_ROUND_UP(nr, nshards);

	return min(cap, nr - min(nr, want * cap));
}

/* Install @nr pages unsplit and check its shard count and capacities. */
static void svcsock_rx_region_expect_layout(struct kunit *test,
					    unsigned long nr)
{
	unsigned int i, foreign, maxcache, nshards, want;
	unsigned long cap, cached;

	svcsock_rx_region_contig(test, nr, 0);
	want = svcsock_rx_region_nshards(nr);
	svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
	KUNIT_EXPECT_EQ(test, nshards, want);
	for (i = 0; i < nshards; i++) {
		KUNIT_EXPECT_EQ(test,
				page_pool_rx_region_kunit_shards(false, i, &cap,
								 &foreign,
								 &cached,
								 &maxcache,
								 &nshards),
				svcsock_rx_region_cap(nr, want, i));
		KUNIT_EXPECT_EQ(test, cap, svcsock_rx_region_cap(nr, want, i));
	}
	page_pool_rx_region_kunit_remove(true);
}

/*
 * pfn-range shards: how many (one per 1024 pages, at most 16 and one per
 * CPU), the last one's remainder, home shard first and then round robin,
 * large takes and gives bypassing the caches, every page back in its owner
 * shard, and min_free as the sum of the shards' low-water marks.
 */
static void svcsock_rx_region_shard_test(struct kunit *test)
{
	unsigned long nr = SVCSOCK_RX_REGION_BIG, first, cap, cached, c, st[4];
	unsigned int foreign, maxcache, nshards, home, next, i;
	unsigned long home_cap;
	struct page **pages;
	int cpu;

	svcsock_rx_region_expect_layout(test, 1023);
	svcsock_rx_region_expect_layout(test, 3001);
	first = svcsock_rx_region_contig(test, nr, 0);
	cpu = svcsock_rx_region_pin(test);
	pages = kunit_kcalloc(test, nr, sizeof(*pages), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pages);
	svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
	KUNIT_ASSERT_EQ(test, nshards, svcsock_rx_region_nshards(nr));
	home = (cpu * nshards) / nr_cpu_ids;
	home_cap = svcsock_rx_region_cap(nr, nshards, home);

	/* A bulk take comes from the home shard; min_free sums the shards. */
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages, 100),
			100U);
	for (i = 0; i < nshards; i++)
		KUNIT_EXPECT_EQ(test,
				page_pool_rx_region_kunit_shards(false, i, &cap,
								 &foreign,
								 &cached,
								 &maxcache,
								 &nshards),
				svcsock_rx_region_cap(nr, nshards, i) -
				(i == home ? 100 : 0));
	page_pool_rx_region_give_pages(pages, 100);
	page_pool_rx_region_kunit_part(false, st);
	KUNIT_EXPECT_EQ(test, st[0], nr);
	KUNIT_EXPECT_EQ(test, st[1], nr - 100);
	page_pool_rx_region_kunit_reset_min_free();
	page_pool_rx_region_kunit_part(false, st);
	KUNIT_EXPECT_EQ(test, st[1], nr);

	/* The home shard emptied, the next one serves. */
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages,
							     home_cap),
			(unsigned int)home_cap);
	for (i = 0; i < home_cap; i++)
		KUNIT_EXPECT_EQ(test, (page_to_pfn(pages[i]) - first) /
				DIV_ROUND_UP(nr, nshards), (unsigned long)home);
	if (nshards > 1) {
		next = home + 1 == nshards ? 0 : home + 1;
		KUNIT_ASSERT_EQ(test,
				page_pool_rx_region_take_pages(true,
							       pages + home_cap,
							       40),
				40U);
		for (i = 0; i < 40; i++)
			KUNIT_EXPECT_EQ(test,
					(page_to_pfn(pages[home_cap + i]) -
					 first) / DIV_ROUND_UP(nr, nshards),
					(unsigned long)next);
		page_pool_rx_region_give_pages(pages, home_cap + 40);
	} else {
		page_pool_rx_region_give_pages(pages, home_cap);
	}
	svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
	KUNIT_EXPECT_EQ(test, cached, 0UL);
	svcsock_rx_region_shards_own(test, false, true);

	/* 257 pages (a 1 MiB READ) each way, and a give of 32: no cache. */
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages, 257),
			257U);
	svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
	KUNIT_EXPECT_EQ(test, cached, 0UL);
	page_pool_rx_region_give_pages(pages, 257);
	svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
	KUNIT_EXPECT_EQ(test, cached, 0UL);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages, 32),
			32U);
	svcsock_rx_region_free(false, &c, &maxcache, &nshards);
	page_pool_rx_region_give_pages(pages, 32);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards), nr);
	KUNIT_EXPECT_EQ(test, cached, c);
	page_pool_rx_region_kunit_drain(false);
	svcsock_rx_region_shards_own(test, false, true);
}

/*
 * A split region: each partition has its own caches and shards, a mixed
 * give returns every page to its partition's owner shard, and an escape
 * makes the read partition one page smaller.
 */
static void svcsock_rx_region_split_shards_test(struct kunit *test)
{
	unsigned long nr = 2 * SVCSOCK_RX_REGION_BIG, half = nr / 2, cached;
	unsigned int maxcache, nshards, i;
	struct page **pages, *mixed[40];
	unsigned long st[4];

	svcsock_rx_region_contig(test, nr, half);
	svcsock_rx_region_pin(test);
	pages = kunit_kcalloc(test, nr, sizeof(*pages), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pages);

	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(true, &cached, &maxcache,
						     &nshards), half);
	KUNIT_EXPECT_EQ(test, nshards, svcsock_rx_region_nshards(half));
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards), half);
	KUNIT_EXPECT_EQ(test, nshards, svcsock_rx_region_nshards(half));

	/* A small read take fills the read cache only (read_cached). */
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages, 1),
			1U);
	svcsock_rx_region_free(true, &cached, &maxcache, &nshards);
	KUNIT_EXPECT_EQ(test, cached, 32UL);
	svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
	KUNIT_EXPECT_EQ(test, cached, 0UL);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(false, pages + 1, 1),
			1U);
	svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
	KUNIT_EXPECT_EQ(test, cached, 32UL);

	/* Bulk runs of each partition in one give. */
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages + 2, 40),
			40U);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(false, pages + 42,
							     40),
			40U);
	page_pool_rx_region_give_pages(pages, 82);

	/* Interleaved: runs of one, through the caches. */
	for (i = 0; i < 20; i++) {
		KUNIT_ASSERT_EQ(test,
				page_pool_rx_region_take_pages(true,
							       &mixed[2 * i], 1),
				1U);
		KUNIT_ASSERT_EQ(test,
				page_pool_rx_region_take_pages(false,
							       &mixed[2 * i + 1],
							       1),
				1U);
	}
	page_pool_rx_region_give_pages(mixed, 40);
	page_pool_rx_region_kunit_drain(true);
	page_pool_rx_region_kunit_drain(false);
	svcsock_rx_region_shards_own(test, true, true);
	svcsock_rx_region_shards_own(test, false, true);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(true, &cached, &maxcache,
						     &nshards), half);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards), half);

	/* An escaped read page: the read partition's capacity is one less. */
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, pages, 1),
			1U);
	get_page(pages[0]);
	page_pool_rx_region_give_pages(pages, 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(pages[0]), 1);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_capacity(true), half - 1);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_capacity(false), half);
	page_pool_rx_region_kunit_part(true, st);
	KUNIT_EXPECT_EQ(test, st[0], half - 1);
	KUNIT_EXPECT_EQ(test, st[3], 1UL);
	page_pool_rx_region_kunit_part(false, st);
	KUNIT_EXPECT_EQ(test, st[3], 0UL);
	/* The escaped page keeps refcount 1; removal frees it with the rest. */
}

/* page_pool.c's bounds on a pool bound to the region. */
#define SVCSOCK_RX_POOL_RING	64
#define SVCSOCK_RX_POOL_REFILL	min_t(unsigned int, PP_ALLOC_CACHE_REFILL, 16)
#define SVCSOCK_RX_POOL_CACHE	(2 * SVCSOCK_RX_POOL_REFILL)
#define SVCSOCK_RX_POOL_HELD	48	/* three refills at most */

struct svcsock_rx_region_pool {
	struct page_pool *pool;
	struct page *pages[SVCSOCK_RX_POOL_HELD];
	unsigned int n;
};

/* Give back the pages the case still holds, then destroy the pool. */
static void svcsock_rx_region_pool_off(void *data)
{
	struct svcsock_rx_region_pool *rp = data;

	while (rp->n)
		page_pool_put_full_page(rp->pool, rp->pages[--rp->n], false);
	page_pool_destroy(rp->pool);
}

/*
 * A pool bound to the region, as every listed device's queue pool is, keeps
 * at most 64 remotely released pages (in 7.3's recycle stack, or in a ring
 * shortened to 64 where the stack could not be allocated), refills 16 pages
 * at a time from the write partition and caches at most 32 (fewer on large
 * pages, as PP_ALLOC_CACHE_REFILL is).
 */
static void svcsock_rx_region_pool_bounds_test(struct kunit *test)
{
	unsigned long nr = SVCSOCK_RX_REGION_BIG, cached, before;
	unsigned int refill = SVCSOCK_RX_POOL_REFILL, maxcache, nshards, i;
	struct svcsock_rx_region_pool *rp;
	struct page *page;

	svcsock_rx_region_contig(test, nr, 0);
	svcsock_rx_region_pin(test);
	rp = kunit_kzalloc(test, sizeof(*rp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rp);
	rp->pool = page_pool_rx_region_kunit_pool();
	KUNIT_ASSERT_FALSE(test, IS_ERR(rp->pool));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_pool_off, rp), 0);
	if (rp->pool->rx_stack)
		KUNIT_EXPECT_EQ(test, rp->pool->rx_stack_size,
				SVCSOCK_RX_POOL_RING);
	else
		KUNIT_EXPECT_EQ(test, rp->pool->ring.size,
				SVCSOCK_RX_POOL_RING);

	/* The first allocation refills the pool from the write partition. */
	before = svcsock_rx_region_free(false, &cached, &maxcache, &nshards);
	KUNIT_ASSERT_EQ(test, before, nr);
	page = page_pool_alloc_pages(rp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	rp->pages[rp->n++] = page;
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards),
			before - refill);
	KUNIT_EXPECT_EQ(test, rp->pool->alloc.count, refill - 1);

	/* Two more refills; every page held, the pool's cache empty. */
	while (rp->n < 3 * refill) {
		page = page_pool_alloc_pages(rp->pool, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, page);
		rp->pages[rp->n++] = page;
	}
	KUNIT_EXPECT_EQ(test, rp->pool->alloc.count, 0U);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards),
			before - 3 * refill);

	/* Direct recycling fills the pool's cache to 32 and refuses the 33rd. */
	for (i = 0; i < SVCSOCK_RX_POOL_CACHE; i++)
		KUNIT_EXPECT_TRUE(test, page_pool_rx_region_kunit_recycle(
					rp->pool, rp->pages[--rp->n]));
	KUNIT_EXPECT_EQ(test, rp->pool->alloc.count, SVCSOCK_RX_POOL_CACHE);
	KUNIT_ASSERT_GT(test, rp->n, 0U);
	KUNIT_EXPECT_FALSE(test, page_pool_rx_region_kunit_recycle(
					rp->pool, rp->pages[rp->n - 1]));
	KUNIT_EXPECT_EQ(test, rp->pool->alloc.count, SVCSOCK_RX_POOL_CACHE);

	/* Destroying the pool returns every page to the write partition. */
	kunit_release_action(test, svcsock_rx_region_pool_off, rp);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards),
			nr);
}

/*
 * A received skb freed on another CPU waits on the defer list of the CPU
 * that allocated it, and only that CPU's receive processing (or the list
 * reaching half of net.core.skb_defer_max) frees it. When that CPU's device
 * has gone, the pool holding the skb's page must still finish its release,
 * and its pages must come back to the region.
 */
static void svcsock_rx_region_pool_defer_test(struct kunit *test)
{
	unsigned long nr = SVCSOCK_RX_REGION_BIG, cached, free;
	unsigned int maxcache, nshards, ms;
	struct svcsock_rx_region_pool *rp;
	struct page *page;

	if (num_online_cpus() < 2)
		kunit_skip(test, "needs a second online CPU");
	/* With deferral off, the skb and its page are freed at once. */
	if (!READ_ONCE(net_hotdata.sysctl_skb_defer_max))
		kunit_skip(test, "needs deferred skb frees (net.core.skb_defer_max is 0)");
	svcsock_rx_region_contig(test, nr, 0);
	svcsock_rx_region_pin(test);
	rp = kunit_kzalloc(test, sizeof(*rp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rp);
	rp->pool = page_pool_rx_region_kunit_pool();
	KUNIT_ASSERT_FALSE(test, IS_ERR(rp->pool));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_pool_off, rp), 0);

	page = page_pool_alloc_pages(rp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_TRUE(test, page_pool_rx_region_kunit_defer(rp->pool, page));

	/* The pool goes with its page still in the deferred skb. */
	kunit_release_action(test, svcsock_rx_region_pool_off, rp);
	KUNIT_EXPECT_EQ(test, svcsock_rx_region_free(false, &cached, &maxcache,
						     &nshards),
			nr - 1);

	/* The release retries every second; allow it three. */
	for (ms = 0; ms < 3500; ms += 100) {
		free = svcsock_rx_region_free(false, &cached, &maxcache,
					      &nshards);
		if (free == nr)
			break;
		msleep(100);
	}
	KUNIT_EXPECT_EQ(test, free, nr);
}
#endif

/*
 * The namespace budgets and the default together may not exceed the write
 * partition, so the read partition never takes receive pressure; unsplit,
 * the whole region is the write partition.
 */
static void svcsock_rx_budget_write_partition_test(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);
	svc_tcp_rx_budget_kunit_default(0, 0);
	svc_tcp_rx_budget_kunit_region(100, 30);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_set(70), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_set(71), -ENOSPC);
	svc_tcp_rx_budget_kunit_default(20, 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_set(51), -ENOSPC);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_set(50), 0);

	svc_tcp_rx_budget_kunit_region(100, 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_set(81), -ENOSPC);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_set(80), 0);
}

static void svcsock_rx_credit_invalid_reset_test(struct kunit *test)
{
	struct svc_tcp_rx_state *state = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *svsk = svcsock_rx_credit_sock(test);
	u32 credit;
	long avail;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(10, 0, 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(svsk, state, 10 * PAGE_SIZE));
	credit = state->cr.credit;
	avail = svc_tcp_rx_budget_kunit_avail();
	state->terminal = false;
	kunit_warning_suppress(test) {
		svc_tcp_rx_reset(state);
		SVCSOCK_EXPECT_ONCE_WARNING(test);
	}
	KUNIT_EXPECT_TRUE(test, state->cr.linked);
	KUNIT_EXPECT_EQ(test, state->cr.credit, credit);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), avail);
	svc_tcp_rx_credit_release(state);
	state->terminal = true;
	svc_tcp_rx_reset(state);
}

static void svcsock_rx_credit_factor_bounds_test(struct kunit *test)
{
	/* The largest and the smallest factor a held buffer can be given. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_scaling_ratio(12800), (u8)1);
	KUNIT_EXPECT_GT(test, svc_tcp_rx_window_clamp(SOCK_MIN_RCVBUF, 12800), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_scaling_ratio(50), (u8)128);
}

/*
 * A configured budget under a receive-buffer clamp below the floor is not
 * in force: a record copies, as for a budget of 0, so nothing is lent
 * outside credit.  At the floor it is admitted under credit (budget 40,
 * reserve 10, factor 100: a 10-page record costs 11).
 */
static void svcsock_rx_credit_rcvbuf_floor_test(struct kunit *test)
{
	struct svc_tcp_rx_state *state = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *svsk = svcsock_rx_credit_sock(test);
	unsigned int min = svc_tcp_rx_kunit_rcvbuf_min();
	const unsigned long pages = 40;
	const u32 len = 10 * PAGE_SIZE;

	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(pages, 10, 100);
	svc_tcp_rx_budget_kunit_rcvbuf(min - 1);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_in_force(), 0UL);
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_budget_copy(svsk));
	svc_tcp_rx_budget_kunit_rcvbuf(min);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_in_force(), pages);
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_budget_copy(svsk));
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_credit_admit(svsk, state, len));
	KUNIT_EXPECT_EQ(test, state->cr.credit, 11U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 19L);
	svc_tcp_rx_credit_release(state);
}

static void svcsock_rx_window_clamp_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_window_clamp(262144, 150), 87040);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_window_clamp(65536, 280), 11520);
	/* Under a byte of memory to a byte of payload counts as one. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_window_clamp(65536, 50), 32768);
	/* The same geometry in TCP_RMEM_TO_WIN_SCALE (1/256) units. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_scaling_ratio(150), 85);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_scaling_ratio(280), 45);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_scaling_ratio(50), 128);
}

static void svcsock_rx_sock_release(void *sock)
{
	sock_release(sock);
}

/*
 * A transport that receives region pages holds its receive window through
 * TCP's interfaces: the buffer locked at svc_tcp_rx_rcvbuf, and the ratio
 * TCP turns free buffer into window with capped at the region's geometry.
 * Factor 280 puts the ceiling (45) below TCP's starting ratio (128), so the
 * ratio and the window clamp drop at once; TCP keeps the ceiling for when it
 * re-learns its ratio.  Held once per transport.
 */
static void svcsock_rx_hold_buffer_test(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_credit_sock(test);
	const int rcvbuf = svc_tcp_rx_kunit_rcvbuf_min();
	struct socket *sock;
	struct tcp_sock *tp;
	u8 ratio = svc_tcp_rx_scaling_ratio(280);

	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
					       IPPROTO_TCP, &sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_sock_release, sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svsk->sk_sock = sock;
	svsk->sk_sk = sock->sk;
	tp = tcp_sk(sock->sk);
	svc_tcp_rx_budget_kunit_configure(0, 0, 280);
	svc_tcp_rx_budget_kunit_rcvbuf(rcvbuf);
	KUNIT_ASSERT_EQ(test, tp->scaling_ratio, TCP_DEFAULT_SCALING_RATIO);
	KUNIT_ASSERT_LT(test, ratio, TCP_DEFAULT_SCALING_RATIO);

	svc_tcp_rx_hold_buffer(svsk);
	KUNIT_EXPECT_TRUE(test, svsk->sk_rx_held);
	KUNIT_EXPECT_TRUE(test, sock->sk->sk_userlocks & SOCK_RCVBUF_LOCK);
	KUNIT_EXPECT_EQ(test, sock->sk->sk_rcvbuf, rcvbuf);
	KUNIT_EXPECT_EQ(test, tp->scaling_ratio_max, ratio);
	KUNIT_EXPECT_EQ(test, tp->scaling_ratio, ratio);
	KUNIT_EXPECT_LE(test, tp->window_clamp,
			(u32)svc_tcp_rx_window_clamp(rcvbuf, 280));
	KUNIT_EXPECT_LE(test, tp->window_clamp,
			(u32)tcp_win_from_space(sock->sk, sock->sk->sk_rcvbuf));

	/* Held once: a later call changes nothing. */
	svc_tcp_rx_budget_kunit_configure(0, 0, 150);
	svc_tcp_rx_budget_kunit_rcvbuf(2 * rcvbuf);
	svc_tcp_rx_hold_buffer(svsk);
	KUNIT_EXPECT_EQ(test, sock->sk->sk_rcvbuf, rcvbuf);
	KUNIT_EXPECT_EQ(test, tp->scaling_ratio_max, ratio);
}

/*
 * A transport that reads only requests, two calls of 220 bytes to an skb of
 * 3960 bytes of memory, after it measured runs of six calls, is held at
 * the factor of the requests: the window it is cut to, of skbs of that
 * weight, fits the receive buffer it is held to, so that TCP never prunes
 * its queue for a request the window admitted.
 */
static void svcsock_rx_hold_small_request_test(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_credit_sock(test);
	const int rcvbuf = svc_tcp_rx_kunit_rcvbuf_min();
	struct socket *sock;
	struct tcp_sock *tp;

	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
					       IPPROTO_TCP, &sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_sock_release, sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svsk->sk_sock = sock;
	svsk->sk_sk = sock->sk;
	tp = tcp_sk(sock->sk);
	svc_tcp_rx_budget_kunit_configure(0, 0, 0);
	svc_tcp_rx_budget_kunit_rcvbuf(rcvbuf);

	svcsock_rx_geometry_window(svsk, 3960, 1320);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_hold_factor(svsk), 300U);
	svcsock_rx_geometry_window(svsk, 3960, 440);

	svc_tcp_rx_hold_buffer(svsk);
	KUNIT_ASSERT_TRUE(test, svsk->sk_rx_held);
	KUNIT_EXPECT_GE_MSG(test, svc_tcp_rx_hold_factor(svsk), 900U,
			    "factor %u, 300 at base and 900 at the fix",
			    svc_tcp_rx_hold_factor(svsk));
	KUNIT_EXPECT_LE_MSG(test, (u64)tp->window_clamp * 3960,
			    (u64)sock->sk->sk_rcvbuf * 440,
			    "window clamp %u of a buffer of %d, 21504 at base and 7168 at the fix for 131072",
			    tp->window_clamp, sock->sk->sk_rcvbuf);
	KUNIT_EXPECT_EQ(test, sock->sk->sk_rcvbuf, rcvbuf);
}

/*
 * The same transport with a call of 220 bytes alone in each skb of 3960
 * (a factor of 1800, a ratio of 7 for 131072) and a jumbo segment of 8949
 * bytes, on a connection that inherited a ratio of 7 from its listener (TCP
 * relearns it from full segments only): the window TCP offers of the held
 * buffer, 3584 bytes at ratio 7,
 * and the clamp, are both held to two segments (17898), the offered one
 * at ratio 35 (17920), so that the sender is never left with a window of
 * less than a segment.  The floor holds from accept (rcv_ssthresh, set to
 * 3584 here, is lifted to 17898 too); the SYN-ACK's window is the
 * listener's, which has no advmss.
 */
static void svcsock_rx_hold_small_request_floor_test(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_credit_sock(test);
	const int rcvbuf = svc_tcp_rx_kunit_rcvbuf_min();
	struct socket *sock;
	struct tcp_sock *tp;

	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
					       IPPROTO_TCP, &sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_sock_release, sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svsk->sk_sock = sock;
	svsk->sk_sk = sock->sk;
	tp = tcp_sk(sock->sk);
	tp->advmss = 8949;
	/* A connection from a held listener inherits its low ratio. */
	tp->scaling_ratio = 7;
	/* ... and a window threshold under the floor (rx_loan_hold_apply()). */
	tp->rcv_ssthresh = 3584;
	svc_tcp_rx_budget_kunit_configure(0, 0, 0);
	svc_tcp_rx_budget_kunit_rcvbuf(rcvbuf);

	svcsock_rx_geometry_window(svsk, 3960, 220);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_hold_factor(svsk), 1800U);
	svc_tcp_rx_hold_buffer(svsk);
	KUNIT_ASSERT_TRUE(test, svsk->sk_rx_held);
	KUNIT_EXPECT_EQ(test, sock->sk->sk_rcvbuf, rcvbuf);
	KUNIT_EXPECT_GE_MSG(test, (u32)tcp_win_from_space(sock->sk,
							  sock->sk->sk_rcvbuf),
			    2U * tp->advmss,
			    "offered window %d, 3584 without the floor and 17920 with it",
			    tcp_win_from_space(sock->sk, sock->sk->sk_rcvbuf));
	KUNIT_EXPECT_GE(test, tp->window_clamp, 2U * tp->advmss);
	/* From accept: 3584 lifted to the floor, 17898. */
	KUNIT_EXPECT_GE(test, tp->rcv_ssthresh, 2U * tp->advmss);
}

/*
 * The lift stops at the floor ratio, not at the hold's cap.  At a fixed
 * factor of 150 the cap is 85 (rx_loan_hold_scaling_ratio()), above the
 * floor ratio, which is above the ratio 7 inherited from a held listener:
 * floor = 2 * 8949 = 17898; floor ratio = ceil(17898 * 256 / 131072) = 35;
 * 131072 * 35 >> 8 = 17920 >= 17898.  The ratio ends at 35: lifted to the
 * cap it would be 85, and TCP's own lower measurement above the floor
 * would be overridden.
 */
static void svcsock_rx_hold_floor_ratio_test(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_credit_sock(test);
	const int rcvbuf = svc_tcp_rx_kunit_rcvbuf_min();
	struct socket *sock;
	struct tcp_sock *tp;
	u8 floor_ratio;

	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
					       IPPROTO_TCP, &sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_sock_release, sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svsk->sk_sock = sock;
	svsk->sk_sk = sock->sk;
	tp = tcp_sk(sock->sk);
	tp->advmss = 8949;
	tp->scaling_ratio = 7;
	svc_tcp_rx_budget_kunit_configure(0, 0, 150);
	svc_tcp_rx_budget_kunit_rcvbuf(rcvbuf);

	floor_ratio = DIV_ROUND_UP_ULL((u64)(2 * tp->advmss) <<
				       TCP_RMEM_TO_WIN_SCALE, rcvbuf);
	KUNIT_ASSERT_GT(test, svc_tcp_rx_scaling_ratio(150), floor_ratio);
	KUNIT_ASSERT_GT(test, floor_ratio, (u8)tp->scaling_ratio);
	svc_tcp_rx_hold_buffer(svsk);
	KUNIT_ASSERT_TRUE(test, svsk->sk_rx_held);
	KUNIT_EXPECT_EQ_MSG(test, tp->scaling_ratio, floor_ratio,
			    "ratio %u, the cap %u without the floor ratio",
			    tp->scaling_ratio, svc_tcp_rx_scaling_ratio(150));
}

/*
 * A transport held before its budget learned its factor (150) and held
 * again at the factor it measured (107, svc_tcp_rx_hold_stale()) gets the
 * window of one held at 107 from the start: the ratio rises to the new
 * ceiling, and rcv_ssthresh, which had grown to the old clamp, by what the
 * clamp rose.  Without that TCP keeps both where the first hold left them.
 */
static void svcsock_rx_hold_again_test(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_credit_sock(test);
	const int rcvbuf = svc_tcp_rx_kunit_rcvbuf_min();
	struct socket *sock;
	struct tcp_sock *tp;

	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
					       IPPROTO_TCP, &sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_sock_release, sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svsk->sk_sock = sock;
	svsk->sk_sk = sock->sk;
	tp = tcp_sk(sock->sk);
	svc_tcp_rx_budget_kunit_rcvbuf(rcvbuf);

	svc_tcp_rx_budget_kunit_configure(0, 0, 150);
	svc_tcp_rx_budget_kunit_rcvbuf(rcvbuf);
	svc_tcp_rx_hold_buffer(svsk);
	KUNIT_ASSERT_TRUE(test, svsk->sk_rx_held);
	KUNIT_ASSERT_EQ(test, tp->scaling_ratio, svc_tcp_rx_scaling_ratio(150));
	KUNIT_ASSERT_EQ(test, tp->window_clamp,
			(u32)svc_tcp_rx_window_clamp(rcvbuf, 150));
	/* The window has grown to the clamp, as it does under load. */
	tp->rcv_ssthresh = tp->window_clamp;

	/* Measured at 107: stale, and held again. */
	svc_tcp_rx_budget_kunit_configure(0, 0, 107);
	svc_tcp_rx_budget_kunit_rcvbuf(rcvbuf);
	svsk->sk_rx_held = false;
	svc_tcp_rx_hold_buffer(svsk);
	KUNIT_EXPECT_TRUE(test, svsk->sk_rx_held);
	KUNIT_EXPECT_EQ(test, svsk->sk_rx_hold_factor, 107U);
	KUNIT_EXPECT_EQ(test, tp->scaling_ratio_max,
			svc_tcp_rx_scaling_ratio(107));
	KUNIT_EXPECT_EQ(test, tp->scaling_ratio, svc_tcp_rx_scaling_ratio(107));
	KUNIT_EXPECT_EQ(test, tp->window_clamp,
			(u32)svc_tcp_rx_window_clamp(rcvbuf, 107));
	KUNIT_EXPECT_EQ(test, tp->rcv_ssthresh, tp->window_clamp);

	/* Measured at 150 again: the window shrinks as TCP shrinks it. */
	svc_tcp_rx_budget_kunit_configure(0, 0, 150);
	svc_tcp_rx_budget_kunit_rcvbuf(rcvbuf);
	svsk->sk_rx_held = false;
	svc_tcp_rx_hold_buffer(svsk);
	KUNIT_EXPECT_EQ(test, tp->scaling_ratio, svc_tcp_rx_scaling_ratio(150));
	KUNIT_EXPECT_LE(test, tp->window_clamp,
			(u32)svc_tcp_rx_window_clamp(rcvbuf, 150));
	KUNIT_EXPECT_LE(test, tp->rcv_ssthresh, tp->window_clamp);
}

/*
 * A held socket whose reader is stalled (waiting on credit, nothing read)
 * keeps receiving: real svc_tcp_rx_hold_buffer(), real svc_data_ready(),
 * and the real tcp_select_window() as ACKs.  TCP's ingest test fails
 * once the buffer is locked and rmem > sk_rcvbuf (tcp_can_ingest()), so a
 * locked buffer must never be left in that state when the next skb arrives:
 * the hold is released by the first svc_data_ready() that sees rmem >
 * sk_rcvbuf.
 */
#define OVR_RCVBUF	262144
#define OVR_FACTOR	314

struct svcsock_rx_ovr {
	struct svc_sock *svsk;
	struct sock *sk;
	struct list_head waitq;
	int held_rcvbuf;
	u8 ratio_max;
	u32 clamp;
	u32 edge0;
	int over_seg;		/* segment after which rmem > held rcvbuf */
	int release_seg;	/* segment after which the lock was clear */
	int segs;
};

struct svcsock_rx_ovr_param {
	unsigned int len;	/* payload per skb */
	unsigned int ack_every;
};

static const struct svcsock_rx_ovr_param svcsock_rx_ovr_params[] = {
	{ 220, 1 }, { 220, 2 }, { 220, 64 },
	{ 1124, 1 }, { 1124, 2 }, { 1124, 64 },
	{ 4220, 1 }, { 4220, 2 }, { 4220, 64 },
	/* eight 220-byte calls merged into one skb */
	{ 8 * 220, 1 }, { 8 * 220, 2 }, { 8 * 220, 64 },
};

static void svcsock_rx_ovr_param_desc(const struct svcsock_rx_ovr_param *p,
				      char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "len-%u-ack-%u", p->len,
		 p->ack_every);
}

KUNIT_ARRAY_PARAM(svcsock_rx_ovr, svcsock_rx_ovr_params,
		  svcsock_rx_ovr_param_desc);

static void svcsock_rx_ovr_unwait(void *svsk)
{
	list_del_init(&((struct svc_sock *)svsk)->sk_rx_wait.node);
}

static void svcsock_rx_ovr_purge(void *sk)
{
	skb_queue_purge(&((struct sock *)sk)->sk_receive_queue);
	WRITE_ONCE(((struct sock *)sk)->sk_forward_alloc, 0);
}

static void svcsock_rx_ovr_unuser(void *sk)
{
	((struct sock *)sk)->sk_user_data = NULL;
}

/* @hold: held by the real hold; else a locked buffer of a transport never held. */
static struct svcsock_rx_ovr *svcsock_rx_ovr_setup(struct kunit *test,
						   bool hold)
{
	struct svcsock_rx_ovr *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	struct svc_sock *svsk;
	struct socket *sock;
	struct tcp_sock *tp;
	struct sock *sk;

	KUNIT_ASSERT_NOT_NULL(test, c);
	INIT_LIST_HEAD(&c->waitq);
	svsk = svcsock_rx_credit_sock(test);
	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
					       IPPROTO_TCP, &sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_sock_release, sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	sk = sock->sk;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_ovr_unuser, sk), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_ovr_purge, sk), 0);
	c->svsk = svsk;
	c->sk = sk;
	svsk->sk_sock = sock;
	svsk->sk_sk = sk;
	svsk->sk_odata = svcsock_rx_noop_data_ready;
	sk->sk_user_data = svsk;
	/* The stalled reader: parked on a credit wait. */
	list_add(&svsk->sk_rx_wait.node, &c->waitq);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_ovr_unwait, svsk), 0);

	tp = tcp_sk(sk);
	/* As the handshake left it (E4): wscale 13, jumbo advmss. */
	tp->rx_opt.rcv_wscale = 13;
	tp->advmss = 8949;
	tp->window_clamp = 65535U << 13;
	tp->rcv_ssthresh = 40960;
	inet_csk(sk)->icsk_ack.rcv_mss = TCP_MSS_DEFAULT;
	tp->rcv_nxt = 1000;
	tp->rcv_wup = tp->rcv_nxt;
	tp->rcv_wnd = 0;

	if (hold) {
		svc_tcp_rx_budget_kunit_configure(0, 0, OVR_FACTOR);
		svc_tcp_rx_budget_kunit_rcvbuf(OVR_RCVBUF);
		svc_tcp_rx_hold_buffer(svsk);
		KUNIT_ASSERT_TRUE(test, svsk->sk_rx_held);
	} else {
		/* factor 0: apply never ran (UDP, unheld TCP) */
		sk->sk_userlocks |= SOCK_RCVBUF_LOCK;
		WRITE_ONCE(sk->sk_rcvbuf, OVR_RCVBUF);
	}
	KUNIT_ASSERT_TRUE(test, sk->sk_userlocks & SOCK_RCVBUF_LOCK);
	KUNIT_ASSERT_EQ(test, sk->sk_rcvbuf, OVR_RCVBUF);
	c->held_rcvbuf = sk->sk_rcvbuf;
	c->ratio_max = tp->scaling_ratio_max;
	c->clamp = tp->window_clamp;
	tcp_kunit_select_window(sk);
	c->edge0 = tp->rcv_wup + tp->rcv_wnd;
	c->over_seg = -1;
	c->release_seg = -1;
	return c;
}

/*
 * Offer skbs of @len until @total bytes of truesize have been offered.
 * @drain: free each after admission.  @check: assert S, B and E.
 */
static void svcsock_rx_ovr_feed(struct kunit *test, struct svcsock_rx_ovr *c,
				unsigned int len, unsigned int ack_every,
				unsigned int total, bool drain, bool check)
{
	struct sock *sk = c->sk;
	struct tcp_sock *tp = tcp_sk(sk);
	unsigned int offered = 0, since_ack = 0;
	struct sk_buff *skb;
	bool locked;
	int rmem;

	while (offered < total) {
		/* S: TCP's next ingest test must never meet this state. */
		if (check)
			KUNIT_ASSERT_FALSE_MSG(test,
				(sk->sk_userlocks & SOCK_RCVBUF_LOCK) &&
				atomic_read(&sk->sk_rmem_alloc) > sk->sk_rcvbuf,
				"S: seg %d admitted into locked rmem %d > rcvbuf %d",
				c->segs, atomic_read(&sk->sk_rmem_alloc),
				sk->sk_rcvbuf);
		skb = alloc_skb(len, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, skb);
		skb_put(skb, len);
		skb_set_owner_r(skb, sk);
		offered += skb->truesize;
		if (!drain)
			__skb_queue_tail(&sk->sk_receive_queue, skb);
		tp->rcv_nxt += len;
		c->segs++;
		svc_data_ready(sk);
		if (drain)
			kfree_skb(skb);
		if (++since_ack >= ack_every) {
			tcp_kunit_select_window(sk);
			since_ack = 0;
		}
		rmem = atomic_read(&sk->sk_rmem_alloc);
		locked = sk->sk_userlocks & SOCK_RCVBUF_LOCK;
		if (rmem > c->held_rcvbuf && c->over_seg < 0)
			c->over_seg = c->segs;
		if (!locked && c->release_seg < 0)
			c->release_seg = c->segs;
		if (!check)
			continue;
		/* E: no release while rmem <= the held rcvbuf. */
		if (rmem <= c->held_rcvbuf)
			KUNIT_ASSERT_TRUE_MSG(test, locked,
				"E: released early at seg %d rmem %d <= %d",
				c->segs, rmem, c->held_rcvbuf);
		/* B: the first data_ready past rcvbuf releases. */
		else if (c->over_seg == c->segs)
			KUNIT_ASSERT_FALSE_MSG(test, locked,
				"B: seg %d rmem %d > rcvbuf %d still locked",
				c->segs, rmem, c->held_rcvbuf);
	}
}

static void svcsock_rx_overrun_release_test(struct kunit *test)
{
	const struct svcsock_rx_ovr_param *p = test->param_value;
	struct svcsock_rx_ovr *c = svcsock_rx_ovr_setup(test, true);
	struct tcp_sock *tp = tcp_sk(c->sk);
	struct sock *sk = c->sk;

	svcsock_rx_ovr_feed(test, c, p->len, p->ack_every, 2 * OVR_RCVBUF,
			    false, true);
	/* L: what tcp_clamp_window() needs to grow the buffer next. */
	KUNIT_EXPECT_GT(test, c->over_seg, 0);
	KUNIT_EXPECT_EQ(test, c->release_seg, c->over_seg);
	KUNIT_EXPECT_FALSE(test, sk->sk_userlocks & SOCK_RCVBUF_LOCK);
	KUNIT_EXPECT_GE(test, sk->sk_rcvbuf, c->held_rcvbuf);
	KUNIT_EXPECT_LT(test, sk->sk_rcvbuf,
			READ_ONCE(sock_net(sk)->ipv4.sysctl_tcp_rmem[2]));
	KUNIT_EXPECT_FALSE(test, tcp_under_memory_pressure(sk));
	KUNIT_EXPECT_EQ(test, tp->scaling_ratio_max, c->ratio_max);
	KUNIT_EXPECT_EQ(test, tp->window_clamp, c->clamp);
	/*
	 * Creep needs an ACK per less than one window-scale unit of data; a
	 * parameter that ACKs less often never moves the edge by design.
	 */
	if (p->ack_every &&
	    (u64)p->len * p->ack_every < (1ULL << tp->rx_opt.rcv_wscale))
		KUNIT_EXPECT_GT(test,
				tp->rcv_wup + tp->rcv_wnd - c->edge0, c->clamp);
}

/* (a) drain: same stream freed as it arrives never unlocks. */
static void svcsock_rx_overrun_drain_control_test(struct kunit *test)
{
	struct svcsock_rx_ovr *c = svcsock_rx_ovr_setup(test, true);

	svcsock_rx_ovr_feed(test, c, 220, 1, 4 << 20, true, true);
	KUNIT_EXPECT_TRUE(test, c->sk->sk_userlocks & SOCK_RCVBUF_LOCK);
	KUNIT_EXPECT_EQ(test, c->sk->sk_rcvbuf, c->held_rcvbuf);
	KUNIT_EXPECT_EQ(test, c->over_seg, -1);
}

/* (b) re-hold refused: after release the hold is never applied again. */
static void svcsock_rx_overrun_rehold_control_test(struct kunit *test)
{
	struct svcsock_rx_ovr *c = svcsock_rx_ovr_setup(test, true);
	struct svc_sock *svsk = c->svsk;
	struct sock *sk = c->sk;
	struct tcp_sock *tp = tcp_sk(sk);
	int rcvbuf;
	u32 clamp;
	u8 ratio, ratio_max;

	svcsock_rx_ovr_feed(test, c, 220, 1, 2 * OVR_RCVBUF, false, false);
	KUNIT_ASSERT_FALSE_MSG(test, sk->sk_userlocks & SOCK_RCVBUF_LOCK,
			       "no release by seg %d (rmem %d > %d)", c->segs,
			       atomic_read(&sk->sk_rmem_alloc), c->held_rcvbuf);
	rcvbuf = sk->sk_rcvbuf;
	clamp = tp->window_clamp;
	ratio = tp->scaling_ratio;
	ratio_max = tp->scaling_ratio_max;

	/* The stale branch of svc_tcp_recv_skb() (svcsock.c), then a new factor. */
	svsk->sk_rx_held = false;
	svsk->sk_rx_hold.pending = true;
	svc_tcp_rx_budget_kunit_configure(0, 0, 500);
	svc_tcp_rx_budget_kunit_rcvbuf(OVR_RCVBUF);
	svc_tcp_rx_hold_buffer(svsk);
	KUNIT_EXPECT_FALSE(test, sk->sk_userlocks & SOCK_RCVBUF_LOCK);
	KUNIT_EXPECT_EQ(test, sk->sk_rcvbuf, rcvbuf);
	KUNIT_EXPECT_EQ(test, tp->window_clamp, clamp);
	KUNIT_EXPECT_EQ(test, tp->scaling_ratio, ratio);
	KUNIT_EXPECT_EQ(test, tp->scaling_ratio_max, ratio_max);
	KUNIT_EXPECT_TRUE(test, svsk->sk_rx_held);
}

/* (c) unheld guard: factor 0, locked buffer, rmem > rcvbuf stays locked. */
static void svcsock_rx_overrun_unheld_control_test(struct kunit *test)
{
	struct svcsock_rx_ovr *c = svcsock_rx_ovr_setup(test, false);

	svcsock_rx_ovr_feed(test, c, 220, 1, 2 * OVR_RCVBUF, false, false);
	KUNIT_EXPECT_GT(test, c->over_seg, 0);
	KUNIT_EXPECT_TRUE(test, c->sk->sk_userlocks & SOCK_RCVBUF_LOCK);
	KUNIT_EXPECT_EQ(test, c->sk->sk_rcvbuf, c->held_rcvbuf);
}

static void svcsock_rx_loopback_down(void *dev)
{
	rtnl_lock();
	dev_close(dev);
	rtnl_unlock();
}

/* A built-in KUnit run starts before anything brings up lo. */
static void svcsock_rx_loopback_up(struct kunit *test)
{
	struct net_device *lo = init_net.loopback_dev;
	int err = 0;

	if (netif_running(lo))
		return;
	rtnl_lock();
	err = dev_open(lo, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_loopback_down, lo), 0);
}

static void svcsock_rx_region_dev_restore(void *saved)
{
	page_pool_rx_region_kunit_param("dev", saved, NULL);
}

/* List @dev (page_pool.rx_region_dev) until the case ends. */
static void svcsock_rx_region_dev(struct kunit *test, const char *dev)
{
	char *saved = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, saved);
	KUNIT_ASSERT_GT(test,
			page_pool_rx_region_kunit_param("dev", NULL, saved), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  svcsock_rx_region_dev_restore,
						  saved), 0);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_kunit_param("dev", dev, NULL),
			0);
}

/*
 * The ingress of a loopback connection: none listed (a loopback mount), a
 * NIC listed but not lo (a NIC without a region pool), then lo listed, as
 * a region NIC would be.
 */
static const char * const svcsock_rx_ingress_dev[] = {
	"", "rx-region-other-nic", "lo",
};

static const struct net_device_ops svcsock_rx_stacked_ops = {};

static void svcsock_rx_stacked_down(void *dev)
{
	unregister_netdev(dev);
	free_netdev(dev);
}

/*
 * A device stacked on a NIC (a VLAN, bond, bridge, VRF or tunnel): no
 * parent bus device, not loopback.  Registered until the case ends.
 */
static struct net_device *svcsock_rx_stacked_dev(struct kunit *test)
{
	struct net_device *dev = alloc_etherdev(0);
	int err;

	KUNIT_ASSERT_NOT_NULL(test, dev);
	dev->netdev_ops = &svcsock_rx_stacked_ops;
	err = register_netdev(dev);
	if (err)
		free_netdev(dev);
	KUNIT_ASSERT_EQ(test, err, 0);
	err = kunit_add_action_or_reset(test, svcsock_rx_stacked_down, dev);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_NULL(test, dev->dev.parent);
	return dev;
}

/*
 * TCP sizes a connection's first window from its listener and never
 * shrinks it. From a listener with a large buffer the window is already
 * above what the region clamp allows when the accepted socket is held;
 * from a held listener (its buffer and ratio only) it opens within the
 * clamp, and the connection, held before its first read when its ingress
 * device is listed for the region, keeps it there.  One whose ingress
 * device is not listed (loopback, another NIC) is not held: TCP's own
 * buffer, unlocked.
 */
static void svcsock_rx_listener_window_test(struct kunit *test)
{
	int want = svc_tcp_rx_window_clamp(SZ_256K, 150);
	u8 ratio = svc_tcp_rx_scaling_ratio(150);
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	struct socket *lsock, *csock, *ssock;
	struct svc_sock *svsk, *child;
	struct tcp_sock *tp;
	int held;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svcsock_rx_loopback_up(test);
	svc_tcp_rx_budget_kunit_configure(40, 10, 150);
	svc_tcp_rx_budget_kunit_rcvbuf(SZ_256K);

	/* 0: a stock listener; 1..: a held one, by svcsock_rx_ingress_dev[]. */
	for (held = 0; held <= ARRAY_SIZE(svcsock_rx_ingress_dev); held++) {
		KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET,
				SOCK_STREAM, IPPROTO_TCP, &lsock), 0);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				svcsock_rx_sock_release, lsock), 0);
		/* A large default receive buffer (tcp_rmem). */
		sock_set_rcvbuf(lsock->sk, SZ_2M);
		addr.sin_port = 0;
		KUNIT_ASSERT_EQ(test, kernel_bind(lsock,
				(struct sockaddr_unsized *)&addr, sizeof(addr)), 0);
		KUNIT_ASSERT_EQ(test, kernel_listen(lsock, 1), 0);
		if (held) {
			svsk = svcsock_rx_credit_sock(test);
			svsk->sk_sock = lsock;
			svsk->sk_sk = lsock->sk;
			svc_tcp_rx_hold_listener(svsk);
			KUNIT_ASSERT_TRUE(test, svsk->sk_rx_held);
			KUNIT_EXPECT_EQ(test, READ_ONCE(lsock->sk->sk_rcvbuf),
					SZ_256K);
			KUNIT_EXPECT_LE(test, tcp_sk(lsock->sk)->scaling_ratio,
					ratio);
		}
		KUNIT_ASSERT_EQ(test, kernel_getsockname(lsock,
				(struct sockaddr *)&addr), (int)sizeof(addr));
		KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET,
				SOCK_STREAM, IPPROTO_TCP, &csock), 0);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				svcsock_rx_sock_release, csock), 0);
		KUNIT_ASSERT_EQ(test, kernel_connect(csock,
				(struct sockaddr_unsized *)&addr, sizeof(addr), 0), 0);
		KUNIT_ASSERT_EQ(test, kernel_accept(lsock, &ssock, 0), 0);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				svcsock_rx_sock_release, ssock), 0);
		tp = tcp_sk(ssock->sk);

		if (!held) {
			KUNIT_EXPECT_GT(test, READ_ONCE(tp->rcv_wnd), (u32)want);
			continue;
		}
		/* svc_tcp_init(): held before its first read, if it may lend. */
		KUNIT_ASSERT_EQ(test, ssock->sk->sk_rx_dst_ifindex,
				init_net.loopback_dev->ifindex);
		svcsock_rx_region_dev(test, svcsock_rx_ingress_dev[held - 1]);
		child = svcsock_rx_credit_sock(test);
		child->sk_sock = ssock;
		child->sk_sk = ssock->sk;
		svc_tcp_rx_hold_conn(child);
		if (held < ARRAY_SIZE(svcsock_rx_ingress_dev)) {
			KUNIT_EXPECT_FALSE_MSG(test, child->sk_rx_held,
					       "ingress %s listed \"%s\"",
					       init_net.loopback_dev->name,
					       svcsock_rx_ingress_dev[held - 1]);
			KUNIT_EXPECT_FALSE(test, ssock->sk->sk_userlocks &
						 SOCK_RCVBUF_LOCK);
			continue;
		}
		KUNIT_EXPECT_TRUE(test, child->sk_rx_held);
		KUNIT_EXPECT_EQ(test, READ_ONCE(ssock->sk->sk_rcvbuf), SZ_256K);
		KUNIT_EXPECT_TRUE(test, ssock->sk->sk_userlocks & SOCK_RCVBUF_LOCK);
		/* Never under two segments (rx_loan_hold_apply()). */
		KUNIT_EXPECT_LE(test, READ_ONCE(tp->window_clamp),
				max_t(u32, want, 2 * READ_ONCE(tp->advmss)));
		KUNIT_EXPECT_LE(test, READ_ONCE(tp->rcv_wnd), (u32)want);
		/*
		 * The ratio is the hold's cap or, if the floor needs more, the
		 * floor ratio: on loopback at 256K (advmss 65495, floor
		 * 130990) that is 128, TCP's default, so the cap does
		 * nothing; the window offered is 131072 >= 130990.
		 */
		KUNIT_EXPECT_LE(test, (u32)tp->scaling_ratio,
				max_t(u32, ratio,
				      min_t(u32, DIV_ROUND_UP(2U * tp->advmss <<
							      TCP_RMEM_TO_WIN_SCALE,
							      SZ_256K), U8_MAX)));
		KUNIT_EXPECT_GE(test, (u32)tcp_win_from_space(ssock->sk,
							      ssock->sk->sk_rcvbuf),
				2U * tp->advmss);
	}
}

/*
 * A held listener must leave its connections TCP's own window scale: one
 * that never lends (a TLS session, svc_tcp_rx_hold_drop(), or one whose
 * ingress device is not listed for the region) opens its window past the
 * hold, up to tcp_rmem, as one from a stock listener does.  A lock or a
 * window clamp on the listener fixes a small scale at the SYN that no
 * later release can widen.  An ingress device the listing cannot judge
 * (not known, gone, stacked on a NIC) is held.
 */
static void svcsock_rx_listener_wscale_test(struct kunit *test)
{
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	struct socket *lsock, *csock, *ssock;
	struct svc_sock *svsk, *child;
	int ifindex[3], held;
	u8 wscale[2];
	struct tcp_sock *tp;
	unsigned int i, j;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svcsock_rx_loopback_up(test);
	svc_tcp_rx_budget_kunit_configure(0, 0, 150);
	svc_tcp_rx_budget_kunit_rcvbuf(SZ_256K);

	for (held = 0; held < 2; held++) {
		KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET,
				SOCK_STREAM, IPPROTO_TCP, &lsock), 0);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				svcsock_rx_sock_release, lsock), 0);
		addr.sin_port = 0;
		KUNIT_ASSERT_EQ(test, kernel_bind(lsock,
				(struct sockaddr_unsized *)&addr, sizeof(addr)), 0);
		KUNIT_ASSERT_EQ(test, kernel_listen(lsock, 1), 0);
		if (held) {
			/* svc_tcp_init() of a listener */
			svsk = svcsock_rx_credit_sock(test);
			svsk->sk_sock = lsock;
			svsk->sk_sk = lsock->sk;
			svc_tcp_rx_hold_listener(svsk);
			KUNIT_ASSERT_TRUE(test, svsk->sk_rx_held);
		}
		KUNIT_ASSERT_EQ(test, kernel_getsockname(lsock,
				(struct sockaddr *)&addr), (int)sizeof(addr));
		KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET,
				SOCK_STREAM, IPPROTO_TCP, &csock), 0);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				svcsock_rx_sock_release, csock), 0);
		KUNIT_ASSERT_EQ(test, kernel_connect(csock,
				(struct sockaddr_unsized *)&addr, sizeof(addr), 0), 0);
		KUNIT_ASSERT_EQ(test, kernel_accept(lsock, &ssock, 0), 0);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				svcsock_rx_sock_release, ssock), 0);
		tp = tcp_sk(ssock->sk);
		wscale[held] = tp->rx_opt.rcv_wscale;
		if (!held)
			continue;

		child = svcsock_rx_credit_sock(test);
		child->sk_sock = ssock;
		child->sk_sk = ssock->sk;
		/*
		 * A budget of 0, with a hold buffer set, lends nothing: TCP's
		 * own buffer from the start, where a hold would lock it.
		 */
		svc_tcp_rx_budget_kunit_default(0, 0);
		svc_tcp_rx_hold_conn(child);
		KUNIT_EXPECT_FALSE(test, child->sk_rx_held);
		KUNIT_EXPECT_FALSE(test,
				   ssock->sk->sk_userlocks & SOCK_RCVBUF_LOCK);

		/*
		 * A budget that lends, an ingress device (lo) that cannot
		 * deliver region pages: not held either.
		 */
		svc_tcp_rx_budget_kunit_configure(40, 10, 150);
		svc_tcp_rx_budget_kunit_rcvbuf(SZ_256K);
		KUNIT_ASSERT_EQ(test, ssock->sk->sk_rx_dst_ifindex,
				init_net.loopback_dev->ifindex);
		for (i = 0; i < ARRAY_SIZE(svcsock_rx_ingress_dev) - 1; i++) {
			svcsock_rx_region_dev(test, svcsock_rx_ingress_dev[i]);
			svc_tcp_rx_hold_conn(child);
			KUNIT_EXPECT_FALSE_MSG(test, child->sk_rx_held,
					       "listed \"%s\"",
					       svcsock_rx_ingress_dev[i]);
			KUNIT_EXPECT_FALSE(test, ssock->sk->sk_userlocks &
						 SOCK_RCVBUF_LOCK);
			KUNIT_EXPECT_GT(test,
					(u32)U16_MAX << tp->rx_opt.rcv_wscale,
					(u32)SZ_256K);
		}

		/*
		 * An ingress device not known yet (0), with no device at its
		 * index, or stacked on a NIC the listing cannot name: held,
		 * with nothing listed.
		 */
		svcsock_rx_region_dev(test, "");
		ifindex[0] = 0;
		ifindex[1] = INT_MAX;
		ifindex[2] = svcsock_rx_stacked_dev(test)->ifindex;
		for (j = 0; j < ARRAY_SIZE(ifindex); j++) {
			WRITE_ONCE(ssock->sk->sk_rx_dst_ifindex, ifindex[j]);
			svc_tcp_rx_hold_conn(child);
			KUNIT_EXPECT_TRUE_MSG(test, child->sk_rx_held,
					      "ingress ifindex %d", ifindex[j]);
			svc_tcp_rx_hold_drop(child);
		}
		WRITE_ONCE(ssock->sk->sk_rx_dst_ifindex,
			   init_net.loopback_dev->ifindex);

		/*
		 * lo listed, as a region NIC: held before its first read, then
		 * found not to lend (TLS).
		 */
		svcsock_rx_region_dev(test, svcsock_rx_ingress_dev[i]);
		svc_tcp_rx_hold_conn(child);
		KUNIT_ASSERT_TRUE(test, child->sk_rx_held);
		svc_tcp_rx_hold_drop(child);
		KUNIT_EXPECT_FALSE(test, child->sk_rx_held);
		KUNIT_EXPECT_FALSE(test,
				   ssock->sk->sk_userlocks & SOCK_RCVBUF_LOCK);
		/* Its scale admits a window past the hold, ... */
		KUNIT_EXPECT_GT(test, (u32)U16_MAX << tp->rx_opt.rcv_wscale,
				(u32)SZ_256K);
	}
	/* ... the one a stock listener's connection negotiates. */
	KUNIT_EXPECT_EQ(test, wscale[1], wscale[0]);
}

static void svcsock_rx_capacity_plus_one_test(struct kunit *test)
{
	enum { FRAG_LEN = 8 };
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	/*
	 * One loaned fragment more than the table holds.  An skb takes
	 * MAX_SKB_FRAGS of them, so where the table is larger than that (64 KiB
	 * pages) the record continues in further skbs and the table fills in
	 * a later one, with the loans of the earlier ones already taken.
	 */
	unsigned int nfrags = state->lt.capacity + 1;
	unsigned int nskbs = DIV_ROUND_UP(nfrags, MAX_SKB_FRAGS);
	unsigned int body_len = 7 * XDR_UNIT + nfrags * FRAG_LEN;
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = {};
	struct sk_buff **skbs;
	struct page **pages;
	unsigned int *refs;
	const u8 *payload;
	u8 *record;
	unsigned int i;
	int ret;

	record = kunit_kzalloc(test, sizeof(rpc_fraghdr) + body_len, GFP_KERNEL);
	pages = kunit_kcalloc(test, nfrags, sizeof(*pages), GFP_KERNEL);
	refs = kunit_kcalloc(test, nfrags, sizeof(*refs), GFP_KERNEL);
	skbs = kunit_kcalloc(test, nskbs, sizeof(*skbs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, record);
	KUNIT_ASSERT_NOT_NULL(test, pages);
	KUNIT_ASSERT_NOT_NULL(test, refs);
	KUNIT_ASSERT_NOT_NULL(test, skbs);
	desc.count = sizeof(rpc_fraghdr) + body_len;

	svcsock_rx_fill_record(record, body_len, true, RPC_CALL, RPC_AUTH_UNIX);
	payload = record + sizeof(rpc_fraghdr) + 7 * XDR_UNIT;
	for (i = 0; i < nfrags; i++) {
		unsigned int s = i / MAX_SKB_FRAGS;
		/* The first skb leads with the record marker and RPC header. */
		unsigned int head = s ? 0 : sizeof(rpc_fraghdr) + 7 * XDR_UNIT;

		if (i % MAX_SKB_FRAGS == 0)
			skbs[s] = svcsock_rx_build_linear_skb(test, record,
							      head);
		pages[i] = svcsock_rx_add_frag(test, skbs[s], i % MAX_SKB_FRAGS,
					       payload + i * FRAG_LEN, FRAG_LEN,
					       31 + i * 19, &refs[i]);
	}

	for (i = 0; i < nskbs; i++) {
		ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc,
					   skbs[i], 0, skbs[i]->len);
		KUNIT_ASSERT_EQ(test, ret, (int)skbs[i]->len);
		KUNIT_EXPECT_EQ(test, actor.complete, i == nskbs - 1);
	}
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_COPY);
	KUNIT_EXPECT_EQ(test, state->reason, (u8)SVC_TCP_RX_REASON_CAPACITY);
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, nfrags - 1);
	KUNIT_EXPECT_EQ(test, state->lt.refs_released, nfrags - 1);
	KUNIT_EXPECT_EQ(test, state->materialized_bytes,
			(nfrags - 1) * FRAG_LEN);
	KUNIT_EXPECT_EQ(test, state->lt.count, 0U);
	KUNIT_EXPECT_MEMEQ(test, page_address(fixture->rqstp->rq_pages[0]),
			   record + sizeof(rpc_fraghdr), body_len);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_publish(fixture->svsk, fixture->rqstp), 0);
	for (i = 0; i < nskbs; i++)
		kunit_kfree_skb(test, skbs[i]);
	for (i = 0; i < nfrags; i++)
		KUNIT_EXPECT_EQ(test, page_ref_count(pages[i]), refs[i] - 1);
}

static void svcsock_rx_partial_save_restore_test(struct kunit *test)
{
	enum { BODY_LEN = 7 * XDR_UNIT + 12 };
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *request_state = fixture->rqstp->rq_tcp_rx;
	struct svc_tcp_rx_state *socket_state = fixture->svsk->sk_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = sizeof(record) };
	struct page *head_page;
	unsigned int head_refs;
	struct sk_buff *skb;
	int ret;

	svcsock_rx_fill_record(record, BODY_LEN, false, RPC_CALL, RPC_AUTH_UNIX);
	skb = svcsock_rx_build_page_skb(test, record, sizeof(record),
					&head_page, &head_refs);
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb, 0,
				   skb->len);
	KUNIT_ASSERT_EQ(test, ret, (int)skb->len);
	KUNIT_EXPECT_FALSE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, request_state->lt.refs_acquired, 1U);
	ret = svc_tcp_save_pages(fixture->svsk, fixture->rqstp);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, fixture->svsk->sk_rx, request_state);
	KUNIT_EXPECT_PTR_EQ(test, fixture->rqstp->rq_tcp_rx, socket_state);
	ret = svc_tcp_restore_pages(fixture->svsk, fixture->rqstp);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, fixture->rqstp->rq_tcp_rx, request_state);
	KUNIT_EXPECT_PTR_EQ(test, fixture->svsk->sk_rx, socket_state);
	ret = svc_tcp_rx_abort(fixture->svsk, fixture->rqstp,
			       request_state, SVC_TCP_RX_ERROR,
			       SVC_TCP_RX_REASON_COPY_FAULT);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, request_state->mode, (u8)SVC_TCP_RX_EMPTY);
	kunit_kfree_skb(test, skb);
	KUNIT_EXPECT_EQ(test, page_ref_count(head_page), head_refs - 1);
}

static void svcsock_rx_spare_restore_max(void *data)
{
	svc_tcp_spare_kunit_set_max((unsigned long)data);
}

/* Bound the pages sockets keep for exchange to @bytes for this test. */
static void svcsock_rx_spare_set_max(struct kunit *test, unsigned long bytes)
{
	unsigned long old = svc_tcp_spare_kunit_set_max(bytes);

	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  svcsock_rx_spare_restore_max,
						  (void *)old),
			0);
}

/*
 * Park a one-page partial record on the socket, then refill the thread's
 * emptied slot with svc_alloc_arg(), as before its next call.  The caller
 * restores the record into that thread.
 */
static struct sk_buff *
svcsock_rx_spare_park(struct kunit *test, struct svcsock_rx_fixture *fixture,
		      struct page **own, unsigned int *own_refs)
{
	enum { BODY_LEN = 7 * XDR_UNIT + 12 };
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = sizeof(record) };
	struct page *head_page;
	unsigned int head_refs;
	struct sk_buff *skb;
	int ret;

	svcsock_rx_fill_record(record, BODY_LEN, false, RPC_CALL, RPC_AUTH_UNIX);
	skb = svcsock_rx_build_page_skb(test, record, sizeof(record),
					&head_page, &head_refs);
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb, 0,
				   skb->len);
	KUNIT_ASSERT_EQ(test, ret, (int)skb->len);
	KUNIT_ASSERT_FALSE(test, actor.complete);
	KUNIT_ASSERT_EQ(test, svc_tcp_save_pages(fixture->svsk, fixture->rqstp), 0);
	KUNIT_ASSERT_NULL(test, fixture->rqstp->rq_pages[0]);

	KUNIT_ASSERT_TRUE(test, svc_alloc_arg(fixture->rqstp));
	*own = fixture->rqstp->rq_pages[0];
	KUNIT_ASSERT_NOT_NULL(test, *own);
	/* The test's reference keeps the page across a free by the code. */
	get_page(*own);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				svcsock_rx_free_page, *own), 0);
	*own_refs = page_ref_count(*own);
	return skb;
}

/* End the restored record and close the socket's receive state. */
static void svcsock_rx_spare_finish(struct kunit *test,
				    struct svcsock_rx_fixture *fixture,
				    struct sk_buff *skb)
{
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_abort(fixture->svsk, fixture->rqstp,
					 fixture->rqstp->rq_tcp_rx,
					 SVC_TCP_RX_ERROR,
					 SVC_TCP_RX_REASON_COPY_FAULT), 0);
	kunit_kfree_skb(test, skb);
	svc_tcp_recv_record_done(fixture->svsk);
	svc_tcp_clear_pages(fixture->svsk);
}

/*
 * With no room under svc_tcp_spare_bytes_max, a restore frees the
 * thread's pages, as it did before sockets kept any.
 */
static void svcsock_rx_spare_none_test(struct kunit *test)
{
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	unsigned int own_refs;
	struct sk_buff *skb;
	struct page *own;
	long base;

	svcsock_rx_spare_set_max(test, 0);
	skb = svcsock_rx_spare_park(test, fixture, &own, &own_refs);
	base = svc_tcp_spare_kunit_pages();

	KUNIT_ASSERT_EQ(test, svc_tcp_restore_pages(fixture->svsk,
						    fixture->rqstp), 0);
	KUNIT_EXPECT_NULL(test, fixture->svsk->sk_pages[0]);
	KUNIT_EXPECT_PTR_NE(test, fixture->rqstp->rq_pages[0], own);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_spare_pages, 0U);
	KUNIT_EXPECT_EQ(test, svc_tcp_spare_kunit_pages(), base);
	KUNIT_ASSERT_EQ(test,
			folio_batch_count(&fixture->rqstp->rq_fbatch), 1U);
	folio_batch_release(&fixture->rqstp->rq_fbatch);
	KUNIT_EXPECT_EQ(test, page_ref_count(own), own_refs - 1);

	svcsock_rx_spare_finish(test, fixture, skb);
	KUNIT_EXPECT_EQ(test, svc_tcp_spare_kunit_pages(), base);
}

/*
 * With room, a restore keeps the thread's pages on the socket and counts
 * them; a save takes them back, and the close frees them, each giving
 * the count back.
 */
static void svcsock_rx_spare_kept_test(struct kunit *test)
{
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	unsigned int own_refs;
	struct sk_buff *skb;
	struct page *own;
	long base;

	svcsock_rx_spare_set_max(test, ULONG_MAX);
	skb = svcsock_rx_spare_park(test, fixture, &own, &own_refs);
	base = svc_tcp_spare_kunit_pages();

	KUNIT_ASSERT_EQ(test, svc_tcp_restore_pages(fixture->svsk,
						    fixture->rqstp), 0);
	KUNIT_EXPECT_PTR_EQ(test, fixture->svsk->sk_pages[0], own);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_spare_pages, 1U);
	KUNIT_EXPECT_EQ(test, svc_tcp_spare_kunit_pages(), base + 1);
	KUNIT_EXPECT_EQ(test,
			folio_batch_count(&fixture->rqstp->rq_fbatch), 0U);

	/* The next save takes the kept page in exchange. */
	KUNIT_ASSERT_EQ(test, svc_tcp_save_pages(fixture->svsk,
						 fixture->rqstp), 0);
	KUNIT_EXPECT_PTR_EQ(test, fixture->rqstp->rq_pages[0], own);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_spare_pages, 0U);
	KUNIT_EXPECT_EQ(test, svc_tcp_spare_kunit_pages(), base);

	/* Kept again, and freed when the socket closes. */
	KUNIT_ASSERT_EQ(test, svc_tcp_restore_pages(fixture->svsk,
						    fixture->rqstp), 0);
	KUNIT_EXPECT_PTR_EQ(test, fixture->svsk->sk_pages[0], own);
	KUNIT_EXPECT_EQ(test, svc_tcp_spare_kunit_pages(), base + 1);
	svcsock_rx_spare_finish(test, fixture, skb);
	KUNIT_EXPECT_NULL(test, fixture->svsk->sk_pages[0]);
	KUNIT_EXPECT_EQ(test, fixture->svsk->sk_spare_pages, 0U);
	KUNIT_EXPECT_EQ(test, svc_tcp_spare_kunit_pages(), base);
	KUNIT_EXPECT_EQ(test, page_ref_count(own), own_refs - 1);
}

/*
 * A loaned record of more than a page, partly received: nothing of it past
 * the fixed bytes is in rq_pages.  The marker promises four pages.
 */
static void svcsock_rx_park_partial(struct kunit *test,
				    struct svcsock_rx_fixture *fixture)
{
	const unsigned int len = SKB_WITH_OVERHEAD(PAGE_SIZE);
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = 2 * len };
	unsigned int refs, i;
	struct page *head;
	u8 *bytes;

	bytes = kunit_kzalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bytes);
	for (i = 0; i < 2; i++) {
		struct sk_buff *skb;

		if (!i) {
			svcsock_rx_fill_body(bytes + sizeof(rpc_fraghdr),
					     len - sizeof(rpc_fraghdr),
					     RPC_CALL, RPC_AUTH_UNIX);
			put_unaligned_be32(4 * PAGE_SIZE, bytes);
		}
		skb = svcsock_rx_build_page_skb(test, bytes, len, &head, &refs);
		KUNIT_ASSERT_EQ(test,
				svcsock_rx_run_actor(fixture->rqstp, &actor,
						     &desc, skb, 0, skb->len),
				(int)skb->len);
	}
	KUNIT_ASSERT_FALSE(test, actor.complete);
	KUNIT_ASSERT_EQ(test, fixture->rqstp->rq_tcp_rx->mode,
			(u8)SVC_TCP_RX_MIXED);
	KUNIT_ASSERT_EQ(test, fixture->rqstp->rq_tcp_rx->lt.copied_bytes, 0U);
	KUNIT_ASSERT_GT(test, fixture->svsk->sk_datalen, (u32)PAGE_SIZE);
}

/* End the record @rqstp took up and close the socket's receive state. */
static void svcsock_rx_park_finish(struct kunit *test,
				   struct svcsock_rx_fixture *fixture,
				   struct svc_rqst *rqstp)
{
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_abort(fixture->svsk, rqstp, rqstp->rq_tcp_rx,
					 SVC_TCP_RX_ERROR,
					 SVC_TCP_RX_REASON_COPY_FAULT), 0);
	svc_tcp_recv_record_done(fixture->svsk);
	svc_tcp_clear_pages(fixture->svsk);
}

/* A loaned record trades its first page and leaves the thread the others. */
static void svcsock_rx_park_loaned_test(struct kunit *test)
{
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 8);
	struct svc_rqst *rqstp = fixture->rqstp;
	struct page *first = rqstp->rq_pages[0];
	struct page *second = rqstp->rq_pages[1];

	svcsock_rx_park_partial(test, fixture);
	KUNIT_ASSERT_EQ(test, svc_tcp_save_pages(fixture->svsk, rqstp), 0);
	KUNIT_EXPECT_PTR_EQ(test, fixture->svsk->sk_pages[0], first);
	KUNIT_EXPECT_NULL(test, rqstp->rq_pages[0]);
	KUNIT_EXPECT_PTR_EQ(test, rqstp->rq_pages[1], second);
	KUNIT_EXPECT_NULL(test, fixture->svsk->sk_pages[1]);
	KUNIT_EXPECT_EQ(test, rqstp->rq_pages_nfree, 1UL);

	/* The thread refills the page it traded, as before its next call. */
	KUNIT_ASSERT_TRUE(test, svc_alloc_arg(rqstp));
	KUNIT_EXPECT_NOT_NULL(test, rqstp->rq_pages[0]);
	KUNIT_ASSERT_EQ(test, svc_tcp_restore_pages(fixture->svsk, rqstp), 0);
	KUNIT_EXPECT_PTR_EQ(test, rqstp->rq_pages[0], first);
	KUNIT_EXPECT_PTR_EQ(test, rqstp->rq_pages[1], second);
	svcsock_rx_park_finish(test, fixture, rqstp);
}

/*
 * A copied piece's bvec names the rq_pages entry it is in, so that page goes
 * with the record to the next thread.  Left with the first thread it would
 * be used again under the record.
 */
static void svcsock_rx_park_copied_test(struct kunit *test)
{
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 8);
	struct svc_rqst *rqstp = fixture->rqstp;
	struct svc_rqst *fresh = svcsock_rx_real_request(test,
							 rqstp->rq_server,
							 fixture->svsk);
	struct page *piece;
	unsigned int pages;

	svcsock_rx_park_partial(test, fixture);
	/* What svc_tcp_rx_copy_skb() does, at this offset in the record. */
	pages = DIV_ROUND_UP(fixture->svsk->sk_datalen, PAGE_SIZE);
	piece = rqstp->rq_pages[pages - 1];
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_copied(rqstp->rq_tcp_rx, piece, 0, 8),
			0);
	fixture->svsk->sk_datalen = rqstp->rq_tcp_rx->lt.body_bytes;

	KUNIT_ASSERT_EQ(test, svc_tcp_save_pages(fixture->svsk, rqstp), 0);
	KUNIT_EXPECT_NULL(test, rqstp->rq_pages[pages - 1]);
	KUNIT_EXPECT_PTR_EQ(test, fixture->svsk->sk_pages[pages - 1], piece);
	KUNIT_EXPECT_EQ(test, rqstp->rq_pages_nfree, (unsigned long)pages);

	KUNIT_ASSERT_EQ(test, svc_tcp_restore_pages(fixture->svsk, fresh), 0);
	KUNIT_EXPECT_PTR_EQ(test, fresh->rq_pages[pages - 1], piece);
	svcsock_rx_park_finish(test, fixture, fresh);
}

static void svcsock_rx_exclusion_table_test(struct kunit *test)
{
	static const struct {
		const char *name;
		u32 direction;
		u32 auth;
		u8 mode;
		u8 reason;
		bool tls;
		bool managed;
		bool unreadable;
		bool no_budget;
	} cases[] = {
		{ "auth-sys", RPC_CALL, RPC_AUTH_UNIX, SVC_TCP_RX_MIXED,
		  SVC_TCP_RX_REASON_NONE },
		{ "gss", RPC_CALL, RPC_AUTH_GSS, SVC_TCP_RX_COPY,
		  SVC_TCP_RX_REASON_AUTH },
		{ "reply", RPC_REPLY, RPC_AUTH_UNIX, SVC_TCP_RX_COPY,
		  SVC_TCP_RX_REASON_DIRECTION },
		{ "ktls", RPC_CALL, RPC_AUTH_UNIX, SVC_TCP_RX_COPY,
		  SVC_TCP_RX_REASON_TLS, true },
		{ "managed", RPC_CALL, RPC_AUTH_UNIX, SVC_TCP_RX_COPY,
		  SVC_TCP_RX_REASON_MANAGED_FRAGS, false, true },
		{ "unreadable", RPC_CALL, RPC_AUTH_UNIX, SVC_TCP_RX_MIXED,
		  SVC_TCP_RX_REASON_UNREADABLE, false, false, true },
		{ "no-budget", RPC_CALL, RPC_AUTH_UNIX, SVC_TCP_RX_COPY,
		  SVC_TCP_RX_REASON_NO_BUDGET, false, false, false, true },
	};
	enum { BODY_LEN = 7 * XDR_UNIT + 12 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct svcsock_rx_fixture *fixture =
			svcsock_rx_real_fixture_pages(test, 5);
		struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
		u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
		struct svcsock_rx_actor_state actor = {};
		read_descriptor_t desc = { .count = sizeof(record) };
		struct page *page;
		unsigned int refs;
		unsigned int skb_len;
		struct sk_buff *skb;
		const u8 *payload;
		int ret;

		kunit_info(test, "exclusion case: %s\n", cases[i].name);
		svcsock_rx_fill_record(record, BODY_LEN, true,
				       cases[i].direction, cases[i].auth);
		payload = record + sizeof(rpc_fraghdr) + 7 * XDR_UNIT;
		if (cases[i].unreadable) {
			skb = svcsock_rx_build_linear_skb(test, record,
							  sizeof(rpc_fraghdr) +
						      7 * XDR_UNIT);
			page = svcsock_rx_add_frag(test, skb, 0,
						   payload,
				BODY_LEN - 7 * XDR_UNIT, 61, &refs);
			skb->unreadable = true;
		} else {
			skb = svcsock_rx_build_page_skb(test, record,
							sizeof(record), &page, &refs);
		}
		if (cases[i].tls)
			set_bit(XPT_TLS_SESSION, &fixture->svsk->sk_xprt.xpt_flags);
		if (cases[i].managed)
			skb_shinfo(skb)->flags |= SKBFL_MANAGED_FRAG_REFS;
		if (cases[i].no_budget) {
			svc_tcp_rx_budget_kunit_configure(0, 0, 0);
			svc_tcp_rx_budget_kunit_default(0, 0);
		}

		skb_len = skb->len;
		ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb, 0, skb_len);
		svc_tcp_rx_budget_kunit_default(SVCSOCK_RX_LOAN_BUDGET, 0);
		if (cases[i].unreadable) {
			KUNIT_EXPECT_EQ(test, ret, (int)sizeof(rpc_fraghdr));
			KUNIT_EXPECT_EQ(test, desc.error, -EFAULT);
			KUNIT_EXPECT_FALSE(test, actor.complete);
			KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 0U);
			KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
			KUNIT_EXPECT_EQ(test, state->reason, cases[i].reason);
			ret = svc_tcp_rx_abort(fixture->svsk, fixture->rqstp,
					       state, SVC_TCP_RX_ERROR,
					       SVC_TCP_RX_REASON_COPY_FAULT);
			KUNIT_ASSERT_EQ(test, ret, 0);
			kunit_kfree_skb(test, skb);
			KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);
			continue;
		}

		KUNIT_ASSERT_EQ(test, ret, (int)skb->len);
		KUNIT_EXPECT_EQ(test, desc.error, 0);
		KUNIT_EXPECT_TRUE(test, actor.complete);
		KUNIT_EXPECT_EQ(test, state->mode, cases[i].mode);
		KUNIT_EXPECT_EQ(test, state->reason, cases[i].reason);
		if (cases[i].mode == SVC_TCP_RX_MIXED) {
			KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 1U);
			ret = svc_tcp_rx_publish(fixture->svsk, fixture->rqstp);
			KUNIT_ASSERT_EQ(test, ret, 0);
			kunit_kfree_skb(test, skb);
			svcsock_rx_expect_bvec_bytes(test, state,
						     payload,
				BODY_LEN - 7 * XDR_UNIT);
			svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
		} else {
			KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 0U);
			KUNIT_EXPECT_MEMEQ(test,
					   page_address(fixture->rqstp->rq_pages[0]),
				record + sizeof(rpc_fraghdr), BODY_LEN);
			ret = svc_tcp_rx_publish(fixture->svsk, fixture->rqstp);
			KUNIT_ASSERT_EQ(test, ret, 0);
			kunit_kfree_skb(test, skb);
		}
		KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);
	}
}

static void svcsock_rx_free_state(void *data)
{
	struct svc_tcp_rx_state *state = data;

	if (state->mode != SVC_TCP_RX_EMPTY && !state->terminal &&
	    svc_tcp_rx_release_refs(state))
		return;
	if (state->terminal)
		svc_tcp_rx_reset(state);
	svc_tcp_rx_state_free(state);
}

static struct svc_tcp_rx_state *
svcsock_rx_alloc_state(struct kunit *test, unsigned int capacity)
{
	struct svc_tcp_rx_state *state;

	state = svc_tcp_rx_state_alloc(capacity, GFP_KERNEL, NUMA_NO_NODE);
	if (!state)
		return NULL;
	if (kunit_add_action_or_reset(test, svcsock_rx_free_state, state))
		return NULL;
	state->mode = SVC_TCP_RX_MIXED;
	state->fixed_bytes = 28;
	state->lt.body_bytes = 28;
	return state;
}

static void svcsock_rx_write(struct page *page, unsigned int offset,
			     const void *source, unsigned int len)
{
	void *address = kmap_local_page(page);

	memcpy(address + offset, source, len);
	kunmap_local(address);
}

static void svcsock_rx_materialize_test(struct kunit *test)
{
	static const u8 borrowed[] = {
		0x10, 0x11, 0x12, 0x13, 0x14, 0x15,
		0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,
	};
	static const u8 copied[] = { 0xc0, 0xc1, 0xc2, 0xc3 };
	struct svc_tcp_rx_state *state = svcsock_rx_alloc_state(test, 4);
	struct page *source = svcsock_rx_alloc_page(test);
	struct page *arena = svcsock_rx_alloc_page(test);
	struct page *pages[] = { arena };
	unsigned int source_refs;
	void *address;

	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_ASSERT_NOT_NULL(test, source);
	KUNIT_ASSERT_NOT_NULL(test, arena);
	source_refs = page_ref_count(source);

	svcsock_rx_write(source, 7, borrowed, sizeof(borrowed));
	svcsock_rx_write(arena, 40, copied, sizeof(copied));

	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(state, source, 7, 8, false), 0);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(state, source, 15, 4, false), 0);
	KUNIT_EXPECT_EQ(test, state->lt.count, 1U);
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 1U);
	KUNIT_EXPECT_EQ(test, page_ref_count(source), source_refs + 1);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_append_copied(state, arena, 40,
						       sizeof(copied)), 0);

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_materialize(state, pages), 0);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_COPY);
	KUNIT_EXPECT_EQ(test, state->lt.count, 0U);
	KUNIT_EXPECT_EQ(test, state->lt.borrowed_bytes, 0U);
	KUNIT_EXPECT_EQ(test, state->lt.copied_bytes,
			(u32)(sizeof(borrowed) + sizeof(copied)));
	KUNIT_EXPECT_EQ(test, state->materialized_bytes,
			(u32)sizeof(borrowed));
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, state->lt.refs_released);
	KUNIT_EXPECT_EQ(test, page_ref_count(source), source_refs);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(state->lt.borrowed,
					     state->lt.capacity));
	KUNIT_EXPECT_TRUE(test, bitmap_empty(state->lt.page_pool,
					     state->lt.capacity));

	address = kmap_local_page(arena);
	KUNIT_EXPECT_MEMEQ(test, address + 28, borrowed, sizeof(borrowed));
	KUNIT_EXPECT_MEMEQ(test, address + 40, copied, sizeof(copied));
	kunmap_local(address);
}

static void svcsock_rx_capacity_release_test(struct kunit *test)
{
	struct svc_tcp_rx_state *state = svcsock_rx_alloc_state(test, 1);
	struct page *first = svcsock_rx_alloc_pp_page(test, NULL);
	struct page *second = svcsock_rx_alloc_page(test);
	unsigned int first_refs;
	unsigned int second_refs;
	unsigned int i;
	long first_pp_refs;

	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_ASSERT_NOT_NULL(test, second);
	first_refs = page_ref_count(first);
	first_pp_refs = svcsock_rx_pp_refs(first);
	second_refs = page_ref_count(second);

	/* fill the table; gaps keep each fragment its own entry */
	for (i = 0; i < state->lt.capacity; i++)
		KUNIT_ASSERT_EQ(test,
				svc_tcp_rx_append_borrowed(state, first,
							   1 + i * 8, 3, true),
				0);
	KUNIT_EXPECT_EQ(test,
			svc_tcp_rx_append_borrowed(state, second, 5, 7, false),
			-ENOSPC);
	KUNIT_EXPECT_EQ(test, page_ref_count(first), first_refs);
	KUNIT_EXPECT_EQ(test, svcsock_rx_pp_refs(first),
			first_pp_refs + state->lt.capacity);
	KUNIT_EXPECT_EQ(test, page_ref_count(second), second_refs);
	KUNIT_EXPECT_TRUE(test, test_bit(0, state->lt.page_pool));

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_release_refs(state), 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(first), first_refs);
	KUNIT_EXPECT_EQ(test, svcsock_rx_pp_refs(first), first_pp_refs);
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, state->lt.refs_released);
}

/*
 * The loan table is sized for 4 KiB fragments, not pages: a loan takes
 * one entry per fragment, and fragments do not grow with PAGE_SIZE.
 */
static void svcsock_rx_capacity_sizing_test(struct kunit *test)
{
	struct svc_tcp_rx_state *state = svcsock_rx_alloc_state(test, 2);
	struct page *page = svcsock_rx_alloc_page(test);
	unsigned int refs;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_EXPECT_EQ(test, (unsigned long)state->lt.capacity,
			svc_pages_to_bvecs(2));
	KUNIT_EXPECT_EQ(test, state->arena_pages, 2U);
	refs = page_ref_count(page);

	for (i = 0; i < state->lt.capacity; i++)
		KUNIT_ASSERT_EQ(test,
				svc_tcp_rx_append_borrowed(state, page,
							   i * 8, 4, false),
				0);
	KUNIT_EXPECT_EQ(test, state->lt.count, state->lt.capacity);
	KUNIT_EXPECT_EQ(test,
			svc_tcp_rx_append_borrowed(state, page,
						   state->lt.capacity * 8, 4,
						   false),
			-ENOSPC);

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_release_refs(state), 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
}

/*
 * When the table holds more entries than the arena has pages (pages
 * larger than 4 KiB), materializing a record longer than the arena must
 * fail at the arena bound instead of indexing past the page array.
 */
static void svcsock_rx_arena_bound_test(struct kunit *test)
{
	struct svc_tcp_rx_state *state = svcsock_rx_alloc_state(test, 1);
	struct page *arena = svcsock_rx_alloc_page(test);
	struct page *first = svcsock_rx_alloc_page(test);
	struct page *second = svcsock_rx_alloc_page(test);
	struct page *pages[1];
	unsigned int first_refs, second_refs;

	if (svc_pages_to_bvecs(1) == 1)
		kunit_skip(test, "table and arena are the same size on %lu-byte pages",
			   PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_ASSERT_NOT_NULL(test, arena);
	KUNIT_ASSERT_NOT_NULL(test, first);
	KUNIT_ASSERT_NOT_NULL(test, second);
	pages[0] = arena;
	first_refs = page_ref_count(first);
	second_refs = page_ref_count(second);

	/* 28 fixed bytes plus a full page: the record outgrows one page */
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(state, first, 0,
						   PAGE_SIZE / 2, false), 0);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(state, second, 0,
						   PAGE_SIZE / 2, false), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_materialize(state, pages), -EFAULT);

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_release_refs(state), 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(first), first_refs);
	KUNIT_EXPECT_EQ(test, page_ref_count(second), second_refs);
}

/*
 * The skb drops its page-pool reference while the loan still holds the
 * page; releasing the loan recycles the page into the same pool's ring
 * instead of the page allocator.
 */
/*
 * Stand-in for the fixed receive region: page_pool_page_in_rx_region() only
 * asks whether a pool is bound to one, and the region code is never reached
 * while the test holds the binding (it is cleared before any page returns).
 */
static int svcsock_rx_fake_region;

/*
 * A pool bound to the fake region holds page_pool_rx_region_key on, as a
 * real region does, so that region pages are looked for; unbinding twice
 * (by hand, then as the test's cleanup) lets it go once.
 */
static void svcsock_rx_unbind_region(void *data)
{
	struct page_pool *pool = data;

	if (!pool->rx_region)
		return;
	pool->rx_region = NULL;
	static_branch_dec(&page_pool_rx_region_key);
}

static void svcsock_rx_bind_region(struct kunit *test, struct page_pool *pool)
{
	if (!pool->rx_region)
		static_branch_inc(&page_pool_rx_region_key);
	pool->rx_region = (struct page_pool_rx_region *)&svcsock_rx_fake_region;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_unbind_region, pool), 0);
}

/*
 * Only pages from a pool bound to the region count toward region credit:
 * a plain head, a plain frag and a plain page-pool frag add nothing, a
 * region frag adds its pages, in the parent and through frag_list alike.
 */
static void svcsock_rx_skb_region_pages_test(struct kunit *test)
{
	static const u8 bytes[64];
	struct sk_buff *skb = svcsock_rx_build_linear_skb(test, bytes, 16);
	struct sk_buff *child = svcsock_rx_build_linear_skb(test, bytes, 8);
	struct svcsock_rx_pp *plain_pp, *region_pp, *child_pp;
	struct page *plain_page, *region_page, *child_page;
	unsigned int refs;

	plain_page = svcsock_rx_alloc_pp_page(test, &plain_pp);
	region_page = svcsock_rx_alloc_pp_page(test, &region_pp);
	child_page = svcsock_rx_alloc_pp_page(test, &child_pp);
	svcsock_rx_add_frag(test, skb, 0, bytes, 32, 0, &refs);
	get_page(plain_page);
	skb_add_rx_frag(skb, 1, plain_page, 0, 32, PAGE_SIZE);
	get_page(region_page);
	skb_add_rx_frag(skb, 2, region_page, 100, 40, PAGE_SIZE);
	get_page(child_page);
	skb_add_rx_frag(child, 0, child_page, 0, 24, PAGE_SIZE);
	svcsock_rx_attach_frag_list(test, skb, child);

	/* Nothing is bound to the region: nothing counts. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_skb_region_pages(skb, 0, 0, skb->len),
			0U);

	svcsock_rx_bind_region(test, region_pp->pool);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_skb_region_pages(skb, 0, 0, skb->len),
			1U);
	/* Bytes before the region frag, and after it, count nothing. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_skb_region_pages(skb, 0, 0, 80), 0U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_skb_region_pages(skb, 0, 120,
							   skb->len), 0U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_skb_region_pages(skb, 0, 90, 100), 1U);

	svcsock_rx_bind_region(test, child_pp->pool);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_skb_region_pages(skb, 0, 0, skb->len),
			2U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_skb_region_pages(skb, 0, 120,
							   skb->len), 1U);

	/*
	 * A second frame in the region page: two fragments, one page.  Where
	 * a page holds several frames the charge follows the pages.
	 */
	get_page(region_page);
	skb_add_rx_frag(skb, 3, region_page, 400, 40, PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_skb_region_pages(skb, 0, 0, skb->len),
			2U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_skb_region_pages(skb, 0, 80, 160),
			1U);
}

/*
 * The lazy hold of svc_tcp_recv_skb() on a connection svc_tcp_rx_hold_conn()
 * left unheld: a real socket, its transport, and an skb carrying one region
 * page.  The receive clamp is in force (svc_tcp_rx_rcvbuf_effective()) and
 * there is no TLS session, so only the connection's budget decides.
 */
static struct sk_buff *
svcsock_rx_lazy_hold_setup(struct kunit *test,
			   struct svcsock_rx_fixture **out)
{
	static const u8 bytes[64];
	struct svcsock_rx_fixture *fixture = svcsock_rx_alloc_fixture(test, 4);
	struct svc_sock *svsk = fixture->svsk;
	struct svcsock_rx_pp *pp;
	struct sk_buff *skb;
	struct socket *sock;
	struct page *page;

	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, svcsock_rx_budget_off,
						  NULL), 0);
	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
					       IPPROTO_TCP, &sock), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, svcsock_rx_sock_release,
						  sock), 0);
	svsk->sk_sock = sock;
	svsk->sk_sk = sock->sk;
	page = svcsock_rx_alloc_pp_page(test, &pp);
	svcsock_rx_bind_region(test, pp->pool);
	skb = svcsock_rx_build_linear_skb(test, bytes, 0);
	get_page(page);
	skb_add_rx_frag(skb, 0, page, 0, sizeof(bytes), PAGE_SIZE);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_skb_region_pages(skb, 0, 0, skb->len),
			1U);

	/* No budget at accept, nor a default one: not held. */
	svc_tcp_rx_budget_kunit_configure(0, 0, 150);
	svc_tcp_rx_budget_kunit_default(0, 0);
	svc_tcp_rx_budget_kunit_rcvbuf(SZ_256K);
	svc_tcp_rx_hold_conn(svsk);
	KUNIT_ASSERT_FALSE(test, svsk->sk_rx_held);
	KUNIT_ASSERT_FALSE(test, svsk->sk_rx_hold_pending);
	*out = fixture;
	return skb;
}

/* The actor sees @skb with nothing to read: only the lazy hold runs. */
/* This relies on the hold being decided before the desc->count test. */
static bool svcsock_rx_lazy_hold_pending(struct kunit *test,
					 struct svcsock_rx_fixture *fixture,
					 struct sk_buff *skb)
{
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = 0 };

	KUNIT_EXPECT_EQ(test, svcsock_rx_run_actor(fixture->rqstp, &actor,
						   &desc, skb, 0, skb->len), 0);
	return fixture->svsk->sk_rx_hold_pending;
}

/*
 * A connection whose budget is 0 copies every record, so a region page
 * does not hold it: it keeps TCP's own buffer, unlocked.  Under a lazy
 * hold that ignores the budget it is set pending and, once the read
 * releases the socket, held for life.
 */
static void svcsock_rx_lazy_hold_expect_none(struct kunit *test,
					     struct svcsock_rx_fixture *fixture,
					     struct sk_buff *skb)
{
	struct svc_sock *svsk = fixture->svsk;
	int i;

	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_FALSE_MSG(test,
				       svcsock_rx_lazy_hold_pending(test,
								    fixture,
								    skb),
				       "budget 0, region page %d", i);
		/* As svc_tcp_recvfrom() does once the read releases it. */
		if (svsk->sk_rx_hold_pending)
			svc_tcp_rx_hold_buffer(svsk);
		KUNIT_EXPECT_FALSE(test, svsk->sk_rx_held);
	}
	KUNIT_EXPECT_FALSE(test, svsk->sk_sk->sk_userlocks & SOCK_RCVBUF_LOCK);
}

/* No budget anywhere: svc_tcp_rx_loans is off. */
static void svcsock_rx_lazy_hold_budget_none_test(struct kunit *test)
{
	struct svcsock_rx_fixture *fixture;
	struct sk_buff *skb = svcsock_rx_lazy_hold_setup(test, &fixture);

	svcsock_rx_lazy_hold_expect_none(test, fixture, skb);
}

/*
 * A budget is requested, so svc_tcp_rx_loans is on, but the clamp below
 * SVC_TCP_RX_RCVBUF_MIN leaves the connection's own budget at 0 while
 * svc_tcp_rx_rcvbuf_effective() is not.
 */
static void svcsock_rx_lazy_hold_budget_zero_test(struct kunit *test)
{
	struct svcsock_rx_fixture *fixture;
	struct sk_buff *skb = svcsock_rx_lazy_hold_setup(test, &fixture);

	svc_tcp_rx_budget_kunit_configure(40, 10, 150);
	svc_tcp_rx_budget_kunit_rcvbuf(svc_tcp_rx_kunit_rcvbuf_min() - 1);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_in_force(), 0UL);
	svcsock_rx_lazy_hold_expect_none(test, fixture, skb);
}

/*
 * A connection whose budget lends only after accept is set pending by its
 * next region page and held when that read releases the socket
 * (svc_tcp_recvfrom()), before its next read.
 */
static void svcsock_rx_lazy_hold_late_budget_test(struct kunit *test)
{
	struct svcsock_rx_fixture *fixture;
	struct sk_buff *skb = svcsock_rx_lazy_hold_setup(test, &fixture);
	struct svc_sock *svsk = fixture->svsk;

	svc_tcp_rx_budget_kunit_configure(40, 10, 150);
	svc_tcp_rx_budget_kunit_rcvbuf(SZ_256K);
	KUNIT_EXPECT_TRUE(test, svcsock_rx_lazy_hold_pending(test, fixture,
							     skb));
	KUNIT_EXPECT_FALSE(test, svsk->sk_rx_held);
	svc_tcp_rx_hold_buffer(svsk);
	KUNIT_EXPECT_TRUE(test, svsk->sk_rx_held);
	KUNIT_EXPECT_FALSE(test, svsk->sk_rx_hold_pending);
	KUNIT_EXPECT_EQ(test, READ_ONCE(svsk->sk_sk->sk_rcvbuf), SZ_256K);
	KUNIT_EXPECT_TRUE(test, svsk->sk_sk->sk_userlocks & SOCK_RCVBUF_LOCK);
	/* Held: a later region page leaves it so. */
	KUNIT_EXPECT_FALSE(test, svcsock_rx_lazy_hold_pending(test, fixture,
							      skb));
	KUNIT_EXPECT_TRUE(test, svsk->sk_rx_held);
}

/*
 * A loan of a region page raises the record's region count; a loan of a
 * plain page-pool page does not.  Charge measures what a record holds by it.
 */
static void svcsock_rx_region_count_test(struct kunit *test)
{
	struct svc_tcp_rx_state *state = svcsock_rx_alloc_state(test, 4);
	struct svcsock_rx_pp *plain_pp, *region_pp;
	struct page *plain_page = svcsock_rx_alloc_pp_page(test, &plain_pp);
	struct page *region_page = svcsock_rx_alloc_pp_page(test, &region_pp);

	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(state, plain_page, 0, 8, true),
			0);
	KUNIT_EXPECT_EQ(test, state->lt.region_count, 0U);
	svcsock_rx_bind_region(test, region_pp->pool);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(state, region_page, 0, 8, true),
			0);
	KUNIT_EXPECT_EQ(test, state->lt.region_count, 1U);
	KUNIT_EXPECT_EQ(test, state->lt.borrowed_count, 2U);
	/* Another fragment of the same region page is one more loan, no more pages. */
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(state, region_page, 64, 8, true),
			0);
	KUNIT_EXPECT_EQ(test, state->lt.region_count, 1U);
	KUNIT_EXPECT_EQ(test, state->lt.borrowed_count, 3U);
	svcsock_rx_unbind_region(region_pp->pool);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_release_refs(state), 0);
}

/*
 * Budget 10, no reserve, factor 100: a record holds it all, so a transport
 * is refused at its record's first skb that carries a region page, and a
 * second transport queues behind it.  The first record ends, leaving two
 * waiters and nothing in flight.  The oldest waiter's unread bytes then come
 * from an skb with no region page, as after tcp_collapse(): it draws no
 * credit and is never admitted, so reading on must itself take it off the
 * wait list and wake the next waiter, or both are stranded.
 */
static void svcsock_rx_credit_collapsed_unwaits_test(struct kunit *test)
{
	enum {
		HEAD_LEN = sizeof(rpc_fraghdr) + 7 * XDR_UNIT,
		TAIL_LEN = 64,
		BODY_LEN = 7 * XDR_UNIT + TAIL_LEN,
	};
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *c = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sb = fixture->svsk;
	struct svc_sock *sc = svcsock_rx_credit_sock_forget(test);
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = sizeof(record) };
	const u32 len = 10 * PAGE_SIZE;
	struct sk_buff *region_skb, *plain_skb;
	struct svcsock_rx_pp *region_pp;
	struct page *region_page, *page;
	unsigned int refs;
	int ret;

	/* As svcsock_rx_credit_sock(): the budget and the wake need these. */
	kref_init(&sb->sk_xprt.xpt_ref);
	sb->sk_xprt.xpt_net = &init_net;
	sb->sk_xprt.xpt_locallen = sizeof(struct sockaddr_in);
	sb->sk_xprt.xpt_remotelen = sizeof(struct sockaddr_in);
	sb->sk_xprt.xpt_local.ss_family = AF_INET;
	sb->sk_xprt.xpt_remote.ss_family = AF_INET;
	set_bit(XPT_BUSY, &sb->sk_xprt.xpt_flags);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_credit_forget_action, sb), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);

	svcsock_rx_fill_record(record, BODY_LEN, true, RPC_CALL, RPC_AUTH_UNIX);
	region_page = svcsock_rx_alloc_pp_page(test, &region_pp);
	svcsock_rx_bind_region(test, region_pp->pool);
	region_skb = svcsock_rx_build_linear_skb(test, record, HEAD_LEN);
	svcsock_rx_write(region_page, 0, record + HEAD_LEN, TAIL_LEN);
	get_page(region_page);
	skb_add_rx_frag(region_skb, 0, region_page, 0, TAIL_LEN, PAGE_SIZE);

	svc_tcp_rx_budget_kunit_configure(10, 0, 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 0L);

	/* Refused at the region page: only the prefix before it is taken. */
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, region_skb,
				   0, region_skb->len);
	KUNIT_ASSERT_EQ(test, ret, (int)HEAD_LEN);
	KUNIT_ASSERT_FALSE(test, actor.complete);
	KUNIT_ASSERT_EQ(test, state->mode, (u8)SVC_TCP_RX_MIXED);
	KUNIT_ASSERT_FALSE(test, state->cr.linked);
	KUNIT_ASSERT_FALSE(test, list_empty(&sb->sk_rx_wait.node));
	KUNIT_ASSERT_FALSE(test, svc_tcp_rx_credit_admit(sc, c, len));

	/* The record in flight ends unseen; from here wakes are real. */
	svc_tcp_rx_credit_release(a);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_set(10), 0);
	KUNIT_ASSERT_FALSE(test, list_empty(&sb->sk_rx_wait.node));
	KUNIT_ASSERT_FALSE(test, test_bit(XPT_DATA, &sc->sk_xprt.xpt_flags));

	/* The same bytes, no longer in the region. */
	kunit_kfree_skb(test, region_skb);
	plain_skb = svcsock_rx_build_page_skb(test, record, sizeof(record),
					      &page, &refs);
	desc.count = sizeof(record) - HEAD_LEN;
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, plain_skb,
				   HEAD_LEN, sizeof(record) - HEAD_LEN);
	KUNIT_ASSERT_EQ(test, ret, (int)(sizeof(record) - HEAD_LEN));
	KUNIT_EXPECT_TRUE(test, actor.complete);
	KUNIT_EXPECT_FALSE(test, state->cr.linked);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), 10L);
	KUNIT_EXPECT_TRUE(test, list_empty(&sb->sk_rx_wait.node));
	KUNIT_EXPECT_EQ(test, sb->sk_rx_wait.ticket, 0ULL);
	KUNIT_EXPECT_NULL(test, sb->sk_rx_wait.budget);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &sc->sk_xprt.xpt_flags));
	KUNIT_EXPECT_EQ(test, kref_read(&sc->sk_xprt.xpt_ref), 1U);
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_credit_admit(sc, c, len));
	KUNIT_EXPECT_TRUE(test, list_empty(&sc->sk_rx_wait.node));
	svc_tcp_rx_credit_release(c);

	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_publish(fixture->svsk, fixture->rqstp), 0);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
	kunit_kfree_skb(test, plain_skb);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs - 1);
}

/*
 * A record's first skb has a locked head, so its bytes past the prefix are
 * copied into the arena.  The budget is turned off before the next skb,
 * which carries a region page, so the record is materialized: the locked
 * head's bytes are counted as copied once, and nothing stays borrowed.
 * (With no budget when it is classified, a record is copied from its start.)
 */
static void svcsock_rx_locked_head_then_materialize_test(struct kunit *test)
{
	enum {
		PREFIX_LEN = 7 * XDR_UNIT,
		HEAD_LEN = sizeof(rpc_fraghdr) + PREFIX_LEN,
		MERGE_LEN = 40,
		TAIL_LEN = 64,
		BODY_LEN = PREFIX_LEN + MERGE_LEN + TAIL_LEN,
	};
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = sizeof(record) };
	struct sk_buff *locked_skb, *region_skb;
	struct svcsock_rx_pp *region_pp;
	struct page *region_page;
	int ret;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);

	svcsock_rx_fill_record(record, BODY_LEN, true, RPC_CALL, RPC_AUTH_UNIX);
	locked_skb = svcsock_rx_build_linear_skb(test, record,
						 HEAD_LEN + MERGE_LEN);
	KUNIT_ASSERT_TRUE(test, skb_head_is_locked(locked_skb));
	region_page = svcsock_rx_alloc_pp_page(test, &region_pp);
	svcsock_rx_bind_region(test, region_pp->pool);
	region_skb = svcsock_rx_build_linear_skb(test, record, 0);
	svcsock_rx_write(region_page, 0, record + HEAD_LEN + MERGE_LEN,
			 TAIL_LEN);
	get_page(region_page);
	skb_add_rx_frag(region_skb, 0, region_page, 0, TAIL_LEN, PAGE_SIZE);

	/* The locked head's bytes past the prefix land in the arena. */
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, locked_skb,
				   0, locked_skb->len);
	KUNIT_ASSERT_EQ(test, ret, (int)(HEAD_LEN + MERGE_LEN));
	KUNIT_ASSERT_FALSE(test, actor.complete);
	KUNIT_ASSERT_EQ(test, state->mode, (u8)SVC_TCP_RX_MIXED);
	KUNIT_ASSERT_EQ(test, state->lt.count, 1U);
	KUNIT_ASSERT_EQ(test, state->lt.borrowed_count, 0U);
	KUNIT_ASSERT_EQ(test, state->lt.borrowed_bytes, 0U);
	KUNIT_ASSERT_EQ(test, state->lt.copied_bytes, (u32)MERGE_LEN);

	/* A region page and no budget: the record is copied. */
	svc_tcp_rx_budget_kunit_default(0, 0);
	desc.count = TAIL_LEN;
	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, region_skb,
				   0, region_skb->len);
	KUNIT_EXPECT_EQ(test, desc.error, 0);
	KUNIT_EXPECT_EQ(test, ret, (int)TAIL_LEN);
	KUNIT_EXPECT_TRUE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_COPY);
	KUNIT_EXPECT_EQ(test, state->reason,
			(u8)SVC_TCP_RX_REASON_NO_BUDGET);
	KUNIT_EXPECT_EQ(test, state->lt.borrowed_count, 0U);
	KUNIT_EXPECT_EQ(test, state->lt.borrowed_bytes, 0U);
	KUNIT_EXPECT_EQ(test, state->lt.copied_bytes,
			(u32)(MERGE_LEN + TAIL_LEN));
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, state->lt.refs_released);
	KUNIT_EXPECT_MEMEQ(test, page_address(fixture->rqstp->rq_pages[0]),
			   record + sizeof(rpc_fraghdr), BODY_LEN);

	kunit_kfree_skb(test, region_skb);
	kunit_kfree_skb(test, locked_skb);
}

static void svcsock_rx_page_pool_recycle_test(struct kunit *test)
{
	struct svc_tcp_rx_state *state = svcsock_rx_alloc_state(test, 1);
	struct svcsock_rx_pp *pp;
	struct page *page = svcsock_rx_alloc_pp_page(test, &pp);
	unsigned int refs = page_ref_count(page);

	KUNIT_ASSERT_NOT_NULL(test, state);
	state->mode = SVC_TCP_RX_MIXED;
	state->fixed_bytes = 28;
	state->lt.body_bytes = 28;
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(state, page, 1, 3, true), 0);

	pp->page = NULL;
	page_pool_put_full_page(pp->pool, page, false);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
	KUNIT_EXPECT_TRUE(test, page_pool_page_is_pp(page));
	KUNIT_EXPECT_TRUE(test, ptr_ring_empty(&pp->pool->ring));

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_release_refs(state), 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
	KUNIT_EXPECT_TRUE(test, page_pool_page_is_pp(page));
	pp->page = netmem_to_page((__force netmem_ref)
				  ptr_ring_consume_bh(&pp->pool->ring));
	KUNIT_EXPECT_PTR_EQ(test, pp->page, page);
}

/* More than one full batch of one pool's pages, and a remainder. */
#define SVCSOCK_RX_TEST_BULK_PAGES	(4 * XDP_BULK_QUEUE_SIZE + 1)

struct svcsock_rx_pp_set {
	struct page_pool *pool;
	unsigned int held;	/* pages[0..held) are the test's to put */
	struct page *pages[SVCSOCK_RX_TEST_BULK_PAGES];
};

static void svcsock_rx_pp_set_release(void *data)
{
	struct svcsock_rx_pp_set *set = data;

	while (set->held)
		page_pool_put_full_page(set->pool, set->pages[--set->held],
					false);
	page_pool_destroy(set->pool);
}

/*
 * A record whose page-pool pages it alone holds gives them all back to
 * their pool when it is released.  The pages go to the pool in batches;
 * page_pool_put_netmem_bulk() takes no more than XDP_BULK_QUEUE_SIZE at
 * a time, so a record of more pages than that, all of one pool and all
 * dropping their last reference, must be split before it gets there.
 */
static void svcsock_rx_page_pool_bulk_release_test(struct kunit *test)
{
	struct page_pool_params params = {
		.order = 0,
		.pool_size = 2 * SVCSOCK_RX_TEST_BULK_PAGES,
		.nid = NUMA_NO_NODE,
	};
	struct svc_tcp_rx_state *state;
	struct svcsock_rx_pp_set *set;
	unsigned int i, refs;
	netmem_ref netmem;

	if (!IS_ENABLED(CONFIG_PAGE_POOL))
		kunit_skip(test, "CONFIG_PAGE_POOL is not set");
	set = kunit_kzalloc(test, sizeof(*set), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, set);
	set->pool = page_pool_create(&params);
	KUNIT_ASSERT_FALSE(test, IS_ERR(set->pool));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  svcsock_rx_pp_set_release,
						  set),
			0);
	state = svcsock_rx_alloc_state(test, SVCSOCK_RX_TEST_BULK_PAGES);
	KUNIT_ASSERT_NOT_NULL(test, state);

	for (i = 0; i < SVCSOCK_RX_TEST_BULK_PAGES; i++) {
		struct page *page = page_pool_alloc_pages(set->pool,
							  GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, page);
		set->pages[set->held++] = page;
		KUNIT_ASSERT_EQ(test,
				svc_tcp_rx_append_borrowed(state, page, 1, 3,
							   true), 0);
	}
	KUNIT_EXPECT_EQ(test, state->lt.count, SVCSOCK_RX_TEST_BULK_PAGES);
	refs = page_ref_count(set->pages[0]);

	/* The record now holds each page's last reference. */
	while (set->held)
		page_pool_put_full_page(set->pool, set->pages[--set->held],
					false);
	KUNIT_EXPECT_TRUE(test, ptr_ring_empty(&set->pool->ring));

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_release_refs(state), 0);
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, state->lt.refs_released);
	KUNIT_EXPECT_EQ(test, state->lt.borrowed_count, 0U);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(state->lt.borrowed,
					     state->lt.capacity));
	KUNIT_EXPECT_TRUE(test, bitmap_empty(state->lt.page_pool,
					     state->lt.capacity));

	/* Every page went back to the pool, none to the page allocator. */
	while (set->held < SVCSOCK_RX_TEST_BULK_PAGES &&
	       (netmem = (__force netmem_ref)
			ptr_ring_consume_bh(&set->pool->ring))) {
		struct page *page = netmem_to_page(netmem);

		set->pages[set->held++] = page;
		KUNIT_EXPECT_TRUE(test, page_pool_page_is_pp(page));
		KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
	}
	KUNIT_EXPECT_EQ(test, set->held, SVCSOCK_RX_TEST_BULK_PAGES);
	KUNIT_EXPECT_TRUE(test, ptr_ring_empty(&set->pool->ring));
}

static void svcsock_rx_duplicate_cleanup_test(struct kunit *test)
{
	struct svc_tcp_rx_state *release_state = svcsock_rx_alloc_state(test, 1);
	struct svc_tcp_rx_state *abort_state = svcsock_rx_alloc_state(test, 1);
	struct svc_sock *svsk;
	struct page *page = svcsock_rx_alloc_page(test);

	KUNIT_ASSERT_NOT_NULL(test, release_state);
	KUNIT_ASSERT_NOT_NULL(test, abort_state);
	KUNIT_ASSERT_NOT_NULL(test, page);
	svsk = kunit_kzalloc(test, sizeof(*svsk), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, svsk);

	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(release_state, page, 1, 3,
						   false), 0);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_release_refs(release_state), 0);
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_release_refs(release_state),
				-EINVAL);
		SVCSOCK_EXPECT_ONCE_WARNING(test);
	}

	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_abort(svsk, NULL, abort_state, SVC_TCP_RX_ABORT,
					 SVC_TCP_RX_REASON_NONE), 0);
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test,
				svc_tcp_rx_abort(svsk, NULL, abort_state,
						 SVC_TCP_RX_ABORT,
						 SVC_TCP_RX_REASON_NONE),
				-EINVAL);
		SVCSOCK_EXPECT_ONCE_WARNING(test);
	}
}

static void svcsock_rx_concurrent_release_test(struct kunit *test)
{
	struct svc_tcp_rx_state *request_state = svcsock_rx_alloc_state(test, 1);
	struct svc_tcp_rx_state *socket_state = svcsock_rx_alloc_state(test, 1);
	struct svc_tcp_rx_state socket_snapshot;
	struct svc_rqst *request;
	struct svc_sock *svsk;
	struct page *request_page = svcsock_rx_alloc_page(test);
	struct page *socket_page = svcsock_rx_alloc_page(test);
	unsigned int request_refs;
	unsigned int socket_refs;

	KUNIT_ASSERT_NOT_NULL(test, request_state);
	KUNIT_ASSERT_NOT_NULL(test, socket_state);
	KUNIT_ASSERT_NOT_NULL(test, request_page);
	KUNIT_ASSERT_NOT_NULL(test, socket_page);
	request = kunit_kzalloc(test, sizeof(*request), GFP_KERNEL);
	svsk = kunit_kzalloc(test, sizeof(*svsk), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, request);
	KUNIT_ASSERT_NOT_NULL(test, svsk);
	request_refs = page_ref_count(request_page);
	socket_refs = page_ref_count(socket_page);

	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(request_state, request_page,
						   1, 3, false), 0);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(socket_state, socket_page,
						   5, 7, false), 0);
	request_state->mode = SVC_TCP_RX_PUBLISHED;
	request_state->rqstp = request;
	request->rq_tcp_rx = request_state;
	request->rq_xprt_ctxt = request_state;
	request->rq_arg.page_mode = XDRBUF_PAGE_BVECS;
	request->rq_arg.bvec = request_state->lt.bvec;
	request->rq_arg.bvec_count = request_state->lt.count;
	svsk->sk_rx = socket_state;
	socket_snapshot = *socket_state;

	svc_tcp_release_ctxt(&svsk->sk_xprt, request_state);
	KUNIT_EXPECT_EQ(test, page_ref_count(request_page), request_refs);
	KUNIT_EXPECT_EQ(test, request_state->mode, (u8)SVC_TCP_RX_EMPTY);
	KUNIT_EXPECT_EQ(test, request->rq_arg.page_mode,
			(u8)XDRBUF_PAGE_ARRAY);
	KUNIT_EXPECT_PTR_EQ(test, request->rq_arg.bvec, NULL);
	KUNIT_EXPECT_PTR_EQ(test, svsk->sk_rx, socket_state);
	KUNIT_EXPECT_MEMEQ(test, socket_state, &socket_snapshot,
			   sizeof(socket_snapshot));
	KUNIT_EXPECT_EQ(test, page_ref_count(socket_page), socket_refs + 1);

	kunit_warning_suppress(test) {
		svc_tcp_release_ctxt(&svsk->sk_xprt, request_state);
		SVCSOCK_EXPECT_ONCE_WARNING(test);
	}
	KUNIT_EXPECT_EQ(test, page_ref_count(request_page), request_refs);
	KUNIT_EXPECT_MEMEQ(test, socket_state, &socket_snapshot,
			   sizeof(socket_snapshot));
	KUNIT_EXPECT_EQ(test, page_ref_count(socket_page), socket_refs + 1);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_abort(svsk, NULL, socket_state, SVC_TCP_RX_ABORT,
					 SVC_TCP_RX_REASON_NONE), 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(socket_page), socket_refs);
	KUNIT_EXPECT_EQ(test, socket_state->mode, (u8)SVC_TCP_RX_EMPTY);
}

static void svcsock_rx_exchange_test(struct kunit *test)
{
	struct svc_tcp_rx_state *active = svcsock_rx_alloc_state(test, 2);
	struct svc_tcp_rx_state *empty;
	struct svc_tcp_rx_state *original_active = active;
	struct svc_tcp_rx_state *original_empty;

	KUNIT_ASSERT_NOT_NULL(test, active);

	empty = svc_tcp_rx_state_alloc(2, GFP_KERNEL, NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, empty);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, svcsock_rx_free_state, empty),
			0);
	original_empty = empty;
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_exchange(&active, &empty), 0);
	KUNIT_EXPECT_PTR_EQ(test, active, original_empty);
	KUNIT_EXPECT_PTR_EQ(test, empty, original_active);
}

#define SVCSOCK_RX_TEST_MAX_CAPACITY	1028

static void svcsock_rx_max_capacity_reset_test(struct kunit *test)
{
	struct svc_tcp_rx_state *state =
		svcsock_rx_alloc_state(test, SVCSOCK_RX_TEST_MAX_CAPACITY);
	struct page *page = svcsock_rx_alloc_page(test);
	struct page *pp_page;
	unsigned int refs;
	long pp_refs;

	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_ASSERT_NOT_NULL(test, page);
	refs = page_ref_count(page);
	state->mode = SVC_TCP_RX_COPY;

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_release_refs(state), 0);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(state->lt.borrowed,
					     state->lt.capacity));
	KUNIT_EXPECT_TRUE(test, bitmap_empty(state->lt.page_pool,
					     state->lt.capacity));
	svc_tcp_rx_reset(state);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(state->lt.borrowed,
					     state->lt.capacity));
	KUNIT_EXPECT_TRUE(test, bitmap_empty(state->lt.page_pool,
					     state->lt.capacity));

	state->mode = SVC_TCP_RX_MIXED;
	state->fixed_bytes = 28;
	state->lt.body_bytes = 28;
	pp_page = svcsock_rx_alloc_pp_page(test, NULL);
	pp_refs = svcsock_rx_pp_refs(pp_page);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(state, pp_page, 1, 3, true), 0);
	KUNIT_EXPECT_EQ(test, svcsock_rx_pp_refs(pp_page), pp_refs + 1);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_release_refs(state), 0);
	KUNIT_EXPECT_EQ(test, svcsock_rx_pp_refs(pp_page), pp_refs);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(state->lt.borrowed,
					     state->lt.capacity));
	KUNIT_EXPECT_TRUE(test, bitmap_empty(state->lt.page_pool,
					     state->lt.capacity));
	svc_tcp_rx_reset(state);

	state->mode = SVC_TCP_RX_MIXED;
	state->fixed_bytes = 28;
	state->lt.body_bytes = 28;
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(state, page, 5, 7, false), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(0, state->lt.borrowed));
	KUNIT_EXPECT_FALSE(test, test_bit(0, state->lt.page_pool));
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_release_refs(state), 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
}

static void svcsock_rx_wrong_partial_owner_test(struct kunit *test)
{
	struct svc_tcp_rx_state *first = svcsock_rx_alloc_state(test, 2);
	struct svc_tcp_rx_state *second = svcsock_rx_alloc_state(test, 2);
	struct svc_tcp_rx_state *original_first = first;
	struct svc_tcp_rx_state *original_second = second;

	KUNIT_ASSERT_NOT_NULL(test, first);
	KUNIT_ASSERT_NOT_NULL(test, second);
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_exchange(&first, &second),
				-EINVAL);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	KUNIT_EXPECT_PTR_EQ(test, first, original_first);
	KUNIT_EXPECT_PTR_EQ(test, second, original_second);

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_release_refs(first), 0);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_release_refs(second), 0);
	svc_tcp_rx_reset(first);
	svc_tcp_rx_reset(second);
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_exchange(&first, &second),
				-EINVAL);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
}

/*
 * The loan tables and rq_bvec are sized for a maximum message in 9000-byte
 * MTU frames, in one slab object each: never a larger object than the
 * page-based sizing takes (260, 272 and 320 entries for 1 MiB on 4 KiB,
 * 16 KiB and 64 KiB pages). The sizes are logged for the record.
 */
static void svcsock_rx_loan_table_fit_test(struct kunit *test)
{
	struct svc_serv serv = { .sv_max_mesg = SZ_1M + PAGE_SIZE };
	unsigned long frames = DIV_ROUND_UP(serv.sv_max_mesg, 8948) + 1;
	unsigned long pages = svc_serv_maxpages(&serv);
	unsigned long entries = svc_serv_maxbvecs(&serv);
	unsigned long by_pages = svc_pages_to_bvecs(pages);
	struct bio_vec *fit, *old;
	struct svc_tcp_rx_state *state;
	size_t fit_obj, old_obj;

	/* Every frame split at every page it can span, plus head and tail. */
	KUNIT_EXPECT_GE(test, entries,
			frames * (DIV_ROUND_UP(8948, PAGE_SIZE) + 1) + 2);
	KUNIT_EXPECT_GE(test, entries, pages);
	if (PAGE_SIZE == SZ_4K)
		KUNIT_EXPECT_EQ(test, entries, 479UL);
	if (PAGE_SIZE == SZ_16K)
		KUNIT_EXPECT_EQ(test, entries, 245UL);
	if (PAGE_SIZE == SZ_64K)
		KUNIT_EXPECT_EQ(test, entries, 255UL);

	fit = kcalloc(entries, sizeof(*fit), GFP_KERNEL);
	old = kcalloc(by_pages, sizeof(*old), GFP_KERNEL);
	state = svc_tcp_rx_state_alloc_entries(entries, pages, GFP_KERNEL,
					       NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, fit);
	KUNIT_ASSERT_NOT_NULL(test, old);
	KUNIT_ASSERT_NOT_NULL(test, state);
	fit_obj = ksize(fit);
	old_obj = ksize(old);
	KUNIT_EXPECT_EQ(test, (unsigned long)state->lt.capacity, entries);
	KUNIT_EXPECT_EQ(test, (unsigned long)state->arena_pages, pages);
	KUNIT_EXPECT_EQ(test, ksize(state->lt.bvec), fit_obj);
	/* One slab object: 8 KiB on 4 KiB pages, 4 KiB on larger ones. */
	KUNIT_EXPECT_LE(test, fit_obj,
			PAGE_SIZE == SZ_4K ? (size_t)SZ_8K : (size_t)SZ_4K);
	KUNIT_EXPECT_LE(test, fit_obj, old_obj);
	kunit_info(test, "P3SIZES page=%lu max_mesg=%u maxpages=%lu fit_entries=%lu fit_bytes=%zu fit_obj=%zu pages_entries=%lu pages_bytes=%zu pages_obj=%zu bitmap_obj=%zu state_obj=%zu",
		   (unsigned long)PAGE_SIZE, serv.sv_max_mesg, pages, entries,
		   entries * sizeof(*fit), fit_obj, by_pages,
		   by_pages * sizeof(*old), old_obj, ksize(state->lt.borrowed),
		   ksize(state));
	svc_tcp_rx_state_free(state);
	kfree(old);
	kfree(fit);
}

static void svcsock_rx_vfree(void *data)
{
	vfree(data);
}

/*
 * A 1 MiB WRITE at a 9000-byte MTU, at production table sizes: each frame
 * arrives as its own skb, its 8948 payload bytes in page fragments filled
 * from the worst in-page offset, so every frame splits at every page it
 * can span. The record completes as a loan: no capacity fallback, every
 * byte in place.
 */
static void svcsock_rx_loan_1m_mtu9000_test(struct kunit *test)
{
	enum { FRAME = 8948, FIRST_LEN = 596 };
	const unsigned int body_len = 7 * XDR_UNIT + SZ_1M;
	const unsigned int record_len = sizeof(rpc_fraghdr) + body_len;
	const unsigned int head_len = sizeof(rpc_fraghdr) + 7 * XDR_UNIT;
	struct svcsock_rx_fixture *fixture =
		svcsock_rx_real_fixture(test, SZ_1M);
	struct svc_rqst *rqstp = fixture->rqstp;
	struct svc_tcp_rx_state *state = rqstp->rq_tcp_rx;
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = record_len };
	unsigned int at, frags = 0, index, cursor;
	struct sk_buff *skb;
	u8 *record;
	int ret;

	record = vmalloc(record_len);
	KUNIT_ASSERT_NOT_NULL(test, record);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, svcsock_rx_vfree,
							record), 0);
	svcsock_rx_fill_record(record, body_len, true, RPC_CALL, RPC_AUTH_UNIX);
	skb = svcsock_rx_build_linear_skb(test, record, head_len);
	ret = svcsock_rx_run_actor(rqstp, &actor, &desc, skb, 0, skb->len);
	KUNIT_ASSERT_EQ(test, ret, (int)head_len);
	for (at = head_len; at < record_len; ) {
		unsigned int frame = min_t(unsigned int, FRAME, record_len - at);
		unsigned int offset = PAGE_SIZE - FIRST_LEN, slot = 0, refs;

		skb = svcsock_rx_build_linear_skb(test, record, 0);
		while (frame) {
			unsigned int len = min_t(unsigned int, frame,
						 PAGE_SIZE - offset);

			svcsock_rx_add_frag(test, skb, slot++, record + at, len,
					    offset, &refs);
			at += len;
			frame -= len;
			offset = 0;
		}
		frags += slot;
		ret = svcsock_rx_run_actor(rqstp, &actor, &desc, skb, 0,
					   skb->len);
		KUNIT_ASSERT_EQ(test, ret, (int)skb->len);
	}
	KUNIT_ASSERT_TRUE(test, actor.complete);
	kunit_info(test, "P3COVER page=%lu frags=%u capacity=%u arena_pages=%u mode=%u(MIXED=2,COPY=3) reason=%u(NONE=0,CAPACITY=12) materialized_bytes=%u count=%u LOAN=%d",
		   (unsigned long)PAGE_SIZE, frags, state->lt.capacity,
		   state->arena_pages, state->mode, state->reason,
		   state->materialized_bytes, state->lt.count,
		   state->mode == SVC_TCP_RX_MIXED &&
		   state->reason == SVC_TCP_RX_REASON_NONE &&
		   !state->materialized_bytes && state->lt.count == frags);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_MIXED);
	KUNIT_EXPECT_EQ(test, state->reason, (u8)SVC_TCP_RX_REASON_NONE);
	KUNIT_EXPECT_EQ(test, state->materialized_bytes, 0U);
	KUNIT_EXPECT_EQ(test, state->lt.count, frags);
	KUNIT_EXPECT_LE(test, state->lt.count, state->lt.capacity);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_publish(fixture->svsk, rqstp), 0);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_PUBLISHED);
	for (index = 0, cursor = head_len; index < state->lt.count; index++) {
		const struct bio_vec *bvec = &state->lt.bvec[index];

		KUNIT_ASSERT_TRUE(test, test_bit(index, state->lt.borrowed));
		KUNIT_ASSERT_EQ(test, memcmp(page_address(bvec->bv_page) +
					     bvec->bv_offset,
					     record + cursor, bvec->bv_len), 0);
		cursor += bvec->bv_len;
	}
	KUNIT_EXPECT_EQ(test, cursor, record_len);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
}

/* ---- NFSD READ region confinement (svc_tcp_rx_region_read) ---- */

static void svcsock_region_release_ctxt(struct svc_xprt *xprt, void *ctxt)
{
}

/* What svc_revisit() and free_deferred() need of a dead transport. */
static const struct svc_xprt_ops svcsock_region_ops = {
	.xpo_release_ctxt	= svcsock_region_release_ctxt,
	.xpo_rx_region_unconfine = svc_tcp_rx_region_unconfine_op,
	.xpo_rx_region_park_free = svc_tcp_rx_region_park_free,
};

struct svcsock_region {
	struct svcsock_rx_fixture	*fx;
	struct page			**region;
	struct page			**resp;
	struct page			*orig[16];
	unsigned int			nregion;
};

/*
 * The service's payload: the largest READ the cases make is ten pages with
 * its direct-I/O alignment page, R in svc_rx_region_share().
 */
#define SVCSOCK_REGION_PAYLOAD	(9 * PAGE_SIZE)
/* The decoded READ call each request holds in rq_arg. */
#define SVCSOCK_REGION_ARGS	64
/* The stand-in region's write partition. */
#define SVCSOCK_REGION_WRITE	4096

/* Defined with the parameter tests below. */
static void svcsock_rx_param_save(struct kunit *test, const char *name);

/* conn_share is @val until the case ends. */
static void svcsock_rx_conn_share(struct kunit *test, const char *val)
{
	svcsock_rx_param_save(test, "conn_share");
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_budget_kunit_param("conn_share", val, NULL),
			0);
}

/* Return what the fixture's request still holds (nothing: a no-op). */
static void svcsock_region_unhold(void *rqstp)
{
	svc_tcp_rx_region_unconfine(rqstp);
}

static void svcsock_region_off(void *unused)
{
	svc_tcp_rx_region_kunit_reads(false);
	svc_tcp_rx_budget_kunit_region(0, 0);
	svc_tcp_rx_budget_kunit_init();
	svc_tcp_rx_region_kunit_drain_waiters();
	svc_tcp_rx_region_kunit_flush();
	svc_tcp_rx_region_kunit_read_region(NULL, 0);
}

/* Where the request holds its call: the head, its first page. */
static u8 *svcsock_region_args(struct kunit *test, struct svcsock_region *r)
{
	struct page *page = r->fx->rqstp->rq_pages[0];

	KUNIT_ASSERT_NOT_NULL(test, page);
	return page_address(page);
}

/*
 * rq_arg as svc_alloc_arg() lays it out in the request's pages, holding the
 * decoded READ call, as the receive leaves it.
 */
static void svcsock_region_set_args(struct svc_rqst *rqstp)
{
	struct xdr_buf *arg = &rqstp->rq_arg;

	arg->head[0].iov_base = page_address(rqstp->rq_pages[0]);
	arg->head[0].iov_len = PAGE_SIZE;
	arg->pages = rqstp->rq_pages + 1;
	arg->page_base = 0;
	arg->page_len = (rqstp->rq_maxpages - 2) * PAGE_SIZE;
	arg->tail[0].iov_len = 0;
	svc_rqst_set_arg_len(rqstp, SVCSOCK_REGION_ARGS);
}

static bool svcsock_region_page(const struct svcsock_region *r,
				const struct page *page);

/*
 * Run after svcsock_region_unhold() and before the request is freed: a
 * stand-in region page still in a reply slot belongs to the case, not the
 * request, so svc_rqst_free() must not put it.
 */
static void svcsock_region_scrub(void *data)
{
	struct svcsock_region *r = data;
	struct svc_rqst *rqstp = r->fx->rqstp;
	unsigned int i;

	for (i = 0; i <= rqstp->rq_maxpages; i++)
		if (rqstp->rq_respages[i] &&
		    svcsock_region_page(r, rqstp->rq_respages[i]))
			rqstp->rq_respages[i] = NULL;
}

/*
 * A request on a TCP transport in the initial namespace, with @nregion
 * stand-in READ-partition pages and an initial-namespace budget of @budget
 * pages (no reserve: the oldest READ starts by overrun, 1b).  A largest
 * READ is 5 pages (4 and its alignment page); with no transport open the
 * auto share is max(5, @nregion) for a smaller READ and min(that, 10) for
 * a largest one.  Cases written for a fixed share pin conn_share.
 * The topology is shared unless a test forces the split.
 */
static struct svcsock_region *svcsock_region_alloc(struct kunit *test,
						   unsigned int nregion,
						   unsigned int budget)
{
	struct svcsock_region *r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	struct svc_sock *svsk;
	struct svc_rqst *rqstp;
	struct svc_xprt *xprt;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, r);
	r->fx = svcsock_rx_real_fixture(test, SVCSOCK_REGION_PAYLOAD);
	rqstp = r->fx->rqstp;
	svsk = r->fx->svsk;
	xprt = &svsk->sk_xprt;
	kref_init(&xprt->xpt_ref);
	spin_lock_init(&xprt->xpt_lock);
	INIT_LIST_HEAD(&xprt->xpt_deferred);
	set_bit(XPT_BUSY, &xprt->xpt_flags);
	xprt->xpt_ops = &svcsock_region_ops;
	xprt->xpt_net = &init_net;
	spin_lock_init(&svsk->sk_rx_region_lock);
	INIT_LIST_HEAD(&svsk->sk_rx_region_waiters);

	/* The reply pages svc_alloc_arg() gave the request, as svc_process()
	 * lays them out: the head in the first, the rest from the second.
	 */
	r->resp = rqstp->rq_respages;
	KUNIT_ASSERT_LE(test, rqstp->rq_maxpages, ARRAY_SIZE(r->orig));
	for (i = 0; i < rqstp->rq_maxpages; i++) {
		KUNIT_ASSERT_NOT_NULL(test, r->resp[i]);
		r->orig[i] = r->resp[i];
	}
	rqstp->rq_next_page = r->resp + 1;
	rqstp->rq_res.pages = rqstp->rq_next_page;
	rqstp->rq_authop = svcauth_unix_kunit_ops(RPC_AUTH_UNIX);
	svcsock_region_set_args(rqstp);

	r->nregion = nregion;
	r->region = kunit_kcalloc(test, nregion, sizeof(*r->region), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r->region);
	for (i = 0; i < nregion; i++) {
		r->region[i] = svcsock_rx_alloc_page(test);
		KUNIT_ASSERT_NOT_NULL(test, r->region[i]);
	}
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, svcsock_region_scrub, r),
			0);
	/* Registered first, run last: the pages outlive every action. */
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_region_off, NULL), 0);
	/*
	 * A split stand-in region (design M6): READs are region READs only
	 * with a READ partition (unsplit READs take the normal path), so
	 * @budget pages are split off for reads and the READ pool is
	 * @budget, as the transport budget was.  The write side is large
	 * enough for the suite's default budgets.  svcsock_region_off()
	 * resets it to 0, 0.
	 */
	svc_tcp_rx_budget_kunit_region(SVCSOCK_REGION_WRITE + budget, budget);
	svc_tcp_rx_budget_kunit_configure(budget, 0, 100);
	svc_tcp_rx_region_kunit_read_region(r->region, nregion);
	svc_tcp_rx_region_kunit_reads(true);
	/*
	 * Registered last, run first: a READ still held when a case stops
	 * early returns its credit to the read pool, which (unlike a
	 * transport budget) outlives the case.
	 */
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_region_unhold, rqstp), 0);
	return r;
}

/* One field of @c's stats line, as the module parameter prints it. */
static long svcsock_budget_stat(struct kunit *test, struct svc_tcp_rx_budget *c,
				const char *name)
{
	size_t n = strlen(name);
	char buf[1024];
	const char *p = buf;
	long v;

	memset(buf, 0, sizeof(buf));
	svc_tcp_rx_budget_kunit_stats(c, buf, sizeof(buf));
	while (p && *p) {
		if (!strncmp(p, name, n) && p[n] == ' ') {
			KUNIT_ASSERT_EQ(test, sscanf(p + n + 1, "%ld", &v), 1);
			return v;
		}
		p = strchr(p, ' ');
		if (p)
			p++;
	}
	KUNIT_FAIL(test, "no field %s in the budget stats", name);
	return -1;
}

/* One field of a budget's stats line, as the module parameter prints it. */
static long svcsock_region_stat_of(struct kunit *test, struct svc_sock *svsk,
				   enum svc_tcp_rx_kunit_stats which,
				   const char *name)
{
	return svcsock_budget_stat(test,
				   svc_tcp_rx_region_kunit_budget(svsk, which),
				   name);
}

/* A field of the budget READs on @r's transport draw on. */
static long svcsock_region_stat(struct kunit *test,
				struct svcsock_region *r, const char *name)
{
	return svcsock_region_stat_of(test, r->fx->svsk,
				      SVC_TCP_RX_STATS_READ, name);
}

/* Credit the READ budget can still give: what is available plus the reserve. */
static long svcsock_region_credit(struct kunit *test, struct svcsock_region *r)
{
	return svcsock_region_stat(test, r, "avail") +
	       svcsock_region_stat(test, r, "reserve");
}

/* Is @page one of @r's region pages? */
static bool svcsock_region_page(const struct svcsock_region *r,
				const struct page *page)
{
	unsigned int i;

	for (i = 0; i < r->nregion; i++)
		if (r->region[i] == page)
			return true;
	return false;
}

/* What a direct READ does: fill its next @n slots and move past them. */
static void svcsock_region_read(struct kunit *test, struct svc_rqst *rqstp,
				unsigned int n)
{
	KUNIT_ASSERT_TRUE(test, svc_rqst_rx_region_fill(rqstp, n));
	rqstp->rq_next_page += n;
}

/* Send the reply and make the thread ready for its next request. */
static struct ubuf_info *svcsock_region_send(struct svcsock_region *r,
					     unsigned int skbs)
{
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct ubuf_info *ubuf = svc_tcp_rx_region_kunit_send(rqstp, skbs);

	svc_rqst_rx_region_restore(rqstp);
	rqstp->rq_next_page = r->resp + 1;
	return ubuf;
}

/*
 * Take the oldest request replayed on @r's transport into @rqstp, as
 * svc_recv() does: svc_deferred_recv() rebuilds rq_arg and hands back the
 * deferral's context.
 */
static struct svc_deferred_req *
svcsock_region_replay_on(struct kunit *test, struct svcsock_region *r,
			 struct svc_rqst *rqstp)
{
	struct svc_xprt *xprt = &r->fx->svsk->sk_xprt;
	unsigned long ready = BIT(XPT_CONN) | BIT(XPT_CLOSE) |
			      BIT(XPT_HANDSHAKE) | BIT(XPT_DATA) |
			      BIT(XPT_DEFERRED);
	struct svc_deferred_req *dr;
	unsigned long flags;

	KUNIT_ASSERT_FALSE(test, list_empty(&xprt->xpt_deferred));
	dr = list_last_entry(&xprt->xpt_deferred, struct svc_deferred_req,
			     handle.recent);
	list_del_init(&dr->handle.recent);
	rqstp->rq_deferred = dr;
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	/* Not ready, so svc_xprt_received() enqueues nothing; busy again. */
	flags = xprt->xpt_flags & ready;
	xprt->xpt_flags &= ~ready;
	KUNIT_EXPECT_EQ(test, svc_deferred_kunit_recv(rqstp),
			(int)((dr->argslen << 2) + dr->arg_page_len));
	xprt->xpt_flags |= flags | BIT(XPT_BUSY);
	return dr;
}

static struct svc_deferred_req *svcsock_region_replay(struct kunit *test,
						      struct svcsock_region *r)
{
	struct svc_rqst *rqstp = r->fx->rqstp;

	rqstp->rq_next_page = r->resp + 1;
	return svcsock_region_replay_on(test, r, rqstp);
}

/* Free a parked request the way free_deferred() does. */
static void svcsock_region_free_dr(struct svcsock_region *r,
				   struct svc_deferred_req *dr)
{
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct page *page, *next;

	if (rqstp->rq_deferred == dr)
		rqstp->rq_deferred = NULL;
	/* As svc_alloc_arg() does before the next call: no rq_arg in dr. */
	if (rqstp->rq_arg.head[0].iov_base == dr->args)
		svcsock_region_set_args(rqstp);

	svc_tcp_release_ctxt(&r->fx->svsk->sk_xprt, dr->xprt_ctxt);
	dr->xprt_ctxt = NULL;
	if (dr->rx_region.parked)
		svc_tcp_rx_region_park_free(&dr->rx_region);
	list_for_each_entry_safe(page, next, &dr->arg_pages, lru) {
		list_del(&page->lru);
		put_page(page);
	}
	kfree(dr);
}

/* Run releases until nothing more is queued (grant chains run in work). */
static void svcsock_region_settle(void)
{
	int i;

	for (i = 0; i < 16; i++)
		svc_tcp_rx_region_kunit_flush();
}

/*
 * K1.  Admission takes pages and credit; each READ installs only what it
 * reads, in its own slots.  The pages and credit return exactly once, when
 * TCP frees the reply's last socket buffer, and the request's own pages go
 * back into their slots.
 */
static void svcsock_rx_region_admit_send_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 8);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long admitted = svcsock_region_stat(test, r, "read_admitted");
	long completed = svcsock_region_stat(test, r, "read_completed");
	struct ubuf_info *ubuf;
	unsigned int i;

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), 0);
	KUNIT_ASSERT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_used(rqstp));
	KUNIT_EXPECT_PTR_EQ(test, r->resp[1], r->orig[1]);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 4U);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_admitted"),
			admitted + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 4);

	/* Two READs of one COMPOUND: 2 pages, then 1, each in its slots. */
	svcsock_region_read(test, rqstp, 2);
	svcsock_region_read(test, rqstp, 1);
	for (i = 1; i <= 3; i++) {
		KUNIT_EXPECT_TRUE(test, svcsock_region_page(r, r->resp[i]));
		KUNIT_EXPECT_PTR_EQ(test, rqstp->rq_rx_region_saved[i],
				    r->orig[i]);
	}
	KUNIT_EXPECT_PTR_EQ(test, r->resp[4], r->orig[4]);
	/* A third finds one page left, too few for 2: it keeps its own. */
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_fill(rqstp, 2));

	/* Sent: two socket buffers still queued. */
	ubuf = svc_tcp_rx_region_kunit_send(rqstp, 2);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	for (i = 1; i <= 3; i++)
		KUNIT_EXPECT_NULL(test, r->resp[i]);
	svc_tcp_rx_region_kunit_flush();
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 4U);

	/* TCP frees one, then (purged, copied) the last. */
	ubuf->ops->complete(NULL, ubuf, true);
	svc_tcp_rx_region_kunit_flush();
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 4U);
	ubuf->ops->complete(NULL, ubuf, false);
	svc_tcp_rx_region_kunit_flush();
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_completed"),
			completed + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 8);
	KUNIT_EXPECT_EQ(test, atomic_read(&r->fx->svsk->sk_rx_region_inflight),
			0);

	/* The thread gets its displaced pages back after release. */
	svc_rqst_rx_region_restore(rqstp);
	for (i = 1; i <= 3; i++)
		KUNIT_EXPECT_PTR_EQ(test, r->resp[i], r->orig[i]);
}

/*
 * K2.  Unconfined before any READ used the pages (a file without direct
 * I/O, or a reply never sent): pages, credit and the thread's pages back at
 * once.
 */
static void svcsock_rx_region_unconfine_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 8);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	svcsock_region_read(test, rqstp, 2);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 6U);
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_PTR_EQ(test, r->resp[1], r->orig[1]);
	KUNIT_EXPECT_PTR_EQ(test, r->resp[2], r->orig[2]);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 8);
	/* A second release finds nothing to return. */
	svc_rqst_rx_region_unconfine(rqstp, true);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	/* Served from ordinary pages after admission: counted (m1). */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	svc_rqst_rx_region_unconfine(rqstp, true);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined + 1);
}

/* What a forced carve failure case changes, to undo at its end. */
struct svcsock_carve_failed {
	struct svcsock_rx_region_params saved;
	struct page *base;		/* the pages the second carve gets */
	bool fail;			/* the carve's allocation fails */
	unsigned int carves;
};

/* The allocation a carve makes, in place of alloc_contig_pages(). */
static struct page *svcsock_carve_failed_pages(void *arg, unsigned long nr)
{
	struct svcsock_carve_failed *f = arg;

	return f->fail || nr != SVCSOCK_RX_REGION_PAGES ? NULL : f->base;
}

static void svcsock_carve_failed_carving(void *arg)
{
	struct svcsock_carve_failed *f = arg;

	f->carves++;
}

static void svcsock_carve_failed_off(void *data)
{
	struct svcsock_carve_failed *f = data;
	unsigned long i;

	page_pool_rx_region_kunit_pages(NULL, NULL);
	page_pool_rx_region_kunit_on_carve(NULL, NULL);
	/* The region's pages are the case's: given back here, not reaped. */
	page_pool_rx_region_kunit_remove(false);
	page_pool_rx_region_kunit_config(f->saved.pages, f->saved.read_pages,
					 f->saved.failed);
	for (i = 0; i < SVCSOCK_RX_REGION_PAGES; i++)
		__free_page(f->base + i);
}

/*
 * Case 1 (RED): a bound region with no READ split confines no READ: the
 * READ returns 0 before any share, credit or count and is not held, so it
 * takes the normal path; it never lands in the WRITE partition.
 */
static void svcsock_rx_region_read_unsplit_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 8);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svc_sock *svsk = r->fx->svsk;
	long unconfined, unbound;

	svc_tcp_rx_budget_kunit_region(64, 0);
	unconfined = svcsock_region_stat(test, r, "read_unconfined");
	unbound = svcsock_region_stat(test, r, "read_unbound");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unbound"),
			unbound);
	if (svc_rqst_rx_region_held(rqstp))
		svc_tcp_rx_region_unconfine(rqstp);
}

/*
 * A carve that fails is reported once and is not retried until a write of
 * svc_tcp_rx_region_reads=Y re-arms it: each READ meanwhile is unconfined
 * and counted in read_unbound as well as read_unconfined, and an ineligible
 * READ only in read_unconfined.  After the re-arm, a READ's bind carves
 * the region, and a READ is then admitted.
 */
static void svcsock_rx_region_carve_failed_test(struct kunit *test)
{
	struct svcsock_carve_failed *f;
	struct svcsock_region *r;
	struct svc_rqst *rqstp;
	struct page *base;
	long unbound, unconfined, admitted;
	unsigned int pages, read_pages;
	bool failed;

	if (page_pool_rx_region_size())
		kunit_skip(test, "a region is carved or configured already");
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	base = alloc_pages(GFP_KERNEL, SVCSOCK_RX_REGION_ORDER);
	KUNIT_ASSERT_NOT_NULL(test, base);
	split_page(base, SVCSOCK_RX_REGION_ORDER);
	f->base = base;
	f->fail = true;
	page_pool_rx_region_kunit_params(&f->saved.pages, &f->saved.read_pages,
					 &f->saved.failed);
	r = svcsock_region_alloc(test, 8, 8);
	rqstp = r->fx->rqstp;
	/* Undone first: the region goes before the fixture's budgets. */
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_carve_failed_off, f), 0);
	/*
	 * No stand-in READ pages and no stand-in region: a READ binds the
	 * real region.  It is split (half for READs, the READ pool): an
	 * unsplit region confines no READ, so the last READ below would take
	 * the normal path, not be admitted.
	 */
	svc_tcp_rx_region_kunit_read_region(NULL, 0);
	svc_tcp_rx_budget_kunit_region(0, 0);
	page_pool_rx_region_kunit_config(SVCSOCK_RX_REGION_PAGES,
					 SVCSOCK_RX_REGION_PAGES / 2, false);
	page_pool_rx_region_kunit_on_carve(svcsock_carve_failed_carving, f);
	page_pool_rx_region_kunit_pages(svcsock_carve_failed_pages, f);
	unbound = svcsock_region_stat(test, r, "read_unbound");
	unconfined = svcsock_region_stat(test, r, "read_unconfined");

	/* The first READ's carve fails: unconfined, as unbound. */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, f->carves, 1U);
	page_pool_rx_region_kunit_params(&pages, &read_pages, &failed);
	KUNIT_EXPECT_TRUE(test, failed);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unbound"),
			unbound + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined + 1);

	/* Not retried: no second carve, no second warning. */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	KUNIT_EXPECT_EQ(test, f->carves, 1U);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unbound"),
			unbound + 2);

	/*
	 * An ineligible READ is unconfined for its own reason (TLS: not the
	 * oversized reply-pages arm, a WARN_ON_ONCE that would taint the run
	 * and blind case 7's WARN check).
	 */
	set_bit(XPT_TLS_SESSION, &r->fx->svsk->sk_xprt.xpt_flags);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	clear_bit(XPT_TLS_SESSION, &r->fx->svsk->sk_xprt.xpt_flags);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unbound"),
			unbound + 2);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined + 3);

	/* Re-armed by the write: the next READ's bind carves the region. */
	f->fail = false;
	svc_tcp_rx_region_kunit_reads(true);
	KUNIT_EXPECT_TRUE(test, page_pool_rx_region_bind_reads());
	KUNIT_EXPECT_EQ(test, f->carves, 2U);
	KUNIT_EXPECT_TRUE(test, page_pool_rx_region_exists());

	/*
	 * A READ is then admitted.  Its descriptors come from the stand-in
	 * pages: real ones would outlive the case (rx_loan_tx_bind()).
	 */
	svc_tcp_rx_region_kunit_read_region(r->region, r->nregion);
	admitted = svcsock_region_stat(test, r, "read_admitted");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_admitted"),
			admitted + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unbound"),
			unbound + 2);
	svc_tcp_rx_region_unconfine(rqstp);
}

static int svcsock_txs_allocs;

/* The READ descriptor allocation fails, as a transient shortage would. */
static bool svcsock_txs_alloc_fails(unsigned long nr, void **txs, u32 **links,
				    struct rx_loan_tx_chain **chains)
{
	svcsock_txs_allocs++;
	return false;
}

static void svcsock_txs_forget(void *unused)
{
	rx_loan_kunit_txs_reset();
}

/*
 * The kNFSd half of rx_loan_tx_bind_transient_failure_test: a READ through
 * svc_tcp_rx_region_read() and the real rx_loan_tx_bind() (no stand-in READ
 * partition, a real contiguous region).  While the bind fails the READ is
 * served unconfined "unbound"; once the bind has recovered the next READ is
 * confined (admitted), and the unbound count does not move.
 */
static void svcsock_rx_region_bind_recovers_test(struct kunit *test)
{
	struct svcsock_rx_region_params *saved;
	struct svcsock_region *r;
	struct svc_rqst *rqstp;
	long unconfined, admitted;
	unsigned long failures;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_txs_forget, NULL), 0);
	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	page_pool_rx_region_kunit_params(&saved->pages, &saved->read_pages,
					 &saved->failed);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_bind_off, saved), 0);
	r = svcsock_region_alloc(test, 8, 8);
	rqstp = r->fx->rqstp;
	/* The real READ partition, not the stand-in. */
	svc_tcp_rx_region_kunit_read_region(NULL, 0);
	/* A configured size is what lets a READ bind the region. */
	page_pool_rx_region_kunit_config(2 * SVCSOCK_RX_REGION_BIG, 0, false);
	svcsock_rx_region_contig(test, 2 * SVCSOCK_RX_REGION_BIG,
				 SVCSOCK_RX_REGION_BIG);
	svcsock_txs_allocs = 0;
	unconfined = svcsock_region_stat(test, r, "read_unconfined");
	admitted = svcsock_region_stat(test, r, "read_admitted");
	failures = rx_loan_kunit_txs_failures();

	kunit_activate_static_stub(test, rx_loan_txs_alloc,
				   svcsock_txs_alloc_fails);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	KUNIT_EXPECT_EQ(test, svcsock_txs_allocs, 1);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_txs_failures(), failures + 1);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_admitted"),
			admitted);

	kunit_deactivate_static_stub(test, rx_loan_txs_alloc);
	rx_loan_kunit_txs_retry_now();
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_admitted"),
			admitted + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined + 1);
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
}

/*
 * K3.  A frag downgraded from managed holds a page reference past the
 * reply's completion: the pages wait for it rather than leaving the region.
 */
static void svcsock_rx_region_busy_page_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 4, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct page *held;

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	svcsock_region_read(test, rqstp, 2);
	held = r->resp[1];
	get_page(held);
	svc_tcp_rx_region_kunit_send(rqstp, 0);
	svc_tcp_rx_region_kunit_flush();
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 2U);
	put_page(held);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 4U);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
}

/*
 * K4.  A READ without credit parks off-thread, and a younger READ queues
 * behind it even though it would fit.  Returned credit is granted oldest
 * first, before the replay, which takes the pages.  There is no reserve
 * (1b): B needs 3 of the 1 credit left, C needs 2, and A's return of 3
 * grants B only, because C then waits behind a READ that holds credit.
 */
static void svcsock_rx_region_park_grant_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long parked = svcsock_region_stat(test, r, "read_parked");
	long granted = svcsock_region_stat(test, r, "read_granted");
	struct svc_deferred_req *b, *c;
	struct ubuf_info *ubuf;

	/* A takes 3 of 4. */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	svcsock_region_read(test, rqstp, 3);
	ubuf = svcsock_region_send(r, 1);

	/* B wants 3 of the 1 credit left: parked, no reply. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_DROPME, &rqstp->rq_flags));
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	/* C wants 2, which is not there either, and B is older. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_parked"),
			parked + 2);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_waiters"), 2);
	KUNIT_EXPECT_TRUE(test, list_empty(&r->fx->svsk->sk_xprt.xpt_deferred));

	/*
	 * A's reply is freed: B, the oldest, is granted credit and queued for
	 * replay; C, behind a READ that holds credit, waits.  Pages are taken
	 * by the replay, not the grant.
	 */
	ubuf->ops->complete(NULL, ubuf, true);
	svc_tcp_rx_region_kunit_flush();
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_granted"),
			granted + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_waiters"), 1);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);

	/* B replays and takes its 3 pages; its release grants C. */
	b = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 5U);
	svcsock_region_read(test, rqstp, 3);
	KUNIT_EXPECT_TRUE(test, svcsock_region_page(r, r->resp[1]));
	KUNIT_EXPECT_TRUE(test, svcsock_region_page(r, r->resp[3]));
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_free_dr(r, b);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_granted"),
			granted + 2);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);

	c = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_free_dr(r, c);

	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 4);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_waiters"), 0);
}

/* K5.  A granted READ whose request is dropped before replay returns its credit. */
static void svcsock_rx_region_park_drop_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svc_deferred_req *dr;
	struct ubuf_info *ubuf;

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), 0);
	ubuf = svcsock_region_send(r, 1);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	ubuf->ops->complete(NULL, ubuf, true);
	svc_tcp_rx_region_kunit_flush();
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 1);

	/* The drop returns the credit at once; its kick runs in work. */
	dr = svcsock_region_replay(test, r);
	svcsock_region_free_dr(r, dr);
	svc_tcp_rx_region_kunit_flush();
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 4);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
}

/*
 * K6.  Many READs parked on a transport that dies: each grant's revisit
 * frees the request, whose credit returns through the kick work, which
 * grants the next.  The chain runs iteratively, not by recursion, and
 * everything comes back.
 */
static void svcsock_rx_region_dead_chain_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 8);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct ubuf_info *ubuf;
	unsigned int i;

	/* A large share: the READs wait for credit, not for the connection. */
	r->fx->svsk->sk_xprt.xpt_server->sv_max_payload = 64 * PAGE_SIZE;
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 8), 0);
	ubuf = svcsock_region_send(r, 1);
	for (i = 0; i < 6; i++) {
		KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2),
				-EAGAIN);
		clear_bit(RQ_DROPME, &rqstp->rq_flags);
	}
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_waiters"), 6);
	set_bit(XPT_DEAD, &r->fx->svsk->sk_xprt.xpt_flags);
	svc_tcp_rx_region_kunit_conn_drain(r->fx->svsk);
	ubuf->ops->complete(NULL, ubuf, true);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 8);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_waiters"), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&r->fx->svsk->sk_rx_region_inflight),
			0);
	KUNIT_EXPECT_TRUE(test, list_empty(&r->fx->svsk->sk_xprt.xpt_deferred));
}

/*
 * K7.  The connection share is a hard bound: a READ that would take the
 * connection past it waits on the connection, and is admitted afresh once a
 * reply returns.  A closing connection drops its waiters.
 */
static void svcsock_rx_region_share_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 11, 11);
	struct svc_sock *svsk = r->fx->svsk;
	struct svc_rqst *rqstp = r->fx->rqstp;
	long stalls = svcsock_region_stat(test, r, "share_stalls");
	struct svc_deferred_req *dr;

	/* The share these cases were written for: 10 pages, every READ. */
	svcsock_rx_conn_share(test, "10");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 7), 0);
	KUNIT_EXPECT_FALSE(test, svsk->sk_rx_region_stalled);
	/* 7 + 4 > 10: B waits on the connection, not the pool. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test,
			list_count_nodes(&svsk->sk_rx_region_waiters), 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_waiters"), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 7);

	/* A returns: B replays and is admitted afresh. */
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	dr = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 4);
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_free_dr(r, dr);
	KUNIT_EXPECT_PTR_EQ(test, rqstp->rq_arg.head[0].iov_base,
			    (void *)svcsock_region_args(test, r));

	/*
	 * At the share the connection takes no new request, but it still
	 * replays deferred ones: a READ granted credit while parked holds
	 * credit and share, and only its reply returns them (else every
	 * parked READ waits for ever).  has_wspace reads the socket's flags
	 * once past the stall check, so a stand-in socket covers the checks.
	 */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 10), 0);
	KUNIT_EXPECT_TRUE(test, svsk->sk_rx_region_stalled);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "share_stalls"),
			stalls + 1);
	{
		struct socket *saved = svsk->sk_sock, *sock;
		LIST_HEAD(deferred);
		int held;

		sock = kunit_kzalloc(test, sizeof(*sock), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, sock);
		svsk->sk_sock = sock;
		/* XPT_DEFERRED alone (left set after a replay) admits nothing. */
		set_bit(XPT_DEFERRED, &svsk->sk_xprt.xpt_flags);
		KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_xprt.xpt_deferred));
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_has_wspace(svsk),
				0);
		list_add(&deferred, &svsk->sk_xprt.xpt_deferred);
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_has_wspace(svsk),
				1);
		list_del(&deferred);
		clear_bit(XPT_DEFERRED, &svsk->sk_xprt.xpt_flags);

		/*
		 * The reply returning the last pages can run between a READ's
		 * reservation and its stall flag, and see no stall: the flag
		 * is checked again once set, so it never outlives the pages.
		 * Neither recheck counts a stall that did not stick twice.
		 */
		held = atomic_read(&svsk->sk_rx_region_inflight);
		WRITE_ONCE(svsk->sk_rx_region_stalled, false);
		atomic_sub(held, &svsk->sk_rx_region_inflight);
		svc_rx_region_share_stall(svsk, 10, held, 0);
		KUNIT_EXPECT_FALSE(test, svsk->sk_rx_region_stalled);
		KUNIT_EXPECT_EQ(test,
				svcsock_region_stat(test, r, "share_stalls"),
				stalls + 1);
		atomic_add(held, &svsk->sk_rx_region_inflight);
		svc_rx_region_share_stall(svsk, 10, held, 0);
		KUNIT_EXPECT_TRUE(test, svsk->sk_rx_region_stalled);
		KUNIT_EXPECT_EQ(test,
				svcsock_region_stat(test, r, "share_stalls"),
				stalls + 2);
		svsk->sk_sock = saved;
	}
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 1), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	set_bit(XPT_DEAD, &svsk->sk_xprt.xpt_flags);
	svc_tcp_rx_region_kunit_conn_drain(svsk);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_FALSE(test, svsk->sk_rx_region_stalled);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 11U);
}

/*
 * Park READs of @sizes pages on @r's transport behind an 8-page READ that
 * another connection, @o, holds on the read pool (budget 12, so 4 are
 * left), so they reserve the share and wait for credit, then return that
 * READ's credit.  (READs and receives no longer share a budget: every
 * region READ draws on the read pool.)  The connection is at its share;
 * every READ, granted while parked, still replays and is admitted, and the
 * share and credit come back whole.
 */
static void svcsock_region_park_at_share(struct kunit *test,
					 struct svcsock_region *r,
					 struct svcsock_region *o,
					 const unsigned int *sizes,
					 unsigned int n)
{
	struct svc_sock *svsk = r->fx->svsk;
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct socket *saved = svsk->sk_sock, *sock;
	struct svc_deferred_req *dr;
	unsigned int i;

	sock = kunit_kzalloc(test, sizeof(*sock), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sock);
	/* With transport wakes on (the fixture mutes them). */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_set(12), 0);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(o->fx->rqstp, 8), 0);
	KUNIT_ASSERT_TRUE(test, svc_rqst_rx_region_held(o->fx->rqstp));
	KUNIT_ASSERT_EQ(test, svcsock_region_credit(test, r), 4);

	for (i = 0; i < n; i++) {
		KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, sizes[i]),
				-EAGAIN);
		clear_bit(RQ_DROPME, &rqstp->rq_flags);
	}
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_waiters"), n);
	KUNIT_EXPECT_TRUE(test, svsk->sk_rx_region_stalled);

	/* The other connection's credit returns: every READ is granted. */
	svc_tcp_rx_region_unconfine(o->fx->rqstp);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_waiters"), 0);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&svsk->sk_xprt.xpt_deferred), n);

	/* Still stalled, the connection must hand its grants to a thread. */
	svsk->sk_sock = sock;
	KUNIT_EXPECT_TRUE(test, svsk->sk_rx_region_stalled);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_has_wspace(svsk), 1);
	svsk->sk_sock = saved;
	for (i = 0; i < n; i++) {
		dr = svcsock_region_replay(test, r);
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, sizes[i]),
				0);
		KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
		svc_tcp_rx_region_unconfine(rqstp);
		svcsock_region_free_dr(r, dr);
	}
	svcsock_region_settle();
	KUNIT_EXPECT_FALSE(test, svsk->sk_rx_region_stalled);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 12);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), r->nregion);
}

/*
 * K20 (review-p4-r1 M1).  Two maximum READs and a 2-page one park for
 * credit and together reach the share exactly; a READ larger than a small
 * share (a connection holding nothing may take one) parks the same way.
 * Once granted, the stalled connection still replays them; before the fix
 * nothing woke it.
 */
static void svcsock_rx_region_share_park_test(struct kunit *test)
{
	static const unsigned int two_max_small[] = { 5, 5, 2 }, one_large[] = { 7 };
	struct svcsock_region *o = svcsock_region_alloc(test, 12, 12);
	/* Allocated last: its stand-in pages are the ones READs take. */
	struct svcsock_region *r = svcsock_region_alloc(test, 12, 12);

	/* sv_max_payload 4 pages: a maximum READ is 5, the share 12. */
	svcsock_region_park_at_share(test, r, o, two_max_small,
				     ARRAY_SIZE(two_max_small));
	/* A share of 6 and a READ of 7. */
	svcsock_rx_conn_share(test, "6");
	svcsock_region_park_at_share(test, r, o, one_large,
				     ARRAY_SIZE(one_large));
}

/*
 * An rtc attempt (RQ_RTC_TRY) whose READ would park on the connection's
 * share is abandoned for a thread (RQ_RTC_MISS), which reruns the call.
 * The attempt is not an unconfined READ: nothing is counted, no share or
 * credit stays taken, nothing is parked; the rerun is admitted once.
 */
static void svcsock_rx_region_rtc_miss_share_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 11, 11);
	struct svc_sock *svsk = r->fx->svsk;
	struct svc_rqst *rqstp = r->fx->rqstp;
	long unconfined, admitted, parked;

	svcsock_rx_conn_share(test, "10");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 7), 0);
	unconfined = svcsock_region_stat(test, r, "read_unconfined");
	admitted = svcsock_region_stat(test, r, "read_admitted");
	parked = svcsock_region_stat(test, r, "read_parked");

	/* 7 + 4 > 10: the attempt cannot park, so it misses. */
	set_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &rqstp->rq_flags));
	KUNIT_EXPECT_EQ(test, rqstp->rq_rtc_reason, SVC_RTC_FB_REGION_PARK);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_admitted"),
			admitted);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_parked"),
			parked);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_xprt.xpt_deferred));
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 7);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 4);

	/* The first READ's reply returns; a thread reruns the call. */
	svc_tcp_rx_region_unconfine(rqstp);
	clear_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	clear_bit(RQ_RTC_MISS, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_admitted"),
			admitted + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 11);
}

/* The same when the grant, not the share, would park (-EAGAIN). */
static void svcsock_rx_region_rtc_miss_grant_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 4);
	struct svc_sock *svsk = r->fx->svsk;
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct ubuf_info *ubuf;
	long unconfined, admitted, parked, credit;

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), 0);
	ubuf = svcsock_region_send(r, 1);
	unconfined = svcsock_region_stat(test, r, "read_unconfined");
	admitted = svcsock_region_stat(test, r, "read_admitted");
	parked = svcsock_region_stat(test, r, "read_parked");
	credit = svcsock_region_credit(test, r);

	set_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &rqstp->rq_flags));
	KUNIT_EXPECT_EQ(test, rqstp->rq_rtc_reason, SVC_RTC_FB_REGION_PARK);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_admitted"),
			admitted);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_parked"),
			parked);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_waiters"), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_xprt.xpt_deferred));
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), credit);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 4);

	/* The sent reply completes; a thread reruns the call and is admitted. */
	ubuf->ops->complete(NULL, ubuf, true);
	svcsock_region_settle();
	clear_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	clear_bit(RQ_RTC_MISS, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_admitted"),
			admitted + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 4);
}

/*
 * RQ_RTC_MISS set before region admission (decode).  Rewritten (design r2
 * §2.4, §6 row 8): a READ larger than the partition's span is admitted for
 * the span, never served unconfined, so neither the rtc attempt (missed or
 * not) nor the thread rerun counts it.
 */
static void svcsock_rx_region_rtc_miss_early_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 4, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");

	r->fx->svsk->sk_xprt.xpt_server->sv_max_payload = 8 * PAGE_SIZE;
	set_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 6), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	svc_rtc_miss(rqstp, SVC_RTC_FB_REGION_PARK);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 6), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);

	clear_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	clear_bit(RQ_RTC_MISS, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 6), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 4);
	KUNIT_EXPECT_EQ(test, atomic_read(&r->fx->svsk->sk_rx_region_inflight),
			0);
}

/*
 * K21 (review-p4-r1 m4).  Rewritten (design r2 §2.4, §6 row 8): a READ that
 * fits the partition but not what it can still lend once pages escaped is
 * admitted for the shrunk span, without parking or counting; one that fits
 * the shrunk capacity is admitted whole.
 */
static void svcsock_rx_region_escaped_capacity_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 8);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");
	long parked = svcsock_region_stat(test, r, "read_parked");

	r->fx->svsk->sk_xprt.xpt_server->sv_max_payload = 8 * PAGE_SIZE;
	svc_tcp_rx_region_kunit_escape(3);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 6), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, atomic_read(&r->fx->svsk->sk_rx_region_inflight),
			5);
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_parked"),
			parked);
	KUNIT_EXPECT_EQ(test, atomic_read(&r->fx->svsk->sk_rx_region_inflight),
			0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 5), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 8);
}

/*
 * K8 (rewritten, design r2 §1, §2.4).  Off, a READ is not a region READ:
 * normal path, uncounted.  A READ larger than the partition's span is
 * admitted for the span (a short READ), never served unconfined.  The
 * arg-pages and reply-pages exits of base K8 are case 10 (slice 3) and the
 * §2.5 WARN (slice 4).  RED (span): the base serves it unconfined.
 */
static void svcsock_rx_region_unconfined_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 16);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");

	svcsock_rx_conn_share(test, "16");
	svc_tcp_rx_region_kunit_reads(false);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	svc_tcp_rx_region_kunit_reads(true);
	/* 9 pages fit the reply but not the 8-page partition: 8 held. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 9), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 0U);
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
	KUNIT_EXPECT_EQ(test, atomic_read(&r->fx->svsk->sk_rx_region_inflight),
			0);
}

/*
 * K9.  The send picks zero-copy bvecs by reply slot, never by address: with
 * a head, a tail, ordinary pages around the region page, and a pages base
 * other than the first payload slot.
 */
static void svcsock_rx_region_send_map_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 4, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct xdr_buf *res = &rqstp->rq_res;

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 1), 0);
	rqstp->rq_next_page = r->resp + 2;
	KUNIT_ASSERT_TRUE(test, svc_rqst_rx_region_fill(rqstp, 1));	/* slot 2 */

	/* marker, head, pages in slots 1..3, tail */
	res->head[0].iov_len = 100;
	res->pages = r->resp + 1;
	res->page_len = 3 * PAGE_SIZE;
	res->tail[0].iov_len = 4;
	KUNIT_EXPECT_FALSE(test, svc_rx_region_send_bvec(rqstp, 6, 0));
	KUNIT_EXPECT_FALSE(test, svc_rx_region_send_bvec(rqstp, 6, 1));
	KUNIT_EXPECT_FALSE(test, svc_rx_region_send_bvec(rqstp, 6, 2));
	KUNIT_EXPECT_TRUE(test, svc_rx_region_send_bvec(rqstp, 6, 3));
	KUNIT_EXPECT_FALSE(test, svc_rx_region_send_bvec(rqstp, 6, 4));
	KUNIT_EXPECT_FALSE(test, svc_rx_region_send_bvec(rqstp, 6, 5));

	/* No head, and pages starting at slot 2. */
	res->head[0].iov_len = 0;
	res->pages = r->resp + 2;
	res->page_len = 2 * PAGE_SIZE;
	KUNIT_EXPECT_FALSE(test, svc_rx_region_send_bvec(rqstp, 4, 0));
	KUNIT_EXPECT_TRUE(test, svc_rx_region_send_bvec(rqstp, 4, 1));
	KUNIT_EXPECT_FALSE(test, svc_rx_region_send_bvec(rqstp, 4, 2));
	KUNIT_EXPECT_FALSE(test, svc_rx_region_send_bvec(rqstp, 4, 3));

	res->head[0].iov_len = 0;
	res->tail[0].iov_len = 0;
	res->page_len = 0;
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 4U);
}

/*
 * K10.  The connection waiters that fit are replayed when a reply returns,
 * and each is admitted; a READ parking on a dead connection is dropped at
 * once.
 */
static void svcsock_rx_region_conn_wake_test(struct kunit *test)
{
	/* Credit to spare: only the connection share holds READs back. */
	struct svcsock_region *r = svcsock_region_alloc(test, 11, 20);
	struct svc_sock *svsk = r->fx->svsk;
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svc_deferred_req *b, *c;
	struct ubuf_info *ubuf;

	/* The share these cases were written for: 10 pages, every READ. */
	svcsock_rx_conn_share(test, "10");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 7), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test,
			list_count_nodes(&svsk->sk_rx_region_waiters), 2);

	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	KUNIT_EXPECT_EQ(test, list_count_nodes(&svsk->sk_xprt.xpt_deferred), 2);
	b = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	/* Hold B's reply; C fits beside it (4 + 4 <= 10). */
	ubuf = svc_tcp_rx_region_kunit_send(rqstp, 1);
	svcsock_region_free_dr(r, b);
	c = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 8);
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_free_dr(r, c);

	/* The connection dies with B's reply out: a new waiter is dropped. */
	set_bit(XPT_DEAD, &svsk->sk_xprt.xpt_flags);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 7), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_xprt.xpt_deferred));

	/* B's reply is freed: everything is back. */
	ubuf->ops->complete(NULL, ubuf, true);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 11U);
}

/*
 * K11.  A page still referenced at the busy limit leaves with the reply:
 * the reply's credit and share return, so the pool does not stay short.
 */
static void svcsock_rx_region_busy_escape_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 4, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct ubuf_info *ubuf;
	struct page *held;

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	svcsock_region_read(test, rqstp, 2);
	held = r->resp[1];
	get_page(held);
	ubuf = svc_tcp_rx_region_kunit_send(rqstp, 1);
	svc_tcp_rx_region_kunit_age(ubuf);
	ubuf->ops->complete(NULL, ubuf, true);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 4);
	KUNIT_EXPECT_EQ(test, atomic_read(&r->fx->svsk->sk_rx_region_inflight),
			0);
	put_page(held);
}

/*
 * K12.  A region READ draws on the read pool (the namespace's READ budget)
 * whatever budget its transport's receive draws on: its namespace's, the
 * default, or none.  An unsplit region has no region READs (case 1), so
 * the transport budgets are never READ budgets.  Only the initial
 * namespace can be driven here.
 */
static void svcsock_rx_region_shared_budget_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 8);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svc_sock *svsk = r->fx->svsk;
	long init = svcsock_region_stat_of(test, svsk, SVC_TCP_RX_STATS_INIT,
					   "read_admitted");
	long dflt = svcsock_region_stat_of(test, svsk,
					   SVC_TCP_RX_STATS_DEFAULT,
					   "read_admitted");
	long pool = svcsock_region_stat_of(test, svsk, SVC_TCP_RX_STATS_POOL,
					   "read_admitted");
	int i;

	for (i = 0; i < 3; i++) {
		if (i == 1) {
			/* No budget in the namespace: the default one. */
			svc_tcp_rx_budget_kunit_configure(0, 0, 100);
			svc_tcp_rx_budget_kunit_rcvbuf(
				svc_tcp_rx_kunit_rcvbuf_min());
			svc_tcp_rx_budget_kunit_default(6, 0);
		} else if (i == 2) {
			/* No budget anywhere. */
			svc_tcp_rx_budget_kunit_default(0, 0);
		}
		KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
		KUNIT_ASSERT_TRUE(test, svc_rqst_rx_region_held(rqstp));
		KUNIT_EXPECT_EQ(test, svcsock_region_stat_of(test, svsk,
				 SVC_TCP_RX_STATS_POOL, "read_inflight"), 1);
		KUNIT_EXPECT_EQ(test, svcsock_region_stat_of(test, svsk,
				 SVC_TCP_RX_STATS_POOL, "avail"), 6);
		svc_tcp_rx_region_unconfine(rqstp);
		KUNIT_EXPECT_EQ(test, svcsock_region_stat_of(test, svsk,
				 SVC_TCP_RX_STATS_POOL, "read_admitted"),
				pool + i + 1);
		KUNIT_EXPECT_EQ(test, svcsock_region_stat_of(test, svsk,
				 SVC_TCP_RX_STATS_INIT, "read_admitted"), init);
		KUNIT_EXPECT_EQ(test, svcsock_region_stat_of(test, svsk,
				 SVC_TCP_RX_STATS_DEFAULT, "read_admitted"),
				dflt);
	}
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
}

/*
 * K13.  RQ_SECURE is saved when a READ first parks and kept by every later
 * park of the same request, whatever the thread running it has set; each
 * replay (svc_deferred_recv()) restores it.
 */
static void svcsock_rx_region_park_secure_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 3);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svc_sock *svsk = r->fx->svsk;
	struct svc_deferred_req *dr;
	struct ubuf_info *ua, *uc;

	/*
	 * Share 4, credit 3: A (2) and C (1) hold all the credit; B (3)
	 * waits on the connection.
	 */
	svcsock_rx_conn_share(test, "4");
	set_bit(RQ_SECURE, &rqstp->rq_flags);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	ua = svcsock_region_send(r, 1);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	/* Later requests come in on a thread without the bit. */
	clear_bit(RQ_SECURE, &rqstp->rq_flags);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 1), 0);
	uc = svcsock_region_send(r, 1);

	/*
	 * A returns: B's share is reserved (1 + 3 <= 4) and B is replayed,
	 * still marked secure; 2 of its 3 credit are free, so it parks again,
	 * on the credit.
	 */
	ua->ops->complete(NULL, ua, true);
	svcsock_region_settle();
	dr = svcsock_region_replay(test, r);
	KUNIT_EXPECT_TRUE(test, dr->secure);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_EXPECT_NULL(test, rqstp->rq_deferred);
	/* The replay restored it from the deferral. */
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_SECURE, &rqstp->rq_flags));
	KUNIT_EXPECT_TRUE(test, dr->secure);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_waiters"), 1);

	/* C returns: B is granted, and the second replay is admitted. */
	uc->ops->complete(NULL, uc, true);
	svcsock_region_settle();
	clear_bit(RQ_SECURE, &rqstp->rq_flags);
	KUNIT_ASSERT_PTR_EQ(test, svcsock_region_replay(test, r), dr);
	KUNIT_EXPECT_TRUE(test, dr->secure);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_SECURE, &rqstp->rq_flags));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_free_dr(r, dr);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
}

/*
 * K14.  Split topology: READs draw the global read pool, sized to the
 * region's read partition and unaffected by writes to the receive budgets;
 * its stats line carries the READ fields.
 */
static void svcsock_rx_region_split_pool_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 20);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svc_sock *svsk = r->fx->svsk;
	long init = svcsock_region_stat_of(test, svsk, SVC_TCP_RX_STATS_INIT,
					   "read_admitted");
	long pool = svcsock_region_stat_of(test, svsk, SVC_TCP_RX_STATS_POOL,
					   "read_admitted");
	long done = svcsock_region_stat_of(test, svsk, SVC_TCP_RX_STATS_POOL,
					   "read_completed");
	struct ubuf_info *ubuf;

	/* A 64-page region with its last 8 pages split off for reads. */
	svc_tcp_rx_budget_kunit_region(64, 8);
	/* The suite's default budget alone would overrun its write partition. */
	svc_tcp_rx_budget_kunit_default(0, 0);
	svc_tcp_rx_budget_kunit_init();
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	KUNIT_ASSERT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	ubuf = svcsock_region_send(r, 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "budget"), 8);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "reserve_size"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "avail"), 5);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat_of(test, svsk,
			 SVC_TCP_RX_STATS_POOL, "read_admitted"), pool + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat_of(test, svsk,
			 SVC_TCP_RX_STATS_INIT, "read_admitted"), init);

	/* The receive budget moves; the read pool does not. */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_set(12), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat_of(test, svsk,
			 SVC_TCP_RX_STATS_INIT, "budget"), 12);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "budget"), 8);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "avail"), 5);

	ubuf->ops->complete(NULL, ubuf, true);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "avail"), 8);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat_of(test, svsk,
			 SVC_TCP_RX_STATS_POOL, "read_completed"), done + 1);
}

/*
 * K15.  With no reserve the oldest READ with nothing in flight starts by
 * overrun, and is counted; a younger READ does not overrun but waits; and
 * the reply returns only real credit, so the pool is never inflated.
 */
static void svcsock_rx_region_overrun_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 2);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long overrun = svcsock_region_stat(test, r, "overrun");
	struct svc_deferred_req *dr;
	struct ubuf_info *ubuf;

	/* 3 pages on a budget of 2: the oldest starts, 1 page over. */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	KUNIT_ASSERT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "overrun"),
			overrun + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 0);
	ubuf = svcsock_region_send(r, 1);

	/* A younger READ waits for credit instead of overrunning. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 1), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "overrun"),
			overrun + 1);

	/* A's reply returns its 2 real pages of credit, not 3: B holds 1. */
	ubuf->ops->complete(NULL, ubuf, true);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 1);
	dr = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 1), 0);
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_free_dr(r, dr);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 2);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
}

/*
 * K16.  A live change of the READ partition (the read pool's budget) with
 * READs in flight moves the free count by
 * the change (it may go negative) and, once every READ has returned, leaves
 * it exactly at the new budget.
 */
static void svcsock_rx_region_live_change_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 6);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct ubuf_info *ua, *ub;

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	ua = svcsock_region_send(r, 1);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	ub = svcsock_region_send(r, 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 1);

	/* The READ partition, the read pool's budget, is resized live. */
	svc_tcp_rx_budget_kunit_region(SVCSOCK_REGION_WRITE + 10, 10);
	svc_tcp_rx_budget_kunit_init();
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "budget"), 10);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 5);
	svc_tcp_rx_budget_kunit_region(SVCSOCK_REGION_WRITE + 4, 4);
	svc_tcp_rx_budget_kunit_init();
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "budget"), 4);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), -1);

	ua->ops->complete(NULL, ua, true);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 2);
	ub->ops->complete(NULL, ub, true);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 4);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
}

/*
 * K17.  A granted park dropped (its transport died) returns its credit at
 * once and passes it on from the budget's own kick work, which the test
 * flushes as net_exit does before freeing the budget: the next waiter is
 * granted and nothing is left pending.  (The net_exit flush itself needs a
 * real namespace and is not driven here.)
 */
static void svcsock_rx_region_drop_kick_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long granted = svcsock_region_stat(test, r, "read_granted");
	struct svc_deferred_req *b, *c;
	struct ubuf_info *ubuf;

	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	ubuf = svcsock_region_send(r, 1);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);

	/* A returns: B granted (3 of 4), C (2) still short. */
	ubuf->ops->complete(NULL, ubuf, true);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_granted"),
			granted + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_waiters"), 1);

	/* B is dropped unreplayed; the kick grants C. */
	b = svcsock_region_replay(test, r);
	svcsock_region_free_dr(r, b);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_granted"),
			granted + 2);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_waiters"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 1);

	c = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_free_dr(r, c);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 4);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
}

/* A device ring: @n stand-in pages held outside READ credit and shares. */
static const struct rx_loan_tx_ops svcsock_region_ring_ops = {
	.ubuf.complete	= rx_loan_tx_complete,
	.release	= rx_loan_tx_give,
};

static struct rx_loan_tx *svcsock_region_ring(struct kunit *test,
					      unsigned int n)
{
	struct page *pages[16];

	KUNIT_ASSERT_LE(test, n, 16U);
	KUNIT_ASSERT_EQ(test, rx_loan_tx_take_pages(pages, n), n);
	return rx_loan_tx_make(pages, n, &svcsock_region_ring_ops);
}

/* A bare page waiter: served-type with @served (pages set), else kicked. */
struct svcsock_region_txw {
	struct rx_loan_tx_waiter w;
	struct page		*pages[16];
	int			woken;
	int			order;
};

static int svcsock_region_txw_seq;

static bool svcsock_region_txw_pin(struct rx_loan_tx_waiter *w)
{
	return true;
}

static void svcsock_region_txw_wake(struct rx_loan_tx_waiter *w)
{
	struct svcsock_region_txw *tw =
		container_of(w, struct svcsock_region_txw, w);

	tw->woken++;
	tw->order = ++svcsock_region_txw_seq;
}

static const struct rx_loan_tx_waiter_ops svcsock_region_txw_ops = {
	.pin	= svcsock_region_txw_pin,
	.wake	= svcsock_region_txw_wake,
};

static void svcsock_region_txw_unwait(void *w)
{
	rx_loan_tx_unwait(w);
}

static struct svcsock_region_txw *svcsock_region_txw(struct kunit *test,
						     unsigned int need,
						     bool served)
{
	struct svcsock_region_txw *tw = kunit_kzalloc(test, sizeof(*tw),
						      GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, tw);
	INIT_LIST_HEAD(&tw->w.node);
	tw->w.need = need;
	tw->w.ops = &svcsock_region_txw_ops;
	tw->w.pages = served ? tw->pages : NULL;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
					svcsock_region_txw_unwait, &tw->w), 0);
	return tw;
}

/*
 * The replayed request, or NULL (a failed expectation, no abort: a RED case
 * on the base must still return the replies it sent, or the global read
 * pool stays short for every later case).  With @xid, it must be that READ.
 */
static struct svc_deferred_req *svcsock_region_replay_xid(struct kunit *test,
							  struct svcsock_region *r,
							  u32 xid)
{
	struct svc_deferred_req *dr;

	KUNIT_EXPECT_FALSE(test, list_empty(&r->fx->svsk->sk_xprt.xpt_deferred));
	if (list_empty(&r->fx->svsk->sk_xprt.xpt_deferred))
		return NULL;
	dr = svcsock_region_replay(test, r);
	if (xid)
		KUNIT_EXPECT_EQ(test, be32_to_cpu(dr->rx_region.xid), xid);
	return dr;
}

/*
 * K19 / case 3 (short-admit, design r2 §2.1).  Credit is there, the
 * partition's pages are not (a reply holds them): the READ keeps its credit
 * and share and waits on the page FIFO (-EAGAIN, read_short = waited), is
 * served at the next give and its replay holds the pages.  RED: the base
 * returns the credit and serves it unconfined (why=short).
 */
static void svcsock_rx_region_read_short_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 4, 12);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long shorts = svcsock_region_stat(test, r, "read_short");
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");
	struct svc_deferred_req *dr;
	struct ubuf_info *ubuf;

	svcsock_rx_conn_share(test, "10");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	ubuf = svcsock_region_send(r, 1);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 1U);

	/* 3 pages of credit are there, 1 page is. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_DROPME, &rqstp->rq_flags));
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_short"),
			shorts + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 6);
	KUNIT_EXPECT_EQ(test, atomic_read(&r->fx->svsk->sk_rx_region_inflight),
			6);
	KUNIT_EXPECT_TRUE(test, list_empty(&r->fx->svsk->sk_xprt.xpt_deferred));

	/* The give serves the waiting READ: replayed, holding its pages. */
	ubuf->ops->complete(NULL, ubuf, true);
	svcsock_region_settle();
	dr = svcsock_region_replay_xid(test, r, 0);
	if (dr) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
		KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 1U);
		svc_tcp_rx_region_unconfine(rqstp);
		svcsock_region_free_dr(r, dr);
	}
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 4U);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 12);
	KUNIT_EXPECT_EQ(test, atomic_read(&r->fx->svsk->sk_rx_region_inflight),
			0);
}

/*
 * Case 4 (short-replay, §2.1).  A READ parked for credit is granted, but at
 * its replay a ring holds pages: it page-waits holding the credit, and the
 * ring's give replays it held.  RED: the base serves it unconfined.
 */
static void svcsock_rx_region_short_replay_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 4, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");
	struct svc_deferred_req *dr, *first;
	struct ubuf_info *ubuf;
	struct rx_loan_tx *ring;

	svcsock_rx_conn_share(test, "10");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	ubuf = svcsock_region_send(r, 1);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	ring = svcsock_region_ring(test, 1);
	ubuf->ops->complete(NULL, ubuf, true);
	svcsock_region_settle();

	/* Granted: 4 credit, 3 pages. */
	dr = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), -EAGAIN);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	/*
	 * A re-park reuses the deferral (__svc_defer() takes rq_deferred);
	 * the base did not (it is freed here then, never leaked).
	 */
	KUNIT_EXPECT_NULL(test, rqstp->rq_deferred);
	if (rqstp->rq_deferred == dr) {
		svcsock_region_free_dr(r, dr);
		dr = NULL;
	}

	rx_loan_tx_give(ring);
	svcsock_region_settle();
	first = dr;
	dr = svcsock_region_replay_xid(test, r, 0);
	KUNIT_EXPECT_PTR_EQ(test, dr, first);
	if (dr) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), 0);
		KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 0U);
		svc_tcp_rx_region_unconfine(rqstp);
		svcsock_region_free_dr(r, dr);
	}
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 4U);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 4);
}

/*
 * Case 5 (short-order, §2.1b, review r2 P1).  A kNFSd park, then a bare
 * served-type and a bare kick-type waiter: one give serves the first two
 * oldest first and kicks the third.  A served-type join with pages free
 * takes them and is never listed; one whose take misses while a give lands
 * in the window before it is listed (no kick: the list read empty) is still
 * served.  RED: the base does not park the READ, never serves a waiter, and
 * loses the windowed give (P1).
 */
static void svcsock_rx_region_short_order_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 16);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svcsock_region_txw *s = svcsock_region_txw(test, 1, true);
	struct svcsock_region_txw *k = svcsock_region_txw(test, 1, false);
	struct svcsock_region_txw *j = svcsock_region_txw(test, 2, true);
	struct svcsock_region_txw *j2 = svcsock_region_txw(test, 2, true);
	struct page *held[8];
	struct svc_deferred_req *dr;
	struct rx_loan_tx *ring;

	svcsock_rx_conn_share(test, "16");
	ring = svcsock_region_ring(test, 6);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_wait(&s->w, s->pages), 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_wait(&k->w, k->pages), 0U);

	rx_loan_tx_give(ring);
	svcsock_region_settle();
	/* The park, then s, served; k kicked behind them. */
	KUNIT_EXPECT_FALSE(test,
			   list_empty(&r->fx->svsk->sk_xprt.xpt_deferred));
	KUNIT_EXPECT_EQ(test, s->woken, 1);
	KUNIT_EXPECT_TRUE(test, list_empty(&s->w.node));
	KUNIT_EXPECT_EQ(test, k->woken, 1);
	KUNIT_EXPECT_LT(test, s->order, k->order);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_retry(&k->w, k->pages), 1U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 3U);
	dr = svcsock_region_replay_xid(test, r, 0);
	if (dr) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
		KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
		svc_tcp_rx_region_unconfine(rqstp);
		svcsock_region_free_dr(r, dr);
	}
	ring = rx_loan_tx_make(s->pages, 1, &svcsock_region_ring_ops);
	rx_loan_tx_give(ring);
	ring = rx_loan_tx_make(k->pages, 1, &svcsock_region_ring_ops);
	rx_loan_tx_give(ring);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);

	/* n2: an empty list and pages free: taken, never listed. */
	KUNIT_EXPECT_EQ(test, rx_loan_tx_wait(&j->w, j->pages), 2U);
	KUNIT_EXPECT_TRUE(test, list_empty(&j->w.node));
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_waited());
	rx_loan_tx_give(rx_loan_tx_make(j->pages, 2, &svcsock_region_ring_ops));

	/* P1: the join's take misses; a give lands before it is listed. */
	KUNIT_ASSERT_EQ(test, rx_loan_tx_take_pages(held, 8), 8U);
	rx_loan_kunit_tx_give_in_window(held, 8);
	if (rx_loan_tx_wait(&j2->w, j2->pages) != 2U) {
		rx_loan_kunit_tx_window_finish();
		KUNIT_EXPECT_EQ(test, j2->woken, 1);
	}
	KUNIT_EXPECT_TRUE(test, list_empty(&j2->w.node));
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_waited());
	if (list_empty(&j2->w.node))
		rx_loan_tx_give(rx_loan_tx_make(j2->pages, 2,
						&svcsock_region_ring_ops));
	rx_loan_tx_unwait(&j2->w);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
}

/*
 * Case 5a (code review r1 M1).  A served-type join whose need exceeds a span
 * that shrank after its admission, no page outstanding (so no give will
 * kick a pass): the join clamps to the span as the pass does and takes it,
 * never left the head; with no span left it takes nothing and a pass serves
 * it 0.  RED: the join takes the unclamped need, misses, and stays the head
 * for good, every later READ waiting behind it.
 */
static void svcsock_rx_region_join_shrunk_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 16);
	struct svcsock_region_txw *j = svcsock_region_txw(test, 8, true);
	struct svcsock_region_txw *z = svcsock_region_txw(test, 2, true);
	struct page *held[1];
	unsigned int got;

	(void)r;
	/* One page escapes: gone from the free pages and from the span. */
	KUNIT_ASSERT_EQ(test, rx_loan_tx_take_pages(held, 1), 1U);
	svc_tcp_rx_region_kunit_escape(1);
	got = rx_loan_tx_wait(&j->w, j->pages);
	KUNIT_EXPECT_EQ(test, got, 7U);
	KUNIT_EXPECT_TRUE(test, list_empty(&j->w.node));
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_waited());
	if (got)
		rx_loan_tx_give(rx_loan_tx_make(j->pages, got,
						&svcsock_region_ring_ops));
	rx_loan_tx_unwait(&j->w);

	/* No span left: taken nothing, served 0 by a pass, off the list. */
	svc_tcp_rx_region_kunit_escape(8);
	got = rx_loan_tx_wait(&z->w, z->pages);
	KUNIT_EXPECT_EQ(test, got, 0U);
	KUNIT_EXPECT_EQ(test, z->woken, 1);
	KUNIT_EXPECT_EQ(test, z->w.need, 0U);
	KUNIT_EXPECT_TRUE(test, list_empty(&z->w.node));
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_waited());
	if (got)
		rx_loan_tx_give(rx_loan_tx_make(z->pages, got,
						&svcsock_region_ring_ops));
	rx_loan_tx_unwait(&z->w);
	svc_tcp_rx_region_kunit_escape(0);
	rx_loan_tx_give(rx_loan_tx_make(held, 1, &svcsock_region_ring_ops));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
}

/*
 * Case 7 (design §2.3, guard).  A READ over its budget waits for credit:
 * parked, uncounted as unconfined, no WARNING (the dead over-budget arm is
 * a WARN_ON_ONCE), and its replay after the return is held.  Fails if the
 * READ is served (unconfined or held) without credit, or the WARN fires.
 * Grant rows: rtc attempt (abandoned), head-only and arg-pages (parked).
 * The share-wait row is cases 3 and share_park's; the suite is WARNING-free
 * before this case (any earlier taint fails it).
 */
/* The kernel warned before the suite ran: TAINT_WARN says nothing of it. */
static bool svcsock_rx_tainted_before;

/* No case of the suite has warned so far. */
static void svcsock_rx_expect_no_warning(struct kunit *test)
{
	if (svcsock_rx_tainted_before)
		kunit_info(test, "TAINT_WARN set before the suite: not checked");
	else
		KUNIT_EXPECT_FALSE(test, test_taint(TAINT_WARN));
}

static void svcsock_rx_region_over_budget_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");
	long parked = svcsock_region_stat(test, r, "read_parked");
	struct svc_deferred_req *dr;
	struct ubuf_info *ubuf;
	struct page *pay;

	/* Every earlier case is WARNING-free: an existing taint is a failure. */
	svcsock_rx_expect_no_warning(test);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	svcsock_region_read(test, rqstp, 3);
	ubuf = svcsock_region_send(r, 1);
	/* Row rtc attempt: 3 of the 1 credit left, abandoned (RQ_RTC_MISS). */
	set_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &rqstp->rq_flags));
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	clear_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	clear_bit(RQ_RTC_MISS, &rqstp->rq_flags);
	/* Row head-only: 3 of the 1 credit left, parked. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_parked"),
			parked + 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	svcsock_rx_expect_no_warning(test);
	ubuf->ops->complete(NULL, ubuf, true);
	svc_tcp_rx_region_kunit_flush();
	dr = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_free_dr(r, dr);

	/* Row arg-pages (a WRITE+READ call): parked with its copy, held. */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	svcsock_region_read(test, rqstp, 3);
	ubuf = svcsock_region_send(r, 1);
	pay = svcsock_rx_alloc_page(test);
	KUNIT_ASSERT_NOT_NULL(test, pay);
	rqstp->rq_arg.pages = &pay;
	rqstp->rq_arg.page_base = 0;
	rqstp->rq_arg.page_len = 100;
	rqstp->rq_arg.len = SVCSOCK_REGION_ARGS + 100;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	rqstp->rq_arg.pages = NULL;
	rqstp->rq_arg.page_len = 0;
	rqstp->rq_arg.len = SVCSOCK_REGION_ARGS;
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_parked"),
			parked + 2);
	ubuf->ops->complete(NULL, ubuf, true);
	svc_tcp_rx_region_kunit_flush();
	dr = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, dr->arg_page_len, 100U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_free_dr(r, dr);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	svcsock_rx_expect_no_warning(test);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 4);
}

/*
 * Case 9a (design §2.5, guard).  A head-only call (no arg pages) with a
 * maximum READ and the least reply room pc_read_pages leaves it (the READ
 * and one page more) is admitted whole: not refused or sent outside
 * (`reply-pages`).  Whether the arg-pages clamp (room - 1) applies is not
 * observable: pc_read_pages bounds a head-only READ to pages < room, which
 * room - 1 never cuts, and pages >= room is the reply-pages arm.
 */
static void svcsock_rx_region_head_max_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 8);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");
	struct page **next = rqstp->rq_next_page;

	svcsock_rx_conn_share(test, "16");
	/* A largest READ: 4 payload pages and its alignment page. */
	rqstp->rq_next_page = rqstp->rq_page_end - 6;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 5), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, rqstp->rq_rx_region_count, 5U);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	svc_tcp_rx_region_unconfine(rqstp);
	rqstp->rq_next_page = next;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
}

/*
 * Case 6 (rtc page miss, §2.1a).  An rtc attempt granted credit whose pages
 * are short abandons the call: 0 with RQ_RTC_MISS, credit and share back,
 * uncounted; a thread reruns it.  RED: the base counts it unconfined
 * (why=short) and leaves RQ_RTC_MISS clear.
 */
static void svcsock_rx_region_rtc_miss_pages_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 4, 12);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");
	struct ubuf_info *ubuf;

	svcsock_rx_conn_share(test, "10");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	ubuf = svcsock_region_send(r, 1);
	set_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &rqstp->rq_flags));
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 9);
	KUNIT_EXPECT_EQ(test, atomic_read(&r->fx->svsk->sk_rx_region_inflight),
			3);
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_waited());
	clear_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	clear_bit(RQ_RTC_MISS, &rqstp->rq_flags);
	ubuf->ops->complete(NULL, ubuf, true);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 12);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 4U);
}

/*
 * Case 13 (K-DL, §5).  The partition is one largest READ, all of it in sent
 * replies; three READs all page-wait at once.  Freeing the replies one by
 * one replays each park held, oldest first; with every page held again in a
 * sent reply, a page return still replays the oldest.  RED: the base serves
 * every one unconfined.  One rqstp issues the three READs: each park is a
 * deferral (-EAGAIN, the thread is free), so no thread is blocked.  The
 * one-give-one-head shape (READ = partition) is cases 14 and 15's.
 */
static void svcsock_rx_region_kdl_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 4, 16);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct ubuf_info *a1, *a2, *u;
	struct svc_deferred_req *dr;
	u32 xid;

	svcsock_rx_conn_share(test, "16");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	a1 = svcsock_region_send(r, 1);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	a2 = svcsock_region_send(r, 1);
	/* The whole partition is out before the three admits. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 0U);
	for (xid = 1; xid <= 3; xid++) {
		rqstp->rq_xid = cpu_to_be32(xid);
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 2),
				-EAGAIN);
		clear_bit(RQ_DROPME, &rqstp->rq_flags);
	}
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 6);

	/* Each step runs only if the last replayed (RED on the base). */
	u = NULL;
	a1->ops->complete(NULL, a1, true);
	svcsock_region_settle();
	dr = svcsock_region_replay_xid(test, r, 1);
	if (dr) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
		KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
		u = svcsock_region_send(r, 1);
		svcsock_region_free_dr(r, dr);
	}
	a2->ops->complete(NULL, a2, true);
	svcsock_region_settle();
	a2 = NULL;
	dr = u ? svcsock_region_replay_xid(test, r, 2) : NULL;
	if (dr) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
		KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
		a2 = svcsock_region_send(r, 1);
		svcsock_region_free_dr(r, dr);
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 0U);
	}
	/* Every page is in a sent reply again: a return replays the oldest. */
	if (u) {
		u->ops->complete(NULL, u, true);
		svcsock_region_settle();
	}
	dr = a2 ? svcsock_region_replay_xid(test, r, 3) : NULL;
	if (dr) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
		KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
		svc_tcp_rx_region_unconfine(rqstp);
		svcsock_region_free_dr(r, dr);
	}
	if (a2) {
		a2->ops->complete(NULL, a2, true);
		svcsock_region_settle();
	}
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 4U);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 16);
}

/*
 * Case 14 (dead connections, §2.1b N1).  Three parks wait for pages, each
 * near the span so one give serves one head, on a connection that dies:
 * one give serves every park, each revisited and dropped, in one outer
 * loop; the wake pass is on the stack once.  RED: the base parks
 * none (unconfined).
 */
static void svcsock_rx_region_dead_served_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 4, 12);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct rx_loan_tx *ring;
	unsigned int i;

	svcsock_rx_conn_share(test, "12");
	ring = svcsock_region_ring(test, 4);
	for (i = 0; i < 3; i++) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3),
				-EAGAIN);
		clear_bit(RQ_DROPME, &rqstp->rq_flags);
	}
	KUNIT_EXPECT_TRUE(test, rx_loan_tx_waited());
	set_bit(XPT_DEAD, &r->fx->svsk->sk_xprt.xpt_flags);
	rx_loan_kunit_tx_depth_take();
	rx_loan_tx_give(ring);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_tx_depth_take(), 1U);
	svcsock_region_settle();
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_waited());
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 4U);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 12);
	KUNIT_EXPECT_EQ(test, atomic_read(&r->fx->svsk->sk_rx_region_inflight),
			0);
	KUNIT_EXPECT_TRUE(test, list_empty(&r->fx->svsk->sk_xprt.xpt_deferred));
}

/*
 * Case 15 (head-of-line, §2.1b M2).  A kNFSd park at the head is never
 * replayed (its connection is never dequeued); a kick-type waiter behind it:
 * one give serves the head and kicks the second, which gets its pages.
 * RED: the base parks nothing and the kick-type waiter takes at its join.
 */
static void svcsock_rx_region_head_of_line_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 16);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svcsock_region_txw *k = svcsock_region_txw(test, 2, false);
	struct svc_deferred_req *dr;
	struct rx_loan_tx *ring;
	unsigned int got, got2;

	svcsock_rx_conn_share(test, "16");
	ring = svcsock_region_ring(test, 6);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	got = rx_loan_tx_wait(&k->w, k->pages);
	KUNIT_EXPECT_EQ(test, got, 0U);
	rx_loan_tx_give(ring);
	svcsock_region_settle();
	KUNIT_EXPECT_EQ(test, k->woken, 1);
	got2 = rx_loan_tx_retry(&k->w, k->pages);
	KUNIT_EXPECT_EQ(test, got2, 2U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 3U);
	if (got || got2)
		rx_loan_tx_give(rx_loan_tx_make(k->pages, 2,
						&svcsock_region_ring_ops));
	/* The head, served but never replayed, is dropped at the end. */
	if (!list_empty(&r->fx->svsk->sk_xprt.xpt_deferred)) {
		dr = svcsock_region_replay(test, r);
		svcsock_region_free_dr(r, dr);
	}
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), 16);
}

/*
 * Per-CPU credit stocks.  The cases pin themselves to the CPU they run on,
 * so the stock they fill is the one they take from.
 */
static int svcsock_rx_stock_pin(struct kunit *test)
{
	int cpu = raw_smp_processor_id();

	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(cpu)),
			0);
	return raw_smp_processor_id();
}

/* Another online CPU than @cpu, or -1 with only one. */
static int svcsock_rx_stock_other(int cpu)
{
	unsigned int other = cpumask_any_but(cpu_online_mask, cpu);

	return other < nr_cpu_ids ? (int)other : -1;
}

static long svcsock_rx_stock(struct svc_tcp_rx_budget *c,
			     enum svc_tcp_rx_kunit_stock_op op, long n)
{
	return svc_tcp_rx_budget_kunit_stock(c, op, n);
}

/* On another CPU: release the reply @rqstp holds. */
static long svcsock_rx_unconfine_fn(void *rqstp)
{
	svc_tcp_rx_region_unconfine(rqstp);
	return 0;
}

/*
 * Port of the old stock case, on the budget READs on the fixture's
 * transport draw on: a refill stocks a batch; takes and puts move credit
 * without the lock; a put beyond 64 spills all but a batch.  The first
 * waiter's drain returns every stock and stops stocking, so a READ takes
 * the budget's ordered path, and its return with nobody waiting turns
 * stocking back on.  The budget's credit (stocked included) never changes.
 */
static void svcsock_rx_credit_stock_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 256);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svc_tcp_rx_budget *c;
	long full, v[8];
	int cpu, other;

	cpu = svcsock_rx_stock_pin(test);
	c = svc_tcp_rx_region_kunit_budget(r->fx->svsk, SVC_TCP_RX_STATS_READ);
	/* The first READ applies the configuration. */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 1), 0);
	svc_tcp_rx_region_unconfine(rqstp);
	full = svcsock_region_credit(test, r);
	KUNIT_ASSERT_EQ(test, full, 256);
	/* Start from empty stocks with stocking on. */
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_DRAIN, 0);
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_APPLY, 0);
	KUNIT_ASSERT_FALSE(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_CONTENDED, 0));

	v[0] = svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0);
	v[1] = svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_FILL, 0);
	v[2] = svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_TAKE, 20);
	v[3] = svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_TAKE, 20);
	v[4] = svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_PUT, 20);
	/* 60 held while refills top the stock up: returning them spills. */
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_TAKE, 30);
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_FILL, 0);
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_TAKE, 30);
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_FILL, 0);
	v[5] = svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0);
	v[6] = svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_PUT, 60);
	v[7] = svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0);
	KUNIT_EXPECT_EQ(test, v[0], 0L);
	KUNIT_EXPECT_EQ(test, v[1], 32L);	/* a batch */
	KUNIT_EXPECT_EQ(test, v[2], 1L);
	KUNIT_EXPECT_EQ(test, v[3], 0L);	/* 12 left */
	KUNIT_EXPECT_EQ(test, v[4], 0L);	/* back to 32, no spill */
	KUNIT_EXPECT_EQ(test, v[5], 36L);	/* 2 + 32, less 30, + 32 */
	KUNIT_EXPECT_EQ(test, v[6], 64L);	/* 96 spills all but a batch */
	KUNIT_EXPECT_EQ(test, v[7], 32L);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), full);

	/* The first waiter's drain: every stock back, stocking off. */
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_DRAIN, 0);
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 0L);
	KUNIT_EXPECT_TRUE(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_CONTENDED, 0));
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_FILL, 0), 0L);
	KUNIT_EXPECT_FALSE(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_TAKE, 1));
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), full);

	/* A READ takes the ordered path; its return, nobody waiting, ends it. */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 1), 0);
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 0L);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 1);
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_FALSE(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_CONTENDED, 0));
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), full);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);

	/* A READ from the stock: lockless, counted, and its credit back. */
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_FILL, 0);
	v[0] = svcsock_region_stat(test, r, "read_admitted");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 30L);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 1);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_admitted"),
			v[0] + 1);
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 32L);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), full);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);

	/*
	 * The reply carries the granting CPU: released on another, its
	 * credit refills this CPU's stock, so all 32 can be taken here.
	 */
	other = svcsock_rx_stock_other(cpu);
	if (other < 0)
		return;	/* one CPU: no release elsewhere */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 2), 0);
	work_on_cpu(other, svcsock_rx_unconfine_fn, rqstp);
	KUNIT_EXPECT_TRUE(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_TAKE, 32));
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_PUT, 32);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_credit(test, r), full);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
}

static struct svc_tcp_rx_budget *svcsock_rx_stock_init_budget(void)
{
	return svc_tcp_rx_region_kunit_budget(NULL, SVC_TCP_RX_STATS_INIT);
}

/*
 * A receive record admitted from a stock is off the in-flight list but
 * counted in the inflight and admitted stats.  A charge beyond its stock
 * links it as the youngest record.  While a stocked record holds credit no
 * other record is the oldest, so the reserve is refused to a newer one
 * until it returns.  An orphaned stocked record keeps its credit spent and
 * leaves the in-flight list intact.
 */
static void svcsock_rx_credit_stock_record_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *big = svcsock_rx_alloc_state(test, 300);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sb = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sc = svcsock_rx_credit_sock_forget(test);
	const u32 len = 10 * PAGE_SIZE;		/* costs 11 */
	struct svc_tcp_rx_budget *c;
	long admitted, orphaned;

	/*
	 * It orphans a record of the initial namespace's budget: under a
	 * carved region that credit stays spent in the live consumer's share.
	 */
	if (page_pool_rx_region_exists())
		kunit_skip(test, "a region is carved already");
	KUNIT_ASSERT_NOT_NULL(test, a);
	KUNIT_ASSERT_NOT_NULL(test, b);
	KUNIT_ASSERT_NOT_NULL(test, big);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svcsock_rx_stock_pin(test);
	svc_tcp_rx_budget_kunit_configure(256, 16, 100);
	c = svcsock_rx_stock_init_budget();
	KUNIT_ASSERT_NOT_NULL(test, c);
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_APPLY, 0);
	admitted = svcsock_budget_stat(test, c, "admitted");

	/* Stocking off: b is admitted in order, onto the in-flight list. */
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_DRAIN, 0);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_EXPECT_FALSE(test, b->cr.stocked);
	KUNIT_EXPECT_GT(test, b->cr.ticket, 0ULL);

	/* Its admission turned stocking back on: a comes from the stock. */
	KUNIT_ASSERT_EQ(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_FILL, 0), 32L);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_TRUE(test, a->cr.stocked);
	KUNIT_EXPECT_TRUE(test, a->cr.linked);
	KUNIT_EXPECT_EQ(test, a->cr.credit, 11U);
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 21L);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "inflight"), 2);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "admitted"),
			admitted + 2);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "avail"),
			256 - 16 - 22);

	/* A charge the stock still covers stays lockless. */
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_credit_charge(sa, a, 20));
	KUNIT_EXPECT_TRUE(test, a->cr.stocked);
	KUNIT_EXPECT_EQ(test, a->cr.credit, 20U);
	/* Beyond it: an ordinary record, the youngest. */
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_credit_charge(sa, a, 50));
	KUNIT_EXPECT_FALSE(test, a->cr.stocked);
	KUNIT_EXPECT_TRUE(test, a->cr.linked);
	KUNIT_EXPECT_EQ(test, a->cr.credit, 50U);
	KUNIT_EXPECT_GT(test, a->cr.ticket, b->cr.ticket);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "inflight"), 2);
	svc_tcp_rx_credit_release(a);
	svc_tcp_rx_credit_release(b);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "avail") +
			svcsock_budget_stat(test, c, "reserve"), 256);

	/*
	 * A stocked record holds credit and the list is empty: a newer record
	 * that avail does not cover is not the oldest and gets no reserve.
	 */
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_FILL, 0);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_ASSERT_TRUE(test, a->cr.stocked);
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_credit_admit(sc, big,
							 250 * PAGE_SIZE));
	KUNIT_EXPECT_FALSE(test, list_empty(&sc->sk_rx_wait.node));
	/* The waiter drained every stock and turned stocking off. */
	KUNIT_EXPECT_TRUE(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_CONTENDED, 0));
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 0L);
	/* Once it returns, the waiter is the oldest and starts on the reserve. */
	svc_tcp_rx_credit_release(a);
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_credit_admit(sc, big,
							250 * PAGE_SIZE));
	KUNIT_EXPECT_TRUE(test, big->cr.linked);
	KUNIT_EXPECT_GT(test, big->cr.reserve, 0U);
	KUNIT_EXPECT_TRUE(test, list_empty(&sc->sk_rx_wait.node));
	svc_tcp_rx_credit_release(big);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "avail") +
			svcsock_budget_stat(test, c, "reserve"), 256);

	/* An orphaned stocked record: credit kept spent, list untouched. */
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_APPLY, 0);
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_FILL, 0);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_ASSERT_TRUE(test, b->cr.stocked);
	orphaned = svcsock_budget_stat(test, c, "orphaned");
	b->lt.refs_acquired = 1;
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_release_refs(b), -EINVAL);
	}
	b->lt.refs_acquired = 0;
	KUNIT_EXPECT_FALSE(test, b->cr.linked);
	KUNIT_EXPECT_FALSE(test, b->cr.stocked);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "orphaned"),
			orphaned + 11);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "avail") +
			svcsock_budget_stat(test, c, "reserve") + 11, 256);
	/* The list is intact: an ordinary record still links and returns. */
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_DRAIN, 0);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_FALSE(test, a->cr.stocked);
	svc_tcp_rx_credit_release(a);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "inflight"), 0);
}

/*
 * 7.3 port of the stocks: the cost estimate is learned, not a fixed factor.
 * Until RX_LOAN_COST_WARMUP records have ended on the locked path no
 * record takes stocked credit, even where the stock would cover it.  Once
 * warm, a record released to its stock without the lock leaves its sample
 * on the CPU, and the next refill folds it in under the lock.
 */
static void svcsock_rx_credit_stock_learn_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	const u32 len = 10 * PAGE_SIZE;
	struct svc_tcp_rx_budget *c;
	unsigned int i;
	long whole;

	KUNIT_ASSERT_NOT_NULL(test, a);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svcsock_rx_stock_pin(test);
	svc_tcp_rx_budget_kunit_configure(256, 16, 0);	/* learned cost */
	c = svcsock_rx_stock_init_budget();
	KUNIT_ASSERT_NOT_NULL(test, c);
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_APPLY, 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_cost_factor(), 0U);
	/*
	 * Credit orphaned by earlier cases stays spent (credit_orphan), so
	 * the budget need not be whole here: what is must be kept.
	 */
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "inflight"), 0);
	whole = svcsock_budget_stat(test, c, "avail") +
		svcsock_budget_stat(test, c, "reserve");

	/* Each record held 11 region pages for 10 pages: sample 100. */
	for (i = 0; i < RX_LOAN_COST_WARMUP; i++) {
		svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_FILL, 0);
		KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
		KUNIT_EXPECT_FALSE(test, a->cr.stocked);
		a->fixed_bytes = 0;
		a->lt.body_bytes = len;
		a->lt.region_count = 11;
		svc_tcp_rx_credit_release(a);
		a->lt.region_count = 0;
	}
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_cost_factor(), 100U);

	/* Warm: the stock covers the learned cost, 10 + 1. */
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_FILL, 0);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_TRUE(test, a->cr.stocked);
	KUNIT_EXPECT_EQ(test, a->cr.credit, 11U);
	/* It held 31 pages: sample 300, kept on this CPU, not yet learned. */
	a->fixed_bytes = 0;
	a->lt.body_bytes = len;
	a->lt.region_count = 31;
	svc_tcp_rx_credit_release(a);
	a->lt.region_count = 0;
	/*
	 * Admission still charges 100 (it reads the estimate as last folded,
	 * svc_tcp_rx_credit_cost()); svc_tcp_rx_budget_cost_factor() would
	 * fold first, so ask admission and the stats line instead.
	 */
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "cost_factor"), 100);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_TRUE(test, a->cr.stocked);
	KUNIT_EXPECT_EQ(test, a->cr.credit, 11U);
	svc_tcp_rx_credit_release(a);		/* no region page: no sample */
	/* The refill takes the lock and folds it in: now 30 + 1. */
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_FILL, 0);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "cost_factor"), 300);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_cost_factor(), 300U);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_EXPECT_TRUE(test, a->cr.stocked);
	KUNIT_EXPECT_EQ(test, a->cr.credit, 31U);
	svc_tcp_rx_credit_release(a);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "inflight"), 0);
	/*
	 * Nothing is lost: the line's avail already counts what is stocked
	 * (svc_tcp_rx_budget_format()), so with nothing in flight it and the
	 * reserve make up what they did before the first record, stocked
	 * credit included once.
	 */
	KUNIT_EXPECT_GT(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 0L);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "avail") +
			svcsock_budget_stat(test, c, "reserve"), whole);
}

/*
 * A record admitted from a stock bounces: what it does not lend goes back
 * to the stock without the lock, the lent unit is counted in "lent" and the
 * record stays counted in flight until bounce_done returns the unit to the
 * stock.  The budget's credit (stocked included) never changes.
 */
static void svcsock_rx_bounce_stocked_test(struct kunit *test)
{
	enum { BODY_LEN = 7 * XDR_UNIT + 300, OFFSET = 8, LEN = 200, ALIGN = 512 };
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svc_tcp_rx_budget *c;
	struct bio_vec out[4];
	struct xdr_buf payload;
	unsigned int refs;
	long avail;
	int n;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svcsock_rx_stock_pin(test);
	svc_tcp_rx_budget_kunit_configure(256, 16, 100);
	svcsock_rx_region_fixture(test, 0);
	svcsock_rx_publish_loan(test, fixture, record, BODY_LEN, &refs);
	c = svcsock_rx_stock_init_budget();
	KUNIT_ASSERT_NOT_NULL(test, c);
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_APPLY, 0);
	KUNIT_ASSERT_EQ(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_FILL, 0), 32L);
	avail = svcsock_rx_budget_stat(c, "avail");
	KUNIT_ASSERT_PTR_EQ(test, svcsock_rx_bounce_admit(test, fixture,
							  sizeof(record)), c);
	KUNIT_ASSERT_TRUE(test, state->cr.stocked);
	KUNIT_ASSERT_EQ(test, state->cr.credit, 2U);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), avail - 2);

	svcsock_rx_payload_view(&payload, state, OFFSET, LEN);
	n = svc_tcp_rx_bounce(fixture->svsk, fixture->rqstp, &payload, ALIGN,
			      512, out, ARRAY_SIZE(out));
	KUNIT_ASSERT_EQ(test, n, 1);
	KUNIT_EXPECT_TRUE(test, state->bounce_stocked);
	KUNIT_EXPECT_EQ(test, state->bounce_credit, 1U);
	KUNIT_EXPECT_FALSE(test, state->cr.linked);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), avail - 1);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "lent"), 1L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "inflight"), 1L);
	/* Not lent from the lock's side: the stock got the rest back. */
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 31L);

	svc_tcp_rx_bounce_done(fixture->rqstp, out, n);
	KUNIT_EXPECT_FALSE(test, state->bounce_stocked);
	KUNIT_EXPECT_EQ(test, state->bounce_pages, 0U);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"), avail);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "lent"), 0L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "inflight"), 0L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 32L);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
}

/*
 * R1: a live change with stocked holders in flight drains the stocks and
 * moves avail by the change rather than resetting it, so once every holder
 * returns, avail plus the reserve is exactly the new budget.
 */
static void svcsock_rx_credit_stock_live_change_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_state *b = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	struct svc_sock *sb = svcsock_rx_credit_sock_forget(test);
	const u32 len = 10 * PAGE_SIZE;		/* costs 11 */
	struct svc_tcp_rx_budget *c;

	KUNIT_ASSERT_NOT_NULL(test, a);
	KUNIT_ASSERT_NOT_NULL(test, b);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svcsock_rx_stock_pin(test);
	svc_tcp_rx_budget_kunit_configure(256, 8, 100);
	c = svcsock_rx_stock_init_budget();
	KUNIT_ASSERT_NOT_NULL(test, c);
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_APPLY, 0);
	KUNIT_ASSERT_EQ(test, svcsock_rx_stock(c,
				SVC_TCP_RX_KUNIT_STOCK_FILL, 0), 32L);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sb, b, len));
	KUNIT_ASSERT_TRUE(test, a->cr.stocked && b->cr.stocked);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "avail"), 248 - 22);

	/* Up by 44 with stocked holders only: a delta, not a reset. */
	svc_tcp_rx_budget_kunit_configure(300, 8, 100);
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_APPLY, 0);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "budget"), 300);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "avail"), 292 - 22);
	svc_tcp_rx_credit_release(a);
	/* Down by 100 with one left, its reserve moved too. */
	svc_tcp_rx_budget_kunit_configure(200, 4, 100);
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_APPLY, 0);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "avail"), 196 - 11);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "reserve"), 4);
	svc_tcp_rx_credit_release(b);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "inflight"), 0);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "avail") +
			svcsock_budget_stat(test, c, "reserve"), 200);
	/* With nothing in flight a change resets: still exactly the budget. */
	svc_tcp_rx_budget_kunit_configure(256, 0, 100);
	svcsock_rx_stock(c, SVC_TCP_RX_KUNIT_STOCK_APPLY, 0);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, c, "avail"), 256);
}

struct svcsock_rx_stock_put {
	struct svc_tcp_rx_budget *c;
	struct svc_tcp_rx_state *state;
	long n;
};

/* On another CPU: release a record, or put @n pages to @c's stock there. */
static long svcsock_rx_stock_put_fn(void *data)
{
	struct svcsock_rx_stock_put *p = data;

	if (p->state)
		svc_tcp_rx_credit_release(p->state);
	else
		svc_tcp_rx_budget_kunit_stock(p->c, SVC_TCP_RX_KUNIT_STOCK_PUT,
					      p->n);
	return 0;
}

static void svcsock_rx_stock_free(void *c)
{
	svc_tcp_rx_budget_kunit_free(c);
}

/*
 * Each budget stocks separately, and credit goes back to the budget it
 * came from even when it returns on another CPU.  A namespace budget's
 * teardown (net_exit's) finds no stocked holder and warns nothing.
 */
static void svcsock_rx_credit_stock_netns_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);
	const u32 len = 10 * PAGE_SIZE;		/* costs 11 */
	struct svc_tcp_rx_budget *ci, *cd, *cx;
	struct svcsock_rx_stock_put put = {};
	long avail_i, avail_d;
	int cpu, other;

	KUNIT_ASSERT_NOT_NULL(test, a);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	cpu = svcsock_rx_stock_pin(test);
	other = svcsock_rx_stock_other(cpu);
	svc_tcp_rx_budget_kunit_configure(256, 0, 100);
	svc_tcp_rx_budget_kunit_default(256, 0);
	ci = svcsock_rx_stock_init_budget();
	cd = svc_tcp_rx_region_kunit_budget(NULL, SVC_TCP_RX_STATS_DEFAULT);
	KUNIT_ASSERT_NOT_NULL(test, ci);
	svcsock_rx_stock(ci, SVC_TCP_RX_KUNIT_STOCK_APPLY, 0);
	svcsock_rx_stock(cd, SVC_TCP_RX_KUNIT_STOCK_APPLY, 0);
	KUNIT_ASSERT_EQ(test, svcsock_rx_stock(ci,
				SVC_TCP_RX_KUNIT_STOCK_FILL, 0), 32L);
	KUNIT_ASSERT_EQ(test, svcsock_rx_stock(cd,
				SVC_TCP_RX_KUNIT_STOCK_FILL, 0), 32L);
	avail_i = svcsock_budget_stat(test, ci, "avail");
	avail_d = svcsock_budget_stat(test, cd, "avail");

	/* The record draws on its namespace's stock only. */
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, len));
	KUNIT_ASSERT_TRUE(test, a->cr.stocked);
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(ci,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 21L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(cd,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 32L);

	/* Released on another CPU: back to that CPU's stock of the same budget. */
	if (other >= 0) {
		put.state = a;
		work_on_cpu(other, svcsock_rx_stock_put_fn, &put);
	} else {
		svc_tcp_rx_credit_release(a);
		kunit_mark_skipped(test, "one CPU: no release elsewhere");
	}
	KUNIT_EXPECT_FALSE(test, a->cr.linked);
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(ci,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 32L);
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(cd,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 32L);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, ci, "avail"), avail_i);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, cd, "avail"), avail_d);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, ci, "inflight"), 0);

	/* A namespace's budget, stocked on two CPUs, then torn down. */
	cx = svc_tcp_rx_budget_kunit_alloc();
	KUNIT_ASSERT_NOT_NULL(test, cx);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_stock_free, cx), 0);
	svcsock_rx_stock(cx, SVC_TCP_RX_KUNIT_STOCK_APPLY, 0);
	KUNIT_ASSERT_EQ(test, svcsock_rx_stock(cx,
				SVC_TCP_RX_KUNIT_STOCK_FILL, 0), 32L);
	KUNIT_ASSERT_TRUE(test, svcsock_rx_stock(cx,
				SVC_TCP_RX_KUNIT_STOCK_TAKE, 20));
	put.c = cx;
	put.state = NULL;
	put.n = 20;
	if (other >= 0)
		work_on_cpu(other, svcsock_rx_stock_put_fn, &put);
	else
		svcsock_rx_stock_put_fn(&put);
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(cx,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 32L);
	KUNIT_EXPECT_EQ(test, svcsock_budget_stat(test, cx, "avail"), 256);
	KUNIT_EXPECT_EQ(test, svcsock_rx_stock(ci,
				SVC_TCP_RX_KUNIT_STOCK_STOCKED, 0), 32L);
	kunit_warning_suppress(test) {
		kunit_release_action(test, svcsock_rx_stock_free, cx);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
}

#define SVCSOCK_RX_CONSUMER_GRANTS	16

/*
 * The server and a second consumer (a stand-in for nvmet-tcp's port) take
 * exact grants from the read pool in turn until both are refused: the
 * region's outstanding total never passes the region, and neither holds
 * more than its share beyond one oldest-record overrun.
 */
static void svcsock_rx_second_consumer_test(struct kunit *test)
{
	struct rx_loan_waiter *ws, *wo;
	struct rx_loan_consumer *rc, *other;
	struct svc_tcp_rx_budget *c;
	const long region = 64, step = 4;
	long out_s, out_o, share;
	int ns = 0, no = 0, i;
	bool more_s = true, more_o = true;

	/*
	 * It restarts and then unregisters the initial namespace's consumer,
	 * and counts what that consumer holds against the share: it must not
	 * touch a live server's.
	 */
	svcsock_rx_skip_live_consumer(test);
	ws = kunit_kcalloc(test, SVCSOCK_RX_CONSUMER_GRANTS, sizeof(*ws), GFP_KERNEL);
	wo = kunit_kcalloc(test, SVCSOCK_RX_CONSUMER_GRANTS, sizeof(*wo), GFP_KERNEL);
	other = kunit_kzalloc(test, sizeof(*other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ws);
	KUNIT_ASSERT_NOT_NULL(test, wo);
	KUNIT_ASSERT_NOT_NULL(test, other);
	svc_tcp_rx_budget_kunit_region(region, region / 2);
	c = svc_tcp_rx_budget_kunit_read();
	KUNIT_ASSERT_NOT_NULL(test, c);
	rc = svcsock_rx_own_consumer(test, 1, PAGE_SIZE);
	KUNIT_ASSERT_EQ(test, rx_loan_consumer_register(other, rx_loan_net(&init_net),
							"standin", 0), 0);
	share = rx_loan_consumer_share(rc);
	KUNIT_EXPECT_EQ(test, (long)rx_loan_consumer_share(other), share);

	for (i = 0; i < SVCSOCK_RX_CONSUMER_GRANTS && (more_s || more_o); i++) {
		if (more_s) {
			more_s = !svc_tcp_rx_budget_kunit_grant(c, rc, &ws[ns], step);
			ns += more_s;
		}
		if (more_o) {
			more_o = !svc_tcp_rx_budget_kunit_grant(c, other, &wo[no], step);
			no += more_o;
		}
		KUNIT_EXPECT_LE(test, rx_loan_region_out(), region);
	}
	out_s = rx_loan_consumer_out(rc, true) + rx_loan_consumer_out(rc, false);
	out_o = rx_loan_consumer_out(other, true) +
		rx_loan_consumer_out(other, false);
	KUNIT_EXPECT_GT(test, ns, 0);
	KUNIT_EXPECT_GT(test, no, 0);
	KUNIT_EXPECT_LE(test, out_s + out_o, region);
	KUNIT_EXPECT_LE(test, out_s, share +
			(atomic_long_read(&rc->overrun_share) ? step : 0));
	KUNIT_EXPECT_LE(test, out_o, share +
			(atomic_long_read(&other->overrun_share) ? step : 0));

	while (ns--)
		svc_tcp_rx_budget_kunit_grant_return(c, &ws[ns]);
	while (no--)
		svc_tcp_rx_budget_kunit_grant_return(c, &wo[no]);
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_out(rc, true), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_out(other, true), 0L);
	rx_loan_consumer_unregister(other);
	rx_loan_consumer_destroy(other);
	rx_loan_consumer_unregister(rc);
}

/*
 * The large-server shape's floor, @threads of 1 MiB payloads: four records per
 * thread, each of the payload's pages and its alignment page.
 */
static unsigned long svcsock_rx_m8a_floor(unsigned long threads)
{
	return threads * 4 * ((SZ_1M >> PAGE_SHIFT) + 1);
}

/*
 * kNFSd's floor is four records of the largest payload, each with its
 * alignment page, per thread; the large-server shape (192 threads, 1 MiB) asks
 * 197376 pages on 4 KiB pages (49920 on 16 KiB, 13056 on 64 KiB), which
 * the region rounds to 262144 (65536, 16384).
 */
static void svcsock_rx_default_sizing_test(struct kunit *test)
{
	unsigned long floor = svc_tcp_rx_consumer_floor(192, 1U << 20);

	KUNIT_EXPECT_EQ(test, svc_tcp_rx_consumer_floor(0, 1U << 20), 0UL);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_consumer_floor(1, PAGE_SIZE),
			8UL);
	KUNIT_EXPECT_EQ(test, floor, svcsock_rx_m8a_floor(192));
	if (PAGE_SIZE == SZ_4K) {
		KUNIT_EXPECT_EQ(test, floor, 197376UL);
		KUNIT_EXPECT_EQ(test, roundup_pow_of_two(floor), 262144UL);
	}
	/* The region is that floor rounded up to a power of two. */
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_size_for(0, floor,
								 1UL << 30),
			roundup_pow_of_two(floor));
}

/*
 * The large-server shape, with the floor set after registration: nfsd registers as
 * it starts, before its threads, so registering asks nothing of the
 * region and carves nothing; the threads set the floor, and the region
 * carved then (at the first connection, READ or NIC pool) is its floor
 * rounded up to a power of two (262144 pages on 4 KiB pages, 65536 on
 * 16 KiB, 16384 on 64 KiB) for the write partition, plus as much again
 * for the read split: nfsd's READ floor is its region floor.
 */
static void svcsock_rx_floor_follows_threads_test(struct kunit *test)
{
	const unsigned long ram = 1UL << 30;	/* pages: no RAM cap */
	const unsigned long f = svcsock_rx_m8a_floor(192);
	struct rx_loan_consumer *rc;
	unsigned long base, m8a, nr_read;

	m8a = page_pool_rx_region_kunit_split_for(0, f, f, ram, &nr_read);
	KUNIT_EXPECT_EQ(test, nr_read, roundup_pow_of_two(f));
	KUNIT_EXPECT_EQ(test, m8a, 2 * roundup_pow_of_two(f));
	svcsock_rx_skip_live_consumer(test);
	rc = svcsock_rx_own_consumer(test, 0, 1U << 20);
	base = page_pool_rx_region_kunit_carve_size(ram);
	if (base != page_pool_rx_region_kunit_size_for(0, 0, ram))
		kunit_skip(test, "other receive demand is registered");
	KUNIT_EXPECT_TRUE(test, rc->registered);
	KUNIT_EXPECT_FALSE(test, page_pool_rx_region_exists());

	svc_tcp_rx_kunit_threads(192, 1U << 20);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_carve_size(ram), m8a);
	KUNIT_EXPECT_FALSE(test, page_pool_rx_region_exists());

	svc_tcp_rx_kunit_threads(0, 1U << 20);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_carve_size(ram), base);
	rx_loan_consumer_unregister(rc);
}

/*
 * A pooled server's threads, each recording the region a carve would make
 * as it starts, as the first accept of the first thread to run would.
 */
#define SVCSOCK_RX_DSR_MAX	64

static struct {
	atomic_t	started;
	int		fail_at;	/* the start that fails, or -1 */
	unsigned long	seen[SVCSOCK_RX_DSR_MAX];
} svcsock_rx_dsr;

static int svcsock_rx_dsr_thread(void *data)
{
	struct svc_rqst *rqstp = data;
	int n = atomic_fetch_inc(&svcsock_rx_dsr.started);

	if (n < SVCSOCK_RX_DSR_MAX)
		svcsock_rx_dsr.seen[n] =
			page_pool_rx_region_kunit_carve_size(1UL << 30);
	svc_thread_init_status(rqstp, n == svcsock_rx_dsr.fail_at ? -EIO : 0);
	while (!svc_thread_should_stop(rqstp))
		msleep(1);
	svc_exit_thread(rqstp);
	return 0;
}

struct svcsock_rx_dsr_env {
	struct svc_serv	*serv;
	char		mode[16];
};

static void svcsock_rx_dsr_free(void *data)
{
	struct svcsock_rx_dsr_env *env = data;

	svc_set_num_threads(env->serv, 0, 0);
	svc_destroy(&env->serv);
	sunrpc_set_pool_mode(env->mode);
}

/*
 * A pooled server of at least two pools, bound to the initial namespace's
 * consumer with no threads, and the region's carve size with no demand.
 */
static struct svc_serv *svcsock_rx_dsr_serv(struct kunit *test,
					    unsigned long *base)
{
	const unsigned long ram = 1UL << 30;
	struct svcsock_rx_dsr_env *env;

	svcsock_rx_skip_live_consumer(test);
	env = kunit_kzalloc(test, sizeof(*env), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);
	sunrpc_get_pool_mode(env->mode, sizeof(env->mode));
	if (sunrpc_set_pool_mode("percpu"))
		kunit_skip(test, "the pool mode is held");
	env->serv = svc_create_pooled(&svcsock_rx_test_program, 1,
				      NULL, &init_net, SZ_1M, svcsock_rx_dsr_thread);
	if (!env->serv) {
		sunrpc_set_pool_mode(env->mode);
		kunit_skip(test, "no pooled server");
	}
	if (kunit_add_action_or_reset(test, svcsock_rx_dsr_free, env))
		kunit_skip(test, "no cleanup");
	if (svc_serv_nrpools(env->serv) < 2)
		kunit_skip(test, "one pool: needs two cpus");
	svcsock_rx_own_consumer(test, 0, SZ_1M);
	svc_tcp_rx_consumer_start(&init_net, env->serv);
	*base = page_pool_rx_region_kunit_carve_size(ram);
	if (*base != page_pool_rx_region_kunit_size_for(0, 0, ram))
		kunit_skip(test, "other receive demand is registered");
	atomic_set(&svcsock_rx_dsr.started, 0);
	svcsock_rx_dsr.fail_at = -1;
	return env->serv;
}

/* The region a carve makes for @threads of @serv. */
static unsigned long svcsock_rx_dsr_size(struct svc_serv *serv,
					 unsigned long threads)
{
	unsigned long f = svc_tcp_rx_consumer_floor(threads,
						    serv->sv_max_payload);
	unsigned long nr_read;

	return page_pool_rx_region_kunit_split_for(0, f, f, 1UL << 30,
						   &nr_read);
}

/*
 * The first accept can come from the first thread started, while the pools
 * after its are still to be set: the region is carved for every thread the
 * call sets, not for the pools set so far.
 */
static void svcsock_rx_carve_at_configured_threads_test(struct kunit *test)
{
	unsigned long base, want;
	struct svc_serv *serv;
	unsigned int total, n, checked;

	serv = svcsock_rx_dsr_serv(test, &base);
	total = 4 * svc_serv_nrpools(serv);
	want = svcsock_rx_dsr_size(serv, total);
	KUNIT_ASSERT_NE(test, want, svcsock_rx_dsr_size(serv, total / 2));

	KUNIT_ASSERT_EQ(test, svc_set_num_threads(serv, 0, total), 0);
	KUNIT_ASSERT_EQ(test, atomic_read(&svcsock_rx_dsr.started), (int)total);
	/* The threads record only the first SVCSOCK_RX_DSR_MAX starts. */
	checked = min_t(unsigned int, total, ARRAY_SIZE(svcsock_rx_dsr.seen));
	for (n = 0; n < checked; n++)
		KUNIT_EXPECT_EQ_MSG(test, svcsock_rx_dsr.seen[n], want,
				    "thread %u", n);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_carve_size(1UL << 30),
			want);
}

/*
 * nfsd_set_nrthreads() with several counts: the same entry publishes the
 * per-pool counts before any pool starts, then each pool is set in turn.
 * The counts are uneven, so a pool whose maximum is published after a
 * thread started would carve a smaller region.
 */
static void svcsock_rx_dsr_per_pool_test(struct kunit *test)
{
	unsigned long base, want;
	struct svc_serv *serv;
	unsigned int nrpools, total = 0, n, i;
	int counts[8];

	serv = svcsock_rx_dsr_serv(test, &base);
	nrpools = min_t(unsigned int, svc_serv_nrpools(serv),
			ARRAY_SIZE(counts));
	for (i = 0; i < nrpools; i++) {
		counts[i] = i + 2;
		total += counts[i];
	}
	want = svcsock_rx_dsr_size(serv, total);
	KUNIT_ASSERT_NE(test, want, svcsock_rx_dsr_size(serv, counts[0]));

	svc_pools_publish_threads(serv, 0, counts, nrpools, false);
	for (i = 0; i < nrpools; i++)
		KUNIT_EXPECT_EQ_MSG(test, serv->sv_pools[i].sp_nrthrmax,
				    (unsigned int)counts[i], "pool %u", i);
	for (i = 0; i < nrpools; i++)
		KUNIT_ASSERT_EQ(test, svc_set_pool_threads(serv,
					&serv->sv_pools[i], 0, counts[i]), 0);
	KUNIT_ASSERT_EQ(test, atomic_read(&svcsock_rx_dsr.started), (int)total);
	for (n = 0; n < total; n++)
		KUNIT_EXPECT_EQ_MSG(test, svcsock_rx_dsr.seen[n], want,
				    "thread %u", n);
}

/*
 * Threads already run: lowering publishes the smaller ranges and stops to
 * them, raising publishes the larger ranges and starts the missing threads
 * of each pool (a start from a non-zero count), and a minimum is shared one
 * per pool.
 */
static void svcsock_rx_dsr_raise_lower_test(struct kunit *test)
{
	unsigned long base;
	struct svc_serv *serv;
	unsigned int nrpools, total, i, sum;
	int started;

	serv = svcsock_rx_dsr_serv(test, &base);
	nrpools = svc_serv_nrpools(serv);
	total = 4 * nrpools;

	KUNIT_ASSERT_EQ(test, svc_set_num_threads(serv, 0, total), 0);
	KUNIT_ASSERT_EQ(test, svc_set_num_threads(serv, 0, total / 2), 0);
	for (i = 0, sum = 0; i < nrpools; i++) {
		struct svc_pool *pool = &serv->sv_pools[i];

		KUNIT_EXPECT_EQ_MSG(test, pool->sp_nrthrmax, pool->sp_nrthreads,
				    "lowered, pool %u", i);
		sum += pool->sp_nrthreads;
	}
	KUNIT_EXPECT_EQ(test, sum, total / 2);

	/* raise: each pool runs 2 and starts 2 more */
	started = atomic_read(&svcsock_rx_dsr.started);
	KUNIT_ASSERT_EQ(test, svc_set_num_threads(serv, 0, total), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&svcsock_rx_dsr.started) - started,
			(int)(total / 2));
	for (i = 0, sum = 0; i < nrpools; i++) {
		struct svc_pool *pool = &serv->sv_pools[i];

		KUNIT_EXPECT_EQ_MSG(test, pool->sp_nrthrmax, 4U, "pool %u", i);
		KUNIT_EXPECT_EQ_MSG(test, pool->sp_nrthreads, 4U, "pool %u", i);
		sum += pool->sp_nrthreads;
	}
	KUNIT_EXPECT_EQ(test, sum, total);

	KUNIT_ASSERT_EQ(test, svc_set_num_threads(serv, nrpools, total), 0);
	for (i = 0; i < nrpools; i++) {
		struct svc_pool *pool = &serv->sv_pools[i];

		KUNIT_EXPECT_EQ_MSG(test, pool->sp_nrthrmin, 1U, "pool %u", i);
		KUNIT_EXPECT_EQ_MSG(test, pool->sp_nrthrmax, 4U, "pool %u", i);
		KUNIT_EXPECT_EQ_MSG(test, pool->sp_nrthreads, 4U, "pool %u", i);
	}
}

/*
 * A thread that does not start leaves the pools' maxima, which the routing
 * reads, and the floor at the threads that run.
 */
static void svcsock_rx_dsr_start_failure_test(struct kunit *test)
{
	unsigned long base, want;
	struct svc_serv *serv;
	unsigned int total, per, i, running = 0;

	serv = svcsock_rx_dsr_serv(test, &base);
	total = 4 * svc_serv_nrpools(serv);
	per = total / svc_serv_nrpools(serv);
	/* pool 0 starts, pool 1 starts one thread and its second fails */
	svcsock_rx_dsr.fail_at = per + 1;

	KUNIT_ASSERT_NE(test, svc_set_num_threads(serv, 0, total), 0);
	for (i = 0; i < svc_serv_nrpools(serv); i++) {
		struct svc_pool *pool = &serv->sv_pools[i];

		KUNIT_EXPECT_EQ_MSG(test, pool->sp_nrthrmax,
				    pool->sp_nrthreads, "pool %u", i);
		running += pool->sp_nrthreads;
	}
	KUNIT_EXPECT_EQ(test, serv->sv_pools[0].sp_nrthrmax, per);
	KUNIT_EXPECT_EQ(test, serv->sv_pools[1].sp_nrthrmax, 1U);
	/* with four or more cpus pool 1 is not the last: those after it got none */
	for (i = 2; i < svc_serv_nrpools(serv); i++)
		KUNIT_EXPECT_EQ_MSG(test, serv->sv_pools[i].sp_nrthrmax, 0U,
				    "pool %u", i);
	KUNIT_EXPECT_EQ(test, running, per + 1);
	want = svcsock_rx_dsr_size(serv, running);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_carve_size(1UL << 30),
			want);
}

/*
 * With a minimum, a pool starts only to it: pool 0 starts its one thread,
 * pool 1's fails.  The re-publish keeps min(min, running) of each pool, so
 * pool 0 stays 1..1 and every pool after it is 0..0.
 */
static void svcsock_rx_dsr_start_failure_min_test(struct kunit *test)
{
	unsigned long base;
	struct svc_serv *serv;
	unsigned int nrpools, i;

	serv = svcsock_rx_dsr_serv(test, &base);
	nrpools = svc_serv_nrpools(serv);
	svcsock_rx_dsr.fail_at = 1;

	KUNIT_ASSERT_NE(test, svc_set_num_threads(serv, nrpools, 4 * nrpools),
			0);
	KUNIT_EXPECT_EQ(test, serv->sv_pools[0].sp_nrthrmin, 1U);
	KUNIT_EXPECT_EQ(test, serv->sv_pools[0].sp_nrthrmax, 1U);
	for (i = 1; i < nrpools; i++) {
		KUNIT_EXPECT_EQ_MSG(test, serv->sv_pools[i].sp_nrthrmin, 0U,
				    "pool %u", i);
		KUNIT_EXPECT_EQ_MSG(test, serv->sv_pools[i].sp_nrthrmax, 0U,
				    "pool %u", i);
	}
}

/*
 * nfsd registers its consumer as it starts a server, not with a listener.
 * A 1-thread server started first, then a new 192-thread one, re-binds
 * the consumer: its floor is the new server's, and the region carved then
 * is that floor rounded up to a power of two (262144 pages on 4 KiB
 * pages, 65536 on 16 KiB, 16384 on 64 KiB), plus as much again for the
 * read split.  Stopping the server unregisters the consumer.
 */
static void svcsock_rx_consumer_rebind_test(struct kunit *test)
{
	const unsigned long ram = 1UL << 30;	/* pages: no RAM cap */
	const unsigned long f1 = svcsock_rx_m8a_floor(1);
	const unsigned long f = svcsock_rx_m8a_floor(192);
	struct rx_loan_consumer *rc;
	unsigned long base, m8a, nr_read;

	m8a = page_pool_rx_region_kunit_split_for(0, f, f, ram, &nr_read);
	svcsock_rx_skip_live_consumer(test);
	base = page_pool_rx_region_kunit_carve_size(ram);
	if (base != page_pool_rx_region_kunit_size_for(0, 0, ram))
		kunit_skip(test, "other receive demand is registered");
	rc = svcsock_rx_own_consumer(test, 1, 1U << 20);
	KUNIT_EXPECT_TRUE(test, rc->registered);
	/* one thread: 4 records of 1 MiB, each with its alignment page */
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_carve_size(ram),
			page_pool_rx_region_kunit_split_for(0, f1, f1, ram,
							    &nr_read));

	KUNIT_EXPECT_PTR_EQ(test, svc_tcp_rx_kunit_consumer(192, 1U << 20), rc);
	KUNIT_EXPECT_TRUE(test, rc->registered);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_carve_size(ram), m8a);
	KUNIT_EXPECT_FALSE(test, page_pool_rx_region_exists());

	svc_tcp_rx_kunit_consumer_stop();
	KUNIT_EXPECT_FALSE(test, rc->registered);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_carve_size(ram), base);
}

static void svcsock_rx_pool_destroy(void *pool)
{
	page_pool_destroy(pool);
}

/*
 * The region is carved when rx_region_dev is set or at kNFSd's first
 * READ while svc_tcp_rx_region_reads=Y; autosize sizes a region once
 * opted in, it does not enable one.  With neither (the suite runs with
 * confinement off), a one-thread server's demand
 * sizes a region (small enough to carve, so that a default that enabled
 * it would show), yet a pool created on a device, the carve
 * svc_tcp_accept() makes and a READ leave none carved.
 */
static void svcsock_rx_region_default_off_test(struct kunit *test)
{
	const unsigned long ram = 1UL << 30;	/* pages: no RAM cap */
	struct page_pool_params params = {
		.order = 0,
		.pool_size = 16,
		.nid = NUMA_NO_NODE,
	};
	struct svcsock_rx_fixture *fixture;
	struct page_pool *pool;
	char *buf;

	svcsock_rx_skip_live_consumer(test);
	buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	/* No device listed, an auto size, and READs unconfined
	 * (the suite's setting, and the default). */
	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("dev", NULL, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "\n");
	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("pages", NULL, buf), 0);
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, " (auto)"));
	KUNIT_ASSERT_FALSE(test, svc_tcp_rx_region_kunit_reads_on());

	svcsock_rx_own_consumer(test, 1, 1U << 20);
	KUNIT_EXPECT_GT(test, page_pool_rx_region_kunit_carve_size(ram), 0UL);

	params.dev = kunit_device_register(test, "rx-region-default-off");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, params.dev);
	pool = page_pool_create(&params);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pool);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, svcsock_rx_pool_destroy,
						  pool),
			0);
	KUNIT_EXPECT_FALSE(test, page_pool_rx_region_exists());

	rx_loan_region_carve();
	KUNIT_EXPECT_FALSE(test, page_pool_rx_region_exists());

	fixture = svcsock_rx_real_fixture_pages(test, 8);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(fixture->rqstp, 2), 0);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(fixture->rqstp));
	KUNIT_EXPECT_FALSE(test, page_pool_rx_region_exists());
}

/*
 * The initial namespace's sunrpc budget is rx_loan_net()'s write budget,
 * and unconfigured it lends the region's write share.
 */
static void svcsock_rx_computed_default_test(struct kunit *test)
{
	struct rx_loan_budget *lb = NULL;
	unsigned long pages;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	/* the receive clamp at the loan minimum, as a loaning server runs */
	svc_tcp_rx_budget_kunit_rcvbuf(svc_tcp_rx_kunit_rcvbuf_min());
	svc_tcp_rx_budget_kunit_region(64, 16);
	pages = svc_tcp_rx_kunit_computed_default(true, &lb);
	svc_tcp_rx_kunit_computed_default(false, &lb);
	svc_tcp_rx_budget_kunit_region(0, 0);
	if (!lb)
		kunit_skip(test, "no initial namespace budget");
	KUNIT_EXPECT_PTR_EQ(test, lb, &rx_loan_net(&init_net)->write);
	KUNIT_EXPECT_EQ(test, pages, 48UL);
}

static void svcsock_rx_netns_own_action(void *unused)
{
	svc_tcp_rx_kunit_netns_alias(false);
}

/*
 * With the namespace aliasing in place, as outside KUnit: a record the
 * initial namespace admits takes its credit from rx_loan_net(&init_net)'s
 * write budget and the region, and a READ grant from its READ budget and
 * the region; both give it back.
 */
static void svcsock_rx_netns_lend_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *svsk = svcsock_rx_credit_sock_forget(test);
	struct svc_tcp_rx_budget *read;
	struct rx_loan_consumer *rc;
	struct rx_loan_waiter w;
	long free0, out0, taken;
	bool aliased;

	svcsock_rx_skip_live_consumer(test);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_off, NULL), 0);
	svc_tcp_rx_kunit_netns_alias(true);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_netns_own_action, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);
	svc_tcp_rx_budget_kunit_default(0, 0);
	svc_tcp_rx_budget_kunit_rcvbuf(0);
	svc_tcp_rx_budget_kunit_region(100, 30);
	svc_tcp_rx_budget_kunit_init();
	svc_tcp_rx_budget_kunit_configure(10, 0, 100);
	/* configuration applies at a budget's next locked op: apply it now */
	svc_tcp_rx_kunit_netns_alias(true);

	/* a record, through the normal admit path */
	free0 = svc_tcp_rx_kunit_netns_free(false, &aliased);
	if (!aliased)
		kunit_skip(test, "no initial namespace budget");
	KUNIT_EXPECT_EQ(test, free0, 10L);
	out0 = rx_loan_region_out();
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(svsk, a, 5 * PAGE_SIZE));
	KUNIT_ASSERT_TRUE(test, a->cr.linked);
	KUNIT_EXPECT_PTR_EQ(test, a->cr.budget, &rx_loan_net(&init_net)->write);
	taken = (long)a->cr.credit + a->cr.reserve;
	KUNIT_EXPECT_GT(test, taken, 0L);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_kunit_netns_free(false, &aliased),
			free0 - taken);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out0 + taken);
	svc_tcp_rx_credit_release(a);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_kunit_netns_free(false, &aliased),
			free0);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out0);

	/* a READ grant, from the read pool */
	read = svc_tcp_rx_budget_kunit_read();
	KUNIT_ASSERT_NOT_NULL(test, read);
	rc = svcsock_rx_own_consumer(test, 1, PAGE_SIZE);
	free0 = svc_tcp_rx_kunit_netns_free(true, &aliased);
	KUNIT_EXPECT_TRUE(test, aliased);
	out0 = rx_loan_region_out();
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_grant(read, rc, &w, 4), 0);
	taken = w.credit + w.reserve;
	KUNIT_EXPECT_EQ(test, taken, 4L);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_kunit_netns_free(true, &aliased),
			free0 - taken);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out0 + taken);
	svc_tcp_rx_budget_kunit_grant_return(read, &w);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_kunit_netns_free(true, &aliased),
			free0);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out0);
}

static void svcsock_rx_computed_default_off(void *unused)
{
	struct rx_loan_budget *lb;

	svc_tcp_rx_kunit_computed_default(false, &lb);
}

/*
 * With no svc_tcp_rx_rcvbuf given, the clamp is SVC_TCP_RX_RCVBUF_DEFAULT
 * while a region exists and the computed default is in force, so that the
 * default budget lends the write share; with no region it is 0.
 */
static void svcsock_rx_rcvbuf_default_test(struct kunit *test)
{
	struct rx_loan_budget *lb = NULL;
	unsigned int bytes;
	unsigned long pages;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_computed_default_off, NULL), 0);
	svcsock_rx_skip_live_consumer(test);
	svcsock_rx_own_consumer(test, 1, PAGE_SIZE);
	svc_tcp_rx_budget_kunit_region(64, 16);
	svc_tcp_rx_kunit_computed_default(true, &lb);
	bytes = svc_tcp_rx_kunit_rcvbuf_ungiven();
	pages = svc_tcp_rx_kunit_computed_default(true, &lb);
	KUNIT_EXPECT_EQ(test, bytes, 256U * 1024);
	KUNIT_EXPECT_EQ(test, pages, 48UL);

	svc_tcp_rx_budget_kunit_region(0, 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_kunit_rcvbuf_ungiven(), 0U);
}

/* @c's admitted count, from its stats line. */
static unsigned long long svcsock_rx_admitted(struct kunit *test,
					      struct svc_tcp_rx_budget *c)
{
	unsigned long long admitted = 0;
	char buf[256];
	char *at;
	int n;

	svc_tcp_rx_budget_kunit_stats(c, buf, sizeof(buf));
	at = strstr(buf, " admitted ");
	KUNIT_ASSERT_NOT_NULL_MSG(test, at, "%s", buf);
	n = sscanf(at, " admitted %llu", &admitted);
	KUNIT_ASSERT_EQ_MSG(test, n, 1, "%s", buf);
	return admitted;
}

/*
 * The initial namespace's budget on the computed default with no region,
 * applied as its namespace's init applies it (0), then a region of
 * @pages pages with @read split off carved under it: the write share is
 * the budget's once the clamp allows, and nothing has applied it yet.
 * Returns the write share.
 */
static unsigned long svcsock_rx_default_carve(struct kunit *test,
					      unsigned long pages,
					      unsigned long read)
{
	struct rx_loan_budget *lb = NULL;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_computed_default_off, NULL), 0);
	svc_tcp_rx_budget_kunit_region(0, 0);
	svc_tcp_rx_kunit_computed_default(true, &lb);
	if (!lb)
		kunit_skip(test, "no initial namespace budget");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_set(0), 0);
	svc_tcp_rx_budget_kunit_region(pages, read);
	return rx_loan_region_write_default();
}

/*
 * A record of @svsk is admitted against the computed default of @pages,
 * whose budget was never applied: it holds credit from the initial
 * namespace's budget, which applies @pages and counts the record.
 */
static void svcsock_rx_expect_default_admit(struct kunit *test,
					    struct svc_sock *svsk,
					    unsigned long pages)
{
	struct svc_tcp_rx_state *state = svcsock_rx_alloc_state(test, 64);
	struct svc_tcp_rx_budget *c;
	unsigned long long admitted;
	char want[32];

	KUNIT_ASSERT_NOT_NULL(test, state);
	c = svc_tcp_rx_region_kunit_budget(svsk, SVC_TCP_RX_STATS_INIT);
	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_GT(test, pages, 0UL);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_in_force(), pages);
	/* the receive path loans: the copy check sees the budget in force */
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_budget_copy(svsk));
	svcsock_rx_expect_stats(test, c, "budget 0 ");
	admitted = svcsock_rx_admitted(test, c);
	KUNIT_ASSERT_TRUE(test,
			  svc_tcp_rx_credit_admit(svsk, state, 10 * PAGE_SIZE));
	KUNIT_EXPECT_TRUE(test, state->cr.linked);
	KUNIT_EXPECT_GT(test, state->cr.credit, 0U);
	KUNIT_EXPECT_LE(test, (unsigned long)state->cr.credit, pages);
	scnprintf(want, sizeof(want), "budget %lu ", pages);
	svcsock_rx_expect_stats(test, c, want);
	KUNIT_EXPECT_EQ(test, svcsock_rx_admitted(test, c), admitted + 1);
	svc_tcp_rx_credit_release(state);
}

/*
 * The computed default, a region carved, no budget configured: the
 * receive path loans (the budget in force is the write share), so a record
 * is admitted under credit, as with a configured budget.
 */
static void svcsock_rx_computed_default_admit_test(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_credit_sock_forget(test);
	unsigned long pages;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);
	/* the receive clamp at the loan minimum, as a loaning server runs */
	svc_tcp_rx_budget_kunit_rcvbuf(svc_tcp_rx_kunit_rcvbuf_min());
	pages = svcsock_rx_default_carve(test, 64, 16);
	svcsock_rx_expect_default_admit(test, svsk, pages);
}

/*
 * As above with no svc_tcp_rx_rcvbuf given and no other budget, in boot
 * order: the budget is staged before the server starts, when no clamp is
 * in force, and the server's start puts SVC_TCP_RX_RCVBUF_DEFAULT in
 * force.  Admission must lend under the clamp in force, not the one the
 * budget was staged under.
 */
static void svcsock_rx_computed_default_admit_start_test(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_credit_sock_forget(test);
	unsigned long pages;

	svcsock_rx_skip_live_consumer(test);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);
	svc_tcp_rx_budget_kunit_default(0, 0);
	pages = svcsock_rx_default_carve(test, 64, 16);
	/* no server yet: no clamp, so nothing is lent */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_kunit_rcvbuf_ungiven(), 0U);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_budget_kunit_in_force(), 0UL);
	svcsock_rx_own_consumer(test, 1, PAGE_SIZE);
	svcsock_rx_expect_default_admit(test, svsk, pages);
}

/*
 * The default budget set while nothing wants loans, with no
 * svc_tcp_rx_rcvbuf given, as at load: svc_tcp_rx_budget_init() staged it
 * with no clamp in force (off), and svc_tcp_rx_budget_apply_staged_locked()
 * sets its pages without staging it.  The pages turn the clamp on; the
 * default budget is staged again, so a record is admitted under credit.
 */
static void svcsock_rx_restage_default_test(struct kunit *test)
{
	struct svc_tcp_rx_state *a = svcsock_rx_alloc_state(test, 64);
	struct svc_sock *sa = svcsock_rx_credit_sock_forget(test);

	KUNIT_ASSERT_NOT_NULL(test, a);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);
	svc_tcp_rx_budget_kunit_default(0, 0);
	/* nothing wants loans: no clamp */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_kunit_rcvbuf_ungiven(), 0U);
	svc_tcp_rx_budget_kunit_default(20, 0);
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_budget_copy(sa));
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_credit_admit(sa, a, 10 * PAGE_SIZE));
	KUNIT_EXPECT_TRUE(test, a->cr.linked);
	KUNIT_EXPECT_EQ(test, a->cr.credit, 11U);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_default_avail(), 9L);
	svc_tcp_rx_credit_release(a);
}

/*
 * The computed default lending with no svc_tcp_rx_rcvbuf given, then the
 * server stops: nothing wants loans, so the clamp goes, and the budget is
 * staged off.  Records copy from there, and the return of the one in
 * flight applies the budget at 0.
 */
static void svcsock_rx_restage_stop_test(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_credit_sock_forget(test);
	struct svc_tcp_rx_state *state;
	struct svc_tcp_rx_budget *c;
	unsigned long pages;
	char want[32];

	svcsock_rx_skip_live_consumer(test);
	state = svcsock_rx_alloc_state(test, 64);
	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_default_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(0, 0, 100);
	svc_tcp_rx_budget_kunit_default(0, 0);
	pages = svcsock_rx_default_carve(test, 64, 16);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_kunit_rcvbuf_ungiven(), 0U);
	svcsock_rx_own_consumer(test, 1, PAGE_SIZE);
	c = svc_tcp_rx_region_kunit_budget(svsk, SVC_TCP_RX_STATS_INIT);
	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_TRUE(test,
			  svc_tcp_rx_credit_admit(svsk, state, 10 * PAGE_SIZE));
	KUNIT_ASSERT_TRUE(test, state->cr.linked);
	scnprintf(want, sizeof(want), "budget %lu ", pages);
	svcsock_rx_expect_stats(test, c, want);

	svc_tcp_rx_kunit_consumer_stop();
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_in_force(), 0UL);
	KUNIT_EXPECT_TRUE(test, svc_tcp_rx_budget_copy(svsk));
	svc_tcp_rx_credit_release(state);
	svcsock_rx_expect_stats(test, c, "budget 0 ");
}

/* A setting of the initial namespace's, put back however the case ends. */
struct svcsock_rx_param_saved {
	const char *name;
	char *line;
};

static void svcsock_rx_param_restore(void *data)
{
	struct svcsock_rx_param_saved *saved = data;

	svc_tcp_rx_budget_kunit_param(saved->name, saved->line, NULL);
}

static void svcsock_rx_param_save(struct kunit *test, const char *name)
{
	struct svcsock_rx_param_saved *saved;

	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	saved->name = name;
	saved->line = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved->line);
	KUNIT_ASSERT_GT(test, svc_tcp_rx_budget_kunit_param(name, NULL,
							    saved->line), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_param_restore, saved), 0);
}

/* the stand-in region: 1000 pages beyond the other configured budgets */
static unsigned long svcsock_rx_param_region;
#define SVCSOCK_RX_PARAM_REGION	svcsock_rx_param_region

/*
 * The initial namespace's budget is @pages in force and read back as
 * @line, and the configured budgets, which the shared region's read pool
 * leaves to the budgets, are @base (the others') plus @counted.
 */
static void svcsock_rx_param_expect(struct kunit *test, char *buf,
				    const char *line, unsigned long pages,
				    unsigned long base, unsigned long counted)
{
	unsigned int read_pool;

	KUNIT_ASSERT_GT(test, svc_tcp_rx_budget_kunit_param("pages", NULL, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, line);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_in_force(), pages);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_configured(&read_pool),
			base + counted);
	KUNIT_EXPECT_EQ(test, (unsigned long)read_pool,
			SVCSOCK_RX_PARAM_REGION - base - counted);
}

/*
 * The initial namespace's budget and the connection share, through the
 * ops the module parameters, sysctls and debugfs files share: 0 is auto
 * (the region's write share), N is manual N, "off" a manual 0, and back
 * to 0 is auto again.  A budget given before the namespace's budget
 * exists (kernel command line, modprobe line) is applied as a run-time
 * write is: counted in the configured budgets, which the shared region's
 * read pool leaves to them, and refused, staying auto, past the write
 * partition.
 */
static void svcsock_rx_param_auto_manual_test(struct kunit *test)
{
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	char autoline[32], over[24];
	unsigned int read_pool;
	unsigned long base;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	svcsock_rx_param_save(test, "pages");
	svcsock_rx_param_save(test, "reserve");
	svcsock_rx_param_save(test, "conn_share");
	/* auto configures nothing: what is configured is the others' */
	KUNIT_ASSERT_GT(test, svc_tcp_rx_budget_kunit_param("pages", "0", buf), 0);
	base = svc_tcp_rx_budget_kunit_configured(&read_pool);
	svcsock_rx_param_region = base + 1000;
	snprintf(autoline, sizeof(autoline), "%lu (auto)\n", SVCSOCK_RX_PARAM_REGION);
	snprintf(over, sizeof(over), "%lu", SVCSOCK_RX_PARAM_REGION + 1);
	/* a shared region of a known size, with a clamp that lets it lend */
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_region_off, NULL), 0);
	svc_tcp_rx_budget_kunit_rcvbuf(svc_tcp_rx_kunit_rcvbuf_min());
	svc_tcp_rx_budget_kunit_region(SVCSOCK_RX_PARAM_REGION, 0);
	svc_tcp_rx_budget_kunit_init();
	/* auto lends the region's write share */
	KUNIT_ASSERT_GT(test, svc_tcp_rx_budget_kunit_param("pages", "0", buf), 0);
	svcsock_rx_param_expect(test, buf, autoline,
				SVCSOCK_RX_PARAM_REGION, base, 0);

	KUNIT_ASSERT_GT(test, svc_tcp_rx_budget_kunit_param("pages", "3", buf), 0);
	svcsock_rx_param_expect(test, buf, "3 (manual)\n", 3, base, 3);

	KUNIT_ASSERT_GT(test, svc_tcp_rx_budget_kunit_param("pages", "0", buf), 0);
	svcsock_rx_param_expect(test, buf, autoline,
				SVCSOCK_RX_PARAM_REGION, base, 0);

	/* a manual 0 is no budget: nothing lent */
	KUNIT_ASSERT_GT(test, svc_tcp_rx_budget_kunit_param("pages", "off", buf), 0);
	svcsock_rx_param_expect(test, buf, "0 (manual)\n", 0, base, 0);

	/* past the write partition: refused, the budget as it was */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_param("pages", over, NULL),
			-ENOSPC);
	svcsock_rx_param_expect(test, buf, "0 (manual)\n", 0, base, 0);

	/* a line read back restores what it says */
	KUNIT_ASSERT_GT(test, svc_tcp_rx_budget_kunit_param("pages", "3 (auto)", buf), 0);
	svcsock_rx_param_expect(test, buf, autoline,
				SVCSOCK_RX_PARAM_REGION, base, 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_param("pages", "3 (later)", NULL), -EINVAL);

	/* given at boot, before the budget exists: in force and counted */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_boot("300"), 0);
	svcsock_rx_param_expect(test, buf, "300 (manual)\n", 300, base, 300);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_boot("off"), 0);
	svcsock_rx_param_expect(test, buf, "0 (manual)\n", 0, base, 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_boot("auto"), 0);
	svcsock_rx_param_expect(test, buf, autoline,
				SVCSOCK_RX_PARAM_REGION, base, 0);
	/* given at boot past the write partition: refused, so auto */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_boot(over), 0);
	svcsock_rx_param_expect(test, buf, autoline,
				SVCSOCK_RX_PARAM_REGION, base, 0);

	KUNIT_ASSERT_GT(test, svc_tcp_rx_budget_kunit_param("reserve", "5", buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "5 (manual)\n");
	KUNIT_ASSERT_GT(test, svc_tcp_rx_budget_kunit_param("reserve", "0", buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0 (auto)\n");

	KUNIT_ASSERT_GT(test, svc_tcp_rx_budget_kunit_param("conn_share", "7", buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "7 (manual)\n");
	KUNIT_ASSERT_GT(test, svc_tcp_rx_budget_kunit_param("conn_share", "0", buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0 (auto)\n");
}

/*
 * Release walks the entries of a record that was never published.  A
 * published one had them checked at publish, so a bad entry shows that the
 * walk was spared, while its counts are still checked.
 */
static void svcsock_rx_release_published_test(struct kunit *test)
{
	struct svc_tcp_rx_state *state = svcsock_rx_alloc_state(test, 8);
	struct page *page = svcsock_rx_alloc_page(test);
	unsigned int refs;

	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_ASSERT_NOT_NULL(test, page);
	refs = page_ref_count(page);
	state->mode = SVC_TCP_RX_MIXED;
	state->fixed_bytes = 28;
	state->lt.body_bytes = 28;
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_append_borrowed(state, page, 1, 3, false), 0);
	KUNIT_ASSERT_EQ(test, page_ref_count(page), refs + 1);

	state->lt.bvec[0].bv_len = 0;
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_release_refs(state), -EINVAL);
	}
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs + 1);

	state->lt.bvec[0].bv_len = 3;
	state->mode = SVC_TCP_RX_PUBLISHED;
	state->lt.refs_acquired++;
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, svc_tcp_rx_release_refs(state), -EINVAL);
	}
	state->lt.refs_acquired--;
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs + 1);

	state->lt.bvec[0].bv_len = 0;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_release_refs(state), 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), refs);
	svc_tcp_rx_reset(state);
}

/*
 * Share sizing.  R is one largest READ with its direct-I/O
 * alignment page; B = max(R, min(2048, partition / connections)); every
 * READ, a largest one included, is admitted while the connection holds at
 * most B.  The region fixture has R = 5 (a 4-page largest READ) and, over
 * one connection, B = its partition.
 */

/* Admit an @n-page READ on @r's transport and hand its reply to TCP. */
static struct ubuf_info *svcsock_region_admit_send(struct kunit *test,
						   struct svcsock_region *r,
						   unsigned int n)
{
	int ret = svc_tcp_rx_region_read(r->fx->rqstp, n);

	KUNIT_EXPECT_EQ(test, ret, 0);
	if (ret) {
		clear_bit(RQ_DROPME, &r->fx->rqstp->rq_flags);
		return NULL;
	}
	svcsock_region_read(test, r->fx->rqstp, n);
	return svcsock_region_send(r, 1);
}

/* TCP frees the reply's last socket buffer. */
static void svcsock_region_complete(struct ubuf_info *ubuf)
{
	if (ubuf)
		ubuf->ops->complete(NULL, ubuf, true);
	svcsock_region_settle();
}

/* An @n-page READ waits on @r's connection. */
static void svcsock_region_conn_waits(struct kunit *test,
				      struct svcsock_region *r, unsigned int n)
{
	int ret = svc_tcp_rx_region_read(r->fx->rqstp, n);

	KUNIT_EXPECT_EQ(test, ret, -EAGAIN);
	if (!ret && svc_rqst_rx_region_held(r->fx->rqstp))
		svc_tcp_rx_region_unconfine(r->fx->rqstp);	/* give it back */
	clear_bit(RQ_DROPME, &r->fx->rqstp->rq_flags);
}

/* svc_delete_xprt()'s detach, and the namespace svc_xprt_free() puts. */
static void svcsock_rx_tcp_detach(void *data)
{
	struct svc_xprt *xprt = &((struct svc_sock *)data)->sk_xprt;

	xprt->xpt_ops->xpo_detach(xprt);
	put_net_track(xprt->xpt_net, &xprt->ns_tracker);
}

/* What svc_setup_socket() does with @sock: a TCP transport. */
static struct svc_sock *svcsock_rx_tcp_attach(struct kunit *test,
					     struct svc_sock *svsk,
					     struct socket *sock)
{
	struct sock *sk = sock->sk;
	int ret;

	spin_lock_init(&svsk->sk_rx_region_lock);
	INIT_LIST_HEAD(&svsk->sk_rx_region_waiters);
	svsk->sk_sock = sock;
	svsk->sk_sk = sk;
	svsk->sk_ostate = sk->sk_state_change;
	svsk->sk_odata = sk->sk_data_ready;
	svsk->sk_owspace = sk->sk_write_space;
	sk->sk_user_data = svsk;
	svc_tcp_init(svsk, svsk->sk_xprt.xpt_server);
	/* Before the socket's release, which the actions run later. */
	ret = kunit_add_action_or_reset(test, svcsock_rx_tcp_detach, svsk);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return svsk;
}

static struct svc_sock *svcsock_rx_tcp_init(struct kunit *test,
					    struct socket *sock)
{
	return svcsock_rx_tcp_attach(test,
				     svcsock_rx_real_fixture_pages(test, 8)->svsk,
				     sock);
}

/* @n accepted loopback connections in @ssock, and their listener. */
static struct socket *svcsock_rx_loopback_conns(struct kunit *test,
						struct socket **ssock,
						struct socket **csocks,
						unsigned int n)
{
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	struct socket *lsock, *csock;
	unsigned int i;
	int ret;

	svcsock_rx_loopback_up(test);
	ret = sock_create_kern(&init_net, AF_INET, SOCK_STREAM, IPPROTO_TCP,
			       &lsock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = kunit_add_action_or_reset(test, svcsock_rx_sock_release, lsock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = kernel_bind(lsock, (struct sockaddr_unsized *)&addr, sizeof(addr));
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, kernel_listen(lsock, n), 0);
	ret = kernel_getsockname(lsock, (struct sockaddr *)&addr);
	KUNIT_ASSERT_EQ(test, ret, (int)sizeof(addr));
	for (i = 0; i < n; i++) {
		ret = sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
				       IPPROTO_TCP, &csock);
		KUNIT_ASSERT_EQ(test, ret, 0);
		ret = kunit_add_action_or_reset(test, svcsock_rx_sock_release,
						csock);
		KUNIT_ASSERT_EQ(test, ret, 0);
		ret = kernel_connect(csock, (struct sockaddr_unsized *)&addr,
				     sizeof(addr), 0);
		KUNIT_ASSERT_EQ(test, ret, 0);
		if (csocks)
			csocks[i] = csock;
		KUNIT_ASSERT_EQ(test, kernel_accept(lsock, &ssock[i], 0), 0);
		ret = kunit_add_action_or_reset(test, svcsock_rx_sock_release,
						ssock[i]);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}
	return lsock;
}

/*
 * S1a.  A largest READ is held to B like any other, not to two replies
 * (RTC-DECLINE): with B above 2R its share is B, and the third of three
 * pipelined largest READs on one connection is admitted, not parked.
 */
static void svcsock_rx_region_share_max_read_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 40, 40);
	struct svc_sock *svsk = r->fx->svsk;
	const unsigned int rr = 3;	/* R: 2-page payload plus one */
	struct ubuf_info *ubuf[3] = {};
	unsigned int i;

	svsk->sk_xprt.xpt_server->sv_max_payload = 2 * PAGE_SIZE;
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, 40), 40U);
	/* Each reply is sent and completed on every path, pass or fail. */
	for (i = 0; i < ARRAY_SIZE(ubuf); i++) {
		ubuf[i] = svcsock_region_admit_send(test, r, rr);
		KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight),
				(int)(rr * (i + 1)));
	}
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	for (i = 0; i < ARRAY_SIZE(ubuf); i++)
		svcsock_region_complete(ubuf[i]);
	/* A refused READ was parked: free it, so a failure leaks nothing. */
	while (!list_empty(&svsk->sk_xprt.xpt_deferred))
		svcsock_region_free_dr(r, svcsock_region_replay(test, r));
}

/*
 * S1.  The formula: R the floor, B capped at 2048 pages, every READ held
 * to B, a largest one included; a nonzero conn_share is that
 * many pages for every READ.  No transport is open, which counts as one.
 */
static void svcsock_rx_region_share_rule_test(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_real_fixture(test, SZ_1M)->svsk;
	const unsigned int r = DIV_ROUND_UP(SZ_1M, PAGE_SIZE) + 1;
	const unsigned long big = 1UL << 20, mid = r + r / 2;

	KUNIT_ASSERT_EQ(test, svsk->sk_xprt.xpt_server->sv_max_payload,
			(u32)SZ_1M);
	/* A large partition: B is 2048, for a largest READ too. */
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, big), 2048U);
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, 1000), max(r, 1000U));
	/* Between R and 2R: B for every READ. */
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, mid), (unsigned int)mid);
	/* Under R: one largest READ, the floor. */
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, r - 1), r);
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, 0), r);

	/* The manual share: that many pages for every READ, no reply term. */
	svcsock_rx_conn_share(test, "7");
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, big), 7U);
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, 1), 7U);
	svcsock_rx_conn_share(test, "0");
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, big), 2048U);
}

/*
 * S2.  Connections are counted from svc_tcp_init() to svc_tcp_sock_detach(),
 * listeners not, and B divides the partition among them.
 */
static void svcsock_rx_region_share_conns_test(struct kunit *test)
{
	struct svc_sock *svsk = svcsock_rx_real_fixture_pages(test, 8)->svsk;
	struct socket *lsock, *ssock[3];
	struct svc_sock *l, *c[3];
	unsigned int i;

	/* R = 5: the partition (1200 pages) over the connections is B. */
	KUNIT_ASSERT_EQ(test, svsk->sk_xprt.xpt_server->sv_max_payload,
			(u32)(4 * PAGE_SIZE));
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, 1200), 1200U);
	lsock = svcsock_rx_loopback_conns(test, ssock, NULL,
					 ARRAY_SIZE(ssock));
	l = svcsock_rx_tcp_init(test, lsock);
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, 1200), 1200U);
	for (i = 0; i < ARRAY_SIZE(c); i++)
		c[i] = svcsock_rx_tcp_init(test, ssock[i]);
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, 1200), 400U);
	kunit_release_action(test, svcsock_rx_tcp_detach, c[0]);
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, 1200), 600U);
	kunit_release_action(test, svcsock_rx_tcp_detach, l);
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, 1200), 600U);
	kunit_release_action(test, svcsock_rx_tcp_detach, c[1]);
	kunit_release_action(test, svcsock_rx_tcp_detach, c[2]);
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, 1200), 1200U);
}

/*
 * S3.  Largest and small READs on one connection (B = 16, R = 5): largest
 * READs are held to B like any other, so three are in flight and a small
 * one fills the connection; a waiter that fits once a reply returns is
 * replayed, one that does not is not, and every waiter is admitted once
 * replies return.
 */
static void svcsock_rx_region_share_mixed_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 16, 16);
	struct svc_sock *svsk = r->fx->svsk;
	struct ubuf_info *max[4] = {}, *s1, *s2 = NULL;
	struct svc_deferred_req *dr;

	max[0] = svcsock_region_admit_send(test, r, 5);
	max[1] = svcsock_region_admit_send(test, r, 5);
	max[2] = svcsock_region_admit_send(test, r, 5);
	s1 = svcsock_region_admit_send(test, r, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 16);
	KUNIT_EXPECT_TRUE(test, svsk->sk_rx_region_stalled);
	svcsock_region_conn_waits(test, r, 5);
	svcsock_region_conn_waits(test, r, 2);
	KUNIT_EXPECT_EQ(test,
			list_count_nodes(&svsk->sk_rx_region_waiters), 2);

	/*
	 * A largest reply returns: 11 held.  11 + 5 <= B: the largest waiter
	 * is reserved and replayed; 16 + 2 > B: the small one is not.
	 */
	svcsock_region_complete(max[0]);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&svsk->sk_xprt.xpt_deferred), 1);
	if (!list_empty(&svsk->sk_xprt.xpt_deferred)) {
		dr = svcsock_region_replay(test, r);
		KUNIT_EXPECT_EQ(test, dr->rx_region.count, 5U);
		max[3] = svcsock_region_admit_send(test, r, 5);
		svcsock_region_free_dr(r, dr);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 16);
	KUNIT_EXPECT_EQ(test,
			list_count_nodes(&svsk->sk_rx_region_waiters), 1);

	/* Another returns: 11 held, the 2-page waiter fits. */
	svcsock_region_complete(max[1]);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&svsk->sk_xprt.xpt_deferred), 1);
	if (!list_empty(&svsk->sk_xprt.xpt_deferred)) {
		dr = svcsock_region_replay(test, r);
		KUNIT_EXPECT_EQ(test, dr->rx_region.count, 2U);
		s2 = svcsock_region_admit_send(test, r, 2);
		svcsock_region_free_dr(r, dr);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 13);

	svcsock_region_complete(max[2]);
	svcsock_region_complete(max[3]);
	svcsock_region_complete(s1);
	svcsock_region_complete(s2);
	KUNIT_EXPECT_FALSE(test, svsk->sk_rx_region_stalled);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 16U);
}

/* S4.  Small READs alone fill one connection to B (16), past 2R. */
static void svcsock_rx_region_share_small_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 16, 16);
	struct svc_sock *svsk = r->fx->svsk;
	struct ubuf_info *u[4], *one = NULL;
	struct svc_deferred_req *dr;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(u); i++)
		u[i] = svcsock_region_admit_send(test, r, 4);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 16);
	KUNIT_EXPECT_TRUE(test, svsk->sk_rx_region_stalled);
	svcsock_region_conn_waits(test, r, 1);

	svcsock_region_complete(u[0]);
	if (!list_empty(&svsk->sk_xprt.xpt_deferred)) {
		dr = svcsock_region_replay(test, r);
		one = svcsock_region_admit_send(test, r, 1);
		svcsock_region_free_dr(r, dr);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 13);
	for (i = 1; i < ARRAY_SIZE(u); i++)
		svcsock_region_complete(u[i]);
	svcsock_region_complete(one);
	KUNIT_EXPECT_FALSE(test, svsk->sk_rx_region_stalled);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 16U);
}

/*
 * S5.  A small partition over many connections: 24 pages over 4 is 6,
 * under R, so B is R (10); over 2 it is 12.  One connection never holds
 * less than one largest READ.
 */
static void svcsock_rx_region_share_many_conns_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 24, 24);
	struct svc_sock *svsk = r->fx->svsk;
	struct ubuf_info *a, *b = NULL, *c;
	struct socket *ssock[4];
	struct svc_sock *conn[4];
	struct svc_deferred_req *dr;
	unsigned int i;

	svcsock_rx_loopback_conns(test, ssock, NULL, ARRAY_SIZE(ssock));
	for (i = 0; i < ARRAY_SIZE(conn); i++)
		conn[i] = svcsock_rx_tcp_init(test, ssock[i]);
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, 24), 10U);
	a = svcsock_region_admit_send(test, r, 6);
	svcsock_region_conn_waits(test, r, 6);

	/* Two close: B is 12, and the waiter fits beside a new 6-page READ. */
	kunit_release_action(test, svcsock_rx_tcp_detach, conn[0]);
	kunit_release_action(test, svcsock_rx_tcp_detach, conn[1]);
	KUNIT_EXPECT_EQ(test, svc_rx_region_share(svsk, 24), 12U);
	svcsock_region_complete(a);
	if (!list_empty(&svsk->sk_xprt.xpt_deferred)) {
		dr = svcsock_region_replay(test, r);
		b = svcsock_region_admit_send(test, r, 6);
		svcsock_region_free_dr(r, dr);
	}
	c = svcsock_region_admit_send(test, r, 6);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 12);
	svcsock_region_complete(b);
	svcsock_region_complete(c);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 24U);
}

/* S6.  A manual conn_share keeps its meaning: 7 pages for every READ. */
static void svcsock_rx_region_share_manual_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 16, 16);
	struct svc_sock *svsk = r->fx->svsk;
	struct ubuf_info *a, *b = NULL, *c;
	struct svc_deferred_req *dr;

	svcsock_rx_conn_share(test, "7");
	a = svcsock_region_admit_send(test, r, 4);
	svcsock_region_conn_waits(test, r, 4);
	svcsock_region_complete(a);
	if (!list_empty(&svsk->sk_xprt.xpt_deferred)) {
		dr = svcsock_region_replay(test, r);
		b = svcsock_region_admit_send(test, r, 4);
		svcsock_region_free_dr(r, dr);
	}
	/* 4 + 3 = 7: at the share, stalled. */
	c = svcsock_region_admit_send(test, r, 3);
	KUNIT_EXPECT_TRUE(test, svsk->sk_rx_region_stalled);
	svcsock_region_complete(b);
	svcsock_region_complete(c);
	/* Largest READs too: one at a time under a share of 7. */
	a = svcsock_region_admit_send(test, r, 5);
	svcsock_region_conn_waits(test, r, 5);
	svcsock_region_complete(a);
	if (!list_empty(&svsk->sk_xprt.xpt_deferred)) {
		dr = svcsock_region_replay(test, r);
		b = svcsock_region_admit_send(test, r, 5);
		svcsock_region_free_dr(r, dr);
		svcsock_region_complete(b);
	}
	KUNIT_EXPECT_FALSE(test, svsk->sk_rx_region_stalled);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 16U);
}

/*
 * S7.  A release reserves the share for the oldest connection waiters
 * that fit and replays only those, each admitted on its reservation: a
 * waiter that cannot fit yet is not replayed, since a replay that parks
 * again is a whole dispatch for nothing.  A reserved waiter dropped
 * before its replay returns its reservation, and every page and share
 * returns once.
 */
static void svcsock_rx_region_share_reserve_test(struct kunit *test)
{
	/* Credit to spare: only the connection share holds READs back. */
	struct svcsock_region *r = svcsock_region_alloc(test, 11, 20);
	struct svc_sock *svsk = r->fx->svsk;
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svc_deferred_req *dr;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");
	struct ubuf_info *b;
	unsigned int i;

	svcsock_rx_conn_share(test, "10");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 7), 0);
	for (i = 0; i < 3; i++)
		svcsock_region_conn_waits(test, r, 4);
	KUNIT_EXPECT_EQ(test,
			list_count_nodes(&svsk->sk_rx_region_waiters), 3);

	/* A returns: B and C fit (4 + 4 <= 10), D does not and stays. */
	svc_tcp_rx_region_unconfine(rqstp);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&svsk->sk_xprt.xpt_deferred), 2);
	KUNIT_EXPECT_EQ(test,
			list_count_nodes(&svsk->sk_rx_region_waiters), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 8);

	/* B and C are admitted on their reservations, not on new ones. */
	dr = svcsock_region_replay(test, r);
	b = svcsock_region_admit_send(test, r, 4);
	svcsock_region_free_dr(r, dr);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 8);
	dr = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 8);

	/* C returns unsent: D now fits, is reserved, and is replayed. */
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_free_dr(r, dr);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	KUNIT_EXPECT_EQ(test, list_count_nodes(&svsk->sk_xprt.xpt_deferred), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 8);

	/* D is dropped before it runs: its reservation goes back. */
	dr = svcsock_region_replay(test, r);
	svcsock_region_free_dr(r, dr);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 4);

	svcsock_region_complete(b);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_xprt.xpt_deferred));
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 11U);
}

/*
 * S8.  A reserved waiter whose replay cannot be confined (here a TLS
 * session, "tls"; a WRITE payload is now copied at park, design §4) is
 * served unconfined and returns
 * its reservation once.
 */
static void svcsock_rx_region_share_reserve_unconfined_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 11, 20);
	struct svc_sock *svsk = r->fx->svsk;
	struct svc_rqst *rqstp = r->fx->rqstp;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");
	struct svc_deferred_req *dr;
	struct ubuf_info *a;

	svcsock_rx_conn_share(test, "10");
	a = svcsock_region_admit_send(test, r, 7);
	svcsock_region_conn_waits(test, r, 4);

	/* A returns: B is reserved (0 + 4 <= 10) and replayed. */
	svcsock_region_complete(a);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 4);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&svsk->sk_xprt.xpt_deferred), 1);

	/* B's replay is not confinable: it gives its 4 pages back. */
	dr = svcsock_region_replay(test, r);
	set_bit(XPT_TLS_SESSION, &svsk->sk_xprt.xpt_flags);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 4), 0);
	clear_bit(XPT_TLS_SESSION, &svsk->sk_xprt.xpt_flags);
	KUNIT_EXPECT_FALSE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined + 1);
	svcsock_region_free_dr(r, dr);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 11U);
}

/*
 * Case 10 (design §4, review r2 P2).  A COMPOUND with WRITE data and a
 * READ, credit short: it parks with a copy of its payload (head and tail
 * in the deferral, the pages on its list), never waits for its share, and
 * stalls its connection with a bias no put can undo: a reply admitted at
 * a larger share does not unstall it.  At replay the bias returns.  RED:
 * the base serves it unconfined ("arg-pages").
 */
/* Defined with the replay tests below. */
static void svcsock_region_unswap(struct svc_rqst *rqstp,
				  struct svc_deferred_req *dr);

/* Release replayed @dr on @rqstp as svc_xprt_release() does. */
static void svcsock_region_release(struct svcsock_region *r,
				   struct svc_rqst *rqstp,
				   struct svc_deferred_req *dr)
{
	svc_tcp_release_ctxt(&r->fx->svsk->sk_xprt, rqstp->rq_xprt_ctxt);
	rqstp->rq_xprt_ctxt = NULL;
	if (dr->arg_page_len)
		svcsock_region_unswap(rqstp, dr);
	/* As svc_alloc_arg() does before the next call. */
	svcsock_region_set_args(rqstp);
	rqstp->rq_deferred = NULL;
	svcsock_region_free_dr(r, dr);
}

/*
 * No WARNING in this case.  TAINT_WARN is sticky: when an earlier case set
 * it, this one cannot tell, and says so (its state checks still gate it).
 */
static void svcsock_region_expect_no_warn(struct kunit *test, bool tainted)
{
	if (tainted)
		kunit_info(test, "TAINT_WARN set before the case: not checked\n");
	else
		KUNIT_EXPECT_FALSE(test, test_taint(TAINT_WARN));
}

static void svcsock_rx_region_arg_pages_test(struct kunit *test)
{
	enum { BODY_LEN = 7 * XDR_UNIT + 300, PAY = BODY_LEN - 7 * XDR_UNIT };
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svc_sock *svsk = r->fx->svsk;
	struct svc_tcp_rx_state *state = rqstp->rq_tcp_rx;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");
	u8 record[sizeof(rpc_fraghdr) + BODY_LEN];
	struct svc_tcp_rx_budget *wb =
		svc_tcp_rx_region_kunit_budget(svsk, SVC_TCP_RX_STATS_INIT);
	struct svc_tcp_rx_budget *c;
	struct svc_deferred_req *dr;
	struct page *lpage;
	struct socket *saved = svsk->sk_sock, *sock;
	struct rx_loan_waiter ww;
	struct ubuf_info *ubuf;
	unsigned int refs, credit;
	bool tainted = test_taint(TAINT_WARN);
	long avail, wavail;
	int held;

	sock = kunit_kzalloc(test, sizeof(*sock), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sock);
	/* A, admitted at share 100, takes 3 of the 4 credit. */
	svcsock_rx_conn_share(test, "100");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	svcsock_region_read(test, rqstp, 3);
	ubuf = svcsock_region_send(r, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 3);

	/*
	 * B: a received WRITE+READ call, its payload a published loan whose
	 * record drew WRITE (transport) credit; wants 3 of the 1 READ credit
	 * left.  Its park must copy the payload and give that credit back.
	 * Share 5: 3 in flight + 3 does not fit it, and an arg-pages call
	 * still never waits for its share (it parks for credit only).
	 */
	svcsock_rx_conn_share(test, "5");
	/* Received as svc_tcp_recvfrom() does: the head is rq_pages[0]. */
	rqstp->rq_arg.head[0].iov_base = page_address(rqstp->rq_pages[0]);
	rqstp->rq_arg.head[0].iov_len = PAGE_SIZE;
	lpage = svcsock_rx_publish_loan(test, r->fx, record, BODY_LEN, &refs);
	c = svcsock_rx_bounce_admit(test, r->fx, sizeof(record));
	credit = state->cr.credit;
	KUNIT_ASSERT_GT(test, credit, 0U);
	avail = svcsock_rx_budget_stat(c, "avail");
	KUNIT_ASSERT_EQ(test, rqstp->rq_arg.page_len, (unsigned int)PAY);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_DROPME, &rqstp->rq_flags));
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	/*
	 * The loan is gone at the park: refs put, credit back, unlinked, and
	 * the thread's state finished (the deferral carries none of it).
	 */
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
	KUNIT_EXPECT_FALSE(test, state->terminal);
	KUNIT_EXPECT_FALSE(test, state->cr.linked);
	KUNIT_EXPECT_PTR_EQ(test, rqstp->rq_xprt_ctxt, NULL);
	KUNIT_EXPECT_EQ(test, page_ref_count(lpage), refs - 1);
	KUNIT_EXPECT_EQ(test, svcsock_rx_budget_stat(c, "avail"),
			avail + credit);
	KUNIT_EXPECT_EQ(test, rqstp->rq_arg.page_len, 0U);
	rqstp->rq_arg.head[0].iov_base = svcsock_region_args(test, r);
	rqstp->rq_arg.head[0].iov_len = SVCSOCK_REGION_ARGS;
	rqstp->rq_arg.len = SVCSOCK_REGION_ARGS;
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	held = atomic_read(&svsk->sk_rx_region_inflight);
	KUNIT_EXPECT_EQ(test, held, 3 + 3 + (1 << 20));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(svsk->sk_rx_region_stalled));
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_xprt.xpt_deferred));
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	/* A second WRITE+READ is not received until B replays. */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_has_wspace(svsk), 0);
	/*
	 * B's park holds no WRITE credit: another connection's WRITE
	 * admission is granted the whole transport budget, the 4 pages
	 * svcsock_region_alloc() configured.
	 */
	wavail = 4;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_grant(wb, NULL, &ww,
							    wavail), 0);
	svc_tcp_rx_budget_kunit_grant_return(wb, &ww);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), wavail);

	/* A's reply (share 100 > B's 5) returns: still stalled; B granted. */
	ubuf->ops->complete(NULL, ubuf, true);
	svc_tcp_rx_region_kunit_flush();
	KUNIT_EXPECT_TRUE(test, READ_ONCE(svsk->sk_rx_region_stalled));
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight),
			held - 3);

	/* B replays: the bias returns, its copy is byte-identical. */
	dr = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, dr->arg_page_len, (unsigned int)PAY);
	KUNIT_EXPECT_EQ(test, dr->arg_head_len, 7U * XDR_UNIT);
	KUNIT_EXPECT_EQ(test, dr->argslen << 2, 7 * XDR_UNIT);
	KUNIT_EXPECT_MEMEQ(test, dr->args, record + sizeof(rpc_fraghdr),
			   7 * XDR_UNIT);
	KUNIT_EXPECT_PTR_EQ(test, dr->xprt_ctxt, NULL);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&dr->arg_pages), 1);
	KUNIT_EXPECT_EQ(test, rqstp->rq_arg.page_len, (unsigned int)PAY);
	KUNIT_EXPECT_MEMEQ(test, page_address(rqstp->rq_arg.pages[0]),
			   record + sizeof(rpc_fraghdr) + 7 * XDR_UNIT, PAY);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 3);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(svsk->sk_rx_region_stalled));
	/* Receiving again (a zeroed socket: no SOCK_NOSPACE). */
	svsk->sk_sock = sock;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_has_wspace(svsk), 1);
	svsk->sk_sock = saved;
	svc_tcp_rx_region_unconfine(rqstp);
	/* Released as svc_xprt_release() does: the context, then dr. */
	svcsock_region_release(r, rqstp, dr);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
	svcsock_region_expect_no_warn(test, tainted);
}

/*
 * B1 (review r4): A in flight with 3 of the 4 READ credit; B, a WRITE+READ
 * whose payload is a published loan, parks for 3.  Returns A's reply.
 */
static struct ubuf_info *svcsock_region_park_loan(struct kunit *test,
						  struct svcsock_region *r)
{
	enum { BODY_LEN = 7 * XDR_UNIT + 300 };
	struct svc_rqst *rqstp = r->fx->rqstp;
	u32 reclen = sizeof(rpc_fraghdr) + BODY_LEN;
	u8 *record = kunit_kzalloc(test, reclen, GFP_KERNEL);
	struct ubuf_info *ubuf;
	unsigned int refs;

	KUNIT_ASSERT_NOT_NULL(test, record);
	svcsock_rx_conn_share(test, "100");
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	svcsock_region_read(test, rqstp, 3);
	ubuf = svcsock_region_send(r, 1);
	svcsock_rx_conn_share(test, "5");
	rqstp->rq_arg.head[0].iov_base = page_address(rqstp->rq_pages[0]);
	rqstp->rq_arg.head[0].iov_len = PAGE_SIZE;
	svcsock_rx_publish_loan(test, r->fx, record, BODY_LEN, &refs);
	svcsock_rx_bounce_admit(test, r->fx, reclen);
	KUNIT_ASSERT_PTR_EQ(test, rqstp->rq_xprt_ctxt, (void *)rqstp->rq_tcp_rx);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	rqstp->rq_arg.head[0].iov_base = svcsock_region_args(test, r);
	rqstp->rq_arg.head[0].iov_len = SVCSOCK_REGION_ARGS;
	rqstp->rq_arg.len = SVCSOCK_REGION_ARGS;
	return ubuf;
}

/* A's reply returns: B is granted and queued for replay. */
static void svcsock_region_unpark(struct kunit *test, struct svcsock_region *r,
				  struct ubuf_info *ubuf)
{
	ubuf->ops->complete(NULL, ubuf, true);
	svc_tcp_rx_region_kunit_flush();
	KUNIT_ASSERT_FALSE(test,
			   list_empty(&r->fx->svsk->sk_xprt.xpt_deferred));
}

/* B1(a): the parking thread receives again before B replays. */
static void svcsock_rx_region_park_receive_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svc_sock *svsk = r->fx->svsk;
	struct svc_tcp_rx_state *state = rqstp->rq_tcp_rx;
	bool tainted = test_taint(TAINT_WARN);
	struct ubuf_info *ubuf = svcsock_region_park_loan(test, r);
	struct svc_deferred_req *dr;

	u32 datalen = svsk->sk_datalen;

	/* The next receive starts a record (no partial one held). */
	svsk->sk_datalen = 0;
	KUNIT_EXPECT_EQ(test, svc_tcp_restore_pages(svsk, rqstp), 0);
	svsk->sk_datalen = datalen;
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
	svcsock_region_unpark(test, r, ubuf);
	dr = svcsock_region_replay(test, r);
	svcsock_region_release(r, rqstp, dr);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
	svcsock_region_expect_no_warn(test, tainted);
}

/* B1(b): another thread replays B and releases it. */
static void svcsock_rx_region_park_other_thread_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	struct svc_rqst *other = svcsock_rx_real_request(test, rqstp->rq_server,
							 r->fx->svsk);
	struct svc_tcp_rx_state *state = rqstp->rq_tcp_rx;
	bool tainted = test_taint(TAINT_WARN);
	struct ubuf_info *ubuf = svcsock_region_park_loan(test, r);
	struct svc_deferred_req *dr;

	svcsock_region_unpark(test, r, ubuf);
	dr = svcsock_region_replay_on(test, r, other);
	svcsock_region_release(r, other, dr);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
	KUNIT_EXPECT_FALSE(test, state->terminal);
	KUNIT_EXPECT_EQ(test, other->rq_tcp_rx->mode, (u8)SVC_TCP_RX_EMPTY);
	svcsock_region_expect_no_warn(test, tainted);
}

/* B1(c): B is dropped before its replay (free_deferred()). */
static void svcsock_rx_region_park_free_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 4);
	struct svc_xprt *xprt = &r->fx->svsk->sk_xprt;
	struct svc_tcp_rx_state *state = r->fx->rqstp->rq_tcp_rx;
	bool tainted = test_taint(TAINT_WARN);
	struct ubuf_info *ubuf = svcsock_region_park_loan(test, r);
	struct svc_deferred_req *dr;

	svcsock_region_unpark(test, r, ubuf);
	dr = list_last_entry(&xprt->xpt_deferred, struct svc_deferred_req,
			     handle.recent);
	list_del_init(&dr->handle.recent);
	svcsock_region_free_dr(r, dr);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
	KUNIT_EXPECT_FALSE(test, state->terminal);
	svcsock_region_expect_no_warn(test, tainted);
}

/* Swap @dr's pages back out of rq_pages[1..], as a re-park does. */
static void svcsock_region_unswap(struct svc_rqst *rqstp,
				  struct svc_deferred_req *dr)
{
	struct page **pp = rqstp->rq_pages + 1;
	struct page *page;
	LIST_HEAD(swapped);

	while (!list_empty(&dr->arg_pages)) {
		page = list_first_entry(&dr->arg_pages, struct page, lru);
		list_del(&page->lru);
		list_add_tail(&(*pp)->lru, &swapped);
		*pp++ = page;
	}
	list_splice(&swapped, &dr->arg_pages);
}

/*
 * Case 10b (design §4, review r2b M2).  The replay of a parked WRITE+READ
 * call rebuilds rq_arg from its deferral (svc_deferred_recv(): head cut
 * back, payload pages swapped into rq_pages[1..], tail in the deferral):
 * every byte, the 100-byte partial last page included, reads back as it
 * was received, though the received buffers were overwritten meanwhile.
 */
static void svcsock_rx_region_replay_payload_test(struct kunit *test)
{
	enum { PAY = PAGE_SIZE + 100, TAIL = 8 };
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	unsigned int len = SVCSOCK_REGION_ARGS + PAY + TAIL;
	struct svc_deferred_req *dr;
	struct page *pay[2];
	struct ubuf_info *ubuf;
	u8 tail[TAIL], *want, *got;
	int i;

	want = kunit_kmalloc(test, len, GFP_KERNEL);
	got = kunit_kzalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, want);
	KUNIT_ASSERT_NOT_NULL(test, got);
	/* A takes 3 of the 4 credit. */
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	svcsock_region_read(test, rqstp, 3);
	ubuf = svcsock_region_send(r, 1);

	/* B: random head, two payload pages (the last 100 bytes), tail. */
	for (i = 0; i < 2; i++) {
		pay[i] = svcsock_rx_alloc_page(test);
		KUNIT_ASSERT_NOT_NULL(test, pay[i]);
		get_random_bytes(page_address(pay[i]), PAGE_SIZE);
	}
	get_random_bytes(svcsock_region_args(test, r), SVCSOCK_REGION_ARGS);
	get_random_bytes(tail, sizeof(tail));
	rqstp->rq_arg.pages = pay;
	rqstp->rq_arg.page_base = 0;
	rqstp->rq_arg.page_len = PAY;
	rqstp->rq_arg.tail[0].iov_base = tail;
	rqstp->rq_arg.tail[0].iov_len = sizeof(tail);
	rqstp->rq_arg.len = len;
	KUNIT_ASSERT_EQ(test, read_bytes_from_xdr_buf(&rqstp->rq_arg, 0, want,
						      len), 0);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	/* The received buffers are reused: the replay must not read them. */
	memset(svcsock_region_args(test, r), 0, SVCSOCK_REGION_ARGS);
	memset(tail, 0, sizeof(tail));
	for (i = 0; i < 2; i++)
		memset(page_address(pay[i]), 0, PAGE_SIZE);
	rqstp->rq_arg.pages = NULL;
	rqstp->rq_arg.page_len = 0;
	rqstp->rq_arg.tail[0].iov_base = NULL;
	rqstp->rq_arg.tail[0].iov_len = 0;
	rqstp->rq_arg.len = 0;

	ubuf->ops->complete(NULL, ubuf, true);
	svc_tcp_rx_region_kunit_flush();
	dr = svcsock_region_replay(test, r);
	KUNIT_EXPECT_EQ(test, rqstp->rq_arg.len, len);
	KUNIT_EXPECT_EQ(test, rqstp->rq_arg.head[0].iov_len,
			SVCSOCK_REGION_ARGS);
	KUNIT_EXPECT_EQ(test, rqstp->rq_arg.page_len, (unsigned int)PAY);
	KUNIT_EXPECT_PTR_EQ(test, rqstp->rq_arg.pages, rqstp->rq_pages + 1);
	KUNIT_EXPECT_EQ(test, rqstp->rq_arg.tail[0].iov_len, sizeof(tail));
	KUNIT_ASSERT_EQ(test, read_bytes_from_xdr_buf(&rqstp->rq_arg, 0, got,
						      len), 0);
	KUNIT_EXPECT_MEMEQ(test, got, want, len);
	/* Its READ is then held (arg-pages, reply room not short). */
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_unswap(rqstp, dr);
	rqstp->rq_arg.pages = NULL;
	rqstp->rq_arg.page_len = 0;
	rqstp->rq_arg.tail[0].iov_len = 0;
	rqstp->rq_arg.head[0].iov_base = svcsock_region_args(test, r);
	rqstp->rq_arg.len = SVCSOCK_REGION_ARGS;
	svcsock_region_free_dr(r, dr);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
}

/*
 * Case 9b (design §2.5): an arg-pages call whose READ would fill the reply
 * room is admitted with its pages clamped to the room less one; RED: the
 * base sends it outside (unconfined "reply-pages").
 */
static void svcsock_rx_region_arg_clamp_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");
	struct page **next = rqstp->rq_next_page;
	struct page *pay;

	pay = svcsock_rx_alloc_page(test);
	KUNIT_ASSERT_NOT_NULL(test, pay);
	rqstp->rq_arg.pages = &pay;
	rqstp->rq_arg.page_len = 100;
	rqstp->rq_arg.len = SVCSOCK_REGION_ARGS + 100;
	rqstp->rq_next_page = rqstp->rq_page_end - 3;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	KUNIT_EXPECT_EQ(test, rqstp->rq_rx_region_count, 2U);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	svc_tcp_rx_region_unconfine(rqstp);
	rqstp->rq_next_page = next;
	rqstp->rq_arg.pages = NULL;
	rqstp->rq_arg.page_len = 0;
	rqstp->rq_arg.len = SVCSOCK_REGION_ARGS;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
}

/*
 * No-defer (design §2.2).  A region park cannot fail: a call whose head
 * fills its page parks (never the "no-defer" exit), in a deferral of order
 * 1 at most (case 4 asserts a re-park reuses it).  A guard: the base parks
 * with a GFP_KERNEL kmalloc of the same deferral, so the check is the exit
 * and the green run's WARN-free order bound.
 */
static void svcsock_rx_region_no_defer_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 8, 4);
	struct svc_rqst *rqstp = r->fx->rqstp;
	long unconfined = svcsock_region_stat(test, r, "read_unconfined");
	struct svc_deferred_req *dr;
	struct ubuf_info *ubuf;
	void *head = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, head);
	KUNIT_ASSERT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	svcsock_region_read(test, rqstp, 3);
	ubuf = svcsock_region_send(r, 1);

	rqstp->rq_arg.head[0].iov_base = head;
	rqstp->rq_arg.head[0].iov_len = PAGE_SIZE;
	rqstp->rq_arg.len = PAGE_SIZE;
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), -EAGAIN);
	clear_bit(RQ_DROPME, &rqstp->rq_flags);
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	ubuf->ops->complete(NULL, ubuf, true);
	svc_tcp_rx_region_kunit_flush();
	dr = svcsock_region_replay(test, r);
	KUNIT_EXPECT_LE(test, ksize(dr), PAGE_SIZE << 1);
	KUNIT_EXPECT_EQ(test, dr->argslen << 2, (int)PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_read(rqstp, 3), 0);
	KUNIT_EXPECT_TRUE(test, svc_rqst_rx_region_held(rqstp));
	svc_tcp_rx_region_unconfine(rqstp);
	svcsock_region_free_dr(r, dr);
	rqstp->rq_arg.head[0].iov_base = svcsock_region_args(test, r);
	rqstp->rq_arg.head[0].iov_len = SVCSOCK_REGION_ARGS;
	rqstp->rq_arg.len = SVCSOCK_REGION_ARGS;
	KUNIT_EXPECT_EQ(test, svcsock_region_stat(test, r, "read_unconfined"),
			unconfined);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 8U);
}

/*
 * S9.  A return on a closing connection reserves nothing and replays
 * nothing: its waiters stay until the drain drops them.
 */
static void svcsock_rx_region_share_reserve_dead_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 11, 20);
	struct svc_sock *svsk = r->fx->svsk;
	struct ubuf_info *a;

	svcsock_rx_conn_share(test, "10");
	a = svcsock_region_admit_send(test, r, 7);
	svcsock_region_conn_waits(test, r, 4);
	set_bit(XPT_DEAD, &svsk->sk_xprt.xpt_flags);

	svcsock_region_complete(a);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test,
			list_count_nodes(&svsk->sk_rx_region_waiters), 1);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_xprt.xpt_deferred));

	svc_tcp_rx_region_kunit_conn_drain(svsk);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_xprt.xpt_deferred));
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 11U);
}

/*
 * S10.  A smaller waiter behind one that does not fit within B is admitted
 * on the return that makes room for it, as at base (B = 16): the
 * 4-page head waits, the 2-page waiter behind it is reserved and replayed,
 * and the head is admitted on a later return.
 */
static void svcsock_rx_region_share_behind_misfit_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 16, 16);
	struct svc_sock *svsk = r->fx->svsk;
	struct ubuf_info *u[4], *one, *two = NULL, *four = NULL;
	struct svc_deferred_req *dr;
	unsigned int i;

	for (i = 0; i < 3; i++)
		u[i] = svcsock_region_admit_send(test, r, 4);
	u[3] = svcsock_region_admit_send(test, r, 2);
	one = svcsock_region_admit_send(test, r, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 15);
	svcsock_region_conn_waits(test, r, 4);
	svcsock_region_conn_waits(test, r, 2);
	KUNIT_EXPECT_EQ(test,
			list_count_nodes(&svsk->sk_rx_region_waiters), 2);

	/* The 1-page reply returns: 14 + 4 > B, the head waits; 14 + 2 fits. */
	svcsock_region_complete(one);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&svsk->sk_xprt.xpt_deferred), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 16);
	KUNIT_EXPECT_EQ(test,
			list_count_nodes(&svsk->sk_rx_region_waiters), 1);
	if (!list_empty(&svsk->sk_xprt.xpt_deferred)) {
		dr = svcsock_region_replay(test, r);
		KUNIT_EXPECT_EQ(test, dr->rx_region.count, 2U);
		two = svcsock_region_admit_send(test, r, 2);
		svcsock_region_free_dr(r, dr);
	}

	/* A 4-page reply returns: 12 + 4 <= B, the head is admitted. */
	svcsock_region_complete(u[0]);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	while (!list_empty(&svsk->sk_xprt.xpt_deferred)) {
		dr = svcsock_region_replay(test, r);
		if (dr->rx_region.count == 4U && !four)
			four = svcsock_region_admit_send(test, r, 4);
		else if (!two)
			two = svcsock_region_admit_send(test, r, 2);
		svcsock_region_free_dr(r, dr);
	}
	KUNIT_EXPECT_NOT_NULL(test, four);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 16);

	for (i = 1; i < ARRAY_SIZE(u); i++)
		svcsock_region_complete(u[i]);
	svcsock_region_complete(two);
	svcsock_region_complete(four);
	KUNIT_EXPECT_FALSE(test, svsk->sk_rx_region_stalled);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 16U);
}

/*
 * S11.  A waiter larger than a manual connection share is admitted by the
 * return that empties the connection ("a connection holding nothing may take
 * one READ larger than the share"): share 4, a 3-page READ in flight, a
 * 5-page READ waits, the 3-page reply returns and reserves the 5 pages.
 * Nothing is left to wake the waiter after that return.
 */
static void svcsock_rx_region_share_oversize_waiter_test(struct kunit *test)
{
	struct svcsock_region *r = svcsock_region_alloc(test, 16, 16);
	struct svc_sock *svsk = r->fx->svsk;
	struct ubuf_info *a, *b = NULL;
	struct svc_deferred_req *dr;

	svcsock_rx_conn_share(test, "4");
	a = svcsock_region_admit_send(test, r, 3);
	svcsock_region_conn_waits(test, r, 5);
	KUNIT_EXPECT_EQ(test,
			list_count_nodes(&svsk->sk_rx_region_waiters), 1);

	svcsock_region_complete(a);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&svsk->sk_xprt.xpt_deferred), 1);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 5);
	if (!list_empty(&svsk->sk_xprt.xpt_deferred)) {
		dr = svcsock_region_replay(test, r);
		b = svcsock_region_admit_send(test, r, 5);
		svcsock_region_free_dr(r, dr);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 5);
	svcsock_region_complete(b);
	KUNIT_EXPECT_EQ(test, atomic_read(&svsk->sk_rx_region_inflight), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&svsk->sk_rx_region_waiters));
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_region_kunit_read_free(), 16U);
}

/*
 * What the module loaded with, no svc_tcp_rx_region_reads given: a server
 * booted that way serves NFSD READs unconfined, Y being the override that
 * confines them to the rx region.  The suite's other cases were written
 * for READs unconfined unless they switch confinement on, so the suite
 * runs with it off and puts the boot value back when it ends.
 */
static bool svcsock_rx_boot_reads;

static void svcsock_rx_region_reads_boot_default_test(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, svcsock_rx_boot_reads);
}

/*
 * Whether a complete record leaves XPT_DATA set follows what the socket
 * still holds: a later record's bytes keep it, an empty socket clears it
 * and the next arrival's data_ready sets it again.
 */
enum { SVCSOCK_RX_EMPTY_BODY = 7 * XDR_UNIT + 12 };

struct svcsock_rx_empty {
	struct svcsock_rx_fixture *fx;
	struct svc_sock *svsk;
	struct svc_pool *pool;
	struct socket *csock;
};

static struct svcsock_rx_empty *svcsock_rx_empty_alloc(struct kunit *test)
{
	struct svcsock_rx_empty *e = kunit_kzalloc(test, sizeof(*e), GFP_KERNEL);
	struct socket *ssock[1], *csock[1];

	KUNIT_ASSERT_NOT_NULL(test, e);
	e->fx = svcsock_rx_real_fixture_pages(test, 8);
	svcsock_rx_loopback_conns(test, ssock, csock, 1);
	e->csock = csock[0];
	/* The pool svc_xprt_enqueue() picks for the service: its only one. */
	e->pool = &e->fx->rqstp->rq_server->sv_pools[0];
	e->svsk = svcsock_rx_tcp_attach(test, e->fx->svsk, ssock[0]);
	return e;
}

static void svcsock_rx_empty_send(struct kunit *test,
				  struct svcsock_rx_empty *e,
				  const u8 *buf, unsigned int len)
{
	struct kvec vec = { .iov_base = (void *)buf, .iov_len = len };
	struct msghdr msg = {};

	KUNIT_ASSERT_EQ(test,
			kernel_sendmsg(e->csock, &msg, &vec, 1, len), (int)len);
}

/* One recvfrom pass on a transport the way the pool hands it over. */
static int svcsock_rx_empty_pass(struct svcsock_rx_empty *e,
				 struct svc_rqst *rqstp)
{
	set_bit(XPT_BUSY, &e->svsk->sk_xprt.xpt_flags);
	return svc_tcp_recvfrom(rqstp);
}

static void svcsock_rx_empty_drain_pool(struct svcsock_rx_empty *e)
{
	while (lwq_dequeue(&e->pool->sp_xprts, struct svc_xprt, xpt_ready))
		percpu_counter_dec(&e->pool->sp_sockets_queued);
}

/* The arrival reached svc_xprt_enqueue(): the transport is on the pool's queue. */
static void svcsock_rx_expect_enqueued(struct kunit *test,
				       struct svcsock_rx_empty *e)
{
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&e->pool->sp_sockets_queued), 1);
	KUNIT_EXPECT_FALSE(test, lwq_empty(&e->pool->sp_xprts));
}

static void svcsock_rx_complete_empty_test(struct kunit *test)
{
	enum { REC = sizeof(rpc_fraghdr) + SVCSOCK_RX_EMPTY_BODY };
	struct svcsock_rx_empty *e = svcsock_rx_empty_alloc(test);
	u8 rec[REC];
	int ret;

	svcsock_rx_fill_record(rec, SVCSOCK_RX_EMPTY_BODY, true, RPC_CALL,
			       RPC_AUTH_NULL);
	svcsock_rx_empty_send(test, e, rec, sizeof(rec));
	KUNIT_ASSERT_TRUE(test, test_bit(XPT_DATA, &e->svsk->sk_xprt.xpt_flags));

	ret = svcsock_rx_empty_pass(e, e->fx->rqstp);
	KUNIT_EXPECT_EQ(test, ret, (int)SVCSOCK_RX_EMPTY_BODY);
	KUNIT_EXPECT_FALSE(test,
			   test_bit(XPT_DATA, &e->svsk->sk_xprt.xpt_flags));
	svcsock_rx_empty_drain_pool(e);
}

static void svcsock_rx_complete_queued_test(struct kunit *test)
{
	enum { REC = sizeof(rpc_fraghdr) + SVCSOCK_RX_EMPTY_BODY };
	struct svcsock_rx_empty *e = svcsock_rx_empty_alloc(test);
	u8 rec[2 * REC];
	int ret;

	svcsock_rx_fill_record(rec, SVCSOCK_RX_EMPTY_BODY, true, RPC_CALL,
			       RPC_AUTH_NULL);
	svcsock_rx_fill_record(rec + REC, SVCSOCK_RX_EMPTY_BODY, true,
			       RPC_CALL, RPC_AUTH_NULL);
	/* Record N whole, then only the first bytes of N+1's marker */
	svcsock_rx_empty_send(test, e, rec, REC + 2);

	ret = svcsock_rx_empty_pass(e, e->fx->rqstp);
	KUNIT_EXPECT_EQ(test, ret, (int)SVCSOCK_RX_EMPTY_BODY);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &e->svsk->sk_xprt.xpt_flags));
	svcsock_rx_empty_drain_pool(e);

	/* The rest of N+1 arrives: its data_ready sets XPT_DATA again. */
	clear_bit(XPT_DATA, &e->svsk->sk_xprt.xpt_flags);
	/* the thread that took the queued transport is done with it */
	clear_bit(XPT_BUSY, &e->svsk->sk_xprt.xpt_flags);
	svcsock_rx_empty_send(test, e, rec + REC + 2, REC - 2);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &e->svsk->sk_xprt.xpt_flags));
	svcsock_rx_expect_enqueued(test, e);
	svcsock_rx_empty_drain_pool(e);
}

static void svcsock_rx_complete_arrival_test(struct kunit *test)
{
	enum { REC = sizeof(rpc_fraghdr) + SVCSOCK_RX_EMPTY_BODY };
	struct svcsock_rx_empty *e = svcsock_rx_empty_alloc(test);
	struct svc_rqst *next;
	u8 rec[REC];
	int ret;

	svcsock_rx_fill_record(rec, SVCSOCK_RX_EMPTY_BODY, true, RPC_CALL,
			       RPC_AUTH_NULL);
	svcsock_rx_empty_send(test, e, rec, sizeof(rec));
	ret = svcsock_rx_empty_pass(e, e->fx->rqstp);
	KUNIT_ASSERT_EQ(test, ret, (int)SVCSOCK_RX_EMPTY_BODY);
	KUNIT_ASSERT_FALSE(test,
			   test_bit(XPT_DATA, &e->svsk->sk_xprt.xpt_flags));
	svcsock_rx_empty_drain_pool(e);

	/* The next record arrives later: data_ready re-arms it to complete. */
	svcsock_rx_empty_send(test, e, rec, sizeof(rec));
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &e->svsk->sk_xprt.xpt_flags));
	svcsock_rx_expect_enqueued(test, e);
	svcsock_rx_empty_drain_pool(e);
	next = svcsock_rx_real_request(test, e->fx->rqstp->rq_server, e->svsk);
	ret = svcsock_rx_empty_pass(e, next);
	KUNIT_EXPECT_EQ(test, ret, (int)SVCSOCK_RX_EMPTY_BODY);
}

/*
 * A transport left waiting for a place in a target's window whose record
 * then completes without drawing one (the copy branch) no longer waits:
 * a stale wait would hold off the next svc_data_ready().
 */
static void svcsock_rx_complete_forgets_target_wait_test(struct kunit *test)
{
	enum { REC = sizeof(rpc_fraghdr) + SVCSOCK_RX_EMPTY_BODY };
	struct svcsock_rx_empty *e = svcsock_rx_empty_alloc(test);
	u8 rec[REC];
	int ret;

	svc_tcp_rx_target_kunit_park(e->svsk);
	KUNIT_ASSERT_TRUE(test, svc_tcp_rx_target_kunit_waiting(e->svsk));

	svcsock_rx_fill_record(rec, SVCSOCK_RX_EMPTY_BODY, true, RPC_CALL,
			       RPC_AUTH_NULL);
	svcsock_rx_empty_send(test, e, rec, sizeof(rec));
	ret = svcsock_rx_empty_pass(e, e->fx->rqstp);
	KUNIT_ASSERT_EQ(test, ret, (int)SVCSOCK_RX_EMPTY_BODY);
	KUNIT_EXPECT_FALSE(test, svc_tcp_rx_target_kunit_waiting(e->svsk));
	svcsock_rx_empty_drain_pool(e);

	/* The next arrival's data_ready reaches svc_xprt_enqueue(). */
	svcsock_rx_empty_send(test, e, rec, sizeof(rec));
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &e->svsk->sk_xprt.xpt_flags));
	svcsock_rx_expect_enqueued(test, e);
	svcsock_rx_empty_drain_pool(e);
}

/* The peek tells an empty socket from a short header. */
static void svcsock_rx_peek_empty_partial_test(struct kunit *test)
{
	struct svcsock_rx_empty *e = svcsock_rx_empty_alloc(test);
	struct svc_xprt *xprt = &e->svsk->sk_xprt;
	struct svc_call_peek pk = {};
	static const u8 two[2] = { 0x80, 0 };

	set_bit(XPT_BUSY, &xprt->xpt_flags);
	KUNIT_EXPECT_EQ(test, xprt->xpt_ops->xpo_peek_call(xprt, &pk), -ENODATA);
	svcsock_rx_empty_send(test, e, two, sizeof(two));
	KUNIT_EXPECT_EQ(test, xprt->xpt_ops->xpo_peek_call(xprt, &pk),
			-EINPROGRESS);
	svcsock_rx_empty_drain_pool(e);
	clear_bit(XPT_BUSY, &xprt->xpt_flags);
}

/*
 * The WRITE gate (svc_tcp_rx_loan_tiles()).  A 4K WRITE as ENA hands it in
 * with 4K pages: the segment's TCP payload starts at page offset 130 of
 * its first frag (NET_SKB_PAD headroom plus the headers) and each later
 * frag starts at offset 64 and ends at 64 + 3712.  The payload spans two
 * frags with a mid-page joint at a 2 mod 4 page offset, which no device
 * takes direct, so a loan of it would bounce: it is copied instead, and
 * draws no credit.  Each shape is a call header (4-byte aligned, as XDR
 * lays it out), the 4K payload, and what follows it: nothing for an NFSv3
 * WRITE; the GETATTR of an NFSv4.2 SEQUENCE, PUTFH, WRITE, GETATTR.
 */
#define SVCSOCK_RX_ENA_FIRST_OFF	130
#define SVCSOCK_RX_ENA_OFF		64
#define SVCSOCK_RX_ENA_LEN		3712

struct svcsock_rx_gate_shape {
	const char	*name;
	unsigned int	header;		/* body bytes before the payload */
	unsigned int	trailer;	/* body bytes after it */
};

static const struct svcsock_rx_gate_shape svcsock_rx_gate_shapes[] = {
	{ "v3 WRITE", 32 * XDR_UNIT, 0 },
	{ "v4.2 SEQUENCE PUTFH WRITE GETATTR", 59 * XDR_UNIT, 4 * XDR_UNIT },
};

static void svcsock_rx_gate_shape_desc(const struct svcsock_rx_gate_shape *s,
				       char *desc)
{
	strscpy(desc, s->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(svcsock_rx_gate, svcsock_rx_gate_shapes,
		  svcsock_rx_gate_shape_desc);

static unsigned int svcsock_rx_gate_body(const struct svcsock_rx_gate_shape *s)
{
	return s->header + SZ_4K + s->trailer;
}

static u8 *svcsock_rx_gate_record(struct kunit *test,
				  const struct svcsock_rx_gate_shape *s)
{
	unsigned int body = svcsock_rx_gate_body(s);
	u8 *record = kunit_kzalloc(test, sizeof(rpc_fraghdr) + body,
				   GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, record);
	svcsock_rx_fill_record(record, body, true, RPC_CALL, RPC_AUTH_UNIX);
	return record;
}

static long svcsock_rx_loan_skipped(struct kunit *test)
{
	return svcsock_budget_stat(test, svc_tcp_rx_budget_kunit_read(),
				   "loan_skipped_unaligned");
}

/*
 * Receive @skb, the whole of @shape's record over @pages, and expect the
 * gate to have copied it from its first loaned skb: no loan taken, no
 * credit drawn, the skip counted once.
 */
static void svcsock_rx_gate_expect_copied(struct kunit *test,
					  struct svcsock_rx_fixture *fixture,
					  const struct svcsock_rx_gate_shape *shape,
					  struct sk_buff *skb,
					  struct page *pages[2],
					  const unsigned int refs[2])
{
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = skb->len };
	long skipped = svcsock_rx_loan_skipped(test);
	int ret;

	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb, 0,
				   skb->len);
	KUNIT_ASSERT_EQ(test, ret, (int)skb->len);
	KUNIT_EXPECT_TRUE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_COPY);
	KUNIT_EXPECT_EQ(test, state->reason, (u8)SVC_TCP_RX_REASON_UNALIGNED);
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 0U);
	KUNIT_EXPECT_FALSE(test, state->cr.linked);
	KUNIT_EXPECT_EQ(test, state->lt.body_bytes, svcsock_rx_gate_body(shape));
	KUNIT_EXPECT_EQ(test, page_ref_count(pages[0]), refs[0]);
	KUNIT_EXPECT_EQ(test, page_ref_count(pages[1]), refs[1]);
	KUNIT_EXPECT_EQ(test, svcsock_rx_loan_skipped(test), skipped + 1);
	kunit_kfree_skb(test, skb);
}

static void svcsock_rx_gate_ena_write_copied_test(struct kunit *test)
{
	const struct svcsock_rx_gate_shape *shape = test->param_value;
	const unsigned int first_len = SVCSOCK_RX_ENA_OFF + SVCSOCK_RX_ENA_LEN -
				       SVCSOCK_RX_ENA_FIRST_OFF;
	const unsigned int len = sizeof(rpc_fraghdr) +
				 svcsock_rx_gate_body(shape);
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct page *pages[2];
	unsigned int refs[2];
	struct sk_buff *skb;
	u8 *record;

	KUNIT_ASSERT_GT(test, len, first_len);
	KUNIT_ASSERT_LE(test, len - first_len, (unsigned int)SVCSOCK_RX_ENA_LEN);
	svc_tcp_rx_loan_tiled_only = true;
	record = svcsock_rx_gate_record(test, shape);
	skb = svcsock_rx_build_linear_skb(test, record, 0);
	pages[0] = svcsock_rx_add_frag(test, skb, 0, record, first_len,
				       SVCSOCK_RX_ENA_FIRST_OFF, &refs[0]);
	pages[1] = svcsock_rx_add_frag(test, skb, 1, record + first_len,
				       len - first_len, SVCSOCK_RX_ENA_OFF,
				       &refs[1]);

	svcsock_rx_gate_expect_copied(test, fixture, shape, skb, pages, refs);
}

/*
 * The same WRITEs with the body laid out at its own page offsets, joined
 * only at a page end and a page start (as a page-aligned receive hands
 * them in), split direct as a copy would: they are still loaned.
 */
static void svcsock_rx_gate_tiled_write_loaned_test(struct kunit *test)
{
	const struct svcsock_rx_gate_shape *shape = test->param_value;
	const unsigned int head = sizeof(rpc_fraghdr) + 7 * XDR_UNIT;
	const unsigned int first_len = PAGE_SIZE - 7 * XDR_UNIT;
	const unsigned int len = sizeof(rpc_fraghdr) +
				 svcsock_rx_gate_body(shape);
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = len };
	struct page *pages[2];
	unsigned int refs[2];
	struct sk_buff *skb;
	long skipped;
	u8 *record;
	int ret;

	if (PAGE_SIZE != SZ_4K)
		kunit_skip(test, "lays the body out on 4K pages");
	svc_tcp_rx_loan_tiled_only = true;
	record = svcsock_rx_gate_record(test, shape);
	skb = svcsock_rx_build_linear_skb(test, record, head);
	pages[0] = svcsock_rx_add_frag(test, skb, 0, record + head, first_len,
				       7 * XDR_UNIT, &refs[0]);
	pages[1] = svcsock_rx_add_frag(test, skb, 1, record + head + first_len,
				       len - head - first_len, 0, &refs[1]);
	skipped = svcsock_rx_loan_skipped(test);

	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skb, 0, len);
	KUNIT_ASSERT_EQ(test, ret, (int)len);
	KUNIT_EXPECT_TRUE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_MIXED);
	KUNIT_EXPECT_EQ(test, state->reason, (u8)SVC_TCP_RX_REASON_NONE);
	KUNIT_EXPECT_EQ(test, state->lt.refs_acquired, 2U);
	KUNIT_EXPECT_EQ(test, page_ref_count(pages[0]), refs[0] + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(pages[1]), refs[1] + 1);
	svcsock_rx_expect_bvec_bytes(test, state, record + head, len - head);
	KUNIT_EXPECT_EQ(test, svcsock_rx_loan_skipped(test), skipped);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_publish(fixture->svsk, fixture->rqstp), 0);
	svc_tcp_release_ctxt(&fixture->svsk->sk_xprt, state);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
	KUNIT_EXPECT_EQ(test, page_ref_count(pages[0]), refs[0]);
	KUNIT_EXPECT_EQ(test, page_ref_count(pages[1]), refs[1]);
	kunit_kfree_skb(test, skb);
}

/*
 * The same WRITEs with every piece at an XDR_UNIT-congruent page offset,
 * but the payload's first frag ending mid-page: the joint after it is a
 * gap under the page mask, so the record is copied.
 */
static void svcsock_rx_gate_midpage_joint_copied_test(struct kunit *test)
{
	const struct svcsock_rx_gate_shape *shape = test->param_value;
	const unsigned int head = sizeof(rpc_fraghdr) + 7 * XDR_UNIT;
	const unsigned int first_len = PAGE_SIZE / 2 - 7 * XDR_UNIT;
	const unsigned int len = sizeof(rpc_fraghdr) +
				 svcsock_rx_gate_body(shape);
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture_pages(test, 5);
	struct page *pages[2];
	unsigned int refs[2];
	struct sk_buff *skb;
	u8 *record;

	if (PAGE_SIZE != SZ_4K)
		kunit_skip(test, "lays the body out on 4K pages");
	svc_tcp_rx_loan_tiled_only = true;
	record = svcsock_rx_gate_record(test, shape);
	skb = svcsock_rx_build_linear_skb(test, record, head);
	pages[0] = svcsock_rx_add_frag(test, skb, 0, record + head, first_len,
				       7 * XDR_UNIT, &refs[0]);
	pages[1] = svcsock_rx_add_frag(test, skb, 1, record + head + first_len,
				       len - head - first_len, 0, &refs[1]);
	svcsock_rx_gate_expect_copied(test, fixture, shape, skb, pages, refs);
}

/*
 * A v3 WRITE over three skbs.  The first two lay the payload's first page
 * out in one page, split mid-page between them: the second runs on where
 * the loan's last entry ends, so it is no joint and the record stays
 * loaned.  The third starts mid-page after a page end: the record is
 * copied at that skb, the loans taken so far return, and the credit drawn
 * for it is kept until publish.
 */
static void svcsock_rx_gate_later_skb_copied_test(struct kunit *test)
{
	const struct svcsock_rx_gate_shape *shape = &svcsock_rx_gate_shapes[0];
	const unsigned int head = sizeof(rpc_fraghdr) + 7 * XDR_UNIT;
	const unsigned int split = PAGE_SIZE / 2;
	const unsigned int body = svcsock_rx_gate_body(shape);
	const unsigned int len = sizeof(rpc_fraghdr) + body;
	struct svcsock_rx_fixture *fixture = svcsock_rx_real_fixture(test, 4096);
	struct svc_tcp_rx_state *state = fixture->rqstp->rq_tcp_rx;
	struct svcsock_rx_actor_state actor = {};
	read_descriptor_t desc = { .count = len };
	struct sk_buff *skbs[3];
	struct page *pages[2];
	unsigned int refs[2], i;
	long skipped, avail;
	u32 credit;
	u8 *record;
	int ret;

	if (PAGE_SIZE != SZ_4K)
		kunit_skip(test, "lays the body out on 4K pages");
	svc_tcp_rx_loan_tiled_only = true;
	record = svcsock_rx_gate_record(test, shape);
	skbs[0] = svcsock_rx_build_linear_skb(test, record, head);
	pages[0] = svcsock_rx_add_frag(test, skbs[0], 0, record + head,
				       split - 7 * XDR_UNIT, 7 * XDR_UNIT,
				       &refs[0]);
	skbs[1] = svcsock_rx_build_linear_skb(test, record, 0);
	get_page(pages[0]);
	svcsock_rx_write(pages[0], split, record + sizeof(rpc_fraghdr) + split,
			 PAGE_SIZE - split);
	skb_add_rx_frag(skbs[1], 0, pages[0], split, PAGE_SIZE - split,
			PAGE_SIZE);
	refs[0] = page_ref_count(pages[0]);
	skbs[2] = svcsock_rx_build_linear_skb(test, record, 0);
	pages[1] = svcsock_rx_add_frag(test, skbs[2], 0,
				       record + sizeof(rpc_fraghdr) + PAGE_SIZE,
				       body - PAGE_SIZE, SVCSOCK_RX_ENA_OFF,
				       &refs[1]);
	skipped = svcsock_rx_loan_skipped(test);

	for (i = 0; i < 2; i++) {
		ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc,
					   skbs[i], 0, skbs[i]->len);
		KUNIT_ASSERT_EQ(test, ret, (int)skbs[i]->len);
	}
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_MIXED);
	KUNIT_EXPECT_EQ(test, svcsock_rx_loan_skipped(test), skipped);
	KUNIT_EXPECT_GT(test, state->lt.refs_acquired, 0U);
	/* Draw the record's region credit, as receive would. */
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			svcsock_rx_budget_off, NULL), 0);
	svc_tcp_rx_budget_kunit_configure(40, 10, 100);
	svcsock_rx_bounce_admit(test, fixture, len);
	credit = state->cr.credit;
	avail = svc_tcp_rx_budget_kunit_avail();

	ret = svcsock_rx_run_actor(fixture->rqstp, &actor, &desc, skbs[2], 0,
				   skbs[2]->len);
	KUNIT_ASSERT_EQ(test, ret, (int)skbs[2]->len);
	KUNIT_EXPECT_TRUE(test, actor.complete);
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_COPY);
	KUNIT_EXPECT_EQ(test, state->reason, (u8)SVC_TCP_RX_REASON_UNALIGNED);
	KUNIT_EXPECT_EQ(test, svcsock_rx_loan_skipped(test), skipped + 1);
	KUNIT_EXPECT_EQ(test, state->lt.refs_released, state->lt.refs_acquired);
	KUNIT_EXPECT_EQ(test, page_ref_count(pages[0]), refs[0]);
	KUNIT_EXPECT_EQ(test, page_ref_count(pages[1]), refs[1]);
	KUNIT_EXPECT_TRUE(test, state->cr.linked);
	KUNIT_EXPECT_EQ(test, state->cr.credit, credit);
	KUNIT_EXPECT_MEMEQ(test, page_address(fixture->rqstp->rq_pages[0]),
			   record + sizeof(rpc_fraghdr), PAGE_SIZE);
	KUNIT_EXPECT_MEMEQ(test, page_address(fixture->rqstp->rq_pages[1]),
			   record + sizeof(rpc_fraghdr) + PAGE_SIZE,
			   body - PAGE_SIZE);
	KUNIT_ASSERT_EQ(test,
			svc_tcp_rx_publish(fixture->svsk, fixture->rqstp), 0);
	/* A copied record is done at publish, and returns its credit. */
	KUNIT_EXPECT_EQ(test, state->mode, (u8)SVC_TCP_RX_EMPTY);
	KUNIT_EXPECT_FALSE(test, state->cr.linked);
	KUNIT_EXPECT_EQ(test, svc_tcp_rx_budget_kunit_avail(), avail + credit);
	for (i = 0; i < 3; i++)
		kunit_kfree_skb(test, skbs[i]);
}

static struct kunit_case svcsock_rx_test_cases[] = {
	KUNIT_CASE_PARAM(svcsock_rx_gate_ena_write_copied_test,
			 svcsock_rx_gate_gen_params),
	KUNIT_CASE_PARAM(svcsock_rx_gate_tiled_write_loaned_test,
			 svcsock_rx_gate_gen_params),
	KUNIT_CASE_PARAM(svcsock_rx_gate_midpage_joint_copied_test,
			 svcsock_rx_gate_gen_params),
	KUNIT_CASE(svcsock_rx_gate_later_skb_copied_test),
	KUNIT_CASE(svcsock_rx_complete_empty_test),
	KUNIT_CASE(svcsock_rx_complete_queued_test),
	KUNIT_CASE(svcsock_rx_complete_arrival_test),
	KUNIT_CASE(svcsock_rx_complete_forgets_target_wait_test),
	KUNIT_CASE(svcsock_rx_peek_empty_partial_test),
	KUNIT_CASE(svcsock_rx_param_auto_manual_test),
	KUNIT_CASE_PARAM(svcsock_rx_actor_split_test,
			 svcsock_rx_split_gen_params),
	KUNIT_CASE(svcsock_rx_multifragment_fresh_request_test),
	KUNIT_CASE(svcsock_rx_two_records_one_skb_test),
	KUNIT_CASE(svcsock_rx_prefix_only_then_loan_test),
	KUNIT_CASE_PARAM(svcsock_rx_socket_owned_clear_test,
			 svcsock_rx_clear_gen_params),
	KUNIT_CASE_PARAM(svcsock_rx_append_fault_outer_close_test,
			 svcsock_rx_fault_gen_params),
	KUNIT_CASE_PARAM(svcsock_rx_materialize_fault_outer_close_test,
			 svcsock_rx_fault_gen_params),
	KUNIT_CASE(svcsock_rx_mixed_geometry_lifetime_test),
	KUNIT_CASE(svcsock_rx_back_to_back_locked_heads_test),
	KUNIT_CASE(svcsock_rx_release_payload_test),
	KUNIT_CASE(svcsock_rx_small_record_copied_test),
	KUNIT_CASE_PARAM(svcsock_rx_write_placement_copy_test,
			 svcsock_rx_place_gen_params),
	KUNIT_CASE_PARAM(svcsock_rx_small_record_split_test,
			 svcsock_rx_split_gen_params),
	KUNIT_CASE(svcsock_rx_credit_fifo_test),
	KUNIT_CASE(svcsock_rx_credit_learn_test),
	KUNIT_CASE(svcsock_rx_geometry_test),
	KUNIT_CASE(svcsock_rx_credit_reserve_oldest_test),
	KUNIT_CASE(svcsock_rx_window_clamp_test),
	KUNIT_CASE(svcsock_rx_listener_window_test),
	KUNIT_CASE(svcsock_rx_listener_wscale_test),
	KUNIT_CASE(svcsock_rx_hold_buffer_test),
	KUNIT_CASE(svcsock_rx_hold_small_request_test),
	KUNIT_CASE(svcsock_rx_hold_small_request_floor_test),
	KUNIT_CASE(svcsock_rx_hold_floor_ratio_test),
	KUNIT_CASE(svcsock_rx_hold_again_test),
	KUNIT_CASE(svcsock_rx_lazy_hold_budget_none_test),
	KUNIT_CASE(svcsock_rx_lazy_hold_budget_zero_test),
	KUNIT_CASE(svcsock_rx_lazy_hold_late_budget_test),
	KUNIT_CASE_PARAM(svcsock_rx_overrun_release_test,
			 svcsock_rx_ovr_gen_params),
	KUNIT_CASE(svcsock_rx_overrun_drain_control_test),
	KUNIT_CASE(svcsock_rx_overrun_rehold_control_test),
	KUNIT_CASE(svcsock_rx_overrun_unheld_control_test),
	KUNIT_CASE(svcsock_rx_credit_rcvbuf_floor_test),
	KUNIT_CASE(svcsock_rx_credit_disable_waiters_test),
	KUNIT_CASE(svcsock_rx_credit_invalid_reset_test),
	KUNIT_CASE(svcsock_rx_credit_orphan_test),
	KUNIT_CASE(svcsock_rx_credit_orphan_region_test),
	KUNIT_CASE(svcsock_rx_credit_fallback_page_test),
	KUNIT_CASE(svcsock_rx_credit_reconfigure_inflight_test),
	KUNIT_CASE(svcsock_rx_credit_reconfigure_wakes_test),
	KUNIT_CASE(svcsock_rx_credit_wake_need_test),
	KUNIT_CASE(svcsock_rx_credit_copy_unwaits_test),
	KUNIT_CASE(svcsock_rx_credit_collapsed_unwaits_test),
	KUNIT_CASE(svcsock_rx_credit_copy_no_budget_test),
	KUNIT_CASE(svcsock_rx_credit_data_ready_test),
	KUNIT_CASE(svcsock_rx_set_want_test),
	KUNIT_CASE(svcsock_rx_want_data_ready_test),
	KUNIT_CASE(svcsock_rx_credit_default_budget_test),
	KUNIT_CASE(svcsock_rx_read_pool_test),
	KUNIT_CASE(svcsock_rx_read_pool_init_test),
#if IS_ENABLED(CONFIG_PAGE_POOL)
	KUNIT_CASE(svcsock_rx_region_take_give_test),
	KUNIT_CASE(svcsock_rx_region_unsplit_test),
	KUNIT_CASE(svcsock_rx_region_bind_reads_test),
	KUNIT_CASE(svcsock_rx_bounce_region_credit_test),
	KUNIT_CASE(svcsock_rx_bounce_region_multi_test),
	KUNIT_CASE(svcsock_rx_bounce_credit_short_test),
	KUNIT_CASE(svcsock_rx_bounce_consumer_test),
	KUNIT_CASE(svcsock_rx_bounce_region_short_test),
	KUNIT_CASE(svcsock_rx_bounce_locked_head_test),
	KUNIT_CASE(svcsock_rx_bounce_reserve_test),
	KUNIT_CASE(svcsock_rx_bounce_capacity_test),
	KUNIT_CASE(svcsock_rx_bounce_unsupported_test),
	KUNIT_CASE(svcsock_rx_bounce_credit_over_short_test),
	KUNIT_CASE(svcsock_rx_bounce_credit_over_test),
	KUNIT_CASE(svcsock_rx_bounce_budget_off_test),
	KUNIT_CASE(svcsock_rx_region_cache_test),
	KUNIT_CASE(svcsock_rx_region_shard_test),
	KUNIT_CASE(svcsock_rx_region_split_shards_test),
	KUNIT_CASE(svcsock_rx_region_pool_bounds_test),
	KUNIT_CASE(svcsock_rx_region_pool_defer_test),
#endif
	KUNIT_CASE(svcsock_rx_bounce_arena_test),
	KUNIT_CASE(svcsock_rx_budget_write_partition_test),
	KUNIT_CASE(svcsock_rx_credit_factor_bounds_test),
	KUNIT_CASE(svcsock_rx_capacity_plus_one_test),
	KUNIT_CASE(svcsock_rx_partial_save_restore_test),
	KUNIT_CASE(svcsock_rx_spare_none_test),
	KUNIT_CASE(svcsock_rx_spare_kept_test),
	KUNIT_CASE(svcsock_rx_park_loaned_test),
	KUNIT_CASE(svcsock_rx_park_copied_test),
	KUNIT_CASE(svcsock_rx_release_published_test),
	KUNIT_CASE(svcsock_rx_exclusion_table_test),
	KUNIT_CASE(svcsock_rx_materialize_test),
	KUNIT_CASE(svcsock_rx_locked_head_then_materialize_test),
	KUNIT_CASE(svcsock_rx_capacity_release_test),
	KUNIT_CASE(svcsock_rx_loan_table_fit_test),
	KUNIT_CASE(svcsock_rx_loan_1m_mtu9000_test),
	KUNIT_CASE(svcsock_rx_capacity_sizing_test),
	KUNIT_CASE(svcsock_rx_arena_bound_test),
	KUNIT_CASE(svcsock_rx_page_pool_recycle_test),
	KUNIT_CASE(svcsock_rx_page_pool_bulk_release_test),
	KUNIT_CASE(svcsock_rx_skb_region_pages_test),
	KUNIT_CASE(svcsock_rx_region_count_test),
	KUNIT_CASE(svcsock_rx_duplicate_cleanup_test),
	KUNIT_CASE(svcsock_rx_concurrent_release_test),
	KUNIT_CASE(svcsock_rx_exchange_test),
	KUNIT_CASE(svcsock_rx_max_capacity_reset_test),
	KUNIT_CASE(svcsock_rx_wrong_partial_owner_test),
	KUNIT_CASE(svcsock_rx_region_admit_send_test),
	KUNIT_CASE(svcsock_rx_region_unconfine_test),
	KUNIT_CASE(svcsock_rx_region_carve_failed_test),
	KUNIT_CASE(svcsock_rx_region_bind_recovers_test),
	KUNIT_CASE(svcsock_rx_region_read_unsplit_test),
	KUNIT_CASE(svcsock_rx_region_busy_page_test),
	KUNIT_CASE(svcsock_rx_region_park_grant_test),
	KUNIT_CASE(svcsock_rx_region_park_drop_test),
	KUNIT_CASE(svcsock_rx_region_dead_chain_test),
	KUNIT_CASE(svcsock_rx_region_share_test),
	KUNIT_CASE(svcsock_rx_region_unconfined_test),
	KUNIT_CASE(svcsock_rx_region_send_map_test),
	KUNIT_CASE(svcsock_rx_region_conn_wake_test),
	KUNIT_CASE(svcsock_rx_region_busy_escape_test),
	KUNIT_CASE(svcsock_rx_region_shared_budget_test),
	KUNIT_CASE(svcsock_rx_region_park_secure_test),
	KUNIT_CASE(svcsock_rx_region_split_pool_test),
	KUNIT_CASE(svcsock_rx_region_overrun_test),
	KUNIT_CASE(svcsock_rx_region_live_change_test),
	KUNIT_CASE(svcsock_rx_region_drop_kick_test),
	KUNIT_CASE(svcsock_rx_region_read_short_test),
	KUNIT_CASE(svcsock_rx_region_short_replay_test),
	KUNIT_CASE(svcsock_rx_region_arg_pages_test),
	KUNIT_CASE(svcsock_rx_region_park_receive_test),
	KUNIT_CASE(svcsock_rx_region_park_other_thread_test),
	KUNIT_CASE(svcsock_rx_region_park_free_test),
	KUNIT_CASE(svcsock_rx_region_replay_payload_test),
	KUNIT_CASE(svcsock_rx_region_arg_clamp_test),
	KUNIT_CASE(svcsock_rx_region_head_max_test),
	KUNIT_CASE(svcsock_rx_region_no_defer_test),
	KUNIT_CASE(svcsock_rx_region_short_order_test),
	KUNIT_CASE(svcsock_rx_region_join_shrunk_test),
	KUNIT_CASE(svcsock_rx_region_over_budget_test),
	KUNIT_CASE(svcsock_rx_region_rtc_miss_pages_test),
	KUNIT_CASE(svcsock_rx_region_kdl_test),
	KUNIT_CASE(svcsock_rx_region_dead_served_test),
	KUNIT_CASE(svcsock_rx_region_head_of_line_test),
	KUNIT_CASE(svcsock_rx_region_share_park_test),
	KUNIT_CASE(svcsock_rx_region_rtc_miss_share_test),
	KUNIT_CASE(svcsock_rx_region_rtc_miss_grant_test),
	KUNIT_CASE(svcsock_rx_region_rtc_miss_early_test),
	KUNIT_CASE(svcsock_rx_region_escaped_capacity_test),
	KUNIT_CASE(svcsock_rx_region_share_max_read_test),
	KUNIT_CASE(svcsock_rx_region_share_rule_test),
	KUNIT_CASE(svcsock_rx_region_share_conns_test),
	KUNIT_CASE(svcsock_rx_region_share_mixed_test),
	KUNIT_CASE(svcsock_rx_region_share_small_test),
	KUNIT_CASE(svcsock_rx_region_share_many_conns_test),
	KUNIT_CASE(svcsock_rx_region_share_manual_test),
	KUNIT_CASE(svcsock_rx_region_share_reserve_test),
	KUNIT_CASE(svcsock_rx_region_share_reserve_unconfined_test),
	KUNIT_CASE(svcsock_rx_region_share_reserve_dead_test),
	KUNIT_CASE(svcsock_rx_region_share_behind_misfit_test),
	KUNIT_CASE(svcsock_rx_region_share_oversize_waiter_test),
	KUNIT_CASE(svcsock_rx_credit_stock_test),
	KUNIT_CASE(svcsock_rx_credit_stock_record_test),
	KUNIT_CASE(svcsock_rx_credit_stock_learn_test),
	KUNIT_CASE(svcsock_rx_bounce_stocked_test),
	KUNIT_CASE(svcsock_rx_credit_stock_live_change_test),
	KUNIT_CASE(svcsock_rx_credit_stock_netns_test),
	KUNIT_CASE(svcsock_rx_second_consumer_test),
	KUNIT_CASE(svcsock_rx_default_sizing_test),
	KUNIT_CASE(svcsock_rx_floor_follows_threads_test),
	KUNIT_CASE(svcsock_rx_carve_at_configured_threads_test),
	KUNIT_CASE(svcsock_rx_dsr_per_pool_test),
	KUNIT_CASE(svcsock_rx_dsr_raise_lower_test),
	KUNIT_CASE(svcsock_rx_dsr_start_failure_test),
	KUNIT_CASE(svcsock_rx_dsr_start_failure_min_test),
	KUNIT_CASE(svcsock_rx_consumer_rebind_test),
	KUNIT_CASE(svcsock_rx_region_default_off_test),
	KUNIT_CASE(svcsock_rx_region_reads_boot_default_test),
	KUNIT_CASE(svcsock_rx_computed_default_test),
	KUNIT_CASE(svcsock_rx_netns_lend_test),
	KUNIT_CASE(svcsock_rx_rcvbuf_default_test),
	KUNIT_CASE(svcsock_rx_computed_default_admit_test),
	KUNIT_CASE(svcsock_rx_computed_default_admit_start_test),
	KUNIT_CASE(svcsock_rx_restage_default_test),
	KUNIT_CASE(svcsock_rx_restage_stop_test),
	{}
};

/*
 * The suite exercises the loan paths directly, so every test starts with
 * a default budget to loan against, whatever the host has set; the suite
 * puts the host's budgets back when it ends.  The fixtures' pages are not
 * the region's, so the budget is never charged; a test about credit sets
 * the budgets it needs itself.
 */
static unsigned int svcsock_rx_saved_copy_below;
static bool svcsock_rx_saved_tiled_only;

static int svcsock_rx_test_init(struct kunit *test)
{
	svcsock_rx_saved_copy_below = svc_tcp_rx_copy_below;
	svcsock_rx_saved_tiled_only = svc_tcp_rx_loan_tiled_only;
	/* a clamp the default budget lends under */
	svc_tcp_rx_budget_kunit_rcvbuf(svc_tcp_rx_kunit_rcvbuf_min());
	svc_tcp_rx_budget_kunit_default(SVCSOCK_RX_LOAN_BUDGET, 0);
	svc_tcp_rx_copy_below = 0;	/* the loan tests use small records */
	/* and lay frags out anywhere; the gate tests turn it back on */
	svc_tcp_rx_loan_tiled_only = false;
	return 0;
}

static void svcsock_rx_test_exit(struct kunit *test)
{
	svc_tcp_rx_copy_below = svcsock_rx_saved_copy_below;
	svc_tcp_rx_loan_tiled_only = svcsock_rx_saved_tiled_only;
}

static int svcsock_rx_suite_init(struct kunit_suite *suite)
{
	svcsock_rx_tainted_before = test_taint(TAINT_WARN);
	svc_tcp_rx_kunit_save();
	svcsock_rx_boot_reads = svc_tcp_rx_region_kunit_reads_on();
	svc_tcp_rx_region_kunit_reads(false);
	return 0;
}

static void svcsock_rx_suite_exit(struct kunit_suite *suite)
{
	svc_tcp_rx_region_kunit_reads(svcsock_rx_boot_reads);
	svc_tcp_rx_kunit_restore();
}

static struct kunit_suite svcsock_rx_test_suite = {
	.name = "sunrpc-svcsock-rx",
	.suite_init = svcsock_rx_suite_init,
	.suite_exit = svcsock_rx_suite_exit,
	.init = svcsock_rx_test_init,
	.exit = svcsock_rx_test_exit,
	.test_cases = svcsock_rx_test_cases,
};

kunit_test_suite(svcsock_rx_test_suite);

/*
 * svc_authenticate() and svc_authorise() get and put the call's auth flavor
 * ops.  A flavor sunrpc itself provides must not touch sunrpc's module
 * refcount, and a flavor another module provides must pin that module from
 * get to put.
 */
#define SVCAUTH_REF_ROUNDS	1024

static void svcauth_builtin_flavor_takes_no_module_ref(struct kunit *test)
{
	static const rpc_authflavor_t flavors[] = {
		RPC_AUTH_NULL, RPC_AUTH_UNIX, RPC_AUTH_TLS,
	};
	unsigned int f, i;

	for (f = 0; f < ARRAY_SIZE(flavors); f++) {
		struct auth_ops *aops = svc_get_auth_ops(flavors[f]);
		struct module *owner;

		KUNIT_ASSERT_NOT_NULL(test, aops);
		KUNIT_EXPECT_EQ(test, aops->flavour, flavors[f]);
		KUNIT_EXPECT_FALSE(test, svc_auth_ops_needs_module_ref(aops));
		owner = aops->owner;
		svc_put_auth_ops(aops);

#if IS_ENABLED(CONFIG_MODULE_UNLOAD)
		/*
		 * sunrpc built in has no module and no refcount to watch;
		 * the decision above is then the whole check.
		 */
		if (!owner)
			continue;

		/*
		 * Other RPC traffic may move the count meanwhile, so hold
		 * SVCAUTH_REF_ROUNDS gets at once: a per-call reference
		 * would move it by that many, and live traffic by far less
		 * than half of it in either direction.
		 */
		{
			int before, held, after;

			before = module_refcount(owner);
			for (i = 0; i < SVCAUTH_REF_ROUNDS; i++)
				KUNIT_ASSERT_PTR_EQ(test,
						    svc_get_auth_ops(flavors[f]),
						    aops);
			held = module_refcount(owner);
			for (i = 0; i < SVCAUTH_REF_ROUNDS; i++)
				svc_put_auth_ops(aops);
			after = module_refcount(owner);

			KUNIT_EXPECT_LT(test, abs(held - before),
					SVCAUTH_REF_ROUNDS / 2);
			KUNIT_EXPECT_LT(test, abs(after - held),
					SVCAUTH_REF_ROUNDS / 2);
			/*
			 * module_put() stops at zero, so unbalanced puts show
			 * as a count below zero, never as a delta of 1024.
			 */
			KUNIT_EXPECT_GE(test, after, 0);
		}
#else
		(void)owner;
		(void)i;
#endif
	}
}

#if IS_ENABLED(CONFIG_MODULE_UNLOAD)
static struct module svcauth_kunit_foreign_owner = {
	.state = MODULE_STATE_LIVE,
	.name = "svcauth_kunit_foreign",
};

/* A stray AUTH_DES call while the test flavor is registered is refused. */
static enum svc_auth_status svcauth_kunit_foreign_accept(struct svc_rqst *rqstp)
{
	rqstp->rq_auth_stat = rpc_autherr_badcred;
	return SVC_DENIED;
}

static int svcauth_kunit_foreign_release(struct svc_rqst *rqstp)
{
	return 0;
}

static struct auth_ops svcauth_kunit_foreign_ops = {
	.name		= "kunit-foreign",
	.flavour	= RPC_AUTH_DES,
	.accept		= svcauth_kunit_foreign_accept,
	.release	= svcauth_kunit_foreign_release,
};
#endif

static void svcauth_foreign_flavor_pins_owner(struct kunit *test)
{
#if IS_ENABLED(CONFIG_MODULE_UNLOAD)
	struct module *owner = &svcauth_kunit_foreign_owner;
	struct auth_ops *aops;

	/* a live, unreferenced module: MODULE_REF_BASE (1) in kernel/module */
	atomic_set(&owner->refcnt, 1);
	svcauth_kunit_foreign_ops.owner = owner;
	if (svc_auth_register(RPC_AUTH_DES, &svcauth_kunit_foreign_ops))
		kunit_skip(test, "RPC_AUTH_DES slot already registered");

	KUNIT_EXPECT_TRUE(test,
			  svc_auth_ops_needs_module_ref(&svcauth_kunit_foreign_ops));
	aops = svc_get_auth_ops(RPC_AUTH_DES);
	KUNIT_EXPECT_PTR_EQ(test, aops, &svcauth_kunit_foreign_ops);
	KUNIT_EXPECT_EQ(test, module_refcount(owner), 1);
	if (aops)
		svc_put_auth_ops(aops);
	KUNIT_EXPECT_EQ(test, module_refcount(owner), 0);

	/* a module on its way out is not handed to a new call */
	owner->state = MODULE_STATE_GOING;
	KUNIT_EXPECT_NULL(test, svc_get_auth_ops(RPC_AUTH_DES));
	KUNIT_EXPECT_EQ(test, module_refcount(owner), 0);
	owner->state = MODULE_STATE_LIVE;

	svc_auth_unregister(RPC_AUTH_DES);
	synchronize_rcu();
#else
	kunit_skip(test, "needs CONFIG_MODULE_UNLOAD to count module references");
#endif
}

static struct kunit_case svcauth_modref_test_cases[] = {
	KUNIT_CASE(svcauth_builtin_flavor_takes_no_module_ref),
	KUNIT_CASE(svcauth_foreign_flavor_pins_owner),
	{}
};

static struct kunit_suite svcauth_modref_test_suite = {
	.name = "sunrpc-svcauth-modref",
	.test_cases = svcauth_modref_test_cases,
};

kunit_test_suite(svcauth_modref_test_suite);

/*
 * rpc_clnt task shards (clnt.c).  The client's one transport is a loopback
 * TCP port nobody listens on, so a task takes a request slot, joins its
 * shard's list and retries the refused connect every 3 s until it is killed
 * or cancelled: the shape of a server that went away.  A parked task sleeps
 * in its prepare step, bound to the client but on no shard's list.
 * Shards follow the clnt's own count and CPU mapping (cl_task_nshards,
 * cpu & (cl_task_nshards - 1)).
 */
#define CLNT_SHARD_TEST_PORT	9	/* discard */
#define CLNT_SHARD_TEST_WAIT	(5 * HZ)

struct clnt_shard_fixture {
	struct rpc_clnt *clnt;
	struct rpc_task **tasks;	/* nr_cpu_ids + 1 entries */
	unsigned int ntasks;
	struct rpc_wait_queue park;
	bool unpark;
	struct rpc_auth gss_auth;	/* clnt_shard_gss_release_test */
};

static void clnt_shard_encode(struct rpc_rqst *req, struct xdr_stream *xdr,
			      const void *obj)
{
}

static int clnt_shard_decode(struct rpc_rqst *req, struct xdr_stream *xdr,
			     void *obj)
{
	return 0;
}

static const struct rpc_procinfo clnt_shard_procs[] = {
	{
		.p_proc = 0,
		.p_encode = clnt_shard_encode,
		.p_decode = clnt_shard_decode,
		.p_name = "NULL",
	},
};

static unsigned int clnt_shard_counts[ARRAY_SIZE(clnt_shard_procs)];

static const struct rpc_version clnt_shard_version = {
	.number = 1,
	.nrprocs = ARRAY_SIZE(clnt_shard_procs),
	.procs = clnt_shard_procs,
	.counts = clnt_shard_counts,
};

static const struct rpc_version *clnt_shard_versions[] = {
	NULL,
	&clnt_shard_version,
};

static const struct rpc_program clnt_shard_program;
static struct rpc_stat clnt_shard_stats = {
	.program = &clnt_shard_program,
};

static const struct rpc_program clnt_shard_program = {
	.name = "kunit-shard",
	.number = 0x20000999,
	.nrvers = ARRAY_SIZE(clnt_shard_versions),
	.version = clnt_shard_versions,
	.stats = &clnt_shard_stats,
};

static void clnt_shard_done(struct rpc_task *task, void *data)
{
}

static const struct rpc_call_ops clnt_shard_run_ops = {
	.rpc_call_done = clnt_shard_done,
};

static void clnt_shard_park_prepare(struct rpc_task *task, void *data)
{
	struct clnt_shard_fixture *f = data;

	if (!READ_ONCE(f->unpark)) {
		rpc_sleep_on(&f->park, task, NULL);
		return;
	}
	rpc_exit(task, -ECANCELED);
}

static const struct rpc_call_ops clnt_shard_park_ops = {
	.rpc_call_prepare = clnt_shard_park_prepare,
	.rpc_call_done = clnt_shard_done,
};

static struct clnt_shard_fixture *clnt_shard_setup(struct kunit *test)
{
	struct sockaddr_in sin = {
		.sin_family = AF_INET,
		.sin_port = htons(CLNT_SHARD_TEST_PORT),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	struct rpc_create_args args = {
		.net = &init_net,
		.protocol = XPRT_TRANSPORT_TCP,
		.address = (struct sockaddr *)&sin,
		.addrsize = sizeof(sin),
		.servername = "kunit-shard",
		.program = &clnt_shard_program,
		.version = 1,
		.authflavor = RPC_AUTH_NULL,
		.cred = current_cred(),
		.flags = RPC_CLNT_CREATE_NOPING | RPC_CLNT_CREATE_NONPRIVPORT,
	};
	struct clnt_shard_fixture *f;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	f->tasks = kunit_kcalloc(test, nr_cpu_ids + 1, sizeof(*f->tasks),
				 GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f->tasks);
	rpc_init_wait_queue(&f->park, "kunit-park");
	f->clnt = rpc_create(&args);
	KUNIT_ASSERT_FALSE(test, IS_ERR(f->clnt));
	return f;
}

static struct rpc_task *clnt_shard_start(struct clnt_shard_fixture *f,
					 const struct rpc_call_ops *ops)
{
	struct rpc_message msg = { .rpc_proc = &clnt_shard_procs[0] };
	struct rpc_task_setup setup = {
		.rpc_client = f->clnt,
		.rpc_message = &msg,
		.callback_ops = ops,
		.callback_data = f,
		.flags = RPC_TASK_ASYNC,
	};
	struct rpc_task *task = rpc_run_task(&setup);

	if (!IS_ERR(task))
		f->tasks[f->ntasks++] = task;
	return task;
}

/*
 * One task from every online CPU, so every shard an online CPU maps to has
 * a task, each on the shard of its CPU (cpu & (cl_task_nshards - 1)).  With
 * at least cl_task_nshards consecutive online CPUs that is every shard; a
 * smaller guest covers fewer, and the log says how many.
 */
static void clnt_shard_start_on_shards(struct kunit *test,
				       struct clnt_shard_fixture *f)
{
	DECLARE_BITMAP(seen, RPC_CLNT_MAX_TASK_SHARDS) = { };
	DECLARE_BITMAP(expect, RPC_CLNT_MAX_TASK_SHARDS) = { };
	unsigned int cpu, bad = 0, n = f->clnt->cl_task_nshards;
	cpumask_var_t saved;

	KUNIT_ASSERT_GE(test, n, 1U);
	KUNIT_ASSERT_LE(test, n, RPC_CLNT_MAX_TASK_SHARDS);
	KUNIT_ASSERT_TRUE(test, alloc_cpumask_var(&saved, GFP_KERNEL));
	cpumask_copy(saved, current->cpus_ptr);
	for_each_online_cpu(cpu) {
		struct rpc_task *task;

		if (set_cpus_allowed_ptr(current, cpumask_of(cpu)))
			continue;
		__set_bit(cpu & (n - 1), expect);
		task = clnt_shard_start(f, &clnt_shard_run_ops);
		if (IS_ERR(task) || task->tk_shard >= n)
			bad++;
		else
			__set_bit(task->tk_shard, seen);
	}
	set_cpus_allowed_ptr(current, saved);
	free_cpumask_var(saved);
	KUNIT_ASSERT_EQ(test, bad, 0);
	KUNIT_ASSERT_GT(test, f->ntasks, 0);
	KUNIT_EXPECT_TRUE(test, bitmap_equal(seen, expect, n));
	/* A walker that visits one shard only must not pass */
	if (bitmap_weight(expect, n) >= 2)
		KUNIT_EXPECT_GE(test, bitmap_weight(seen, n), 2);
	kunit_info(test, "%u tasks on %u of %u shards (%u online CPUs)\n",
		   f->ntasks, bitmap_weight(seen, n), n, num_online_cpus());
}

/* Tasks on shard @i's list, or on every shard's list for CLNT_SHARD_ALL. */
#define CLNT_SHARD_ALL	RPC_CLNT_MAX_TASK_SHARDS
static unsigned int clnt_shard_listed(struct rpc_clnt *clnt, unsigned int i)
{
	unsigned int n = 0, nshards = clnt->cl_task_nshards;
	unsigned int end = i < nshards ? i + 1 : nshards;
	struct rpc_task *task;

	for (i = i < nshards ? i : 0; i < end; i++) {
		struct rpc_task_shard *shard = &clnt->cl_task_shards[i];

		spin_lock(&shard->lock);
		list_for_each_entry(task, &shard->tasks, tk_task)
			n++;
		spin_unlock(&shard->lock);
	}
	return n;
}

/* Every task is listed, each on its own shard's list. */
static void clnt_shard_wait_listed(struct kunit *test,
				   struct clnt_shard_fixture *f)
{
	unsigned long end = jiffies + CLNT_SHARD_TEST_WAIT;
	unsigned int i;

	while (clnt_shard_listed(f->clnt, CLNT_SHARD_ALL) < f->ntasks &&
	       time_before(jiffies, end))
		msleep(20);
	KUNIT_ASSERT_EQ(test, clnt_shard_listed(f->clnt, CLNT_SHARD_ALL),
			f->ntasks);
	for (i = 0; i < f->ntasks; i++)
		KUNIT_ASSERT_GE(test,
				clnt_shard_listed(f->clnt, f->tasks[i]->tk_shard),
				1);
}

static bool clnt_shard_wait_done(struct clnt_shard_fixture *f)
{
	unsigned long end = jiffies + CLNT_SHARD_TEST_WAIT;
	unsigned int i;

	for (i = 0; i < f->ntasks; i++)
		while (RPC_IS_ACTIVATED(f->tasks[i])) {
			if (time_after(jiffies, end))
				return false;
			msleep(20);
		}
	return true;
}

static bool clnt_shard_registered(struct rpc_clnt *clnt)
{
	struct sunrpc_net *sn = net_generic(&init_net, sunrpc_net_id);
	struct rpc_clnt *pos;
	bool found = false;

	/* Compares pointers only: @clnt may already be freed */
	spin_lock(&sn->rpc_client_lock);
	list_for_each_entry(pos, &sn->all_clients, cl_clients)
		if (pos == clnt)
			found = true;
	spin_unlock(&sn->rpc_client_lock);
	return found;
}

static bool clnt_shard_wait_freed(struct rpc_clnt *clnt)
{
	unsigned long end = jiffies + CLNT_SHARD_TEST_WAIT;

	while (clnt_shard_registered(clnt)) {
		if (time_after(jiffies, end))
			return false;
		msleep(20);
	}
	return true;
}

/* Park one task: bound to the client, asleep before call_start. */
static void clnt_shard_park_one(struct kunit *test,
				struct clnt_shard_fixture *f)
{
	unsigned long end = jiffies + CLNT_SHARD_TEST_WAIT;
	struct rpc_task *task = clnt_shard_start(f, &clnt_shard_park_ops);

	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	while (READ_ONCE(task->tk_waitqueue) != &f->park &&
	       time_before(jiffies, end))
		msleep(20);
	KUNIT_ASSERT_PTR_EQ(test, READ_ONCE(task->tk_waitqueue), &f->park);
}

static void clnt_shard_unpark(struct clnt_shard_fixture *f)
{
	WRITE_ONCE(f->unpark, true);
	rpc_wake_up(&f->park);
}

static void clnt_shard_teardown(struct clnt_shard_fixture *f)
{
	unsigned int i;

	clnt_shard_unpark(f);
	if (f->clnt)
		rpc_shutdown_client(f->clnt);
	for (i = 0; i < f->ntasks; i++)
		rpc_put_task(f->tasks[i]);
	rpc_destroy_wait_queue(&f->park);
}

/* rpc_killall_tasks() signals the listed tasks of every shard. */
static void clnt_shard_kill_test(struct kunit *test)
{
	struct clnt_shard_fixture *f = clnt_shard_setup(test);
	unsigned int i;

	clnt_shard_start_on_shards(test, f);
	clnt_shard_wait_listed(test, f);
	rpc_killall_tasks(f->clnt);
	KUNIT_EXPECT_TRUE(test, clnt_shard_wait_done(f));
	for (i = 0; i < f->ntasks; i++)
		KUNIT_EXPECT_EQ(test, READ_ONCE(f->tasks[i]->tk_rpc_status),
				-ERESTARTSYS);
	KUNIT_EXPECT_EQ(test, clnt_shard_listed(f->clnt, CLNT_SHARD_ALL), 0);
	clnt_shard_teardown(f);
}

static bool clnt_shard_match_all(const struct rpc_task *task,
				 const void *data)
{
	return true;
}

/* rpc_cancel_tasks() finds and cancels the listed tasks of every shard. */
static void clnt_shard_cancel_test(struct kunit *test)
{
	struct clnt_shard_fixture *f = clnt_shard_setup(test);
	unsigned int i;

	clnt_shard_start_on_shards(test, f);
	clnt_shard_wait_listed(test, f);
	KUNIT_EXPECT_EQ(test,
			rpc_cancel_tasks(f->clnt, -EIO, clnt_shard_match_all,
					 NULL),
			f->ntasks);
	KUNIT_EXPECT_TRUE(test, clnt_shard_wait_done(f));
	for (i = 0; i < f->ntasks; i++)
		KUNIT_EXPECT_EQ(test, READ_ONCE(f->tasks[i]->tk_rpc_status),
				-EIO);
	clnt_shard_teardown(f);
}

/*
 * rpc_shutdown_client() kills the tasks of every shard and returns once the
 * last is gone, woken by it: without the wake each of its waits runs out
 * its full second.
 */
static void clnt_shard_shutdown_test(struct kunit *test)
{
	struct clnt_shard_fixture *f = clnt_shard_setup(test);
	unsigned long start;
	unsigned int i;

	clnt_shard_start_on_shards(test, f);
	clnt_shard_wait_listed(test, f);
	start = jiffies;
	rpc_shutdown_client(f->clnt);
	f->clnt = NULL;
	KUNIT_EXPECT_LT(test, jiffies - start, (unsigned long)HZ);
	for (i = 0; i < f->ntasks; i++) {
		KUNIT_EXPECT_FALSE(test, RPC_IS_ACTIVATED(f->tasks[i]));
		KUNIT_EXPECT_NULL(test, f->tasks[i]->tk_client);
	}
	clnt_shard_teardown(f);
}

/*
 * The RPCSEC_GSS shape: rpc_free_auth() starts a call while it still holds
 * the clnt's last own reference, after rpc_shutdown_client() has drained
 * the tasks, and then drops that reference.  The clnt lives until the call
 * ends, and the call's release frees it.
 */
static void clnt_shard_after_shutdown_test(struct kunit *test)
{
	struct clnt_shard_fixture *f = clnt_shard_setup(test);
	struct rpc_clnt *clnt = f->clnt;

	refcount_inc(&clnt->cl_count);	/* rpc_free_auth()'s reference */
	rpc_shutdown_client(clnt);
	clnt_shard_park_one(test, f);
	f->clnt = NULL;
	rpc_release_client(clnt);	/* the final own reference */
	KUNIT_EXPECT_TRUE(test, clnt_shard_registered(clnt));
	clnt_shard_unpark(f);
	KUNIT_EXPECT_TRUE(test, clnt_shard_wait_freed(clnt));
	clnt_shard_teardown(f);
}

/*
 * A task that passed call_start() before cl_shutdown was set and lists
 * itself afterwards fails with -EIO at call_reserveresult(): the shutdown
 * kill's walk may already have passed its shard.  The task is held on the
 * transport's backlog (XPRT_CONGESTED) across the set; without the check
 * it goes on to the refused connect and stays active.
 */
static void clnt_shard_listed_after_shutdown_test(struct kunit *test)
{
	struct clnt_shard_fixture *f = clnt_shard_setup(test);
	unsigned long end = jiffies + CLNT_SHARD_TEST_WAIT;
	struct rpc_xprt *xprt;
	struct rpc_task *task;

	rcu_read_lock();
	xprt = xprt_get(rcu_dereference(f->clnt->cl_xprt));
	rcu_read_unlock();
	KUNIT_ASSERT_NOT_NULL(test, xprt);
	set_bit(XPRT_CONGESTED, &xprt->state);
	task = clnt_shard_start(f, &clnt_shard_run_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	while (READ_ONCE(task->tk_waitqueue) != &xprt->backlog &&
	       time_before(jiffies, end))
		msleep(20);
	KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(task->tk_waitqueue), &xprt->backlog);
	f->clnt->cl_shutdown = 1;	/* as fs/nfs/sysfs.c sets it */
	clear_bit(XPRT_CONGESTED, &xprt->state);
	rpc_wake_up(&xprt->backlog);
	KUNIT_EXPECT_TRUE(test, clnt_shard_wait_done(f));
	KUNIT_EXPECT_EQ(test, READ_ONCE(task->tk_status), -EIO);
	xprt_put(xprt);
	clnt_shard_teardown(f);
}

/*
 * The rpcb_getport_async() shape: the creator starts an async task and
 * drops its only reference at once, with no rpc_shutdown_client().  The
 * task's release frees the clnt.
 */
static void clnt_shard_async_last_test(struct kunit *test)
{
	struct clnt_shard_fixture *f = clnt_shard_setup(test);
	struct rpc_clnt *clnt = f->clnt;

	clnt_shard_park_one(test, f);
	f->clnt = NULL;
	rpc_release_client(clnt);
	KUNIT_EXPECT_TRUE(test, clnt_shard_registered(clnt));
	clnt_shard_unpark(f);
	KUNIT_EXPECT_TRUE(test, clnt_shard_wait_freed(clnt));
	clnt_shard_teardown(f);
}

/*
 * The rpcb_getport_async() shape past call_start(): the creator drops its
 * only reference while its async task waits for a request slot, and the
 * task then binds its cred through cl_auth in call_refresh().  The auth
 * lives until the last bound task is gone.  The task is held on the
 * transport's backlog (XPRT_CONGESTED) across the final put.
 */
static void clnt_shard_refresh_after_final_put_test(struct kunit *test)
{
	struct clnt_shard_fixture *f = clnt_shard_setup(test);
	unsigned long end = jiffies + CLNT_SHARD_TEST_WAIT;
	struct rpc_clnt *clnt = f->clnt;
	struct rpc_rqst *req = NULL;
	struct rpc_xprt *xprt;
	struct rpc_task *task;

	rcu_read_lock();
	xprt = xprt_get(rcu_dereference(clnt->cl_xprt));
	rcu_read_unlock();
	KUNIT_ASSERT_NOT_NULL(test, xprt);
	set_bit(XPRT_CONGESTED, &xprt->state);
	task = clnt_shard_start(f, &clnt_shard_run_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	while (READ_ONCE(task->tk_waitqueue) != &xprt->backlog &&
	       time_before(jiffies, end))
		msleep(20);
	KUNIT_ASSERT_PTR_EQ(test, READ_ONCE(task->tk_waitqueue), &xprt->backlog);
	f->clnt = NULL;
	rpc_release_client(clnt);	/* the final own reference */
	KUNIT_EXPECT_TRUE(test, clnt_shard_registered(clnt));
	/* The task is still bound: without the auth it would oops below */
	KUNIT_ASSERT_NOT_NULL(test, READ_ONCE(clnt->cl_auth));
	clear_bit(XPRT_CONGESTED, &xprt->state);
	rpc_wake_up(&xprt->backlog);
	/* call_refresh() bound the cred; the task retries the connect */
	while (time_before(jiffies, end)) {
		req = READ_ONCE(task->tk_rqstp);
		if (req && READ_ONCE(req->rq_cred))
			break;
		msleep(20);
	}
	KUNIT_EXPECT_TRUE(test, req && READ_ONCE(req->rq_cred));
	rpc_killall_tasks(clnt);	/* the bound task keeps @clnt */
	KUNIT_EXPECT_TRUE(test, clnt_shard_wait_done(f));
	KUNIT_EXPECT_TRUE(test, clnt_shard_wait_freed(clnt));
	xprt_put(xprt);
	clnt_shard_teardown(f);
}

/*
 * The RPCSEC_GSS release shape (gss_send_destroy_context()): the auth's
 * destroy, run by the final own put, starts an async call on the clnt being
 * released.  The call binds on a dying shard and holds the clnt: it stays
 * registered with cl_auth NULL, and keeps its reference on its parent, until
 * the call ends.  The call's release then frees it and drops the parent
 * reference, once.
 */
static void clnt_shard_gss_destroy(struct rpc_auth *auth)
{
	struct clnt_shard_fixture *f =
		container_of(auth, struct clnt_shard_fixture, gss_auth);

	clnt_shard_start(f, &clnt_shard_park_ops);
}

static const struct rpc_authops clnt_shard_gss_authops = {
	.au_flavor = RPC_AUTH_NULL,
	.au_name = "kunit-gss",
	.destroy = clnt_shard_gss_destroy,
};

static void clnt_shard_gss_release_test(struct kunit *test)
{
	struct clnt_shard_fixture *f = clnt_shard_setup(test);
	unsigned long end = jiffies + CLNT_SHARD_TEST_WAIT;
	struct rpc_clnt *parent = f->clnt, *clnt;

	clnt = rpc_clone_client(parent);
	KUNIT_ASSERT_FALSE(test, IS_ERR(clnt));
	/* Put the clone's AUTH_NULL reference: a static auth, never the last */
	refcount_dec(&clnt->cl_auth->au_count);
	f->gss_auth.au_ops = &clnt_shard_gss_authops;
	f->gss_auth.au_flavor = RPC_AUTH_NULL;
	refcount_set(&f->gss_auth.au_count, 1);
	clnt->cl_auth = &f->gss_auth;
	f->clnt = clnt;			/* the destroy's call goes to @clnt */
	rpc_shutdown_client(clnt);	/* the final own reference */
	f->clnt = parent;
	KUNIT_ASSERT_EQ(test, f->ntasks, 1);
	/* The call is parked, so it has not ended: @clnt must be alive */
	KUNIT_ASSERT_TRUE(test, clnt_shard_registered(clnt));
	KUNIT_EXPECT_NULL(test, READ_ONCE(clnt->cl_auth));
	KUNIT_EXPECT_EQ(test, refcount_read(&parent->cl_count), 2);
	clnt_shard_unpark(f);
	KUNIT_EXPECT_TRUE(test, clnt_shard_wait_freed(clnt));
	while (refcount_read(&parent->cl_count) != 1 &&
	       time_before(jiffies, end))
		msleep(20);
	KUNIT_EXPECT_EQ(test, refcount_read(&parent->cl_count), 1);
	clnt_shard_teardown(f);
}

static struct kunit_case clnt_shard_test_cases[] = {
	KUNIT_CASE(clnt_shard_kill_test),
	KUNIT_CASE(clnt_shard_cancel_test),
	KUNIT_CASE(clnt_shard_shutdown_test),
	KUNIT_CASE(clnt_shard_after_shutdown_test),
	KUNIT_CASE(clnt_shard_listed_after_shutdown_test),
	KUNIT_CASE(clnt_shard_async_last_test),
	KUNIT_CASE(clnt_shard_refresh_after_final_put_test),
	KUNIT_CASE(clnt_shard_gss_release_test),
	{}
};

static struct kunit_suite clnt_shard_test_suite = {
	.name = "sunrpc-clnt-shards",
	.test_cases = clnt_shard_test_cases,
};

kunit_test_suite(clnt_shard_test_suite);

MODULE_DESCRIPTION("KUnit tests for SUNRPC TCP receive ownership");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
