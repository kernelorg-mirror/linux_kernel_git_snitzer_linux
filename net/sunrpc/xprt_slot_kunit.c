// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the SUNRPC request-slot cache: retained slots decay toward
 * the per-period peak in use under traffic, are trimmed to min_reqs (coldest
 * first) when the transport goes idle, and carry their rpc_malloc() buffer
 * for reuse.
 * Slot lists only; no transport and no network.
 */
#include <kunit/test.h>
#include <kunit/visibility.h>
#include <linux/module.h>
#include <linux/sunrpc/clnt.h>
#include <linux/sunrpc/xprt.h>
#include <net/net_namespace.h>

#include "sunrpc.h"

/* A bare xprt: slot lists only, no transport, no network. */
static void xk_slot_trim(struct kunit *test)
{
	struct rpc_xprt *xprt = xprt_alloc(&init_net, sizeof(*xprt), 2, 16);
	struct rpc_task task = { };
	struct rpc_rqst *held[8];
	int i;

	KUNIT_ASSERT_NOT_NULL(test, xprt);
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 2U);
	for (i = 0; i < 8; i++) {
		xprt_alloc_slot(xprt, &task);
		KUNIT_ASSERT_EQ(test, task.tk_status, 0);
		held[i] = task.tk_rqstp;
	}
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 8U);
	for (i = 0; i < 8; i++)
		xprt_free_slot(xprt, held[i]);
	/* Retained at the high-water mark until idle... */
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 8U);
	/* ...then back to min_reqs. */
	xprt_trim_free_slots(xprt);
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 2U);
	/* A slot held across the trim stays counted and is not freed. */
	xprt_alloc_slot(xprt, &task);
	KUNIT_ASSERT_EQ(test, task.tk_status, 0);
	held[0] = task.tk_rqstp;
	xprt_alloc_slot(xprt, &task);
	KUNIT_ASSERT_EQ(test, task.tk_status, 0);
	held[1] = task.tk_rqstp;
	xprt_alloc_slot(xprt, &task);
	KUNIT_ASSERT_EQ(test, task.tk_status, 0);
	held[2] = task.tk_rqstp;
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 3U);
	xprt_trim_free_slots(xprt);
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 3U);
	for (i = 0; i < 3; i++)
		xprt_free_slot(xprt, held[i]);
	xprt_trim_free_slots(xprt);
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 2U);
	xprt_free(xprt);
}

static struct rpc_rqst *xk_get(struct kunit *test, struct rpc_xprt *xprt)
{
	struct rpc_task task = { };

	xprt_alloc_slot(xprt, &task);
	KUNIT_ASSERT_EQ(test, task.tk_status, 0);
	return task.tk_rqstp;
}

/* Make the next xprt_free_slot() see an elapsed decay period. */
static void xk_period_elapse(struct rpc_xprt *xprt)
{
	xprt->slot_period = jiffies - XPRT_SLOT_DECAY_PERIOD - 1;
}

#define XK_GROW 300U

/* Grow to XK_GROW slots, then release them all. */
static struct rpc_xprt *xk_grown(struct kunit *test)
{
	struct rpc_xprt *xprt = xprt_alloc(&init_net, sizeof(*xprt), 2, 1024);
	struct rpc_rqst **held;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, xprt);
	held = kunit_kcalloc(test, XK_GROW, sizeof(*held), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, held);
	for (i = 0; i < XK_GROW; i++)
		held[i] = xk_get(test, xprt);
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, XK_GROW);
	for (i = 0; i < XK_GROW; i++)
		xprt_free_slot(xprt, held[i]);
	KUNIT_EXPECT_EQ(test, xprt->slot_used, 0U);
	return xprt;
}

/*
 * One RPC at a time keeps the transport from idling; the high-water mark
 * still decays by at most XPRT_SLOT_TRIM_BATCH per period, to the in-use
 * peak, never below a slot that is held.
 */
