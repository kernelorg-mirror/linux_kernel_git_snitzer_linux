// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the SUNRPC reply page recycle: one CPU's FIFO kept,
 * filled from in order once TCP's references are gone, held to its limit
 * and trimmed, and which pages it keeps; and a LIFO of pages the device
 * has sent (svc_reply_tx_volatile), filled from newest first whatever TCP
 * still holds.  Each test drives a ring of its own, never the server's.
 */
#include <kunit/test.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>

#include "svc_reply_recycle.h"

#define NPAGES	4

struct recycle_ctx {
	struct svc_reply_recycle rr;
	struct page *pages[NPAGES];
};

static int recycle_init(struct kunit *test)
{
	struct recycle_ctx *ctx;
	int i;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	spin_lock_init(&ctx->rr.lock);
	ctx->rr.pages = kunit_kcalloc(test, SVC_REPLY_RECYCLE_MAX,
				      sizeof(*ctx->rr.pages), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->rr.pages);
	for (i = 0; i < NPAGES; i++) {
		/* its one reference stands in for TCP's (tcp_lets_go()) */
		ctx->pages[i] = alloc_page(GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, ctx->pages[i]);
	}
	test->priv = ctx;
	return 0;
}

static void recycle_exit(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	int i;

	spin_lock(&ctx->rr.lock);
	svc_reply_recycle_shrink(&ctx->rr, 0);
	spin_unlock(&ctx->rr.lock);
	for (i = 0; i < NPAGES; i++)
		if (ctx->pages[i])
			put_page(ctx->pages[i]);
}

/* Keep @page with a reference of its own, as a released rqst gives. */
static void keep(struct recycle_ctx *ctx, struct page *page,
		 unsigned int limit)
{
	get_page(page);
	spin_lock(&ctx->rr.lock);
	svc_reply_recycle_push(&ctx->rr, page, limit);
	spin_unlock(&ctx->rr.lock);
}

static bool take(struct recycle_ctx *ctx, struct page **slots,
		 unsigned long n)
{
	bool all;

	spin_lock(&ctx->rr.lock);
	all = svc_reply_recycle_take(&ctx->rr, slots, n);
	spin_unlock(&ctx->rr.lock);
	return all;
}

static bool take_lifo(struct recycle_ctx *ctx, struct page **slots,
		      unsigned long n)
{
	bool all;

	spin_lock(&ctx->rr.lock);
	all = svc_reply_recycle_take_lifo(&ctx->rr, slots, n);
	spin_unlock(&ctx->rr.lock);
	return all;
}

/* TCP lets page @i go: only the FIFO's reference, or a slot's, is left. */
static void tcp_lets_go(struct recycle_ctx *ctx, int i)
{
	put_page(ctx->pages[i]);
	ctx->pages[i] = NULL;
}

/* An empty FIFO fills nothing. */
static void recycle_take_empty(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	struct page *slots[2] = {};

	KUNIT_EXPECT_FALSE(test, take(ctx, slots, 2));
	KUNIT_EXPECT_NULL(test, slots[0]);
	KUNIT_EXPECT_NULL(test, slots[1]);
	KUNIT_EXPECT_EQ(test, ctx->rr.busy, 0UL);
}

/* A page still held elsewhere is not taken; once let go, it is. */
static void recycle_take_waits_for_tcp(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	struct page *page = ctx->pages[0];
	struct page *slots[1] = {};

	keep(ctx, page, 8);
	KUNIT_EXPECT_FALSE(test, take(ctx, slots, 1));
	KUNIT_EXPECT_NULL(test, slots[0]);
	KUNIT_EXPECT_EQ(test, ctx->rr.busy, 1UL);
	KUNIT_EXPECT_EQ(test, ctx->rr.count, 1U);

	tcp_lets_go(ctx, 0);
	KUNIT_EXPECT_TRUE(test, take(ctx, slots, 1));
	KUNIT_EXPECT_PTR_EQ(test, slots[0], page);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), 1);
	KUNIT_EXPECT_EQ(test, ctx->rr.count, 0U);
	KUNIT_EXPECT_EQ(test, ctx->rr.reused, 1UL);
	put_page(page);
}

/* Pages come back oldest first. */
static void recycle_take_in_order(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	struct page *a = ctx->pages[0], *b = ctx->pages[1];
	struct page *slots[2] = {};

	keep(ctx, a, 8);
	keep(ctx, b, 8);
	tcp_lets_go(ctx, 0);
	tcp_lets_go(ctx, 1);
	KUNIT_EXPECT_TRUE(test, take(ctx, slots, 2));
	KUNIT_EXPECT_PTR_EQ(test, slots[0], a);
	KUNIT_EXPECT_PTR_EQ(test, slots[1], b);
	put_page(a);
	put_page(b);
}

/* A held page at the head stops the fill, though one behind it is free. */
static void recycle_take_stops_at_held_head(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	struct page *b = ctx->pages[1];
	struct page *slots[2] = {};

	keep(ctx, ctx->pages[0], 8);
	keep(ctx, b, 8);
	tcp_lets_go(ctx, 1);
	KUNIT_EXPECT_FALSE(test, take(ctx, slots, 2));
	KUNIT_EXPECT_NULL(test, slots[0]);
	KUNIT_EXPECT_EQ(test, ctx->rr.count, 2U);
	KUNIT_EXPECT_EQ(test, ctx->rr.busy, 1UL);
}

/* Only empty slots are filled, and a full array reads as filled. */
static void recycle_take_fills_only_empty_slots(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	struct page *a = ctx->pages[0], *mine = ctx->pages[1];
	struct page *slots[2] = { mine, NULL };

	keep(ctx, a, 8);
	tcp_lets_go(ctx, 0);
	KUNIT_EXPECT_TRUE(test, take(ctx, slots, 2));
	KUNIT_EXPECT_PTR_EQ(test, slots[0], mine);
	KUNIT_EXPECT_PTR_EQ(test, slots[1], a);
	KUNIT_EXPECT_TRUE(test, take(ctx, slots, 2));
	KUNIT_EXPECT_EQ(test, ctx->rr.reused, 1UL);
	put_page(a);
}

/* At its limit the FIFO lets its oldest page go, with its reference. */
static void recycle_push_evicts_oldest(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	struct page *a = ctx->pages[0], *b = ctx->pages[1], *c = ctx->pages[2];
	struct page *slots[2] = {};

	keep(ctx, a, 2);
	keep(ctx, b, 2);
	keep(ctx, c, 2);
	KUNIT_EXPECT_EQ(test, ctx->rr.count, 2U);
	KUNIT_EXPECT_EQ(test, ctx->rr.kept, 3UL);
	KUNIT_EXPECT_EQ(test, ctx->rr.evicted, 1UL);
	/* only the reference standing in for TCP's is left on the oldest */
	KUNIT_EXPECT_EQ(test, page_ref_count(a), 1);

	tcp_lets_go(ctx, 1);
	tcp_lets_go(ctx, 2);
	KUNIT_EXPECT_TRUE(test, take(ctx, slots, 2));
	KUNIT_EXPECT_PTR_EQ(test, slots[0], b);
	KUNIT_EXPECT_PTR_EQ(test, slots[1], c);
	put_page(b);
	put_page(c);
}

/* A trim lets pages go down to its limit, the oldest first. */
static void recycle_shrink(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	unsigned long n;
	int i;

	for (i = 0; i < NPAGES; i++)
		keep(ctx, ctx->pages[i], 8);
	spin_lock(&ctx->rr.lock);
	n = svc_reply_recycle_shrink(&ctx->rr, 1);
	spin_unlock(&ctx->rr.lock);
	KUNIT_EXPECT_EQ(test, n, (unsigned long)NPAGES - 1);
	KUNIT_EXPECT_EQ(test, ctx->rr.count, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rr.evicted, (unsigned long)NPAGES - 1);
	for (i = 0; i < NPAGES - 1; i++)
		KUNIT_EXPECT_EQ(test, page_ref_count(ctx->pages[i]), 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(ctx->pages[NPAGES - 1]), 2);

	spin_lock(&ctx->rr.lock);
	n = svc_reply_recycle_shrink(&ctx->rr, 4);
	spin_unlock(&ctx->rr.lock);
	KUNIT_EXPECT_EQ(test, n, 0UL);
}

/* The FIFO's ring wraps: more pages through it than its slots. */
static void recycle_wraps(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	struct page *page = alloc_page(GFP_KERNEL);
	struct page *slot;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, page);
	for (i = 0; i < SVC_REPLY_RECYCLE_MAX + 3; i++) {
		spin_lock(&ctx->rr.lock);
		svc_reply_recycle_push(&ctx->rr, page, 4);
		spin_unlock(&ctx->rr.lock);
		slot = NULL;
		KUNIT_ASSERT_TRUE(test, take(ctx, &slot, 1));
		KUNIT_ASSERT_PTR_EQ(test, slot, page);
	}
	KUNIT_EXPECT_EQ(test, ctx->rr.count, 0U);
	KUNIT_EXPECT_EQ(test, ctx->rr.reused,
			(unsigned long)SVC_REPLY_RECYCLE_MAX + 3);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), 1);
	put_page(page);
}

/* Plain order-0 pages are kept; a compound page is not. */
static void recycle_keepable(struct kunit *test)
{
	struct page *page = alloc_page(GFP_KERNEL);
	struct page *large = alloc_pages(GFP_KERNEL | __GFP_COMP, 1);

	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_NOT_NULL(test, large);
	KUNIT_EXPECT_TRUE(test, svc_reply_page_keepable(page));
	KUNIT_EXPECT_FALSE(test, svc_reply_page_keepable(large));
	__free_pages(large, 1);
	put_page(page);
}