static void xk_slot_decay_trickle(struct kunit *test)
{
	struct rpc_xprt *xprt = xk_grown(test);
	struct rpc_rqst *held[3], *req;
	unsigned int expect = XK_GROW, period, i;

	/* The period that saw the burst frees nothing. */
	xk_period_elapse(xprt);
	xprt_free_slot(xprt, xk_get(test, xprt));
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, XK_GROW);
	/* Within a period nothing is freed. */
	xprt_free_slot(xprt, xk_get(test, xprt));
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, XK_GROW);

	for (i = 0; i < 3; i++)
		held[i] = xk_get(test, xprt);
	for (period = 0; period < 5; period++) {
		req = xk_get(test, xprt);	/* peak in use: 4 */
		xk_period_elapse(xprt);
		xprt_free_slot(xprt, req);
		expect = max(4U, expect - min(expect - 4U,
					       XPRT_SLOT_TRIM_BATCH));
		KUNIT_EXPECT_EQ(test, xprt->num_reqs, expect);
		KUNIT_EXPECT_EQ(test, xprt->slot_used, 3U);
	}
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 4U);

	/* Released, the next quiet periods decay to min_reqs. */
	for (i = 0; i < 3; i++)
		xprt_free_slot(xprt, held[i]);
	xk_period_elapse(xprt);
	/* The period restarted with 3 held, so its peak is 3, not 4. */
	xprt_free_slot(xprt, xk_get(test, xprt));
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 3U);
	xk_period_elapse(xprt);
	xprt_free_slot(xprt, xk_get(test, xprt));	/* peak 1 */
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 2U);
	xprt_free(xprt);
}

/*
 * Overlay 188: rpc_free() parks a buffer of up to RPC_BUFFER_KEEP_MAX on its
 * slot, the slot carries it across xprt_free_slot() and xprt_alloc_slot(),
 * and the next rpc_malloc() on the slot reuses it. A request that outgrows
 * it gets a new buffer sized to fit, which is never kept. Trim and
 * xprt_free() release parked buffers (KASAN, kmemleak).
 * Sizes are above the 2 KiB slab size, so no mempool state is involved.
 */
static void xk_buf_set(struct rpc_task *task, struct rpc_rqst *req,
		       size_t call, size_t rcv)
{
	task->tk_rqstp = req;
	req->rq_callsize = call;
	req->rq_rcvsize = rcv;
}

static struct rpc_buffer *xk_buf_of(struct rpc_rqst *req)
{
	return container_of(req->rq_buffer, struct rpc_buffer, data);
}