/* The LIFO fills newest first, and stops when it runs out. */
static void lifo_take_newest_first(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	struct page *a = ctx->pages[0], *b = ctx->pages[1], *c = ctx->pages[2];
	struct page *slots[2] = {}, *more[2] = {};

	keep(ctx, a, 8);
	keep(ctx, b, 8);
	keep(ctx, c, 8);
	KUNIT_EXPECT_TRUE(test, take_lifo(ctx, slots, 2));
	KUNIT_EXPECT_PTR_EQ(test, slots[0], c);
	KUNIT_EXPECT_PTR_EQ(test, slots[1], b);
	KUNIT_EXPECT_EQ(test, ctx->rr.count, 1U);
	KUNIT_EXPECT_FALSE(test, take_lifo(ctx, more, 2));
	KUNIT_EXPECT_PTR_EQ(test, more[0], a);
	KUNIT_EXPECT_NULL(test, more[1]);
	KUNIT_EXPECT_EQ(test, ctx->rr.reused, 3UL);
	put_page(c);
	put_page(b);
	put_page(a);
}

/* TCP still holds the LIFO's pages: they are taken all the same. */
static void lifo_take_ignores_tcp(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	struct page *a = ctx->pages[0];
	struct page *slots[1] = {};

	keep(ctx, a, 8);
	KUNIT_EXPECT_EQ(test, page_ref_count(a), 2);
	KUNIT_EXPECT_TRUE(test, take_lifo(ctx, slots, 1));
	KUNIT_EXPECT_PTR_EQ(test, slots[0], a);
	KUNIT_EXPECT_EQ(test, ctx->rr.busy, 0UL);
	KUNIT_EXPECT_EQ(test, page_ref_count(a), 2);
	put_page(a);
}

/* Only empty slots are filled from the LIFO. */
static void lifo_take_fills_only_empty_slots(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	struct page *a = ctx->pages[0], *mine = ctx->pages[1];
	struct page *slots[2] = { mine, NULL };

	keep(ctx, a, 8);
	KUNIT_EXPECT_TRUE(test, take_lifo(ctx, slots, 2));
	KUNIT_EXPECT_PTR_EQ(test, slots[0], mine);
	KUNIT_EXPECT_PTR_EQ(test, slots[1], a);
	KUNIT_EXPECT_EQ(test, ctx->rr.reused, 1UL);
	put_page(a);
}

/* At its limit the LIFO lets its oldest go; the newest are taken. */
static void lifo_push_evicts_oldest(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	struct page *a = ctx->pages[0], *b = ctx->pages[1], *c = ctx->pages[2];
	struct page *slots[2] = {};

	keep(ctx, a, 2);
	keep(ctx, b, 2);
	keep(ctx, c, 2);
	KUNIT_EXPECT_EQ(test, ctx->rr.evicted, 1UL);
	KUNIT_EXPECT_EQ(test, page_ref_count(a), 1);
	KUNIT_EXPECT_TRUE(test, take_lifo(ctx, slots, 2));
	KUNIT_EXPECT_PTR_EQ(test, slots[0], c);
	KUNIT_EXPECT_PTR_EQ(test, slots[1], b);
	put_page(c);
	put_page(b);
}

/* The LIFO's tail wraps with its head. */
static void lifo_wraps(struct kunit *test)
{
	struct recycle_ctx *ctx = test->priv;
	struct page *a = ctx->pages[0], *b = ctx->pages[1];
	struct page *slots[1] = {};

	ctx->rr.head = SVC_REPLY_RECYCLE_MAX - 1;
	keep(ctx, a, 8);
	keep(ctx, b, 8);
	KUNIT_EXPECT_PTR_EQ(test, ctx->rr.pages[0], b);
	KUNIT_EXPECT_TRUE(test, take_lifo(ctx, slots, 1));
	KUNIT_EXPECT_PTR_EQ(test, slots[0], b);
	KUNIT_EXPECT_EQ(test, ctx->rr.head, SVC_REPLY_RECYCLE_MAX - 1);
	put_page(b);
}

static struct kunit_case recycle_cases[] = {
	KUNIT_CASE(recycle_take_empty),
	KUNIT_CASE(recycle_take_waits_for_tcp),
	KUNIT_CASE(recycle_take_in_order),
	KUNIT_CASE(recycle_take_stops_at_held_head),
	KUNIT_CASE(recycle_take_fills_only_empty_slots),
	KUNIT_CASE(recycle_push_evicts_oldest),
	KUNIT_CASE(recycle_shrink),
	KUNIT_CASE(recycle_wraps),
	KUNIT_CASE(recycle_keepable),
	KUNIT_CASE(lifo_take_newest_first),
	KUNIT_CASE(lifo_take_ignores_tcp),
	KUNIT_CASE(lifo_take_fills_only_empty_slots),
	KUNIT_CASE(lifo_push_evicts_oldest),
	KUNIT_CASE(lifo_wraps),
	{}
};

static struct kunit_suite recycle_suite = {
	.name = "sunrpc_reply_recycle",
	.init = recycle_init,
	.exit = recycle_exit,
	.test_cases = recycle_cases,
};
kunit_test_suite(recycle_suite);

MODULE_DESCRIPTION("KUnit tests for the SUNRPC reply page recycle");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