static void xk_buf_reuse(struct kunit *test)
{
	struct rpc_xprt *xprt = xprt_alloc(&init_net, sizeof(*xprt), 2, 16);
	struct rpc_task task = { };
	struct rpc_rqst *req, *held[4];
	struct rpc_buffer *buf;
	void *data;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, xprt);
	req = xk_get(test, xprt);
	KUNIT_EXPECT_NULL(test, req->rq_spare_buf);
	xk_buf_set(&task, req, 1500, 1500);
	KUNIT_ASSERT_EQ(test, rpc_malloc(&task), 0);
	buf = xk_buf_of(req);
	data = req->rq_buffer;
	KUNIT_EXPECT_EQ(test, buf->cap, (size_t)RPC_BUFFER_KEEP_MAX);
	KUNIT_EXPECT_PTR_EQ(test, req->rq_rbuffer, data + 1500);
	rpc_free(&task);
	KUNIT_EXPECT_PTR_EQ(test, req->rq_spare_buf, (void *)buf);

	/* Same slot, smaller request: the parked buffer comes back. */
	xk_buf_set(&task, req, 1000, 1200);
	KUNIT_ASSERT_EQ(test, rpc_malloc(&task), 0);
	KUNIT_EXPECT_PTR_EQ(test, req->rq_buffer, data);
	KUNIT_EXPECT_NULL(test, req->rq_spare_buf);
	rpc_free(&task);

	/* The slot carries it across free and reallocation. */
	xprt_free_slot(xprt, req);
	KUNIT_EXPECT_PTR_EQ(test, req->rq_spare_buf, (void *)buf);
	KUNIT_EXPECT_PTR_EQ(test, xk_get(test, xprt), req);
	KUNIT_EXPECT_PTR_EQ(test, req->rq_spare_buf, (void *)buf);
	xk_buf_set(&task, req, 2000, 2000);
	KUNIT_ASSERT_EQ(test, rpc_malloc(&task), 0);
	KUNIT_EXPECT_PTR_EQ(test, req->rq_buffer, data);

	/* Outgrown: released, a buffer sized to fit, never parked. */
	rpc_free(&task);
	xk_buf_set(&task, req, 4000, 4000);
	KUNIT_ASSERT_EQ(test, rpc_malloc(&task), 0);
	KUNIT_EXPECT_NULL(test, req->rq_spare_buf);
	KUNIT_EXPECT_GT(test, xk_buf_of(req)->cap, (size_t)RPC_BUFFER_KEEP_MAX);
	rpc_free(&task);
	KUNIT_EXPECT_NULL(test, req->rq_spare_buf);
	xprt_free_slot(xprt, req);

	/* Grow past min_reqs with a parked buffer on every slot, then trim. */
	for (i = 0; i < 4; i++) {
		held[i] = xk_get(test, xprt);
		xk_buf_set(&task, held[i], 1500, 1500);
		KUNIT_ASSERT_EQ(test, rpc_malloc(&task), 0);
		rpc_free(&task);
		KUNIT_EXPECT_NOT_NULL(test, held[i]->rq_spare_buf);
	}
	for (i = 0; i < 4; i++)
		xprt_free_slot(xprt, held[i]);
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 4U);
	xprt_trim_free_slots(xprt);
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 2U);
	/* The two slots kept are the hottest: the last two freed. */
	KUNIT_EXPECT_PTR_EQ(test, xk_get(test, xprt), held[3]);
	KUNIT_EXPECT_PTR_EQ(test, xk_get(test, xprt), held[2]);
	xprt_free_slot(xprt, held[2]);
	xprt_free_slot(xprt, held[3]);
	/* xprt_free() releases the buffers still parked. */
	xprt_free(xprt);
}

/* Periods that use every slot free nothing. */
static void xk_slot_decay_burst(struct kunit *test)
{
	struct rpc_xprt *xprt = xk_grown(test);
	struct rpc_rqst **held;
	unsigned int period, i;

	held = kunit_kcalloc(test, XK_GROW, sizeof(*held), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, held);
	for (period = 0; period < 3; period++) {
		for (i = 0; i < XK_GROW; i++)
			held[i] = xk_get(test, xprt);
		xk_period_elapse(xprt);
		for (i = 0; i < XK_GROW; i++)
			xprt_free_slot(xprt, held[i]);
		KUNIT_EXPECT_EQ(test, xprt->num_reqs, XK_GROW);
	}
	/* The idle trim frees the excess in batches, down to min_reqs. */
	xprt_trim_free_slots(xprt);
	KUNIT_EXPECT_EQ(test, xprt->num_reqs, 2U);
	xprt_free(xprt);
}

static struct kunit_case xk_slot_cases[] = {
	KUNIT_CASE(xk_slot_trim),
	KUNIT_CASE(xk_slot_decay_trickle),
	KUNIT_CASE(xk_slot_decay_burst),
	KUNIT_CASE(xk_buf_reuse),
	{}
};

static struct kunit_suite xk_slot_suite = {
	.name = "sunrpc_xprt_slot_trim",
	.test_cases = xk_slot_cases,
};

kunit_test_suite(xk_slot_suite);

MODULE_DESCRIPTION("KUnit tests for the SUNRPC request-slot trim");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
