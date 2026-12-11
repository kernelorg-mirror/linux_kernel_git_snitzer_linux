// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the receive page-loan helper (net/core/rx_loan.c).
 * The consumers' own suites (net/sunrpc/svcsock_kunit.c) test it as they
 * drive it; these need no consumer.
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/dma-mapping.h>
#include <linux/dma_evict.h>
#include <linux/delay.h>
#include <linux/gfp.h>
#include <linux/kthread.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/net.h>
#include <linux/skbuff.h>
#include <linux/workqueue.h>
#include <net/page_pool/cfg.h>
#include <net/page_pool/helpers.h>
#include <net/rx_loan.h>
#include <net/sock.h>
#include <net/tcp.h>

static void rx_loan_kunit_table_free(void *data)
{
	rx_loan_table_free(data);
}

static struct rx_loan_table *rx_loan_kunit_table(struct kunit *test,
						 unsigned long entries)
{
	struct rx_loan_table *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, t);
	KUNIT_ASSERT_EQ(test, rx_loan_table_alloc(t, entries, GFP_KERNEL,
						  NUMA_NO_NODE), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_table_free, t), 0);
	return t;
}

static void rx_loan_kunit_page_free(void *data)
{
	__free_page(data);
}

static struct page *rx_loan_kunit_page(struct kunit *test)
{
	struct page *page = alloc_page(GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_page_free, page), 0);
	return page;
}

/* A table takes 1 to U32_MAX entries and starts empty. */
static void rx_loan_table_alloc_test(struct kunit *test)
{
	struct rx_loan_table bad = {};
	struct rx_loan_table *t = rx_loan_kunit_table(test, 3);

	KUNIT_EXPECT_EQ(test, rx_loan_table_alloc(&bad, 0, GFP_KERNEL,
						  NUMA_NO_NODE), -EINVAL);
	KUNIT_EXPECT_NULL(test, bad.bvec);
	KUNIT_EXPECT_EQ(test, t->capacity, 3U);
	KUNIT_EXPECT_EQ(test, t->count, 0U);
	KUNIT_EXPECT_TRUE(test, rx_loan_table_counts_valid(t));
	KUNIT_EXPECT_TRUE(test, rx_loan_table_refs_valid(t));
}

/*
 * Bytes that continue the last entry's page coalesce into it; others take
 * an entry until the table is full.  Invalid ranges take nothing.
 */
static void rx_loan_table_append_test(struct kunit *test)
{
	struct rx_loan_table *t = rx_loan_kunit_table(test, 2);
	struct page *a = rx_loan_kunit_page(test);
	struct page *b = rx_loan_kunit_page(test);
	struct page *c = rx_loan_kunit_page(test);

	KUNIT_EXPECT_EQ(test, rx_loan_table_append(t, NULL, 0, 8, false,
						   false), -EINVAL);
	KUNIT_EXPECT_EQ(test, rx_loan_table_append(t, a, 0, 0, false, false),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, rx_loan_table_append(t, a, PAGE_SIZE, 1, false,
						   false), -EINVAL);
	KUNIT_EXPECT_EQ(test, rx_loan_table_append(t, a, 8, PAGE_SIZE, false,
						   false), -EINVAL);
	/* A page-pool entry is always borrowed. */
	KUNIT_EXPECT_EQ(test, rx_loan_table_append(t, a, 0, 8, false, true),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, t->count, 0U);

	KUNIT_ASSERT_EQ(test, rx_loan_table_append(t, a, 0, 100, false, false),
			0);
	KUNIT_ASSERT_EQ(test, rx_loan_table_append(t, a, 100, 28, false,
						   false), 0);
	KUNIT_EXPECT_EQ(test, t->count, 1U);
	KUNIT_EXPECT_EQ(test, t->bvec[0].bv_len, 128U);
	/* Not contiguous with the last entry: a new one. */
	KUNIT_ASSERT_EQ(test, rx_loan_table_append(t, b, 0, 64, false, false),
			0);
	KUNIT_EXPECT_EQ(test, rx_loan_table_append(t, c, 0, 64, false, false),
			-ENOSPC);
	KUNIT_EXPECT_EQ(test, t->count, 2U);
	KUNIT_EXPECT_EQ(test, t->body_bytes, 192U);
	KUNIT_EXPECT_EQ(test, t->copied_bytes, 192U);
	KUNIT_EXPECT_EQ(test, t->borrowed_bytes, 0U);
	KUNIT_EXPECT_EQ(test, t->borrowed_count, 0U);
	KUNIT_EXPECT_TRUE(test, rx_loan_table_refs_valid(t));
}

/*
 * A borrowed entry holds a page reference until the table is released;
 * a copied one holds none.  Reset then clears the counts and keeps the
 * arrays for the next record.
 */
static void rx_loan_table_release_test(struct kunit *test)
{
	struct rx_loan_table *t = rx_loan_kunit_table(test, 4);
	struct page *a = rx_loan_kunit_page(test);
	struct page *b = rx_loan_kunit_page(test);
	struct bio_vec *bvec = t->bvec;
	int a_refs = page_ref_count(a);
	int b_refs = page_ref_count(b);

	KUNIT_ASSERT_EQ(test, rx_loan_table_append(t, a, 0, 64, true, false),
			0);
	KUNIT_ASSERT_EQ(test, rx_loan_table_append(t, b, 0, 64, false, false),
			0);
	/* Borrowed and copied bytes of one page do not coalesce. */
	KUNIT_ASSERT_EQ(test, rx_loan_table_append(t, a, 64, 64, false, false),
			0);
	KUNIT_EXPECT_EQ(test, t->count, 3U);
	KUNIT_EXPECT_EQ(test, page_ref_count(a), a_refs + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(b), b_refs);
	KUNIT_EXPECT_EQ(test, t->borrowed_count, 1U);
	KUNIT_EXPECT_EQ(test, t->borrowed_bytes, 64U);
	KUNIT_EXPECT_EQ(test, t->copied_bytes, 128U);
	/* Not a page pool's page, not a region page. */
	KUNIT_EXPECT_EQ(test, t->region_count, 0U);
	KUNIT_ASSERT_TRUE(test, rx_loan_table_refs_valid(t));

	KUNIT_EXPECT_EQ(test, rx_loan_table_release(t), 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(a), a_refs);
	KUNIT_EXPECT_EQ(test, t->borrowed_count, 0U);
	KUNIT_EXPECT_EQ(test, t->refs_released, t->refs_acquired);
	KUNIT_EXPECT_EQ(test, t->body_bytes, 192U);

	rx_loan_table_reset(t);
	KUNIT_EXPECT_PTR_EQ(test, t->bvec, bvec);
	KUNIT_EXPECT_EQ(test, t->capacity, 4U);
	KUNIT_EXPECT_EQ(test, t->count, 0U);
	KUNIT_EXPECT_EQ(test, t->body_bytes, 0U);
	KUNIT_EXPECT_EQ(test, t->refs_acquired, 0U);
}

/* Returning one entry drops its reference and keeps its bytes counted. */
static void rx_loan_table_return_entry_test(struct kunit *test)
{
	struct rx_loan_table *t = rx_loan_kunit_table(test, 2);
	struct page *a = rx_loan_kunit_page(test);
	int a_refs = page_ref_count(a);

	KUNIT_ASSERT_EQ(test, rx_loan_table_append(t, a, 0, 64, true, false),
			0);
	rx_loan_table_return_entry(t, 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(a), a_refs);
	KUNIT_EXPECT_EQ(test, t->borrowed_count, 0U);
	KUNIT_EXPECT_EQ(test, t->refs_released, 1U);
	KUNIT_EXPECT_EQ(test, t->borrowed_bytes, 64U);
	KUNIT_EXPECT_FALSE(test, test_bit(0, t->borrowed));
}

/* Pages from no pool bound to the region count nothing. */
static void rx_loan_skb_region_pages_test(struct kunit *test)
{
	struct sk_buff *skb = alloc_skb(256, GFP_KERNEL);
	struct page *prev = NULL;

	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put_zero(skb, 200);
	KUNIT_EXPECT_EQ(test, rx_loan_skb_region_pages(skb, 0, 0, skb->len,
						       &prev), 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_skb_region_pages(skb, 0, 300, 400,
						       &prev), 0U);
	rx_loan_prefetch_pages(skb, 0, 0, skb->len);
	kfree_skb(skb);
}

struct rx_loan_kunit_waiter {
	struct rx_loan_waiter	w;
	struct rx_loan_credit	cr;
	int			pinned;
	int			woken;
	int			order;
};

static int rx_loan_kunit_seq;

static bool rx_loan_kunit_pin(struct rx_loan_waiter *w)
{
	container_of(w, struct rx_loan_kunit_waiter, w)->pinned++;
	return true;
}

static void rx_loan_kunit_wake(struct rx_loan_waiter *w)
{
	struct rx_loan_kunit_waiter *kw =
		container_of(w, struct rx_loan_kunit_waiter, w);

	kw->woken++;
	kw->order = ++rx_loan_kunit_seq;
}

static const struct rx_loan_waiter_ops rx_loan_kunit_waiter_ops = {
	.pin	= rx_loan_kunit_pin,
	.wake	= rx_loan_kunit_wake,
};

static void rx_loan_kunit_budget_free(void *data)
{
	struct rx_loan_budget *lb = data;

	flush_work(&lb->kick_work);
	free_percpu(lb->stock);
}

/* A budget of @budget pages, @reserve of them reserve, below stocking. */
static struct rx_loan_budget *rx_loan_kunit_budget(struct kunit *test,
						   unsigned int budget,
						   unsigned int reserve)
{
	struct rx_loan_budget *lb = kunit_kzalloc(test, sizeof(*lb),
						  GFP_KERNEL);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, lb);
	lb->stock = alloc_percpu(struct rx_loan_stock);
	KUNIT_ASSERT_TRUE(test, lb->stock != NULL);
	ret = kunit_add_action_or_reset(test, rx_loan_kunit_budget_free, lb);
	KUNIT_ASSERT_EQ(test, ret, 0);
	spin_lock_init(&lb->lock);
	lb->next_ticket = 1;
	INIT_LIST_HEAD(&lb->inflight);
	INIT_LIST_HEAD(&lb->waiters);
	INIT_WORK(&lb->kick_work, rx_loan_kick_fn);
	rx_loan_budget_request(lb, budget, reserve, false);
	spin_lock_bh(&lb->lock);
	lb->contended = false;
	spin_unlock_bh(&lb->lock);
	return lb;
}

static void rx_loan_kunit_waiter_init(struct rx_loan_kunit_waiter *kw,
				      bool exact, u32 need)
{
	memset(kw, 0, sizeof(*kw));
	INIT_LIST_HEAD(&kw->w.node);
	kw->w.ops = &rx_loan_kunit_waiter_ops;
	kw->w.exact = exact;
	kw->w.need = need;
}

/* avail with every stock drained back to it */
static long rx_loan_kunit_avail(struct rx_loan_budget *lb)
{
	long avail;

	spin_lock_bh(&lb->lock);
	rx_loan_stock_drain_locked(lb);
	avail = lb->avail;
	spin_unlock_bh(&lb->lock);
	return avail;
}

static void rx_loan_kunit_return(struct rx_loan_kunit_waiter *kw)
{
	struct rx_loan_lend out = {};

	rx_loan_return(&kw->cr, 0, 0, &out);
	KUNIT_EXPECT_FALSE(current->kunit_test, kw->cr.linked);
}

static void rx_loan_kunit_region_reset(void *data)
{
	rx_loan_kunit_region(0, 0);
}

/*
 * Stand in for a region of @pages pages, @read_pages of them for reads,
 * until the test ends, failed or not: a stand-in left in place would size
 * the next test's region, and a running server's.  It starts with nothing
 * out (rx_loan_kunit_region()).
 */
static void rx_loan_kunit_standin(struct kunit *test, unsigned long pages,
				  unsigned long read_pages)
{
	int ret = kunit_add_action_or_reset(test, rx_loan_kunit_region_reset,
					    NULL);

	KUNIT_ASSERT_EQ(test, ret, 0);
	rx_loan_kunit_region(pages, read_pages);
}

/* A stand-in region with a read partition, the shape the split cases share. */
static void rx_loan_kunit_standin_split(struct kunit *test)
{
	rx_loan_kunit_standin(test, 64, 16);
}

static void rx_loan_kunit_consumer_stop(void *data)
{
	struct rx_loan_consumer *c = data;

	if (READ_ONCE(c->registered))
		rx_loan_consumer_unregister(c);
	rx_loan_consumer_destroy(c);
}

/*
 * A consumer registered until the test ends, failed or not, if the test
 * does not unregister it first: the consumers' list is global, a running
 * server's consumer is on it, and a record left on it outlives the test.
 */
static struct rx_loan_consumer *rx_loan_kunit_consumer(struct kunit *test,
							const char *name)
{
	struct rx_loan_consumer *c = kunit_kzalloc(test, sizeof(*c),
						   GFP_KERNEL);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_EQ(test, rx_loan_consumer_register(c, NULL, name, 0), 0);
	ret = kunit_add_action_or_reset(test, rx_loan_kunit_consumer_stop, c);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return c;
}

#define RX_LOAN_KUNIT_PROBE	(1UL << 20)	/* pages: a share each */

/*
 * How many consumers are registered besides the test's own, a running
 * server's for one: every share is the region over all of them.  With the
 * test's stand-in of @pages in place, before it registers its own.
 */
static unsigned long rx_loan_kunit_others(struct kunit *test,
					  unsigned long pages)
{
	struct rx_loan_consumer *p = rx_loan_kunit_consumer(test, "probe");
	unsigned long share;

	rx_loan_kunit_region(RX_LOAN_KUNIT_PROBE, 0);
	share = rx_loan_consumer_share(p);
	rx_loan_consumer_unregister(p);
	rx_loan_kunit_region(pages, 0);
	KUNIT_ASSERT_GT(test, share, 0UL);
	return RX_LOAN_KUNIT_PROBE / share - 1;
}

static void rx_loan_kunit_net_exit(void *data)
{
	rx_loan_net_state_exit(data);
}

/*
 * A stand-in namespace's budgets, on the region's list of budgets until
 * the test ends, failed or not.
 */
static struct rx_loan_net *rx_loan_kunit_net(struct kunit *test)
{
	struct rx_loan_net *ln = kunit_kzalloc(test, sizeof(*ln), GFP_KERNEL);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, ln);
	KUNIT_ASSERT_EQ(test, rx_loan_net_state_init(ln), 0);
	ret = kunit_add_action_or_reset(test, rx_loan_kunit_net_exit, ln);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return ln;
}

/*
 * One FIFO: an exact request parked behind a refused transport is granted
 * only after that transport is admitted, then woken in ticket order.
 */
static void rx_loan_fifo_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_budget(test, 16, 0);
	struct rx_loan_kunit_waiter a, b, p;

	rx_loan_kunit_waiter_init(&a, false, 0);
	rx_loan_kunit_waiter_init(&b, false, 0);
	rx_loan_kunit_waiter_init(&p, true, 1);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &a.w, &a.cr, 12, false));
	KUNIT_ASSERT_FALSE(test, rx_loan_admit(lb, NULL, &b.w, &b.cr, 8, false));
	KUNIT_EXPECT_TRUE(test, rx_loan_waiting(&b.w));
	KUNIT_EXPECT_EQ(test, rx_loan_grant(lb, NULL, &p.w), -EAGAIN);
	rx_loan_park(lb, NULL, &p.w);
	KUNIT_EXPECT_EQ(test, lb->read_parked, 1ULL);
	KUNIT_EXPECT_GT(test, p.w.ticket, b.w.ticket);
	KUNIT_EXPECT_EQ(test, b.woken + p.woken, 0);

	/* A return wakes the oldest, the transport; the READ stays behind. */
	rx_loan_kunit_return(&a);
	KUNIT_EXPECT_EQ(test, b.woken, 1);
	KUNIT_EXPECT_EQ(test, p.woken, 0);

	/* The transport's admission passes the head on to the READ. */
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &b.w, &b.cr, 8, false));
	KUNIT_EXPECT_FALSE(test, rx_loan_waiting(&b.w));
	KUNIT_EXPECT_EQ(test, p.pinned, 1);
	KUNIT_EXPECT_EQ(test, p.woken, 1);
	KUNIT_EXPECT_EQ(test, p.w.credit, 1U);
	KUNIT_EXPECT_LT(test, b.order, p.order);
	KUNIT_EXPECT_EQ(test, lb->read_granted, 1ULL);
	KUNIT_EXPECT_TRUE(test, list_empty(&lb->waiters));

	rx_loan_grant_return(lb, NULL, p.w.credit, p.w.reserve);
	rx_loan_kunit_return(&b);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 16L);
	KUNIT_EXPECT_EQ(test, lb->inflight_count, 0U);
}

/* Only the oldest record draws the reserve, then overruns. */
static void rx_loan_reserve_oldest_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_budget(test, 16, 4);
	struct rx_loan_kunit_waiter a, b;

	rx_loan_kunit_waiter_init(&a, false, 0);
	rx_loan_kunit_waiter_init(&b, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &a.w, &a.cr, 14, false));
	KUNIT_EXPECT_EQ(test, a.cr.credit, 14U);
	KUNIT_EXPECT_EQ(test, a.cr.reserve, 2U);
	KUNIT_EXPECT_EQ(test, lb->reserve, 2L);
	KUNIT_ASSERT_FALSE(test, rx_loan_admit(lb, NULL, &b.w, &b.cr, 1, false));

	/* The oldest grows from the reserve, then past the budget. */
	KUNIT_EXPECT_TRUE(test, rx_loan_charge(&a.w, &a.cr, 16));
	KUNIT_EXPECT_EQ(test, a.cr.reserve, 4U);
	KUNIT_EXPECT_TRUE(test, rx_loan_charge(&a.w, &a.cr, 18));
	KUNIT_EXPECT_EQ(test, a.cr.over, 2U);
	KUNIT_EXPECT_EQ(test, lb->overrun, 1ULL);

	rx_loan_kunit_return(&a);
	KUNIT_EXPECT_EQ(test, b.woken, 1);
	KUNIT_EXPECT_EQ(test, lb->reserve, 4L);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &b.w, &b.cr, 1, false));
	KUNIT_EXPECT_EQ(test, b.cr.reserve, 0U);
	rx_loan_kunit_return(&b);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 12L);
}

/* While a record is in flight, a waiter is woken only when avail covers it. */
static void rx_loan_wake_need_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_budget(test, 16, 0);
	struct rx_loan_kunit_waiter a, b, c;

	rx_loan_kunit_waiter_init(&a, false, 0);
	rx_loan_kunit_waiter_init(&b, false, 0);
	rx_loan_kunit_waiter_init(&c, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &a.w, &a.cr, 10, false));
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &c.w, &c.cr, 4, false));
	KUNIT_ASSERT_FALSE(test, rx_loan_admit(lb, NULL, &b.w, &b.cr, 7, false));
	KUNIT_EXPECT_EQ(test, b.w.need, 7U);

	rx_loan_kunit_return(&c);	/* avail 6 < 7 */
	KUNIT_EXPECT_EQ(test, b.pinned + b.woken, 0);
	rx_loan_kunit_return(&a);	/* avail 16 */
	KUNIT_EXPECT_EQ(test, b.woken, 1);

	rx_loan_unwait(&b.w);
	KUNIT_EXPECT_FALSE(test, rx_loan_waiting(&b.w));
	KUNIT_EXPECT_NULL(test, b.w.budget);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 16L);
}

/* The region's settings as a case found them, put back however it ends. */
struct rx_loan_kunit_region_saved {
	unsigned int pages, read_pages;
	bool failed;
	char *stack;
};

static void rx_loan_kunit_region_params_restore(void *data)
{
	struct rx_loan_kunit_region_saved *saved = data;

	page_pool_rx_region_kunit_config(saved->pages, saved->read_pages,
					 saved->failed);
	page_pool_rx_region_kunit_param("stack", saved->stack, NULL);
}

/* Keep the region's settings as they are now, for when the case ends. */
static void rx_loan_kunit_region_save(struct kunit *test)
{
	struct rx_loan_kunit_region_saved *saved;

	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	saved->stack = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved->stack);
	page_pool_rx_region_kunit_params(&saved->pages, &saved->read_pages,
					 &saved->failed);
	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("stack", NULL,
							      saved->stack), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_region_params_restore, saved), 0);
}

/*
 * Only credit charged while a region was in place can hold its pages: a
 * record charged before the region is carved and grown after it keeps only
 * the growth spent when it is abandoned.  The rest goes back to its
 * consumer's share; the region's total never counted it.
 */
static void rx_loan_orphan_carved_test(struct kunit *test)
{
	long out = rx_loan_region_out(), orphaned = rx_loan_region_orphaned();
	struct rx_loan_consumer *c;
	struct rx_loan_budget *lb;
	struct rx_loan_kunit_waiter a;
	long base;

	if (page_pool_rx_region_exists() || rx_loan_region_size())
		kunit_skip(test, "a region or a region size already exists");
	lb = rx_loan_kunit_budget(test, 256, 0);
	c = rx_loan_kunit_consumer(test, "c");
	rx_loan_kunit_waiter_init(&a, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, c, &a.w, &a.cr, 12, false));
	KUNIT_EXPECT_EQ(test, a.cr.region, 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);

	rx_loan_kunit_standin(test, 1024, 0);
	base = rx_loan_region_out();
	KUNIT_EXPECT_TRUE(test, rx_loan_charge(&a.w, &a.cr, 20));
	KUNIT_EXPECT_EQ(test, a.cr.credit, 20U);
	KUNIT_EXPECT_EQ(test, a.cr.region, 8U);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base + 8);
	rx_loan_orphan(&a.cr, U32_MAX);
	KUNIT_EXPECT_FALSE(test, a.cr.linked);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&c->out_write), 8L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 8L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base + 8);
	KUNIT_EXPECT_EQ(test, lb->orphaned, 20ULL);
	rx_loan_consumer_unregister(c);
	rx_loan_kunit_region(0, 0);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), orphaned);
}

/*
 * A region configured but not yet carved, or whose carve failed, has a size
 * but no pages: a record charged then holds none of them, so the region's
 * total neither counts nor caps it, and an orphan gives all its credit back
 * to its consumer's share.
 */
static void rx_loan_orphan_uncarved_test(struct kunit *test)
{
	long out = rx_loan_region_out(), orphaned = rx_loan_region_orphaned();
	struct rx_loan_consumer *c;
	struct rx_loan_kunit_waiter a;
	struct rx_loan_budget *lb;
	int i;

	if (page_pool_rx_region_exists() || rx_loan_region_size())
		kunit_skip(test, "a region or a region size already exists");
	rx_loan_kunit_region_save(test);
	lb = rx_loan_kunit_budget(test, 256, 0);
	c = rx_loan_kunit_consumer(test, "c");
	for (i = 0; i < 2; i++) {
		/* Configured, then configured with its carve failed. */
		page_pool_rx_region_kunit_config(1024, 0, i);
		KUNIT_EXPECT_NE(test, rx_loan_region_size(), 0UL);
		rx_loan_kunit_waiter_init(&a, false, 0);
		KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, c, &a.w, &a.cr, 12,
						      false));
		KUNIT_EXPECT_TRUE(test, rx_loan_charge(&a.w, &a.cr, 20));
		KUNIT_EXPECT_EQ(test, a.cr.credit, 20U);
		KUNIT_EXPECT_EQ(test, a.cr.region, 0U);
		KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);
		rx_loan_orphan(&a.cr, U32_MAX);
		KUNIT_EXPECT_FALSE(test, a.cr.linked);
		KUNIT_EXPECT_EQ(test, atomic_long_read(&c->out_write), 0L);
		KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);
		KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), orphaned);
	}
	KUNIT_EXPECT_FALSE(test, page_pool_rx_region_exists());
	KUNIT_EXPECT_EQ(test, lb->orphaned, 40ULL);
	rx_loan_consumer_unregister(c);
}

/*
 * What a record holds of the region (cr->region) follows every way its
 * credit grows under one: a stocked admission and its stocked growth, a
 * growth with the budget turned off, and a growth past avail onto the
 * reserve and past the budget; a growth refused in part keeps only what
 * it took.  Each return gives back exactly that.
 */
static void rx_loan_region_charge_paths_test(struct kunit *test)
{
	struct rx_loan_kunit_waiter s, r, q, f;
	struct rx_loan_budget *lb, *lr, *lf;
	long base;

	rx_loan_kunit_standin(test, 1024, 0);
	base = rx_loan_region_out();
	lb = rx_loan_kunit_budget(test, 256, 0);
	rx_loan_kunit_waiter_init(&s, false, 0);
	migrate_disable();
	spin_lock_bh(&lb->lock);
	lb->contended = false;
	KUNIT_EXPECT_EQ(test, rx_loan_stock_refill_locked(lb),
			(long)RX_LOAN_STOCK_BATCH);
	spin_unlock_bh(&lb->lock);
	KUNIT_EXPECT_TRUE(test, rx_loan_admit(lb, NULL, &s.w, &s.cr, 4, true));
	KUNIT_EXPECT_TRUE(test, s.cr.stocked);
	KUNIT_EXPECT_EQ(test, s.cr.region, 4U);
	KUNIT_EXPECT_TRUE(test, rx_loan_charge(&s.w, &s.cr, 10));
	KUNIT_EXPECT_TRUE(test, s.cr.stocked);
	KUNIT_EXPECT_EQ(test, s.cr.region, 10U);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base + 10);
	rx_loan_kunit_return(&s);
	migrate_enable();
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base);

	/* Past avail onto the reserve and past the budget: all of it held. */
	lr = rx_loan_kunit_budget(test, 16, 4);
	rx_loan_kunit_waiter_init(&r, false, 0);
	rx_loan_kunit_waiter_init(&q, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lr, NULL, &r.w, &r.cr, 10, false));
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lr, NULL, &q.w, &q.cr, 2, false));
	/*
	 * Not the oldest, and the avail left is in a stock, which a drained,
	 * contended budget does not take back: it pauses, and the region gets
	 * back what was charged for the growth.
	 */
	KUNIT_EXPECT_FALSE(test, rx_loan_charge(&q.w, &q.cr, 10));
	KUNIT_EXPECT_EQ(test, q.cr.credit, 2U);
	KUNIT_EXPECT_EQ(test, q.cr.region, 2U);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base + 12);
	KUNIT_EXPECT_TRUE(test, rx_loan_charge(&r.w, &r.cr, 30));
	KUNIT_EXPECT_EQ(test, r.cr.reserve, 4U);
	KUNIT_EXPECT_EQ(test, r.cr.over, 16U);
	KUNIT_EXPECT_EQ(test, r.cr.region, 30U);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base + 32);
	rx_loan_unwait(&q.w);
	rx_loan_kunit_return(&q);
	rx_loan_kunit_return(&r);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base);

	/* Turned off: in flight, it grows unthrottled, and it is all held. */
	lf = rx_loan_kunit_budget(test, 16, 0);
	rx_loan_kunit_waiter_init(&f, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lf, NULL, &f.w, &f.cr, 4, false));
	spin_lock_bh(&lf->lock);
	rx_loan_budget_stage_locked(lf, 16, 0, true);
	spin_unlock_bh(&lf->lock);
	KUNIT_EXPECT_TRUE(test, rx_loan_charge(&f.w, &f.cr, 20));
	KUNIT_EXPECT_EQ(test, f.cr.over, 16U);
	KUNIT_EXPECT_EQ(test, f.cr.region, 20U);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base + 20);
	rx_loan_kunit_return(&f);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base);

	/* Abandoned, a stocked record keeps what it charged to this region. */
	rx_loan_kunit_waiter_init(&s, false, 0);
	migrate_disable();
	spin_lock_bh(&lb->lock);
	lb->contended = false;
	rx_loan_stock_refill_locked(lb);
	spin_unlock_bh(&lb->lock);
	KUNIT_EXPECT_TRUE(test, rx_loan_admit(lb, NULL, &s.w, &s.cr, 4, true));
	KUNIT_EXPECT_TRUE(test, s.cr.stocked);
	rx_loan_orphan(&s.cr, 2);
	migrate_enable();
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base + 2);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 2L);
}

/*
 * A test's region sets the real counts aside and they come back when it
 * goes, whatever it left: below nothing (an exact grant charged before it
 * and given back under it, so taken off what was set aside), or spent (a
 * record left charged, as by a failed assertion, or kept orphaned), which
 * goes with it.
 */
static void rx_loan_region_set_aside_test(struct kunit *test)
{
	long out = rx_loan_region_out(), orphaned = rx_loan_region_orphaned();
	long write = rx_loan_region_write_out();
	struct rx_loan_kunit_waiter a, b;
	struct rx_loan_budget *lb;

	if (page_pool_rx_region_exists() || rx_loan_region_size())
		kunit_skip(test, "a region or a region size already exists");
	lb = rx_loan_kunit_budget(test, 256, 0);

	KUNIT_ASSERT_TRUE(test, rx_loan_region_take(3, lb, NULL));
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out + 3);
	rx_loan_kunit_standin(test, 1024, 0);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
	rx_loan_region_put(3, false);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), -3L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_write_out(), -3L);
	rx_loan_kunit_region(0, 0);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);
	KUNIT_EXPECT_EQ(test, rx_loan_region_write_out(), write);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), orphaned);

	rx_loan_kunit_region(1024, 0);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
	rx_loan_kunit_waiter_init(&a, false, 0);
	rx_loan_kunit_waiter_init(&b, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &a.w, &a.cr, 5, false));
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &b.w, &b.cr, 3, false));
	rx_loan_orphan(&a.cr, 2);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 5L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 2L);
	rx_loan_kunit_region(0, 0);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);
	KUNIT_EXPECT_EQ(test, rx_loan_region_write_out(), write);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), orphaned);
	/* Its region is gone with what it counted: the budget gets its own. */
	b.cr.region = 0;
	rx_loan_kunit_return(&b);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);
}

/*
 * A record charged with no region holds none of it: lent on to a bounce,
 * the part lent is counted when the record returns, for the bounce to
 * give back to the region as it does any lent credit.
 */
static void rx_loan_region_lend_uncarved_test(struct kunit *test)
{
	long out = rx_loan_region_out();
	struct rx_loan_lend lent = {};
	struct rx_loan_kunit_waiter a;
	struct rx_loan_budget *lb;

	if (page_pool_rx_region_exists() || rx_loan_region_size())
		kunit_skip(test, "a region or a region size already exists");
	lb = rx_loan_kunit_budget(test, 256, 0);
	rx_loan_kunit_waiter_init(&a, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &a.w, &a.cr, 8, false));
	KUNIT_EXPECT_EQ(test, a.cr.region, 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);
	rx_loan_return(&a.cr, 0, 3, &lent);
	KUNIT_EXPECT_EQ(test, lent.credit, 3U);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out + 3);
	/* The bounce's return of what it was lent, as svcsock's does. */
	rx_loan_region_put(lent.credit, false);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), out);
	spin_lock_bh(&lb->lock);
	lb->avail += lent.credit;
	lb->lent -= lent.credit;
	spin_unlock_bh(&lb->lock);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 256L);
}

/* An orphan stays spent but leaves the in-flight order. */
static void rx_loan_orphan_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_budget(test, 16, 4);
	struct rx_loan_kunit_waiter a, b;

	rx_loan_kunit_waiter_init(&a, false, 0);
	rx_loan_kunit_waiter_init(&b, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &a.w, &a.cr, 12, false));
	KUNIT_ASSERT_FALSE(test, rx_loan_admit(lb, NULL, &b.w, &b.cr, 1, false));
	rx_loan_orphan(&a.cr, U32_MAX);
	KUNIT_EXPECT_FALSE(test, a.cr.linked);
	KUNIT_EXPECT_EQ(test, lb->orphaned, 12ULL);
	KUNIT_EXPECT_EQ(test, lb->inflight_count, 0U);
	KUNIT_EXPECT_EQ(test, b.woken, 1);

	/* Nothing in flight: the next record is the oldest, on the reserve. */
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &b.w, &b.cr, 1, false));
	KUNIT_EXPECT_EQ(test, b.cr.reserve, 1U);
	rx_loan_kunit_return(&b);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 0L);
	KUNIT_EXPECT_EQ(test, lb->reserve, 4L);
}

/* A dropped grant's credit is passed on from the kick work. */
static void rx_loan_grant_drop_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_budget(test, 16, 0);
	struct rx_loan_kunit_waiter g, p;

	rx_loan_kunit_waiter_init(&g, true, 16);
	rx_loan_kunit_waiter_init(&p, true, 1);
	KUNIT_ASSERT_EQ(test, rx_loan_grant(lb, NULL, &g.w), 0);
	KUNIT_EXPECT_EQ(test, g.w.credit, 16U);
	KUNIT_EXPECT_EQ(test, rx_loan_grant(lb, NULL, &p.w), -EAGAIN);
	rx_loan_park(lb, NULL, &p.w);
	KUNIT_EXPECT_EQ(test, p.woken, 0);

	rx_loan_grant_drop(lb, NULL, g.w.credit, g.w.reserve);
	flush_work(&lb->kick_work);
	KUNIT_EXPECT_EQ(test, p.woken, 1);
	KUNIT_EXPECT_EQ(test, p.w.credit, 1U);
	KUNIT_EXPECT_EQ(test, lb->read_granted, 1ULL);
	rx_loan_grant_return(lb, NULL, p.w.credit, p.w.reserve);
	KUNIT_EXPECT_EQ(test, rx_loan_read_inflight(lb), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 16L);
}

/* A change of configuration with a record in flight wakes a waiter. */
static void rx_loan_reconfigure_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_budget(test, 16, 0);
	struct rx_loan_kunit_waiter a, b;

	rx_loan_kunit_waiter_init(&a, false, 0);
	rx_loan_kunit_waiter_init(&b, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &a.w, &a.cr, 10, false));
	KUNIT_ASSERT_FALSE(test, rx_loan_admit(lb, NULL, &b.w, &b.cr, 20, false));

	/* Requested, not applied: the kick's locked op applies it. */
	spin_lock_bh(&lb->lock);
	rx_loan_budget_stage_locked(lb, 32, 0, false);
	spin_unlock_bh(&lb->lock);
	KUNIT_EXPECT_EQ(test, lb->budget, 16U);
	schedule_work(&lb->kick_work);
	flush_work(&lb->kick_work);
	KUNIT_EXPECT_EQ(test, lb->budget, 32U);
	KUNIT_EXPECT_EQ(test, lb->avail, 22L);
	KUNIT_EXPECT_EQ(test, b.woken, 1);

	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &b.w, &b.cr, 20, false));
	rx_loan_kunit_return(&a);
	rx_loan_kunit_return(&b);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 32L);
}

/* A CPU's stock: refilled from avail, taken, trimmed, drained back. */
static void rx_loan_stock_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_budget(test, 256, 0);

	migrate_disable();
	spin_lock_bh(&lb->lock);
	KUNIT_EXPECT_EQ(test, rx_loan_stock_refill_locked(lb),
			(long)RX_LOAN_STOCK_BATCH);
	KUNIT_EXPECT_EQ(test, rx_loan_stock_refill_locked(lb), 0L);
	spin_unlock_bh(&lb->lock);
	KUNIT_EXPECT_EQ(test, lb->avail, 256L - RX_LOAN_STOCK_BATCH);
	KUNIT_EXPECT_TRUE(test, rx_loan_stock_take(lb, 10));
	KUNIT_EXPECT_FALSE(test, rx_loan_stock_take(lb, RX_LOAN_STOCK_BATCH));
	KUNIT_EXPECT_EQ(test, rx_loan_stock_put(lb, 10), 0L);
	/* Past RX_LOAN_STOCK_MAX the stock is trimmed to a batch. */
	KUNIT_EXPECT_EQ(test, rx_loan_stock_put(lb, RX_LOAN_STOCK_MAX),
			(long)RX_LOAN_STOCK_MAX);
	migrate_enable();

	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 256L);
	/* Drained, the budget is contended: no stock until a kick clears it. */
	KUNIT_EXPECT_FALSE(test, rx_loan_stock_take(lb, 1));
	KUNIT_EXPECT_EQ(test, rx_loan_stock_put(lb, 5), 5L);
}

/* The charge is the peak of this window and the last. */
static void rx_loan_cost_window_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_budget(test, 16, 0);
	int i;

	spin_lock_bh(&lb->lock);
	rx_loan_cost_learn_locked(lb, 150);
	for (i = 1; i < RX_LOAN_COST_WINDOW; i++)
		rx_loan_cost_learn_locked(lb, 120);
	KUNIT_EXPECT_EQ(test, lb->cost_factor, 150U);
	for (i = 0; i < RX_LOAN_COST_WINDOW; i++)
		rx_loan_cost_learn_locked(lb, 110);
	KUNIT_EXPECT_EQ(test, lb->cost_factor, 150U);
	for (i = 0; i < RX_LOAN_COST_WINDOW; i++)
		rx_loan_cost_learn_locked(lb, 105);
	KUNIT_EXPECT_EQ(test, lb->cost_factor, 110U);
	spin_unlock_bh(&lb->lock);
	KUNIT_EXPECT_TRUE(test, rx_loan_cost_warm(lb));

	/* Stashed samples fold in as one peak over their count. */
	migrate_disable();
	rx_loan_cost_stash(lb, 200);
	rx_loan_cost_stash(lb, 180);
	spin_lock_bh(&lb->lock);
	rx_loan_cost_fold_cpu_locked(lb, raw_cpu_ptr(lb->stock));
	spin_unlock_bh(&lb->lock);
	migrate_enable();
	KUNIT_EXPECT_EQ(test, lb->cost_factor, 200U);
	KUNIT_EXPECT_EQ(test, lb->cost_records, 2U);
}

/* A unit that copied counts once, with its bytes; one that only lent, not. */
static void rx_loan_copies_test(struct kunit *test)
{
	struct rx_loan_table *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	u64 records, bytes, records2, bytes2;

	KUNIT_ASSERT_NOT_NULL(test, t);
	rx_loan_copies_read(&records, &bytes);
	t->copied_bytes = 300;
	t->borrowed_bytes = 4096;
	rx_loan_table_reset(t);
	KUNIT_EXPECT_EQ(test, t->copied_bytes, 0U);
	rx_loan_table_reset(t);
	t->borrowed_bytes = 4096;
	rx_loan_table_reset(t);
	rx_loan_copies_read(&records2, &bytes2);
	KUNIT_EXPECT_EQ(test, records2 - records, 1ULL);
	KUNIT_EXPECT_EQ(test, bytes2 - bytes, 300ULL);
}

/* Each consumer counts its own copies; the host-wide total is their sum. */
static void rx_loan_consumer_copies_test(struct kunit *test)
{
	struct rx_loan_consumer *a = rx_loan_kunit_consumer(test, "copies-a");
	struct rx_loan_consumer *b = rx_loan_kunit_consumer(test, "copies-b");
	struct rx_loan_table *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	u64 records, bytes, records2, bytes2, ar, ab, br, bb;

	KUNIT_ASSERT_NOT_NULL(test, t);
	KUNIT_ASSERT_TRUE(test, a->copies != NULL);
	KUNIT_ASSERT_TRUE(test, b->copies != NULL);
	rx_loan_copies_read(&records, &bytes);
	t->copied_bytes = 300;
	rx_loan_table_reset_consumer(t, a);
	t->copied_bytes = 500;
	rx_loan_table_reset_consumer(t, b);
	t->copied_bytes = 700;
	rx_loan_table_reset_consumer(t, b);
	t->borrowed_bytes = 4096;
	rx_loan_table_reset_consumer(t, a);
	rx_loan_copies_read(&records2, &bytes2);
	rx_loan_consumer_copies_read(a, &ar, &ab);
	rx_loan_consumer_copies_read(b, &br, &bb);
	KUNIT_EXPECT_EQ(test, ar, 1ULL);
	KUNIT_EXPECT_EQ(test, ab, 300ULL);
	KUNIT_EXPECT_EQ(test, br, 2ULL);
	KUNIT_EXPECT_EQ(test, bb, 1200ULL);
	KUNIT_EXPECT_EQ(test, records2 - records, ar + br);
	KUNIT_EXPECT_EQ(test, bytes2 - bytes, ab + bb);

	/* Kept across registrations, until destroyed. */
	rx_loan_consumer_unregister(a);
	KUNIT_ASSERT_EQ(test, rx_loan_consumer_register(a, NULL, "copies-a", 0),
			0);
	rx_loan_consumer_copies_read(a, &ar, &ab);
	KUNIT_EXPECT_EQ(test, ar, 1ULL);
	rx_loan_consumer_unregister(a);
	rx_loan_copies_read(&records, &bytes);
	rx_loan_consumer_destroy(a);
	KUNIT_EXPECT_TRUE(test, a->copies == NULL);
	rx_loan_consumer_copies_read(a, &ar, &ab);
	KUNIT_EXPECT_EQ(test, ar, 0ULL);
	/* A destroyed consumer's copies stay in the host-wide total. */
	rx_loan_copies_read(&records2, &bytes2);
	KUNIT_EXPECT_EQ(test, records2, records);
	KUNIT_EXPECT_EQ(test, bytes2, bytes);

	/* With no counter of its own, a unit counts host-wide only. */
	t->copied_bytes = 900;
	rx_loan_table_reset_consumer(t, NULL);
	rx_loan_copies_read(&records2, &bytes2);
	KUNIT_EXPECT_EQ(test, records2 - records, 1ULL);
	KUNIT_EXPECT_EQ(test, bytes2 - bytes, 900ULL);
	rx_loan_consumer_copies_read(b, &br, &bb);
	KUNIT_EXPECT_EQ(test, br, 2ULL);
}

/*
 * The tile tests' sizes follow the page size, so that the payload crosses
 * a page of the destination at every page size; on 4 KiB pages they are
 * 1000 copied bytes, a payload from body offset 500 and a region offset
 * of 100.
 */
#define RX_LOAN_KUNIT_TILE_LEN		5000U
#define RX_LOAN_KUNIT_TILE_COPIED	((u32)PAGE_SIZE - 3096)
#define RX_LOAN_KUNIT_TILE_START	((u32)PAGE_SIZE - 3596)
#define RX_LOAN_KUNIT_TILE_REGION_OFF	((u32)PAGE_SIZE - 3996)

/* Byte @off of the tile tests' record body: three pages' patterns. */
static u8 rx_loan_kunit_tile_byte(u32 off)
{
	if (off < RX_LOAN_KUNIT_TILE_COPIED)
		return off * 7 + 1;
	if (off < RX_LOAN_KUNIT_TILE_COPIED + 3000)
		return (off - RX_LOAN_KUNIT_TILE_COPIED) * 11 + 2;
	return (100 + off - RX_LOAN_KUNIT_TILE_COPIED - 3000) * 13 + 3;
}

/*
 * A record of RX_LOAN_KUNIT_TILE_COPIED + 5000 body bytes: the copied bytes
 * of @p[0], 3000 borrowed of @p[1] and 2000 borrowed at offset 100 of @p[2].
 */
static struct rx_loan_table *rx_loan_kunit_tile_table(struct kunit *test,
						      struct page **p)
{
	struct rx_loan_table *t = rx_loan_kunit_table(test, 4);
	u32 i;

	for (i = 0; i < 3; i++)
		p[i] = rx_loan_kunit_page(test);
	for (i = 0; i < PAGE_SIZE; i++) {
		((u8 *)page_address(p[0]))[i] = i * 7 + 1;
		((u8 *)page_address(p[1]))[i] = i * 11 + 2;
		((u8 *)page_address(p[2]))[i] = i * 13 + 3;
	}
	KUNIT_ASSERT_EQ(test, rx_loan_table_append(t, p[0], 0,
						   RX_LOAN_KUNIT_TILE_COPIED,
						   false, false), 0);
	KUNIT_ASSERT_EQ(test, rx_loan_table_append(t, p[1], 0, 3000, true,
						   false), 0);
	KUNIT_ASSERT_EQ(test, rx_loan_table_append(t, p[2], 100, 2000, true,
						   false), 0);
	return t;
}

/*
 * Tiling into region pages from an in-page offset copies every byte, joins
 * pages only at page boundaries, returns each borrowed entry it consumed,
 * and counts one copy of the payload's bytes to the consumer.
 */
static void rx_loan_tile_region_test(struct kunit *test)
{
	struct rx_loan_consumer *c = rx_loan_kunit_consumer(test, "tile");
	struct bio_vec *region = kunit_kcalloc(test, 2, sizeof(*region),
					       GFP_KERNEL);
	struct bio_vec *out = kunit_kcalloc(test, 2, sizeof(*out), GFP_KERNEL);
	u64 records, bytes, records2, bytes2, cr, cb;
	struct rx_loan_table *t;
	struct page *p[3];
	unsigned int n, bad = 0;
	int ref1, ref2;
	u32 k;

	KUNIT_ASSERT_NOT_NULL(test, region);
	KUNIT_ASSERT_NOT_NULL(test, out);
	t = rx_loan_kunit_tile_table(test, p);
	ref1 = page_ref_count(p[1]);
	ref2 = page_ref_count(p[2]);
	region[0].bv_page = rx_loan_kunit_page(test);
	region[1].bv_page = rx_loan_kunit_page(test);
	rx_loan_copies_read(&records, &bytes);

	n = rx_loan_tile(t, 0, RX_LOAN_KUNIT_TILE_START, RX_LOAN_KUNIT_TILE_LEN,
			 NULL, region, RX_LOAN_KUNIT_TILE_REGION_OFF, out, c);
	KUNIT_ASSERT_EQ(test, n, 2U);
	KUNIT_EXPECT_PTR_EQ(test, out[0].bv_page, region[0].bv_page);
	KUNIT_EXPECT_EQ(test, out[0].bv_offset, RX_LOAN_KUNIT_TILE_REGION_OFF);
	KUNIT_EXPECT_EQ(test, out[0].bv_len,
			(u32)PAGE_SIZE - RX_LOAN_KUNIT_TILE_REGION_OFF);
	KUNIT_EXPECT_PTR_EQ(test, out[1].bv_page, region[1].bv_page);
	KUNIT_EXPECT_EQ(test, out[1].bv_offset, 0U);
	KUNIT_EXPECT_EQ(test, out[0].bv_len + out[1].bv_len,
			RX_LOAN_KUNIT_TILE_LEN);
	for (k = 0; k < RX_LOAN_KUNIT_TILE_LEN; k++) {
		u32 d = RX_LOAN_KUNIT_TILE_REGION_OFF + k;
		u8 *dst = page_address(region[d >> PAGE_SHIFT].bv_page);

		bad += dst[offset_in_page(d)] !=
		       rx_loan_kunit_tile_byte(RX_LOAN_KUNIT_TILE_START + k);
	}
	KUNIT_EXPECT_EQ(test, bad, 0U);

	/* The middle entry was consumed whole, the last one only in part. */
	KUNIT_EXPECT_EQ(test, page_ref_count(p[1]), ref1 - 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(p[2]), ref2);
	KUNIT_EXPECT_EQ(test, t->borrowed_count, 1U);
	KUNIT_EXPECT_EQ(test, t->body_bytes, RX_LOAN_KUNIT_TILE_COPIED + 5000);
	KUNIT_ASSERT_TRUE(test, rx_loan_table_refs_valid(t));
	KUNIT_EXPECT_EQ(test, rx_loan_table_release(t), 0);

	rx_loan_copies_read(&records2, &bytes2);
	rx_loan_consumer_copies_read(c, &cr, &cb);
	KUNIT_EXPECT_EQ(test, cr, 1ULL);
	KUNIT_EXPECT_EQ(test, cb, (u64)RX_LOAN_KUNIT_TILE_LEN);
	KUNIT_EXPECT_EQ(test, records2 - records, 1ULL);
	KUNIT_EXPECT_EQ(test, bytes2 - bytes, (u64)RX_LOAN_KUNIT_TILE_LEN);
}

/*
 * Tiling into the consumer's own pages lays the payload out at its body
 * offsets and copies only the borrowed bytes; with no consumer it is not
 * counted.
 */
static void rx_loan_tile_arena_test(struct kunit *test)
{
	struct bio_vec *out = kunit_kcalloc(test, 2, sizeof(*out), GFP_KERNEL);
	struct page *arena[2], *p[3];
	u64 records, bytes, records2, bytes2;
	struct rx_loan_table *t;
	unsigned int n, bad = 0;
	u32 k;

	KUNIT_ASSERT_NOT_NULL(test, out);
	t = rx_loan_kunit_tile_table(test, p);
	arena[0] = rx_loan_kunit_page(test);
	arena[1] = rx_loan_kunit_page(test);
	rx_loan_copies_read(&records, &bytes);

	n = rx_loan_tile(t, 0, RX_LOAN_KUNIT_TILE_START, RX_LOAN_KUNIT_TILE_LEN,
			 arena, NULL, 0, out, NULL);
	KUNIT_ASSERT_EQ(test, n, 2U);
	KUNIT_EXPECT_PTR_EQ(test, out[0].bv_page, arena[0]);
	KUNIT_EXPECT_EQ(test, out[0].bv_offset, RX_LOAN_KUNIT_TILE_START);
	KUNIT_EXPECT_EQ(test, out[0].bv_len,
			(u32)PAGE_SIZE - RX_LOAN_KUNIT_TILE_START);
	KUNIT_EXPECT_PTR_EQ(test, out[1].bv_page, arena[1]);
	KUNIT_EXPECT_EQ(test, out[0].bv_len + out[1].bv_len,
			RX_LOAN_KUNIT_TILE_LEN);
	/* The borrowed bytes landed at their body offsets. */
	for (k = RX_LOAN_KUNIT_TILE_COPIED;
	     k < RX_LOAN_KUNIT_TILE_START + RX_LOAN_KUNIT_TILE_LEN; k++) {
		u8 *dst = page_address(arena[k >> PAGE_SHIFT]);

		bad += dst[offset_in_page(k)] != rx_loan_kunit_tile_byte(k);
	}
	KUNIT_EXPECT_EQ(test, bad, 0U);
	KUNIT_EXPECT_EQ(test, t->borrowed_count, 1U);
	KUNIT_EXPECT_EQ(test, rx_loan_table_release(t), 0);
	rx_loan_copies_read(&records2, &bytes2);
	KUNIT_EXPECT_EQ(test, records2 - records, 0ULL);
	KUNIT_EXPECT_EQ(test, bytes2 - bytes, 0ULL);
}

/*
 * A hold measures its skbs a window at a time, takes the higher of its last
 * two samples, falls back on its budget's figure and then the unlearned one,
 * and is held again once a new figure is an eighth away.
 */
static void rx_loan_hold_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_budget(test, 0, 0);
	struct rx_loan_hold h = {}, fresh = {};
	unsigned int calls = 0;

	KUNIT_EXPECT_EQ(test, rx_loan_hold_factor(&fresh, NULL),
			RX_LOAN_HOLD_FACTOR_UNLEARNED);
	WRITE_ONCE(lb->hold_factor, 186);
	KUNIT_EXPECT_EQ(test, rx_loan_hold_factor(&fresh, lb), 186U);

	/* An skb nothing was read of is not measured. */
	KUNIT_EXPECT_FALSE(test, rx_loan_hold_account(&h, 8448, 7740, 0));
	KUNIT_EXPECT_EQ(test, h.geo_pay, 0U);

	while (!rx_loan_hold_account(&h, 8448, 7740, 7740) && calls < 1000)
		calls++;
	KUNIT_EXPECT_EQ(test, calls, 541U);
	KUNIT_EXPECT_EQ(test, h.geo_factor[0], 110U);
	KUNIT_EXPECT_EQ(test, h.geo_pay, 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_hold_measured(&h), 110U);
	/* Its own sample wins over the budget's. */
	KUNIT_EXPECT_EQ(test, rx_loan_hold_factor(&h, lb), 110U);

	h.factor = 110;
	KUNIT_EXPECT_FALSE(test, rx_loan_hold_stale(&h, 120));
	KUNIT_EXPECT_TRUE(test, rx_loan_hold_stale(&h, 124));
	KUNIT_EXPECT_FALSE(test, rx_loan_hold_stale(&h, 97));
	KUNIT_EXPECT_TRUE(test, rx_loan_hold_stale(&h, 96));

	KUNIT_EXPECT_EQ(test, rx_loan_hold_scaling_ratio(150), 85);
	KUNIT_EXPECT_EQ(test, rx_loan_hold_scaling_ratio(50), 128);
	KUNIT_EXPECT_EQ(test, rx_loan_hold_window_clamp(262144, 150), 87040);
	KUNIT_EXPECT_EQ(test, rx_loan_hold_window_clamp(65536, 280), 11520);
}

static void rx_loan_kunit_sock_release(void *sock)
{
	sock_release(sock);
}

/* A TCP socket held by rx_loan_hold_apply() at 256 KiB, factor 314. */
static struct sock *rx_loan_kunit_held_sock(struct kunit *test,
					    struct rx_loan_hold *h)
{
	struct socket *sock;
	int rcvbuf, clamp;

	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
					       IPPROTO_TCP, &sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_sock_release, sock), 0);
	KUNIT_ASSERT_EQ(test, rx_loan_hold_apply(h, sock->sk, 262144, 314,
						 &rcvbuf, &clamp), 0);
	KUNIT_ASSERT_TRUE(test, sock->sk->sk_userlocks & SOCK_RCVBUF_LOCK);
	return sock->sk;
}

/*
 * The overrun release: a no-op at rmem == rcvbuf and on an unheld hold,
 * the unlock at rcvbuf + 1 (one admitted skb past it), once; a released
 * hold is never stale and apply leaves a released socket alone.
 */
static void rx_loan_hold_overrun_test(struct kunit *test)
{
	struct rx_loan_hold h = {}, unheld = {};
	struct sock *sk = rx_loan_kunit_held_sock(test, &h);
	struct tcp_sock *tp = tcp_sk(sk);
	int rcvbuf = sk->sk_rcvbuf, rcvbuf2, clamp;
	u32 win_clamp;
	u8 ratio;

	atomic_set(&sk->sk_rmem_alloc, rcvbuf);
	rx_loan_hold_overrun(&h, sk);
	KUNIT_EXPECT_TRUE(test, sk->sk_userlocks & SOCK_RCVBUF_LOCK);
	KUNIT_EXPECT_FALSE(test, h.released);

	/* factor 0: never applied (UDP, unheld TCP) */
	atomic_set(&sk->sk_rmem_alloc, rcvbuf + 1);
	rx_loan_hold_overrun(&unheld, sk);
	KUNIT_EXPECT_TRUE(test, sk->sk_userlocks & SOCK_RCVBUF_LOCK);

	rx_loan_hold_overrun(&h, sk);
	KUNIT_EXPECT_FALSE(test, sk->sk_userlocks & SOCK_RCVBUF_LOCK);
	KUNIT_EXPECT_TRUE(test, h.released);
	KUNIT_EXPECT_TRUE(test, h.held);
	KUNIT_EXPECT_GE(test, sk->sk_rcvbuf, rcvbuf);

	KUNIT_EXPECT_FALSE(test, rx_loan_hold_stale(&h, 1000));

	/* Apply on a released hold: -EALREADY, nothing touched. */
	h.held = false;
	rcvbuf = sk->sk_rcvbuf;
	win_clamp = tp->window_clamp;
	ratio = tp->scaling_ratio_max;
	KUNIT_EXPECT_EQ(test, rx_loan_hold_apply(&h, sk, 131072, 500,
						 &rcvbuf2, &clamp), -EALREADY);
	KUNIT_EXPECT_TRUE(test, h.held);
	KUNIT_EXPECT_FALSE(test, sk->sk_userlocks & SOCK_RCVBUF_LOCK);
	KUNIT_EXPECT_EQ(test, sk->sk_rcvbuf, rcvbuf);
	KUNIT_EXPECT_EQ(test, tp->window_clamp, win_clamp);
	KUNIT_EXPECT_EQ(test, tp->scaling_ratio_max, ratio);
	atomic_set(&sk->sk_rmem_alloc, 0);
}

/*
 * A consumer's READ credit is charged to its share a batch at a time and
 * cached on the CPU: a READ's grant and return touch only the cache, the
 * share is judged on what READs hold (rx_loan_consumer_out()), so READs
 * fill it exactly, and unregistering returns the cache.
 */
static void rx_loan_consumer_read_cache_test(struct kunit *test)
{
	struct rx_loan_kunit_waiter *g;
	struct rx_loan_budget *lb;
	struct rx_loan_consumer *c;
	long share, n, i;
	unsigned long o;

	rx_loan_kunit_standin(test, 1024, 0);
	o = rx_loan_kunit_others(test, 1024);
	rx_loan_kunit_region(128 * (o + 1), 128 * (o + 1));
	lb = rx_loan_kunit_budget(test, 0, 0);
	lb->read = true;
	rx_loan_budget_request(lb, 0, 0, false);
	c = rx_loan_kunit_consumer(test, "read-cache");
	share = rx_loan_consumer_share(c);
	KUNIT_ASSERT_EQ(test, share, 128L);
	/* A __percpu pointer is __seg_gs on x86: test it, do not compare it */
	KUNIT_ASSERT_TRUE(test, c->read_cached);
	g = kunit_kcalloc(test, share + 1, sizeof(*g), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, g);

	/* On one CPU throughout: its cache is the one filled and drawn. */
	migrate_disable();
	rx_loan_kunit_waiter_init(&g[0], true, 1);
	KUNIT_EXPECT_EQ(test, rx_loan_grant(lb, c, &g[0].w), 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&c->out_read),
			1L + RX_LOAN_STOCK_BATCH);
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_out(c, true), 1L);
	for (n = 1; n <= RX_LOAN_STOCK_BATCH; n++) {
		rx_loan_kunit_waiter_init(&g[n], true, 1);
		KUNIT_ASSERT_EQ(test, rx_loan_grant(lb, c, &g[n].w), 0);
	}
	/* The batch's READs charged nothing more. */
	KUNIT_EXPECT_EQ(test, atomic_long_read(&c->out_read),
			1L + RX_LOAN_STOCK_BATCH);
	for (; n <= share; n++) {
		rx_loan_kunit_waiter_init(&g[n], true, 1);
		if (rx_loan_grant(lb, c, &g[n].w))
			break;
	}
	KUNIT_EXPECT_EQ(test, n, share);
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_out(c, true), share);
	KUNIT_EXPECT_GT(test, atomic_long_read(&c->share_denied), 0L);
	for (i = 0; i < n; i++)
		rx_loan_grant_return(lb, c, g[i].w.credit, g[i].w.reserve);
	migrate_enable();
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_out(c, true), 0L);
	KUNIT_EXPECT_LE(test, atomic_long_read(&c->out_read),
			(long)RX_LOAN_STOCK_MAX);
	KUNIT_EXPECT_EQ(test, rx_loan_read_inflight(lb), 0L);
	rx_loan_consumer_unregister(c);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&c->out_read), 0L);
}

/* A read pool follows the region's read size at its next locked op. */
static void rx_loan_region_read_pickup_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_budget(test, 0, 0);
	struct rx_loan_kunit_waiter a;
	int ret;

	ret = kunit_add_action_or_reset(test, rx_loan_kunit_region_reset, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	lb->read = true;
	rx_loan_kunit_region(64, 16);
	rx_loan_budget_request(lb, 0, 0, false);
	KUNIT_EXPECT_EQ(test, lb->budget, 16U);

	/* Resized with no request: admission's locked op applies it. */
	rx_loan_kunit_region(64, 24);
	rx_loan_kunit_waiter_init(&a, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &a.w, &a.cr, 4, false));
	KUNIT_EXPECT_EQ(test, lb->budget, 24U);
	KUNIT_EXPECT_EQ(test, lb->avail, 20L);
	rx_loan_kunit_return(&a);

	/* Unsplit, a read pool has what the configured budgets leave. */
	rx_loan_kunit_region(48, 0);
	KUNIT_EXPECT_EQ(test, rx_loan_read_pool_pages(40), 8U);
	KUNIT_EXPECT_EQ(test, rx_loan_read_pool_pages(48), 0U);
}

/*
 * A write_capped budget (nvmet-tcp's) stops at the write partition of a
 * split region, counting every write budget's credit, so the read
 * partition is left for reads; a write budget without it (kNFSd's) is
 * capped by the region total alone, as before.  A write charge the write
 * cap passes and the total refuses leaves the write count as it was.
 */
static void rx_loan_region_write_cap_test(struct kunit *test)
{
	static const struct rx_loan_budget capped = { .write_capped = true };
	static const struct rx_loan_budget plain = {};
	static const struct rx_loan_budget rd = { .read = true };

	rx_loan_kunit_standin_split(test);
	KUNIT_EXPECT_TRUE(test, rx_loan_region_take(30, &capped, NULL));
	KUNIT_EXPECT_TRUE(test, rx_loan_region_take(10, &plain, NULL));
	KUNIT_EXPECT_TRUE(test, rx_loan_region_take(8, &capped, NULL));
	KUNIT_EXPECT_FALSE(test, rx_loan_region_take(1, &capped, NULL));
	KUNIT_EXPECT_EQ(test, rx_loan_region_write_out(), 48L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 48L);

	KUNIT_EXPECT_TRUE(test, rx_loan_region_take(16, &rd, NULL));
	KUNIT_EXPECT_FALSE(test, rx_loan_region_take(1, &rd, NULL));
	KUNIT_EXPECT_EQ(test, rx_loan_region_write_out(), 48L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 64L);
	rx_loan_region_put(16, true);
	rx_loan_region_put(48, false);
	KUNIT_EXPECT_EQ(test, rx_loan_region_write_out(), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);

	/* kNFSd's budget alone: the total, not the write partition. */
	KUNIT_EXPECT_TRUE(test, rx_loan_region_take(60, &plain, NULL));
	KUNIT_EXPECT_EQ(test, rx_loan_region_write_out(), 60L);
	KUNIT_EXPECT_FALSE(test, rx_loan_region_take(1, &capped, NULL));
	KUNIT_EXPECT_FALSE(test, rx_loan_region_take(5, &plain, NULL));
	KUNIT_EXPECT_EQ(test, rx_loan_region_write_out(), 60L);
	rx_loan_region_put(60, false);

	/* Unsplit: the write cap passes, the total refuses, nothing kept. */
	rx_loan_kunit_region(64, 0);
	KUNIT_EXPECT_TRUE(test, rx_loan_region_take(32, &capped, NULL));
	KUNIT_EXPECT_TRUE(test, rx_loan_region_take(32, &rd, NULL));
	KUNIT_EXPECT_FALSE(test, rx_loan_region_take(1, &capped, NULL));
	KUNIT_EXPECT_FALSE(test, rx_loan_region_take(1, &plain, NULL));
	KUNIT_EXPECT_EQ(test, rx_loan_region_write_out(), 32L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 64L);
	rx_loan_region_put(32, true);
	rx_loan_region_put(32, false);
	KUNIT_EXPECT_EQ(test, rx_loan_region_write_out(), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
}

static void rx_loan_kunit_dev_restore(void *data)
{
	page_pool_rx_region_kunit_param("dev", data, NULL);
}

/* rx_region_dev is @val for the test, and what it was after. */
static void rx_loan_kunit_dev_list(struct kunit *test, const char *val)
{
	char *saved = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, saved);
	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("dev", NULL,
							      saved), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_dev_restore, saved), 0);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_kunit_param("dev", val, NULL),
			0);
}

/*
 * The computed size on the qualified shapes: kNFSd's floor is two
 * double-buffered records of one maximum payload (1 MiB) per thread,
 * nrthreads * 4 * (payload pages + 1), and with a device listed a demand
 * comes with the write budget's headroom.
 */
static void rx_loan_region_size_for_test(struct kunit *test)
{
	unsigned long big = 1UL << 30;	/* pages: no memory cap */
	unsigned long payload = (1UL << 20) >> PAGE_SHIFT;

	rx_loan_kunit_dev_list(test, "rx-loan-listed");
	/* Nothing asks: no region. */
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_size_for(0, 0, big), 0UL);
	/* A READ server whose NIC has no page_pool, 192 threads. */
	if (PAGE_SIZE == 4096)
		KUNIT_EXPECT_EQ(test,
				page_pool_rx_region_kunit_size_for(0,
					192 * 4 * (payload + 1), big),
				262144UL);
	/* veth rig: one queue of 256 and 8 threads. */
	KUNIT_EXPECT_EQ(test,
			page_pool_rx_region_kunit_size_for(256,
				8 * 4 * (payload + 1), big),
			roundup_pow_of_two(256 + 8 * 4 * (payload + 1) +
					   RX_LOAN_REGION_WRITE_HEADROOM));
	/* At least one maximum READ. */
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_size_for(1, 0, big),
			roundup_pow_of_two(PAGE_POOL_RX_REGION_READ_MIN));
	/* At most a power of two within a 64th of memory. */
	KUNIT_EXPECT_EQ(test,
			page_pool_rx_region_kunit_size_for(0, 1UL << 20,
							   3000 * 64),
			2048UL);
	/* None where that is less than one maximum READ. */
	KUNIT_EXPECT_EQ(test,
			page_pool_rx_region_kunit_size_for(0, 1UL << 20,
							   100 * 64),
			0UL);
}

/*
 * Shares split the region that exists among every consumer, @o others
 * among them; a late consumer gets its part.
 */
static void rx_loan_consumer_share_test(struct kunit *test)
{
	struct rx_loan_consumer *a, *b;
	unsigned long o;

	rx_loan_kunit_standin(test, 1024, 0);
	o = rx_loan_kunit_others(test, 1024);
	/* Floors of 0: the stand-in region is the one shared. */
	a = rx_loan_kunit_consumer(test, "a");
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_share(a), 1024 / (o + 1));
	b = rx_loan_kunit_consumer(test, "b");
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_share(a), 1024 / (o + 2));
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_share(b), 1024 / (o + 2));
	rx_loan_consumer_unregister(a);
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_share(a), 0UL);
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_share(b), 1024 / (o + 1));
	rx_loan_consumer_unregister(b);
	rx_loan_kunit_region(0, 0);
}

/*
 * What the region holds out past @base, what it had out when the test
 * began: all of @lb's credit not in its avail or its stocks (stocked
 * credit is charged as a record takes it).
 */
static void rx_loan_kunit_expect_out(struct kunit *test,
				     struct rx_loan_budget *lb, long size,
				     long base)
{
	long avail;
	int cpu;

	spin_lock_bh(&lb->lock);
	avail = lb->avail + lb->reserve;
	for_each_possible_cpu(cpu)
		avail += atomic_long_read(&per_cpu_ptr(lb->stock, cpu)->pages);
	spin_unlock_bh(&lb->lock);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out() - base, size - avail);
}

struct rx_loan_kunit_racer {
	struct rx_loan_budget *lb;
	struct rx_loan_consumer *c, *other;
	unsigned long region;
	atomic_t *bad;
	struct completion done;
	u32 seed;
};

static int rx_loan_kunit_race_fn(void *data)
{
	struct rx_loan_kunit_racer *r = data;
	unsigned long share = rx_loan_consumer_share(r->c);
	struct rx_loan_kunit_waiter kw;
	int i;

	for (i = 0; i < 3000; i++) {
		u32 cost;

		r->seed = r->seed * 1103515245 + 12345;
		cost = 1 + (r->seed >> 16) % 32;
		rx_loan_kunit_waiter_init(&kw, false, 0);
		if (rx_loan_admit(r->lb, r->c, &kw.w, &kw.cr, cost, true)) {
			struct rx_loan_lend out = {};

			if (rx_loan_region_out() > (long)r->region ||
			    atomic_long_read(&r->c->out_write) > (long)share)
				atomic_inc(r->bad);
			rx_loan_return(&kw.cr, 0, 0, &out);
		} else {
			rx_loan_unwait(&kw.w);
		}
		if (rx_loan_region_out() > (long)r->region ||
		    atomic_long_read(&r->c->out_write) +
		    atomic_long_read(&r->other->out_write) >
		    (long)r->region)
			atomic_inc(r->bad);
		cond_resched();
	}
	complete(&r->done);
	return 0;
}

/*
 * Two consumers (a sunrpc-like one and an nvmet stand-in) admitting at
 * once from two threads: the region's total and each share hold after
 * every operation.
 */
static void rx_loan_region_total_concurrent_test(struct kunit *test)
{
	struct rx_loan_budget *lb;
	struct rx_loan_consumer *a, *b;
	struct rx_loan_kunit_racer r[2];
	struct task_struct *t;
	atomic_t bad = ATOMIC_INIT(0);
	long base;
	int i;

	rx_loan_kunit_standin(test, 256, 0);
	base = rx_loan_region_out();
	lb = rx_loan_kunit_budget(test, 256, 0);
	a = rx_loan_kunit_consumer(test, "sunrpc");
	b = rx_loan_kunit_consumer(test, "nvmet");
	for (i = 0; i < 2; i++) {
		r[i].lb = lb;
		r[i].c = i ? b : a;
		r[i].other = i ? a : b;
		r[i].region = 256;
		r[i].bad = &bad;
		r[i].seed = 7 + i;
		init_completion(&r[i].done);
		t = kthread_run(rx_loan_kunit_race_fn, &r[i], "rx_loan_race%d",
				i);
		KUNIT_ASSERT_FALSE(test, IS_ERR(t));
	}
	for (i = 0; i < 2; i++)
		wait_for_completion(&r[i].done);
	KUNIT_EXPECT_EQ(test, atomic_read(&bad), 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->out_write), 0L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&b->out_write), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 256L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base);
	rx_loan_consumer_unregister(b);
	rx_loan_consumer_unregister(a);
	rx_loan_kunit_region(0, 0);
}

#define RX_LOAN_KUNIT_HELD	16	/* records and grants a racer holds */
#define RX_LOAN_KUNIT_COST	8	/* the most one asks: stockable */

struct rx_loan_kunit_binder {
	struct rx_loan_budget *lb[2];	/* admits from [0], grants from [1] */
	struct rx_loan_consumer *c[2];	/* [0] is this racer's */
	long region;
	long max_region;		/* the most seen out of the region */
	long max_out[2];		/* and of each consumer, as c[] */
	atomic_t *bad;
	struct completion done;
	u32 seed;
	struct rx_loan_kunit_waiter rec[RX_LOAN_KUNIT_HELD];
	struct rx_loan_kunit_waiter grant[RX_LOAN_KUNIT_HELD];
};

/*
 * The region's total, and each consumer within its share but for one
 * oldest overrun on each budget it draws on.
 */
static void rx_loan_kunit_bind_check(struct rx_loan_kunit_binder *r)
{
	long v = rx_loan_region_out();
	int i;

	r->max_region = max(r->max_region, v);
	if (v > r->region)
		atomic_inc(r->bad);
	for (i = 0; i < 2; i++) {
		v = atomic_long_read(&r->c[i]->out_write);
		r->max_out[i] = max(r->max_out[i], v);
		if (v > (long)rx_loan_consumer_share(r->c[i]) +
		    2 * RX_LOAN_KUNIT_COST)
			atomic_inc(r->bad);
	}
}

/*
 * A racer's waiters decline every wake: their slots are reused at once,
 * and a wake from the other racer must not land in a reused one.  The
 * racer retries on its own.
 */
static bool rx_loan_kunit_bind_pin(struct rx_loan_waiter *w)
{
	return false;
}

static const struct rx_loan_waiter_ops rx_loan_kunit_bind_ops = {
	.pin	= rx_loan_kunit_bind_pin,
	.wake	= rx_loan_kunit_wake,
};

static int rx_loan_kunit_bind_fn(void *data)
{
	struct rx_loan_kunit_binder *r = data;
	struct rx_loan_consumer *c = r->c[0];
	int i;

	for (i = 0; i < 4000; i++) {
		int slot = i % RX_LOAN_KUNIT_HELD;
		struct rx_loan_kunit_waiter *kr = &r->rec[slot];
		struct rx_loan_kunit_waiter *kg = &r->grant[slot];
		struct rx_loan_lend out = {};
		u32 cost;

		r->seed = r->seed * 1103515245 + 12345;
		cost = 1 + (r->seed >> 16) % RX_LOAN_KUNIT_COST;
		/* A stocked admit, or the return of the record in its slot. */
		if (kr->cr.linked) {
			rx_loan_return(&kr->cr, 0, 0, &out);
		} else {
			rx_loan_kunit_waiter_init(kr, false, 0);
			kr->w.ops = &rx_loan_kunit_bind_ops;
			if (!rx_loan_admit(r->lb[0], c, &kr->w, &kr->cr, cost,
					   true))
				rx_loan_unwait(&kr->w);
		}
		rx_loan_kunit_bind_check(r);
		/* A grant, or the return of the grant in its slot. */
		if (kg->w.budget) {
			rx_loan_grant_return(r->lb[1], c, kg->w.credit,
					     kg->w.reserve);
			kg->w.budget = NULL;
		} else {
			rx_loan_kunit_waiter_init(kg, true, cost);
			kg->w.ops = &rx_loan_kunit_bind_ops;
			if (rx_loan_grant(r->lb[1], c, &kg->w))
				kg->w.budget = NULL;
		}
		rx_loan_kunit_bind_check(r);
		cond_resched();
	}
	for (i = 0; i < RX_LOAN_KUNIT_HELD; i++) {
		struct rx_loan_lend out = {};

		if (r->rec[i].cr.linked)
			rx_loan_return(&r->rec[i].cr, 0, 0, &out);
		if (r->grant[i].w.budget)
			rx_loan_grant_return(r->lb[1], c, r->grant[i].w.credit,
					     r->grant[i].w.reserve);
		rx_loan_kunit_bind_check(r);
	}
	complete(&r->done);
	return 0;
}

/*
 * Two consumers on two threads, each taking stocked admits from one budget
 * and grants from another.  The region is a share of 64 for each consumer,
 * the @o others too, so 128 for the two alone.  Each racer would hold up
 * to 256 pages, twice that and four times its share, and the two budgets
 * (1.5 times the region each) together are three times the region, so the
 * region binds and refuses: its total and each consumer's share hold after
 * every operation, and everything comes back.
 */
static void rx_loan_region_binds_concurrent_test(struct kunit *test)
{
	struct rx_loan_consumer *a, *b;
	struct rx_loan_kunit_binder *r;
	struct rx_loan_budget *lb[2];
	atomic_t bad = ATOMIC_INIT(0);
	struct task_struct *t;
	long denied, share, region, base;
	unsigned long o;
	int i;

	r = kunit_kcalloc(test, 2, sizeof(*r), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r);
	rx_loan_kunit_standin(test, 128, 0);
	o = rx_loan_kunit_others(test, 128);
	region = 64 * (o + 2);
	rx_loan_kunit_region(region, 0);
	base = rx_loan_region_out();
	denied = rx_loan_kunit_region_denied();
	lb[0] = rx_loan_kunit_budget(test, region * 3 / 2, 0);
	lb[1] = rx_loan_kunit_budget(test, region * 3 / 2, 0);
	a = rx_loan_kunit_consumer(test, "sunrpc");
	b = rx_loan_kunit_consumer(test, "nvmet");
	share = rx_loan_consumer_share(a);
	KUNIT_ASSERT_EQ(test, share, 64L);
	/*
	 * The shares sum to the region, so only the oldest's overrun passes
	 * it: A's oldest record takes all but 28 pages of it (past its
	 * share), and B's grant of 40, within B's share, must be refused by
	 * the region.
	 */
	rx_loan_kunit_waiter_init(&r[0].rec[0], false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb[0], a, &r[0].rec[0].w,
					      &r[0].rec[0].cr,
					      region - base - 28, false));
	rx_loan_kunit_waiter_init(&r[1].grant[0], true, 40);
	KUNIT_EXPECT_EQ(test, rx_loan_grant(lb[1], b, &r[1].grant[0].w),
			-EAGAIN);
	KUNIT_EXPECT_GT(test, rx_loan_kunit_region_denied(), denied);
	KUNIT_EXPECT_LE(test, rx_loan_region_out(), region);
	{
		struct rx_loan_lend out = {};

		rx_loan_return(&r[0].rec[0].cr, 0, 0, &out);
	}
	KUNIT_ASSERT_EQ(test, rx_loan_region_out(), base);
	memset(r, 0, 2 * sizeof(*r));
	for (i = 0; i < 2; i++) {
		r[i].lb[0] = lb[0];
		r[i].lb[1] = lb[1];
		r[i].c[0] = i ? b : a;
		r[i].c[1] = i ? a : b;
		r[i].region = region;
		r[i].bad = &bad;
		r[i].seed = 11 + i;
		init_completion(&r[i].done);
		t = kthread_run(rx_loan_kunit_bind_fn, &r[i], "rx_loan_bind%d",
				i);
		KUNIT_ASSERT_FALSE(test, IS_ERR(t));
	}
	for (i = 0; i < 2; i++)
		wait_for_completion(&r[i].done);
	flush_work(&lb[0]->kick_work);
	flush_work(&lb[1]->kick_work);
	KUNIT_EXPECT_EQ(test, atomic_read(&bad), 0);
	/* The region was asked for more than it had, and said no. */
	KUNIT_EXPECT_GT(test, rx_loan_kunit_region_denied(), denied);
	/* Its total and each share held throughout, as each racer saw. */
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_LE(test, r[i].max_region, region);
		KUNIT_EXPECT_LE(test, r[i].max_out[0],
				share + 2 * RX_LOAN_KUNIT_COST);
		KUNIT_EXPECT_LE(test, r[i].max_out[1],
				share + 2 * RX_LOAN_KUNIT_COST);
	}
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->out_write), 0L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&b->out_write), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb[0]), region * 3 / 2);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb[1]), region * 3 / 2);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base);
	rx_loan_consumer_unregister(b);
	rx_loan_consumer_unregister(a);
	rx_loan_kunit_region(0, 0);
}

/*
 * A late consumer gets its share; the first's credit is not revoked.  The
 * region is a share of 32 for each consumer, the @o others too; alone, A
 * takes as many records of 12 as its larger share holds, up to four, which
 * passes 32, and the budget is 16 more than that.
 */
static void rx_loan_late_consumer_test(struct kunit *test)
{
	struct rx_loan_budget *lb;
	struct rx_loan_consumer *a, *b;
	struct rx_loan_kunit_waiter ka[5], kb[2];
	long region, budget, base;
	unsigned long o;
	int i, n;

	rx_loan_kunit_standin(test, 64, 0);
	o = rx_loan_kunit_others(test, 64);
	region = 32 * (o + 2);
	rx_loan_kunit_region(region, 0);
	base = rx_loan_region_out();
	a = rx_loan_kunit_consumer(test, "a");
	n = min_t(unsigned long, 4, rx_loan_consumer_share(a) / 12);
	KUNIT_ASSERT_GT(test, 12 * n, 32);
	budget = 12 * n + 16;
	lb = rx_loan_kunit_budget(test, budget, 0);
	for (i = 0; i < n; i++) {
		rx_loan_kunit_waiter_init(&ka[i], false, 0);
		KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, a, &ka[i].w,
						      &ka[i].cr, 12, false));
	}
	b = rx_loan_kunit_consumer(test, "b");
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_share(a), 32UL);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->out_write), 12L * n);
	/* Past its new share, not the oldest: refused, nothing revoked. */
	rx_loan_kunit_waiter_init(&ka[4], false, 0);
	KUNIT_EXPECT_FALSE(test, rx_loan_admit(lb, a, &ka[4].w, &ka[4].cr,
					       12, false));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->share_denied), 1L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->out_write), 12L * n);
	/*
	 * B gets its share of what the budget has left: A's refused record
	 * waits for A, queued, without heading the FIFO in B's way.
	 */
	rx_loan_kunit_waiter_init(&kb[0], false, 0);
	KUNIT_EXPECT_TRUE(test, rx_loan_admit(lb, b, &kb[0].w, &kb[0].cr,
					      12, false));
	KUNIT_EXPECT_TRUE(test, rx_loan_waiting(&ka[4].w));
	rx_loan_kunit_waiter_init(&kb[1], false, 0);
	KUNIT_EXPECT_FALSE(test, rx_loan_admit(lb, b, &kb[1].w, &kb[1].cr,
					       12, false));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&b->share_denied), 0L);
	KUNIT_EXPECT_LE(test, rx_loan_region_out(), region);
	rx_loan_unwait(&kb[1].w);
	rx_loan_kunit_return(&kb[0]);
	/* B's return does not bring A under its share: A's record waits. */
	KUNIT_EXPECT_TRUE(test, rx_loan_waiting(&ka[4].w));
	KUNIT_EXPECT_EQ(test, ka[4].woken, 0);
	for (i = 0; i < n; i++)
		rx_loan_kunit_return(&ka[i]);
	/* A's own returns do. */
	KUNIT_EXPECT_GT(test, ka[4].woken, 0);
	rx_loan_unwait(&ka[4].w);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), budget);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base);
	rx_loan_consumer_unregister(b);
	rx_loan_consumer_unregister(a);
	rx_loan_kunit_region(0, 0);
}

/* A stocked take charges the region; its return refunds it, exactly. */
static void rx_loan_stock_region_charge_test(struct kunit *test)
{
	struct rx_loan_budget *lb;
	struct rx_loan_kunit_waiter kw;
	long base;

	rx_loan_kunit_standin(test, 1024, 0);
	base = rx_loan_region_out();
	lb = rx_loan_kunit_budget(test, 256, 0);
	rx_loan_kunit_waiter_init(&kw, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &kw.w, &kw.cr, 4,
					      true));
	rx_loan_kunit_expect_out(test, lb, 256, base);
	rx_loan_kunit_return(&kw);
	rx_loan_kunit_expect_out(test, lb, 256, base);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 256L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base);
	rx_loan_kunit_region(0, 0);
}

/*
 * A record orphaned under a region keeps spent only what its pages still
 * out can hold: what came back with its pages returns to its consumer's
 * share, the budget and the region, as a return would.
 */
static void rx_loan_orphan_region_refund_test(struct kunit *test)
{
	struct rx_loan_consumer *c;
	struct rx_loan_budget *lb;
	struct rx_loan_kunit_waiter a, s;
	long base, orphaned;

	rx_loan_kunit_standin(test, 1024, 0);
	base = rx_loan_region_out();
	orphaned = rx_loan_region_orphaned();
	lb = rx_loan_kunit_budget(test, 256, 0);
	c = rx_loan_kunit_consumer(test, "c");
	rx_loan_kunit_waiter_init(&a, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, c, &a.w, &a.cr, 12, false));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&c->out_write), 12L);

	/* Four pages still out: those four stay spent, eight come back. */
	rx_loan_orphan(&a.cr, 4);
	KUNIT_EXPECT_FALSE(test, a.cr.linked);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&c->out_write), 4L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), orphaned + 4);
	KUNIT_EXPECT_EQ(test, lb->orphaned, 4ULL);
	KUNIT_EXPECT_EQ(test, lb->inflight_count, 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 252L);
	rx_loan_kunit_expect_out(test, lb, 256, base);

	/* A stocked record whose pages all came back keeps nothing. */
	rx_loan_kunit_waiter_init(&s, false, 0);
	migrate_disable();
	spin_lock_bh(&lb->lock);
	/* Nobody waits: stock again, as a kick would. */
	lb->contended = false;
	KUNIT_EXPECT_EQ(test, rx_loan_stock_refill_locked(lb),
			(long)RX_LOAN_STOCK_BATCH);
	spin_unlock_bh(&lb->lock);
	KUNIT_EXPECT_TRUE(test, rx_loan_admit(lb, c, &s.w, &s.cr, 4, true));
	KUNIT_EXPECT_TRUE(test, s.cr.stocked);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&c->out_write), 8L);
	rx_loan_orphan(&s.cr, 0);
	migrate_enable();
	KUNIT_EXPECT_EQ(test, atomic_long_read(&c->out_write), 4L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), orphaned + 4);
	KUNIT_EXPECT_EQ(test, lb->orphaned, 4ULL);
	KUNIT_EXPECT_EQ(test, rx_loan_stocked_records(lb), 0L);
	rx_loan_kunit_expect_out(test, lb, 256, base);
	rx_loan_consumer_unregister(c);
	rx_loan_kunit_region(0, 0);
}

/* Grants, parked grants and their returns are charged and refunded. */
static void rx_loan_grant_region_test(struct kunit *test)
{
	struct rx_loan_budget *lb;
	struct rx_loan_kunit_waiter g, p;
	long base;

	rx_loan_kunit_standin(test, 1024, 0);
	base = rx_loan_region_out();
	lb = rx_loan_kunit_budget(test, 256, 0);
	rx_loan_kunit_waiter_init(&g, true, 16);
	KUNIT_ASSERT_EQ(test, rx_loan_grant(lb, NULL, &g.w), 0);
	rx_loan_kunit_expect_out(test, lb, 256, base);
	rx_loan_kunit_waiter_init(&p, true, 24);
	rx_loan_park(lb, NULL, &p.w);
	KUNIT_EXPECT_EQ(test, p.woken, 1);
	KUNIT_EXPECT_EQ(test, p.w.credit, 24L);
	rx_loan_kunit_expect_out(test, lb, 256, base);
	rx_loan_grant_return(lb, NULL, g.w.credit, g.w.reserve);
	rx_loan_kunit_expect_out(test, lb, 256, base);
	rx_loan_grant_drop(lb, NULL, p.w.credit, p.w.reserve);
	flush_work(&lb->kick_work);
	rx_loan_kunit_expect_out(test, lb, 256, base);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 256L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base);
	rx_loan_kunit_region(0, 0);
}

/*
 * Progress: the oldest record may pass its share, never the region; it
 * pauses on the region and resumes when another consumer returns.  Each
 * one's first record is its oldest, so other consumers' smaller shares
 * change none of this.
 */
static void rx_loan_progress_region_test(struct kunit *test)
{
	struct rx_loan_budget *lb;
	struct rx_loan_consumer *a, *b;
	struct rx_loan_kunit_waiter ka, kb;
	long base;

	rx_loan_kunit_standin(test, 24, 0);
	base = rx_loan_region_out();
	lb = rx_loan_kunit_budget(test, 32, 0);
	a = rx_loan_kunit_consumer(test, "a");
	b = rx_loan_kunit_consumer(test, "b");
	rx_loan_kunit_waiter_init(&ka, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, a, &ka.w, &ka.cr, 16,
					      false));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->overrun_share), 1L);
	rx_loan_kunit_waiter_init(&kb, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, b, &kb.w, &kb.cr, 6,
					      false));
	KUNIT_EXPECT_FALSE(test, rx_loan_charge(&ka.w, &ka.cr, 20));
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base + 22);
	rx_loan_kunit_return(&kb);
	KUNIT_EXPECT_EQ(test, ka.woken, 1);
	KUNIT_EXPECT_TRUE(test, rx_loan_charge(&ka.w, &ka.cr, 20));
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base + 20);
	rx_loan_kunit_return(&ka);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base);
	rx_loan_consumer_unregister(b);
	rx_loan_consumer_unregister(a);
	rx_loan_kunit_region(0, 0);
}

/*
 * Two namespaces' budgets share one region total: one refused for the
 * region is kicked when the other's credit returns.
 */
static void rx_loan_netns_budget_test(struct kunit *test)
{
	struct rx_loan_net *n1, *n2;
	struct rx_loan_kunit_waiter k1, k2;
	long base;

	rx_loan_kunit_standin(test, 64, 0);
	base = rx_loan_region_out();
	n1 = rx_loan_kunit_net(test);
	n2 = rx_loan_kunit_net(test);
	rx_loan_net_write_request(n1, 48, 0, false);
	rx_loan_net_write_request(n2, 48, 0, false);
	rx_loan_kunit_waiter_init(&k1, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(&n1->write, NULL, &k1.w,
					      &k1.cr, 40, false));
	rx_loan_kunit_waiter_init(&k2, false, 0);
	KUNIT_EXPECT_FALSE(test, rx_loan_admit(&n2->write, NULL, &k2.w,
					       &k2.cr, 40, false));
	flush_work(&n2->write.kick_work);
	k2.woken = 0;	/* the refusal's drain kick wakes it once, by design */
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base + 40);
	rx_loan_kunit_return(&k1);
	flush_work(&n2->write.kick_work);
	KUNIT_EXPECT_EQ(test, k2.woken, 1);
	KUNIT_EXPECT_TRUE(test, rx_loan_admit(&n2->write, NULL, &k2.w,
					      &k2.cr, 40, false));
	rx_loan_kunit_return(&k2);
	rx_loan_net_state_exit(n2);
	rx_loan_net_state_exit(n1);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base);
	rx_loan_kunit_region(0, 0);
}

/*
 * The region's cases with another consumer registered first, as a running
 * server's is when the suite loads after nfsd starts: shares are over
 * every consumer, and each case cleans up what it registers whether it
 * passes or not.
 */
static void rx_loan_other_consumer_test(struct kunit *test)
{
	unsigned long o;

	rx_loan_kunit_standin(test, 1024, 0);
	o = rx_loan_kunit_others(test, 1024);
	rx_loan_kunit_consumer(test, "live");
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_others(test, 1024), o + 1);
	rx_loan_kunit_region(0, 0);
	rx_loan_consumer_share_test(test);
	rx_loan_region_binds_concurrent_test(test);
	rx_loan_late_consumer_test(test);
	rx_loan_progress_region_test(test);
	rx_loan_netns_budget_test(test);
}

static void rx_loan_cfg_parse_expect(struct kunit *test, const char *val,
				     unsigned int want, bool want_manual)
{
	unsigned int out = ~0U;
	bool manual = !want_manual;

	KUNIT_EXPECT_EQ_MSG(test, page_pool_cfg_parse(val, &out, &manual), 0,
			    "%s", val);
	KUNIT_EXPECT_EQ_MSG(test, out, want, "%s", val);
	KUNIT_EXPECT_EQ_MSG(test, manual, want_manual, "%s", val);
}

#define RX_LOAN_KUNIT_CARVED_ORDER	4

static void rx_loan_kunit_carved_free(struct page *base, unsigned int order)
{
	unsigned long i;

	for (i = 0; i < (1UL << order); i++)
		__free_page(base + i);
}

/* A KUnit region over pages of its own, as a carve would publish. */
static void rx_loan_kunit_carved_remove(void *data)
{
	page_pool_rx_region_kunit_remove(false);
	rx_loan_kunit_carved_free(data, RX_LOAN_KUNIT_CARVED_ORDER);
}

struct rx_loan_kunit_published {
	int calls;
	bool exists;
	bool lends;
};

static void rx_loan_kunit_published_seen(void *arg)
{
	struct rx_loan_kunit_published *seen = arg;

	seen->calls++;
	seen->exists = page_pool_rx_region_exists();
	seen->lends = rx_loan_region_lends();
}

static void rx_loan_kunit_published_off(void *data)
{
	page_pool_rx_region_kunit_on_publish(NULL, NULL);
}

/*
 * A region a pool holds lends from the moment it can be seen.  A consumer
 * that sees it exist does not carve, takes no lock and decides once
 * (nvmet-tcp at ICReq: rx_loan_region_carve(), then rx_loan_region_lends()
 * for the queue's lifetime), so a reader that saw the region before its
 * pools were counted would stay stock for good.  Seen here at the instant
 * of publication, from the publish a carve makes for one bound pool.
 */
static void rx_loan_region_publish_lends_test(struct kunit *test)
{
	struct rx_loan_kunit_published *seen;
	struct page *base;
	int ret;

	if (page_pool_rx_region_exists())
		kunit_skip(test, "a region exists");
	seen = kunit_kzalloc(test, sizeof(*seen), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, seen);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_published_off, NULL), 0);
	base = alloc_pages(GFP_KERNEL, RX_LOAN_KUNIT_CARVED_ORDER);
	KUNIT_ASSERT_NOT_NULL(test, base);
	split_page(base, RX_LOAN_KUNIT_CARVED_ORDER);
	page_pool_rx_region_kunit_on_publish(rx_loan_kunit_published_seen, seen);
	ret = page_pool_rx_region_kunit_install(base,
			1UL << RX_LOAN_KUNIT_CARVED_ORDER, 0);
	page_pool_rx_region_kunit_on_publish(NULL, NULL);
	if (ret)
		rx_loan_kunit_carved_free(base, RX_LOAN_KUNIT_CARVED_ORDER);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_carved_remove, base), 0);
	KUNIT_EXPECT_EQ(test, seen->calls, 1);
	KUNIT_EXPECT_TRUE(test, seen->exists);
	KUNIT_EXPECT_TRUE(test, seen->lends);
	KUNIT_EXPECT_TRUE(test, rx_loan_region_lends());
}

/*
 * The region's settings through the ops their module parameters and
 * debugfs files share: 0 is auto (the computed size), N is manual N, and
 * back to 0 is auto again; a line read back parses to what it says.
 * read_pages cannot move once a region is carved, but writing back what
 * it reads is no change and succeeds; pages then still reads the size the
 * next carve uses.
 */
static void rx_loan_region_param_test(struct kunit *test)
{
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	char *line = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	unsigned int out, read_pages;
	struct page *base;
	char want[48];
	bool manual;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_NOT_NULL(test, line);
	rx_loan_kunit_region_save(test);

	rx_loan_cfg_parse_expect(test, "0", 0, false);
	rx_loan_cfg_parse_expect(test, "auto\n", 0, false);
	rx_loan_cfg_parse_expect(test, "7", 7, true);
	rx_loan_cfg_parse_expect(test, "12 (auto)\n", 0, false);
	rx_loan_cfg_parse_expect(test, "12 (manual)\n", 12, true);
	rx_loan_cfg_parse_expect(test, "0 (manual)", 0, true);
	rx_loan_cfg_parse_expect(test, "off", 0, true);
	KUNIT_EXPECT_EQ(test, page_pool_cfg_parse("7 (later)", &out, &manual),
			-EINVAL);
	KUNIT_EXPECT_NE(test, page_pool_cfg_parse("seven", &out, &manual), 0);

	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("pages", "0", buf), 0);
	snprintf(want, sizeof(want), "%lu (auto)\n",
		 page_pool_rx_region_kunit_carve_size(totalram_pages()));
	KUNIT_EXPECT_STREQ(test, buf, want);
	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("pages", "4096", buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "4096 (manual)\n");
	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("pages", "0", buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, want);
	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("pages", "4096 (manual)", buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "4096 (manual)\n");
	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("pages", "4096 (auto)", buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, want);

	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("stack", "16", buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "16 (manual)\n");
	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("stack", "auto", buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0 (auto)\n");

	/* a split too small for one maximum READ is refused */
	snprintf(want, sizeof(want), "%lu", PAGE_POOL_RX_REGION_READ_MIN - 1);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_param("read_pages", want, NULL),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_param("nonesuch", "0", NULL),
			-ENOENT);

	/* a carved region: read_pages is fixed, a write-back is no change */
	base = alloc_pages(GFP_KERNEL, RX_LOAN_KUNIT_CARVED_ORDER);
	KUNIT_ASSERT_NOT_NULL(test, base);
	split_page(base, RX_LOAN_KUNIT_CARVED_ORDER);
	ret = page_pool_rx_region_kunit_install(base,
			1UL << RX_LOAN_KUNIT_CARVED_ORDER, 0);
	if (ret) {	/* -EBUSY: a region is carved already; use it */
		rx_loan_kunit_carved_free(base, RX_LOAN_KUNIT_CARVED_ORDER);
		KUNIT_ASSERT_EQ(test, ret, -EBUSY);
	} else {
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				rx_loan_kunit_carved_remove, base), 0);
	}
	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("read_pages", NULL, line), 0);
	KUNIT_EXPECT_GT(test, page_pool_rx_region_kunit_param("read_pages", line, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, line);
	page_pool_rx_region_kunit_params(&out, &read_pages, &manual);
	snprintf(want, sizeof(want), "%lu",
		 PAGE_POOL_RX_REGION_READ_MIN + (read_pages == PAGE_POOL_RX_REGION_READ_MIN));
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_kunit_param("read_pages", want, buf),
			-EBUSY);
	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("read_pages", NULL, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, line);
	/* the setting is the next carve's size, not the carved region's */
	KUNIT_ASSERT_GT(test, page_pool_rx_region_kunit_param("pages", "4096", buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "4096 (manual)\n");
}

/*
 * A failed carve is re-armed by a write of page_pool.rx_region_pages and
 * by one of rx_region_read_pages (its parameter and debugfs file share the
 * setter), as by sunrpc.svc_tcp_rx_region_reads=Y (svcsock_kunit.c).
 * read_pages re-arms only while no region exists, so the case needs none.
 */
static void rx_loan_region_rearm_test(struct kunit *test)
{
	unsigned int pages, read_pages;
	bool failed;

	if (page_pool_rx_region_exists())
		kunit_skip(test, "a region is carved already");
	rx_loan_kunit_region_save(test);

	page_pool_rx_region_kunit_config(0, 0, true);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_kunit_param("pages", "4096",
							      NULL), 0);
	page_pool_rx_region_kunit_params(&pages, &read_pages, &failed);
	KUNIT_EXPECT_EQ(test, pages, 4096U);
	KUNIT_EXPECT_FALSE(test, failed);

	page_pool_rx_region_kunit_config(0, 0, true);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_kunit_param("read_pages",
				"0", NULL), 0);
	page_pool_rx_region_kunit_params(&pages, &read_pages, &failed);
	KUNIT_EXPECT_FALSE(test, failed);

	page_pool_rx_region_kunit_config(0, 0, true);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_kunit_read_param(0), 0);
	page_pool_rx_region_kunit_params(&pages, &read_pages, &failed);
	KUNIT_EXPECT_FALSE(test, failed);
}

/*
 * Region accounting across a resize, over real KUnit regions: the pages are
 * a region's own, and resizing one is removing it and publishing another,
 * as page_pool_rx_region_reap() and the next pool's carve do.  Nothing is
 * out when the case starts (rx_loan_kunit_region_set_aside()).
 */
struct rx_loan_kunit_resize_region {
	struct page *base;
	unsigned int order;
};

static void rx_loan_kunit_resize_gone(void *data)
{
	struct rx_loan_kunit_resize_region *rr = data;
	unsigned long i;

	page_pool_rx_region_kunit_remove(false);
	for (i = 0; i < (1UL << rr->order); i++)
		__free_page(rr->base + i);
}

static struct rx_loan_kunit_resize_region *
rx_loan_kunit_resize_region(struct kunit *test, unsigned int order)
{
	struct rx_loan_kunit_resize_region *rr;
	unsigned long i;
	int ret;

	rr = kunit_kzalloc(test, sizeof(*rr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rr);
	rr->order = order;
	rr->base = alloc_pages(GFP_KERNEL, order);
	KUNIT_ASSERT_NOT_NULL(test, rr->base);
	split_page(rr->base, order);
	ret = page_pool_rx_region_kunit_install(rr->base, 1UL << order, 0);
	if (ret) {
		for (i = 0; i < (1UL << order); i++)
			__free_page(rr->base + i);
	}
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_resize_gone, rr), 0);
	return rr;
}

/* Take the region away, and put one of 1 << @order pages in its place. */
static struct rx_loan_kunit_resize_region *
rx_loan_kunit_resize(struct kunit *test,
		     struct rx_loan_kunit_resize_region *rr, unsigned int order)
{
	kunit_release_action(test, rx_loan_kunit_resize_gone, rr);
	return rx_loan_kunit_resize_region(test, order);
}

static void rx_loan_kunit_resize_aside_off(void *data)
{
	rx_loan_kunit_region_set_aside(false);
}

static void rx_loan_kunit_resize_begin(struct kunit *test)
{
	if (page_pool_rx_region_exists() || rx_loan_region_size())
		kunit_skip(test, "a region or a region size already exists");
	rx_loan_kunit_region_set_aside(true);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_resize_aside_off, NULL), 0);
}

/*
 * @n of the region's pages leave it: another holder keeps a reference, the
 * one left after the give, which rx_loan_kunit_resize_gone() frees.
 */
static void rx_loan_kunit_resize_escape(struct kunit *test, unsigned int n)
{
	struct page *pages[8];
	unsigned long part[4];
	unsigned int i;

	KUNIT_ASSERT_LE(test, n, (unsigned int)ARRAY_SIZE(pages));
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_kunit_take(false, pages, n,
							     true), n);
	for (i = 0; i < n; i++)
		get_page(pages[i]);
	page_pool_rx_region_give_pages(pages, n);
	for (i = 0; i < n; i++)
		KUNIT_ASSERT_EQ(test, page_ref_count(pages[i]), 1);
	page_pool_rx_region_kunit_part(false, part);
	KUNIT_ASSERT_EQ(test, part[3], (unsigned long)n);
}

/* Control: an orphan with no resize stays spent under its own region. */
static void rx_loan_region_no_resize_control_test(struct kunit *test)
{
	struct rx_loan_kunit_resize_region *rr;
	struct rx_loan_kunit_waiter a;
	struct rx_loan_consumer *c;
	struct rx_loan_budget *lb;

	rx_loan_kunit_resize_begin(test);
	rr = rx_loan_kunit_resize_region(test, 4);
	KUNIT_ASSERT_NOT_NULL(test, rr);
	lb = rx_loan_kunit_budget(test, 256, 0);
	c = rx_loan_kunit_consumer(test, "c");
	rx_loan_kunit_waiter_init(&a, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, c, &a.w, &a.cr, 6, false));
	KUNIT_EXPECT_EQ(test, a.cr.region, 6U);
	rx_loan_orphan(&a.cr, 4);
	rx_loan_kunit_resize_escape(test, 4);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 4L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 4L);
}

/* Control: every record returned before and after a resize leaves nothing. */
static void rx_loan_region_resize_returned_control_test(struct kunit *test)
{
	struct rx_loan_kunit_resize_region *rr;
	struct rx_loan_kunit_waiter a, b;
	struct rx_loan_consumer *c;
	struct rx_loan_budget *lb;

	rx_loan_kunit_resize_begin(test);
	rr = rx_loan_kunit_resize_region(test, 4);
	lb = rx_loan_kunit_budget(test, 256, 0);
	c = rx_loan_kunit_consumer(test, "c");
	rx_loan_kunit_waiter_init(&a, false, 0);
	rx_loan_kunit_waiter_init(&b, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, c, &a.w, &a.cr, 6, false));
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, c, &b.w, &b.cr, 5, false));
	rx_loan_kunit_return(&a);
	rr = rx_loan_kunit_resize(test, rr, 5);
	KUNIT_ASSERT_NOT_NULL(test, rr);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 5L);
	rx_loan_kunit_return(&b);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 0L);
	KUNIT_EXPECT_TRUE(test, rx_loan_region_take(32, lb, NULL));
	rx_loan_region_put(32, lb->read);
}

/*
 * Case 2: a record orphaned under the old region, its pages escaped, the
 * region resized and everything drained: the new region, which lent none
 * of that, shows nothing out or orphaned, and can lend all its pages.
 */
static void rx_loan_region_resize_orphan_drained_test(struct kunit *test)
{
	struct rx_loan_kunit_resize_region *rr;
	struct rx_loan_kunit_waiter a;
	struct rx_loan_consumer *c;
	struct rx_loan_budget *lb;
	bool took;

	rx_loan_kunit_resize_begin(test);
	rr = rx_loan_kunit_resize_region(test, 4);
	lb = rx_loan_kunit_budget(test, 256, 0);
	c = rx_loan_kunit_consumer(test, "c");
	rx_loan_kunit_waiter_init(&a, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, c, &a.w, &a.cr, 6, false));
	KUNIT_EXPECT_EQ(test, a.cr.region, 6U);
	rx_loan_orphan(&a.cr, 4);
	rx_loan_kunit_resize_escape(test, 4);
	rx_loan_consumer_unregister(c);
	rr = rx_loan_kunit_resize(test, rr, 5);
	KUNIT_ASSERT_NOT_NULL(test, rr);
	KUNIT_EXPECT_EQ(test, rx_loan_region_size(), 32UL);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 0L);
	took = rx_loan_region_take(32, lb, NULL);
	KUNIT_EXPECT_TRUE(test, took);
	if (took)
		rx_loan_region_put(32, lb->read);
}

/*
 * Case 1: a record charged under the old region and abandoned under the
 * new one: its charge is none of the new region's.
 */
static void rx_loan_region_resize_orphan_late_test(struct kunit *test)
{
	struct rx_loan_kunit_resize_region *rr;
	struct rx_loan_kunit_waiter a;
	struct rx_loan_consumer *c;
	struct rx_loan_budget *lb;

	rx_loan_kunit_resize_begin(test);
	rr = rx_loan_kunit_resize_region(test, 4);
	lb = rx_loan_kunit_budget(test, 256, 0);
	c = rx_loan_kunit_consumer(test, "c");
	rx_loan_kunit_waiter_init(&a, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, c, &a.w, &a.cr, 5, false));
	KUNIT_EXPECT_EQ(test, a.cr.region, 5U);
	rr = rx_loan_kunit_resize(test, rr, 5);
	KUNIT_ASSERT_NOT_NULL(test, rr);
	rx_loan_orphan(&a.cr, 5);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 0L);
}

/* The two consumers' shares, after a record of @a's was orphaned. */
static void rx_loan_kunit_expect_shares(struct kunit *test,
					struct rx_loan_consumer *a, long in_a,
					struct rx_loan_consumer *b, long in_b)
{
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->out_write), in_a);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&b->out_write), in_b);
}

/*
 * A retire gives each consumer back what its orphans kept, and no other
 * consumer's: its share is whole again once the region has gone.
 */
static void rx_loan_region_retire_consumer_share_test(struct kunit *test)
{
	struct rx_loan_kunit_resize_region *rr;
	struct rx_loan_kunit_waiter a1, b1;
	struct rx_loan_consumer *a, *b;
	struct rx_loan_budget *lb;

	rx_loan_kunit_resize_begin(test);
	rr = rx_loan_kunit_resize_region(test, 6);
	lb = rx_loan_kunit_budget(test, 256, 0);
	a = rx_loan_kunit_consumer(test, "a");
	b = rx_loan_kunit_consumer(test, "b");
	rx_loan_kunit_waiter_init(&a1, false, 0);
	rx_loan_kunit_waiter_init(&b1, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, a, &a1.w, &a1.cr, 6, false));
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, b, &b1.w, &b1.cr, 3, false));
	rx_loan_orphan(&a1.cr, 4);
	rx_loan_kunit_resize_escape(test, 4);
	rx_loan_kunit_expect_shares(test, a, 4, b, 3);
	rr = rx_loan_kunit_resize(test, rr, 5);
	KUNIT_ASSERT_NOT_NULL(test, rr);
	rx_loan_kunit_expect_shares(test, a, 0, b, 3);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 3L);
	rx_loan_kunit_return(&b1);
	rx_loan_kunit_expect_shares(test, a, 0, b, 0);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 0L);
}

/*
 * Only what orphans kept comes back, once: a live record across the retire
 * refunds its own charge when it returns, a record orphaned under the next
 * region kept nothing, and a second retire has nothing left to give.
 */
static void rx_loan_region_retire_share_once_test(struct kunit *test)
{
	struct rx_loan_kunit_resize_region *rr;
	struct rx_loan_kunit_waiter a1, a2, a3, b1;
	struct rx_loan_consumer *a, *b;
	struct rx_loan_budget *lb;

	rx_loan_kunit_resize_begin(test);
	rr = rx_loan_kunit_resize_region(test, 6);
	lb = rx_loan_kunit_budget(test, 256, 0);
	a = rx_loan_kunit_consumer(test, "a");
	b = rx_loan_kunit_consumer(test, "b");
	rx_loan_kunit_waiter_init(&a1, false, 0);
	rx_loan_kunit_waiter_init(&a2, false, 0);
	rx_loan_kunit_waiter_init(&a3, false, 0);
	rx_loan_kunit_waiter_init(&b1, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, a, &a1.w, &a1.cr, 6, false));
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, a, &a2.w, &a2.cr, 5, false));
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, a, &a3.w, &a3.cr, 2, false));
	rx_loan_orphan(&a1.cr, 4);
	rx_loan_kunit_resize_escape(test, 4);
	rr = rx_loan_kunit_resize(test, rr, 5);
	KUNIT_ASSERT_NOT_NULL(test, rr);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->out_write), 7L);
	rx_loan_orphan(&a3.cr, 2);	/* charged under the old region */
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->out_write), 5L);
	rx_loan_kunit_return(&a2);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->out_write), 0L);
	/* Under this region: kept for it, and the next retire takes it. */
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, b, &b1.w, &b1.cr, 3, false));
	rx_loan_orphan(&b1.cr, 3);
	rx_loan_kunit_resize_escape(test, 3);
	rx_loan_kunit_expect_shares(test, a, 0, b, 3);
	rr = rx_loan_kunit_resize(test, rr, 4);
	KUNIT_ASSERT_NOT_NULL(test, rr);
	rx_loan_kunit_expect_shares(test, a, 0, b, 0);
	rr = rx_loan_kunit_resize(test, rr, 5);
	KUNIT_ASSERT_NOT_NULL(test, rr);
	rx_loan_kunit_expect_shares(test, a, 0, b, 0);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 0L);
}

/*
 * A consumer off the list at the retire is missed by it: what its orphans
 * kept comes back when it registers again, its share whole from the start.
 */
static void rx_loan_region_retire_share_reregister_test(struct kunit *test)
{
	struct rx_loan_kunit_resize_region *rr;
	struct rx_loan_kunit_waiter a1;
	struct rx_loan_consumer *a;
	struct rx_loan_budget *lb;

	rx_loan_kunit_resize_begin(test);
	rr = rx_loan_kunit_resize_region(test, 4);
	lb = rx_loan_kunit_budget(test, 256, 0);
	a = rx_loan_kunit_consumer(test, "a");
	rx_loan_kunit_waiter_init(&a1, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, a, &a1.w, &a1.cr, 6, false));
	rx_loan_orphan(&a1.cr, 4);
	rx_loan_kunit_resize_escape(test, 4);
	rx_loan_consumer_unregister(a);
	rr = rx_loan_kunit_resize(test, rr, 5);
	KUNIT_ASSERT_NOT_NULL(test, rr);
	KUNIT_ASSERT_EQ(test, rx_loan_consumer_register(a, NULL, "a", 0), 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->out_write), 0L);
	rr = rx_loan_kunit_resize(test, rr, 4);
	KUNIT_ASSERT_NOT_NULL(test, rr);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->out_write), 0L);
}

/*
 * Registered again before any retire, a consumer has its orphans' part back
 * at once while the region still counts it out; the retire after that gives
 * the region its part and takes nothing more from the share.
 */
static void rx_loan_region_reregister_before_retire_test(struct kunit *test)
{
	struct rx_loan_kunit_resize_region *rr;
	struct rx_loan_kunit_waiter a1;
	struct rx_loan_consumer *a;
	struct rx_loan_budget *lb;

	rx_loan_kunit_resize_begin(test);
	rr = rx_loan_kunit_resize_region(test, 4);
	lb = rx_loan_kunit_budget(test, 256, 0);
	a = rx_loan_kunit_consumer(test, "a");
	rx_loan_kunit_waiter_init(&a1, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, a, &a1.w, &a1.cr, 6, false));
	rx_loan_orphan(&a1.cr, 4);
	rx_loan_kunit_resize_escape(test, 4);
	rx_loan_consumer_unregister(a);
	KUNIT_ASSERT_EQ(test, rx_loan_consumer_register(a, NULL, "a", 0), 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->out_write), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 4L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 4L);
	rr = rx_loan_kunit_resize(test, rr, 5);
	KUNIT_ASSERT_NOT_NULL(test, rr);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&a->out_write), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_orphaned(), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
}

struct rx_loan_kunit_unregister {
	struct rx_loan_consumer *c;
	atomic_t started, returned;
	struct completion go, done;
};

static int rx_loan_kunit_unregister_fn(void *data)
{
	struct rx_loan_kunit_unregister *u = data;

	wait_for_completion(&u->go);
	atomic_set(&u->started, 1);
	rx_loan_consumer_unregister(u->c);
	atomic_set(&u->returned, 1);
	complete(&u->done);
	return 0;
}

/*
 * Unregistering waits for an RCU reader that may stand on the consumer, as
 * a retire's walk of the consumers does: the caller may register it again
 * or free it once unregister returns.  Needs a second CPU.
 */
static void rx_loan_consumer_unregister_grace_test(struct kunit *test)
{
	struct rx_loan_kunit_unregister u = {};
	struct task_struct *t;
	int i, started, returned;

	if (num_online_cpus() < 2)
		kunit_skip(test, "needs 2 CPUs");
	u.c = rx_loan_kunit_consumer(test, "u");
	init_completion(&u.go);
	init_completion(&u.done);
	/* Started outside the reader: kthread_run() sleeps. */
	t = kthread_run(rx_loan_kunit_unregister_fn, &u, "rx_loan_unreg");
	KUNIT_ASSERT_FALSE(test, IS_ERR(t));
	rcu_read_lock();
	complete(&u.go);
	/* Only leaving the reader ends unregister's wait: no flake either way. */
	for (i = 0; i < 50 && !atomic_read(&u.returned); i++)
		mdelay(1);
	started = atomic_read(&u.started);
	returned = atomic_read(&u.returned);
	rcu_read_unlock();
	wait_for_completion(&u.done);
	KUNIT_EXPECT_EQ(test, started, 1);
	KUNIT_EXPECT_EQ(test, returned, 0);
}

/*
 * Case 3: a charge taken with no region (none sized, or sized and not yet
 * carved) holds no region page, so it is not counted in out.
 */
static void rx_loan_region_no_region_charge_test(struct kunit *test)
{
	struct rx_loan_kunit_waiter a;
	struct rx_loan_consumer *c;
	struct rx_loan_budget *lb;

	rx_loan_kunit_resize_begin(test);
	lb = rx_loan_kunit_budget(test, 256, 0);
	c = rx_loan_kunit_consumer(test, "c");
	rx_loan_kunit_waiter_init(&a, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, c, &a.w, &a.cr, 12, false));
	KUNIT_EXPECT_EQ(test, a.cr.region, 0U);
	KUNIT_EXPECT_EQ_MSG(test, rx_loan_region_out(), 0L, "no region size");
	rx_loan_kunit_return(&a);

	rx_loan_kunit_region_save(test);
	page_pool_rx_region_kunit_config(1024, 0, false);
	KUNIT_ASSERT_NE(test, rx_loan_region_size(), 0UL);
	KUNIT_ASSERT_FALSE(test, page_pool_rx_region_exists());
	rx_loan_kunit_waiter_init(&a, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, c, &a.w, &a.cr, 12, false));
	KUNIT_EXPECT_EQ(test, a.cr.region, 0U);
	KUNIT_EXPECT_EQ_MSG(test, rx_loan_region_out(), 0L,
			    "sized, not carved");
	rx_loan_kunit_return(&a);
}

/*
 * A write-partition refill that finds the partition empty takes one system
 * page.  The carved region's read partition is RX_LOAN_KUNIT_PP_READ of
 * its pages, the write partition the rest.
 */
#define RX_LOAN_KUNIT_PP_PAGES	(1UL << RX_LOAN_KUNIT_CARVED_ORDER)
#define RX_LOAN_KUNIT_PP_READ	4UL
#define RX_LOAN_KUNIT_PP_WRITE	(RX_LOAN_KUNIT_PP_PAGES - RX_LOAN_KUNIT_PP_READ)
/* The large fixture: one write shard whose eighth (15 pages) all candidate divisors move. */
#define RX_LOAN_KUNIT_PP_LARGE_ORDER	7
#define RX_LOAN_KUNIT_PP_LARGE_PAGES	(1UL << RX_LOAN_KUNIT_PP_LARGE_ORDER)
#define RX_LOAN_KUNIT_PP_LARGE_WRITE \
	(RX_LOAN_KUNIT_PP_LARGE_PAGES - RX_LOAN_KUNIT_PP_READ)

struct rx_loan_kunit_pp {
	struct page *base;
	struct page_pool *pool;
	unsigned int order;
	unsigned int ntaken;		/* pages of taken[] held by the test */
	struct page *taken[RX_LOAN_KUNIT_PP_LARGE_WRITE];
};

/* READ descriptors are boot-lifetime state: forget what a case bound. */
static void rx_loan_kunit_txs_forget(void *data)
{
	rx_loan_kunit_txs_reset();
}

static int rx_loan_kunit_txs_allocs;

static bool rx_loan_kunit_txs_alloc_fails(unsigned long nr, void **txs,
					  u32 **links,
					  struct rx_loan_tx_chain **chains)
{
	rx_loan_kunit_txs_allocs++;
	return false;
}

static void rx_loan_kunit_pp_destroy(void *data)
{
	struct rx_loan_kunit_pp *pp = data;

	page_pool_destroy(pp->pool);
}

static void rx_loan_kunit_pp_remove(void *data)
{
	struct rx_loan_kunit_pp *pp = data;

	page_pool_rx_region_kunit_remove(false);
	rx_loan_kunit_carved_free(pp->base, pp->order);
}

/*
 * A region of 1 << @order pages of its own and a pool bound to it (to
 * @dev's slot when @dev is set), both gone with the test.
 */
static struct rx_loan_kunit_pp *rx_loan_kunit_pp_region(struct kunit *test,
							unsigned int order,
							unsigned long nr_read)
{
	struct rx_loan_kunit_pp *pp;
	int ret;

	if (page_pool_rx_region_exists())
		kunit_skip(test, "a region exists");
	pp = kunit_kzalloc(test, sizeof(*pp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pp);
	pp->order = order;
	pp->base = alloc_pages(GFP_KERNEL, order);
	KUNIT_ASSERT_NOT_NULL(test, pp->base);
	split_page(pp->base, order);
	ret = page_pool_rx_region_kunit_install(pp->base, 1UL << order,
						nr_read);
	if (ret)
		rx_loan_kunit_carved_free(pp->base, order);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_pp_remove, pp), 0);
	return pp;
}

static struct rx_loan_kunit_pp *rx_loan_kunit_pp_order(struct kunit *test,
						       unsigned int order,
						       struct device *dev)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp_region(test, order,
						RX_LOAN_KUNIT_PP_READ);

	pp->pool = page_pool_rx_region_kunit_pool_dev(dev);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pp->pool));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_pp_destroy, pp), 0);
	return pp;
}

/* A region of its own and a pool bound to it, both gone with the test. */
static struct rx_loan_kunit_pp *rx_loan_kunit_pp(struct kunit *test)
{
	return rx_loan_kunit_pp_order(test, RX_LOAN_KUNIT_CARVED_ORDER, NULL);
}

/* A region, @nr_read pages for READs, sized so a READ can bind it; READ descriptors fail. */
static void rx_loan_kunit_txs_region(struct kunit *test, unsigned long nr_read)
{
	if (page_pool_rx_region_exists())
		kunit_skip(test, "a region exists");
	/* a configured size is what lets a READ bind the region */
	rx_loan_kunit_region_save(test);
	page_pool_rx_region_kunit_config(1UL << RX_LOAN_KUNIT_CARVED_ORDER, 0,
					 false);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_txs_forget, NULL), 0);
	rx_loan_kunit_txs_allocs = 0;
	rx_loan_kunit_pp_region(test, RX_LOAN_KUNIT_CARVED_ORDER, nr_read);
}

/*
 * A failed READ descriptor allocation is not for the boot: later sends
 * make no attempt until a second has passed, then the next binds.
 */
static void rx_loan_tx_bind_transient_failure_test(struct kunit *test)
{
	rx_loan_kunit_txs_region(test, RX_LOAN_KUNIT_PP_READ);
	kunit_activate_static_stub(test, rx_loan_txs_alloc,
				   rx_loan_kunit_txs_alloc_fails);
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_bind());
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_txs_failures(), 1UL);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_txs_allocs, 1);
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_bind());
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_txs_allocs, 1);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_txs_failures(), 1UL);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_span(), 0UL);

	kunit_deactivate_static_stub(test, rx_loan_txs_alloc);
	rx_loan_kunit_txs_retry_now();
	KUNIT_EXPECT_TRUE(test, rx_loan_tx_bind());
	KUNIT_EXPECT_NE(test, rx_loan_tx_span(), 0UL);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_txs_failures(), 1UL);
}

/* A region with no READ partition lends its write partition to READs. */
static void rx_loan_tx_bind_read_fallback_test(struct kunit *test)
{
	rx_loan_kunit_txs_region(test, 0);
	KUNIT_EXPECT_TRUE(test, rx_loan_tx_bind());
	KUNIT_EXPECT_NE(test, rx_loan_tx_span(), 0UL);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_txs_failures(), 0UL);
}

static bool rx_loan_kunit_pp_in_region(const struct rx_loan_kunit_pp *pp,
				       const struct page *page)
{
	return page_to_pfn(page) - page_to_pfn(pp->base) < (1UL << pp->order);
}

/* Pages the pool holds that have not been released to the allocator. */
static u32 rx_loan_kunit_pp_held(const struct rx_loan_kunit_pp *pp)
{
	return pp->pool->pages_state_hold_cnt -
	       atomic_read(&pp->pool->pages_state_release_cnt);
}

/* Free pages of the read or the write partition. */
static unsigned long rx_loan_kunit_pp_free(bool read)
{
	unsigned long out[4];

	page_pool_rx_region_kunit_part(read, out);
	return out[0];
}

/* Leave @left free pages in the write partition. */
static void rx_loan_kunit_pp_drain(struct kunit *test,
				   struct rx_loan_kunit_pp *pp,
				   unsigned long left)
{
	unsigned long n = RX_LOAN_KUNIT_PP_WRITE - left;

	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(false, pp->taken,
							     n), n);
	KUNIT_ASSERT_EQ(test, rx_loan_kunit_pp_free(false), left);
}

/*
 * With the write partition empty a pool's allocation takes one system
 * page, not a failure.  The pool predicate is unchanged, so the page counts
 * for loan credit as a region page does (one page charged, one returned),
 * and on release it goes back to the page allocator, from the pool's cache
 * path and from its ring path alike, not into either and not into the
 * region.
 */
static void rx_loan_region_fallback_alloc_test(struct kunit *test)
{
	static const struct rx_loan_budget plain = {};
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	struct page *page, *prev;
	struct sk_buff *skb;
	const u32 len = 100;
	long base;
	bool direct;

	rx_loan_kunit_standin_split(test);
	rx_loan_kunit_pp_drain(test, pp, 0);
	for (direct = false;; direct = true) {
		page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, page);
		KUNIT_EXPECT_FALSE(test, rx_loan_kunit_pp_in_region(pp, page));
		KUNIT_EXPECT_TRUE(test, page_pool_page_in_rx_region(page));
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_held(pp), 1U);

		skb = alloc_skb(0, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, skb);
		skb_fill_page_desc(skb, 0, page, 0, len);
		skb->len = skb->data_len = len;
		prev = NULL;
		KUNIT_EXPECT_EQ(test, rx_loan_skb_region_pages(skb, 0, 0, len,
							       &prev), 1U);
		/* the page is not the skb's to put in this test */
		skb_shinfo(skb)->nr_frags = 0;
		kfree_skb(skb);
		base = rx_loan_region_write_out();
		KUNIT_EXPECT_TRUE(test, rx_loan_region_take(1, &plain, NULL));
		KUNIT_EXPECT_EQ(test, rx_loan_region_write_out(), base + 1);
		rx_loan_region_put(1, false);
		KUNIT_EXPECT_EQ(test, rx_loan_region_write_out(), base);

		page_pool_put_full_page(pp->pool, page, direct);
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_held(pp), 0U);
		KUNIT_EXPECT_EQ(test, pp->pool->alloc.count, 0U);
		KUNIT_EXPECT_EQ(test, pp->pool->rx_stack_n, 0U);
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_free(false), 0UL);
		if (direct)
			break;
	}
}

/*
 * The refill, put and refill again of a pool that has one region page left
 * and then none: the fallback page goes to the allocator, and the region page
 * goes back to the region (the partition is low, so the pool does not park
 * it), where the next refill finds it again.
 */
static void rx_loan_region_fallback_recycle_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	struct page *region, *fallback, *again;

	rx_loan_kunit_pp_drain(test, pp, 1);
	region = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, region);
	KUNIT_EXPECT_TRUE(test, rx_loan_kunit_pp_in_region(pp, region));
	fallback = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fallback);
	KUNIT_EXPECT_FALSE(test, rx_loan_kunit_pp_in_region(pp, fallback));
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_free(false), 0UL);

	page_pool_put_full_page(pp->pool, fallback, false);
	page_pool_put_full_page(pp->pool, region, false);
	/*
	 * The partition's only shard is empty, so low: the region page is not
	 * parked in the pool's stack but returned to the region.
	 */
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_held(pp), 0U);
	KUNIT_EXPECT_EQ(test, pp->pool->rx_stack_n, 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_free(false), 1UL);
	again = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, again);
	KUNIT_EXPECT_TRUE(test, rx_loan_kunit_pp_in_region(pp, again));
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_free(false), 0UL);
	/* the partition is empty again: the next page is a fallback page */
	fallback = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fallback);
	KUNIT_EXPECT_FALSE(test, rx_loan_kunit_pp_in_region(pp, fallback));
	page_pool_put_full_page(pp->pool, fallback, true);
	page_pool_put_full_page(pp->pool, again, true);
	KUNIT_EXPECT_EQ(test, pp->pool->alloc.count, 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_held(pp), 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_free(false), 1UL);
}

/*
 * The read partition has no fallback: a take with every read page out
 * fails, untouched, and a write pool's fallback pages do not change that.
 */
static void rx_loan_region_fallback_read_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	struct page *reads[RX_LOAN_KUNIT_PP_READ], *one = NULL, *page;

	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(true, reads,
			RX_LOAN_KUNIT_PP_READ), RX_LOAN_KUNIT_PP_READ);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_take_pages(true, &one, 1), 0U);
	KUNIT_EXPECT_NULL(test, one);
	rx_loan_kunit_pp_drain(test, pp, 0);
	page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_take_pages(true, &one, 1), 0U);
	KUNIT_EXPECT_NULL(test, one);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_free(true), 0UL);
	page_pool_put_full_page(pp->pool, page, false);
}

/*
 * A fallback page is not reused as the pool's frag page either: when the
 * page fills and every user is gone it goes back to the allocator, and the
 * next fragment comes from the region once the partition has a page again.
 */
static void rx_loan_region_fallback_frag_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	const unsigned int half = PAGE_SIZE / 2;
	struct page *first, *second, *third;
	unsigned int off;

	rx_loan_kunit_pp_drain(test, pp, 0);
	first = page_pool_alloc_frag(pp->pool, &off, half, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, first);
	KUNIT_EXPECT_FALSE(test, rx_loan_kunit_pp_in_region(pp, first));
	second = page_pool_alloc_frag(pp->pool, &off, half, GFP_KERNEL);
	KUNIT_EXPECT_PTR_EQ(test, second, first);
	page_pool_put_full_page(pp->pool, second, false);
	page_pool_put_full_page(pp->pool, first, false);

	/* The page is full and unused; the partition has a page again. */
	page_pool_rx_region_give_pages(pp->taken, 1);
	third = page_pool_alloc_frag(pp->pool, &off, half, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, third);
	KUNIT_EXPECT_TRUE(test, rx_loan_kunit_pp_in_region(pp, third));
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_held(pp), 1U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_free(false), 0UL);
	/* The last user goes, or the pool never finishes shutting down. */
	page_pool_put_full_page(pp->pool, third, false);
}

/*
 * An unslotted pool parks and refills only while its home write shard is not
 * low.  The oracle is written once here: "low" is fewer free pages in the
 * shard than an eighth of its capacity, as rx_region_shard_low() says.
 */
#define RX_LOAN_KUNIT_LOW(cap)	((cap) / 8)

struct rx_loan_kunit_shard {
	unsigned long nfree;
	unsigned long cap;
};

/* Shard 0 of the write partition (the one shard of these fixtures). */
static struct rx_loan_kunit_shard rx_loan_kunit_pp_shard(void)
{
	struct rx_loan_kunit_shard sh;
	unsigned long cached;
	unsigned int foreign, maxcache, nshards;

	sh.nfree = page_pool_rx_region_kunit_shards(false, 0, &sh.cap, &foreign,
						    &cached, &maxcache,
						    &nshards);
	return sh;
}

/*
 * Set the shard's free pages to exactly @n: the CPU caches are drained into
 * it first, so the level does not depend on the CPU the test runs on, then
 * pages are taken into or given back from the test's own taken[].
 */
static void rx_loan_kunit_pp_level(struct kunit *test,
				   struct rx_loan_kunit_pp *pp,
				   unsigned long n)
{
	unsigned long cur;

	page_pool_rx_region_kunit_drain(false);
	cur = rx_loan_kunit_pp_shard().nfree;
	if (cur > n) {
		KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(false,
				pp->taken + pp->ntaken, cur - n), cur - n);
		pp->ntaken += cur - n;
	} else if (cur < n) {
		KUNIT_ASSERT_GE(test, pp->ntaken, n - cur);
		pp->ntaken -= n - cur;
		page_pool_rx_region_give_pages(pp->taken + pp->ntaken, n - cur);
		page_pool_rx_region_kunit_drain(false);
	}
	KUNIT_ASSERT_EQ(test, rx_loan_kunit_pp_shard().nfree, n);
}

/* A new pool for the fixture's region; the old one's pages return to it. */
static void rx_loan_kunit_pp_repool(struct kunit *test,
				    struct rx_loan_kunit_pp *pp,
				    struct device *dev)
{
	page_pool_destroy(pp->pool);
	pp->pool = page_pool_rx_region_kunit_pool_dev(dev);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pp->pool));
}

/*
 * A pool with no device slot puts a region page back to the region, not into
 * its stack or cache, while its home shard is low, on the ring path and the
 * cache path alike; the next refill finds the page there.
 */
static void rx_loan_region_starved_put_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	const unsigned long low = RX_LOAN_KUNIT_LOW(
					rx_loan_kunit_pp_shard().cap);
	struct page *page;
	bool direct;

	KUNIT_ASSERT_GT(test, low, 0UL);
	for (direct = false;; direct = true) {
		/* Exactly at the limit: not low, so the refill takes it. */
		rx_loan_kunit_pp_level(test, pp, low);
		page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, page);
		KUNIT_EXPECT_TRUE(test, rx_loan_kunit_pp_in_region(pp, page));
		/* and it took the last one: now low */
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_free(false), 0UL);
		KUNIT_EXPECT_EQ(test, pp->pool->alloc.count, 0U);

		page_pool_put_full_page(pp->pool, page, direct);
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_held(pp), 0U);
		KUNIT_EXPECT_EQ(test, pp->pool->alloc.count, 0U);
		KUNIT_EXPECT_EQ(test, pp->pool->rx_stack_n, 0U);
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_free(false), 1UL);
		if (direct)
			break;
	}
}

/*
 * Guard: with the shard not low the same put parks the page, in the cache
 * on the cache path and in the stack on the ring path.
 */
static void rx_loan_region_healthy_put_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	const unsigned long cap = rx_loan_kunit_pp_shard().cap;
	const unsigned long healthy = cap - 1;
	struct page *page;

	rx_loan_kunit_pp_level(test, pp, RX_LOAN_KUNIT_LOW(cap));
	page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	rx_loan_kunit_pp_level(test, pp, healthy);

	page_pool_put_full_page(pp->pool, page, false);
	KUNIT_EXPECT_EQ(test, pp->pool->rx_stack_n, 1U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_held(pp), 1U);
	/* the stack refill moves it to the cache and serves it, no region take */
	page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_EXPECT_EQ(test, pp->pool->rx_stack_n, 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_shard().nfree, healthy);
	page_pool_put_full_page(pp->pool, page, true);
	KUNIT_EXPECT_EQ(test, pp->pool->alloc.count, 1U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_held(pp), 1U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_shard().nfree, healthy);
}

/*
 * A fully released region page held as the frag page goes back to the region
 * when it is drained while the shard is low (the new fragment's page is then
 * a fresh refill, so the old one was released), instead of being reused.
 */
static void rx_loan_region_starved_frag_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	const unsigned int half = PAGE_SIZE / 2;
	struct page *first, *second, *third;
	u32 released;
	unsigned int off;

	rx_loan_kunit_pp_level(test, pp, RX_LOAN_KUNIT_LOW(
				rx_loan_kunit_pp_shard().cap));
	first = page_pool_alloc_frag(pp->pool, &off, half, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, first);
	KUNIT_EXPECT_TRUE(test, rx_loan_kunit_pp_in_region(pp, first));
	second = page_pool_alloc_frag(pp->pool, &off, half, GFP_KERNEL);
	KUNIT_EXPECT_PTR_EQ(test, second, first);
	page_pool_put_full_page(pp->pool, second, false);
	page_pool_put_full_page(pp->pool, first, false);

	/* The page is full and unused; the next fragment drains it. */
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_shard().nfree, 0UL);
	released = atomic_read(&pp->pool->pages_state_release_cnt);
	third = page_pool_alloc_frag(pp->pool, &off, half, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, third);
	KUNIT_EXPECT_EQ(test, atomic_read(&pp->pool->pages_state_release_cnt),
			released + 1);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_held(pp), 1U);
	page_pool_put_full_page(pp->pool, third, false);
}

/*
 * The put gate at its edge: a page put at exactly the limit parks, one page
 * under it goes back to the region.
 */
static void rx_loan_region_put_boundary_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp_order(test,
			RX_LOAN_KUNIT_PP_LARGE_ORDER, NULL);
	const unsigned long low = RX_LOAN_KUNIT_LOW(
					rx_loan_kunit_pp_shard().cap);
	struct page *page;

	KUNIT_ASSERT_GT(test, low, 1UL);
	rx_loan_kunit_pp_level(test, pp, 1);
	page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_EXPECT_EQ(test, pp->pool->alloc.count, 0U);

	rx_loan_kunit_pp_level(test, pp, low);
	page_pool_put_full_page(pp->pool, page, false);
	KUNIT_EXPECT_EQ(test, pp->pool->rx_stack_n, 1U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_held(pp), 1U);
	page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_shard().nfree, low);

	rx_loan_kunit_pp_level(test, pp, low - 1);
	page_pool_put_full_page(pp->pool, page, false);
	KUNIT_EXPECT_EQ(test, pp->pool->rx_stack_n, 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_held(pp), 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_free(false), low);
}

/*
 * The refill gate at its edge: one page under the limit a refill takes one
 * page, at the limit everything the shard has, and with the shard full a
 * whole batch.
 */
static void rx_loan_region_refill_boundary_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp_order(test,
			RX_LOAN_KUNIT_PP_LARGE_ORDER, NULL);
	const unsigned long cap = rx_loan_kunit_pp_shard().cap;
	const unsigned long low = RX_LOAN_KUNIT_LOW(cap);
	struct page *page;

	KUNIT_ASSERT_GT(test, low, 1UL);
	rx_loan_kunit_pp_level(test, pp, low - 1);
	page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_EXPECT_TRUE(test, rx_loan_kunit_pp_in_region(pp, page));
	KUNIT_EXPECT_EQ(test, pp->pool->alloc.count, 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_free(false), low - 2);
	page_pool_put_full_page(pp->pool, page, false);

	rx_loan_kunit_pp_repool(test, pp, NULL);
	rx_loan_kunit_pp_level(test, pp, low);
	page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_EXPECT_EQ(test, pp->pool->alloc.count, low - 1);
	page_pool_put_full_page(pp->pool, page, false);

	rx_loan_kunit_pp_repool(test, pp, NULL);
	rx_loan_kunit_pp_level(test, pp, cap);
	page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_EXPECT_GT(test, pp->pool->alloc.count, 0U);
	page_pool_put_full_page(pp->pool, page, false);
}

/*
 * A pool with a device slot is unchanged: it refills a batch and parks a put
 * page with its shard one under the limit.
 */
static void rx_loan_region_slotted_unchanged_test(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "rx-loan-slotted");
	struct rx_loan_kunit_pp *pp;
	unsigned long low;
	struct page *page;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, dma_coerce_mask_and_coherent(dev,
							   DMA_BIT_MASK(64)), 0);
	pp = rx_loan_kunit_pp_order(test, RX_LOAN_KUNIT_PP_LARGE_ORDER, dev);
	KUNIT_ASSERT_NE(test, pp->pool->rx_region_dev, 0);
	low = RX_LOAN_KUNIT_LOW(rx_loan_kunit_pp_shard().cap);

	rx_loan_kunit_pp_level(test, pp, low - 1);
	page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_EXPECT_TRUE(test, rx_loan_kunit_pp_in_region(pp, page));
	KUNIT_EXPECT_GT(test, pp->pool->alloc.count, 0U);
	page_pool_put_full_page(pp->pool, page, false);
	KUNIT_EXPECT_EQ(test, pp->pool->rx_stack_n, 1U);
}

/*
 * A fallback page goes to the allocator whatever the home shard holds:
 * with the shard full, on the ring path and the cache path alike.
 */
static void rx_loan_region_fallback_healthy_put_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	const unsigned long cap = rx_loan_kunit_pp_shard().cap;
	struct page *page;
	bool direct;

	for (direct = false;; direct = true) {
		rx_loan_kunit_pp_level(test, pp, 0);
		page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, page);
		KUNIT_EXPECT_FALSE(test, rx_loan_kunit_pp_in_region(pp, page));
		rx_loan_kunit_pp_level(test, pp, cap);

		page_pool_put_full_page(pp->pool, page, direct);
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_held(pp), 0U);
		KUNIT_EXPECT_EQ(test, pp->pool->alloc.count, 0U);
		KUNIT_EXPECT_EQ(test, pp->pool->rx_stack_n, 0U);
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_pp_free(false), cap);
		if (direct)
			break;
	}
}

/*
 * Default write budgets, region pages and bound pools: the stand-in gives
 * the region's size and read split, the fixture's region the bound pools.
 */
#define RX_LOAN_KUNIT_RINGS_LEFT	64	/* write pages credit may take */

/* A default (unconfigured) write budget, as a netns's or nvmet-tcp's. */
static struct rx_loan_budget *rx_loan_kunit_default_budget(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_budget(test, 0, 0);

	WRITE_ONCE(lb->cfg_default, true);
	rx_loan_budget_reconfigure(lb);
	return lb;
}

static void rx_loan_kunit_pool_destroy(void *pool)
{
	page_pool_destroy(pool);
}

/* One more pool bound to the fixture's region, gone with the test. */
static struct page_pool *rx_loan_kunit_rings_pool(struct kunit *test)
{
	struct page_pool *pool = page_pool_rx_region_kunit_pool();

	KUNIT_ASSERT_FALSE(test, IS_ERR(pool));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_pool_destroy, pool), 0);
	return pool;
}

/*
 * A stand-in whose write partition is @rings ring pages of bound pools,
 * the headroom and RX_LOAN_KUNIT_RINGS_LEFT more.
 */
static void rx_loan_kunit_rings_standin(struct kunit *test,
					unsigned long rings)
{
	rx_loan_kunit_standin(test, rings + RX_LOAN_REGION_WRITE_HEADROOM +
			      RX_LOAN_KUNIT_RINGS_LEFT + RX_LOAN_KUNIT_PP_READ,
			      RX_LOAN_KUNIT_PP_READ);
}

/*
 * With a pool bound (none waits, so the NIC term is 0) its ring draws on
 * the write partition with no credit charged: the default write budget is
 * the partition less the ring and the headroom, and 0 when they cover it.
 */
static void rx_loan_region_write_rings_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	unsigned long ring = pp->pool->p.pool_size;
	struct rx_loan_budget *lb;

	KUNIT_ASSERT_TRUE(test, page_pool_rx_region_pools_bound());
	rx_loan_kunit_rings_standin(test, ring);
	lb = rx_loan_kunit_default_budget(test);
	KUNIT_EXPECT_EQ(test, lb->budget, (u32)RX_LOAN_KUNIT_RINGS_LEFT);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb),
			(long)RX_LOAN_KUNIT_RINGS_LEFT);

	/* A partition the ring and headroom cover leaves no write budget. */
	rx_loan_kunit_region(ring + RX_LOAN_REGION_WRITE_HEADROOM +
			     RX_LOAN_KUNIT_PP_READ, RX_LOAN_KUNIT_PP_READ);
	rx_loan_budget_reconfigure(lb);
	KUNIT_EXPECT_EQ(test, lb->budget, 0U);
}

/*
 * A pool attaching takes its ring from the default write budget, at the
 * next reconfigure, and gives it back when it detaches.
 */
static void rx_loan_region_write_rings_attach_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	unsigned long ring = pp->pool->p.pool_size;
	struct rx_loan_budget *lb;
	struct page_pool *second;

	rx_loan_kunit_rings_standin(test, 2 * ring);
	lb = rx_loan_kunit_default_budget(test);
	KUNIT_EXPECT_EQ(test, lb->budget, (u32)(ring + RX_LOAN_KUNIT_RINGS_LEFT));

	second = rx_loan_kunit_rings_pool(test);
	KUNIT_EXPECT_EQ(test, second->p.pool_size, ring);
	rx_loan_budget_reconfigure(lb);
	KUNIT_EXPECT_EQ(test, lb->budget, (u32)RX_LOAN_KUNIT_RINGS_LEFT);

	kunit_release_action(test, rx_loan_kunit_pool_destroy, second);
	rx_loan_budget_reconfigure(lb);
	KUNIT_EXPECT_EQ(test, lb->budget, (u32)(ring + RX_LOAN_KUNIT_RINGS_LEFT));
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb),
			(long)(ring + RX_LOAN_KUNIT_RINGS_LEFT));
}

/*
 * Parking does not move a pool's ring: a page parked in the pool's cache
 * or stack, or put back to the region, leaves the default write budget as
 * it was, and so does the pool's rebinding.
 */
static void rx_loan_region_write_rings_park_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	unsigned long ring = pp->pool->p.pool_size;
	struct rx_loan_budget *lb;
	struct page *page;
	bool direct;

	rx_loan_kunit_rings_standin(test, ring);
	lb = rx_loan_kunit_default_budget(test);
	KUNIT_ASSERT_EQ(test, lb->budget, (u32)RX_LOAN_KUNIT_RINGS_LEFT);
	for (direct = false;; direct = true) {
		page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, page);
		rx_loan_budget_reconfigure(lb);
		KUNIT_EXPECT_EQ(test, lb->budget, (u32)RX_LOAN_KUNIT_RINGS_LEFT);
		page_pool_put_full_page(pp->pool, page, direct);
		rx_loan_budget_reconfigure(lb);
		KUNIT_EXPECT_EQ(test, lb->budget, (u32)RX_LOAN_KUNIT_RINGS_LEFT);
		if (direct)
			break;
	}
	rx_loan_kunit_pp_repool(test, pp, NULL);
	rx_loan_budget_reconfigure(lb);
	KUNIT_EXPECT_EQ(test, lb->budget, (u32)RX_LOAN_KUNIT_RINGS_LEFT);
}

/*
 * With no listed device no pool binds: the default write budget is the
 * whole write partition, as before rings were left out.
 */
static void rx_loan_region_write_no_rings_test(struct kunit *test)
{
	struct rx_loan_budget *lb;

	if (page_pool_rx_region_exists())
		kunit_skip(test, "a region exists");
	rx_loan_kunit_rings_standin(test, 0);
	lb = rx_loan_kunit_default_budget(test);
	KUNIT_EXPECT_FALSE(test, page_pool_rx_region_pools_bound());
	KUNIT_EXPECT_EQ(test, lb->budget, (u32)(RX_LOAN_REGION_WRITE_HEADROOM +
						RX_LOAN_KUNIT_RINGS_LEFT));
}

/*
 * A pool attaching while credit is held shrinks the default write budget
 * below it: the credit stays held, avail goes below 0, and the return
 * leaves avail at the new budget.
 */
static void rx_loan_region_write_rings_held_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	const u32 held = 2 * RX_LOAN_KUNIT_RINGS_LEFT;
	unsigned long ring = pp->pool->p.pool_size;
	struct rx_loan_kunit_waiter a;
	struct rx_loan_budget *lb;

	rx_loan_kunit_rings_standin(test, 2 * ring);
	lb = rx_loan_kunit_default_budget(test);
	rx_loan_kunit_waiter_init(&a, false, 0);
	KUNIT_ASSERT_TRUE(test, rx_loan_admit(lb, NULL, &a.w, &a.cr, held,
					      false));

	rx_loan_kunit_rings_pool(test);
	rx_loan_budget_reconfigure(lb);
	KUNIT_EXPECT_EQ(test, lb->budget, (u32)RX_LOAN_KUNIT_RINGS_LEFT);
	KUNIT_EXPECT_EQ(test, a.cr.credit, held);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb),
			(long)RX_LOAN_KUNIT_RINGS_LEFT - held);

	rx_loan_kunit_return(&a);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb),
			(long)RX_LOAN_KUNIT_RINGS_LEFT);
}

/*
 * A pool its driver destroys with a page still out (in an skb, a receive
 * queue or a loan) has no ring any more: its ring leaves the default write
 * budget at the destroy, not when its last page comes back and it is freed,
 * and the free takes nothing more out.
 */
static void rx_loan_region_write_rings_destroy_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	unsigned long ring = pp->pool->p.pool_size;
	struct rx_loan_budget *lb;
	struct page_pool *second;
	struct page *page;

	rx_loan_kunit_rings_standin(test, 2 * ring);
	lb = rx_loan_kunit_default_budget(test);
	second = page_pool_rx_region_kunit_pool();
	KUNIT_ASSERT_FALSE(test, IS_ERR(second));
	page = page_pool_alloc_pages(second, GFP_KERNEL);
	if (!page)
		page_pool_destroy(second);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_ring_pages(), 2 * ring);
	rx_loan_budget_reconfigure(lb);
	KUNIT_EXPECT_EQ(test, lb->budget, (u32)RX_LOAN_KUNIT_RINGS_LEFT);

	page_pool_destroy(second);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_ring_pages(), ring);
	rx_loan_budget_reconfigure(lb);
	KUNIT_EXPECT_EQ(test, lb->budget,
			(u32)(ring + RX_LOAN_KUNIT_RINGS_LEFT));

	/* The page back, the pool is freed: its unbind leaves the term. */
	page_pool_put_full_page(second, page, false);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_kunit_release(second), 0);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_ring_pages(), ring);
	rx_loan_budget_reconfigure(lb);
	KUNIT_EXPECT_EQ(test, lb->budget,
			(u32)(ring + RX_LOAN_KUNIT_RINGS_LEFT));
}

/*
 * A listed device's pool, created as a driver creates it, attaches to the
 * region that exists (page_pool_rx_region_get()) with its ring, sized by
 * its pool size, in the term; destroyed, its ring leaves the term.
 */
static void rx_loan_region_write_rings_listed_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	struct page_pool_params params = {
		.order = 0,
		.pool_size = pp->pool->p.pool_size / 4,
		.nid = NUMA_NO_NODE,
	};
	unsigned long ring = pp->pool->p.pool_size;
	struct page_pool *pool;

	params.dev = kunit_device_register(test, "rx-loan-listed");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, params.dev);
	rx_loan_kunit_dev_list(test, dev_name(params.dev));
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_ring_pages(), ring);

	pool = page_pool_create(&params);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pool));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_pool_destroy, pool), 0);
	KUNIT_EXPECT_PTR_EQ(test, pool->rx_region, pp->pool->rx_region);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_ring_pages(),
			ring + params.pool_size);

	kunit_release_action(test, rx_loan_kunit_pool_destroy, pool);
	KUNIT_EXPECT_EQ(test, page_pool_rx_region_ring_pages(), ring);
}

/*
 * The smallest shape at the computed size: one listed device with one
 * queue whose ring is 1024 pages (the fixture's pool, bound, so the NIC
 * term is 0) and nvmet-tcp the only consumer.  The write partition a carve
 * computes for that ring and the consumers' demand leaves a default write
 * budget of at least the demand once the pool is bound: never 0, so
 * lending is on.  nvmet-tcp's floor is private to its driver; the least
 * demand any consumer asks, one page, is the tightest case of it, checked
 * through rx_loan_region_write_default() for one queue and through the
 * size formula for 1 to 32 such queues.
 */
static void rx_loan_region_write_default_size_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp(test);
	unsigned long big = 1UL << 30;	/* pages: no memory cap */
	unsigned long ring = pp->pool->p.pool_size;
	unsigned long nr, nr_read, q;
	struct rx_loan_budget *lb;

	rx_loan_kunit_dev_list(test, "rx-loan-listed");
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_ring_pages(), ring);
	nr = page_pool_rx_region_kunit_split_for(ring, 1, 0, big, &nr_read);
	rx_loan_kunit_standin(test, nr, nr_read);
	lb = rx_loan_kunit_default_budget(test);
	KUNIT_EXPECT_GT(test, lb->budget, 0U);
	KUNIT_EXPECT_EQ(test, lb->budget + ring + RX_LOAN_REGION_WRITE_HEADROOM,
			nr - nr_read);

	for (q = 1; q <= 32; q++) {
		nr = page_pool_rx_region_kunit_split_for(q * ring, 1, 0, big,
							 &nr_read);
		KUNIT_EXPECT_GT_MSG(test, nr - nr_read,
				    q * ring + RX_LOAN_REGION_WRITE_HEADROOM,
				    "%lu queues", q);
	}
}

/*
 * Region off and no listed device: behaviour is unchanged.  With demand
 * and no device listed (kNFSd's confined READs carve such a region, and no
 * pool can bind to it) the computed write partition is the demand rounded
 * up as before overlay 45, with no write headroom: the default budget
 * leaves the headroom out only while pools are bound.  One kNFSd thread's
 * floor, 4 * (payload pages + 1), is at least one maximum READ.  With a
 * device listed the same demand comes with the headroom.
 */
static void rx_loan_region_write_unlisted_size_test(struct kunit *test)
{
	unsigned long big = 1UL << 30;	/* pages: no memory cap */
	unsigned long demand = 4 * (((1UL << 20) >> PAGE_SHIFT) + 1);
	unsigned long nr, nr_read;

	rx_loan_kunit_dev_list(test, "");
	nr = page_pool_rx_region_kunit_split_for(0, demand, 0, big, &nr_read);
	KUNIT_EXPECT_EQ(test, nr - nr_read, roundup_pow_of_two(demand));

	rx_loan_kunit_dev_list(test, "rx-loan-listed");
	nr = page_pool_rx_region_kunit_split_for(0, demand, 0, big, &nr_read);
	KUNIT_EXPECT_EQ(test, nr - nr_read,
			roundup_pow_of_two(demand +
					   RX_LOAN_REGION_WRITE_HEADROOM));
}

/*
 * The carves the test sees start: how many, and the size the first
 * computed on a host of @ram pages.
 */
struct rx_loan_kunit_carve {
	unsigned long ram;
	int calls;
	unsigned long nr;
};

static void rx_loan_kunit_carve_seen(void *arg)
{
	struct rx_loan_kunit_carve *seen = arg;

	if (!seen->calls++)
		seen->nr = page_pool_rx_region_kunit_carve_size(seen->ram);
}

/* A carve's allocation that fails, as on a fragmented host. */
static struct page *rx_loan_kunit_no_pages(void *arg, unsigned long nr)
{
	return NULL;
}

static void rx_loan_kunit_carve_off(void *data)
{
	page_pool_rx_region_kunit_pages(NULL, NULL);
	page_pool_rx_region_kunit_on_carve(NULL, NULL);
}

static const unsigned long rx_loan_kunit_queues[] = {
	1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
	17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
};

static void rx_loan_kunit_queues_desc(const unsigned long *q, char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "%lu queues", *q);
}

KUNIT_ARRAY_PARAM(rx_loan_kunit_queues, rx_loan_kunit_queues,
		  rx_loan_kunit_queues_desc);

/*
 * The region a listed device's pools are carved, with no region yet and
 * none of its pools waiting: one listed device brings up its queues, each
 * a pool whose ring is 1024 pages, and nvmet-tcp has registered its
 * demand (no rx_region_pages override) beside what is already asked for
 * (another consumer's demand, a live kNFSd's, and other listed devices'
 * waiting rings, both counted), then takes its first connection
 * (rx_loan_region_carve()).  Whichever carve comes first, at a pool's
 * creation (page_pool_rx_region_get()) or at the connection, it is sized
 * for every ring of the device: the default write budget it leaves once
 * they are bound, the write partition less every waiting ring's pages and
 * RX_LOAN_REGION_WRITE_HEADROOM, is not 0, so lending is on, at each
 * queue count.  The consumer's floor, its READ floor too as nvmet-tcp's
 * is, is one page: the tightest case of nvmet-tcp's, as in
 * rx_loan_region_write_default_size_test.  The carve is seen as it starts
 * and its allocation fails: no region outlives the case for another
 * consumer's READs to hold, and none they hold is freed or resized.
 */
static void rx_loan_region_write_pool_carve_test(struct kunit *test)
{
	const unsigned long *q = test->param_value;
	struct page_pool_params params = {
		.order = 0,
		.pool_size = 1024,
		.nid = NUMA_NO_NODE,
	};
	struct rx_loan_kunit_carve *seen;
	struct rx_loan_consumer *c;
	unsigned long i, nr, nr_read, demand, nic;
	struct page_pool *pool;

	if (page_pool_rx_region_exists())
		kunit_skip(test, "a region exists");
	rx_loan_kunit_region_save(test);
	page_pool_rx_region_kunit_config(0, 0, false);
	params.dev = kunit_device_register(test, "rx-loan-carve");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, params.dev);
	rx_loan_kunit_dev_list(test, dev_name(params.dev));
	seen = kunit_kzalloc(test, sizeof(*seen), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, seen);
	seen->ram = 1UL << 30;	/* pages: no memory cap */
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_carve_off, NULL), 0);
	page_pool_rx_region_kunit_on_carve(rx_loan_kunit_carve_seen, seen);
	page_pool_rx_region_kunit_pages(rx_loan_kunit_no_pages, NULL);

	demand = page_pool_rx_region_kunit_demand(&nic);
	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_EQ(test, rx_loan_consumer_register(c, NULL, "nvmet-tcp",
							1), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_consumer_stop, c), 0);
	nr = page_pool_rx_region_kunit_split_for(nic + *q * params.pool_size,
			demand + c->floor,
			page_pool_rx_region_kunit_read_demand(), seen->ram,
			&nr_read);

	for (i = 0; i < *q; i++) {
		pool = page_pool_create(&params);
		KUNIT_ASSERT_FALSE(test, IS_ERR(pool));
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				rx_loan_kunit_pool_destroy, pool), 0);
	}
	rx_loan_region_carve();

	KUNIT_EXPECT_EQ(test, seen->calls, 1);
	KUNIT_EXPECT_EQ_MSG(test, seen->nr, nr,
			    "%lu queues: not sized for every ring", *q);
	KUNIT_EXPECT_GT_MSG(test, seen->nr - nr_read,
			    nic + *q * params.pool_size +
			    RX_LOAN_REGION_WRITE_HEADROOM,
			    "%lu queues: default write budget 0", *q);
}

/* A first READ's carve, stalled where it allocates the region's pages. */
struct rx_loan_kunit_stall {
	struct completion entered, release, done;
	bool bound;
};

static void rx_loan_kunit_alloc_stall(void *arg)
{
	struct rx_loan_kunit_stall *st = arg;

	complete(&st->entered);
	wait_for_completion(&st->release);
}

static int rx_loan_kunit_first_read(void *arg)
{
	struct rx_loan_kunit_stall *st = arg;

	st->bound = page_pool_rx_region_bind_reads();
	complete(&st->done);
	return 0;
}

static void rx_loan_kunit_alloc_off(void *data)
{
	page_pool_rx_region_kunit_on_alloc(NULL, NULL);
}

/*
 * A first READ never waits for the region's allocation, and the allocation
 * runs without rx_region_mutex.  alloc_contig_pages() migrates pages and
 * can wait on a locked folio whose I/O only an nfsd thread can complete (a
 * loopback mount, an nvmet-tcp loopback device): a kNFSd READ that carved
 * under the mutex hung every other READ behind it (LK-117 c006).  The case
 * stalls the allocation as that folio did, from a thread that is not the
 * test's, so bind_reads() runs as an nfsd thread's would.  The READ returns
 * unbound while the carve is stalled, and the mutex is free.
 */
static void rx_loan_region_first_read_carve_test(struct kunit *test)
{
	struct rx_loan_kunit_stall *st;
	struct task_struct *t;
	bool locked, returned;

	if (page_pool_rx_region_size())
		kunit_skip(test, "a region is carved or configured already");
	rx_loan_kunit_region_save(test);
	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	init_completion(&st->entered);
	init_completion(&st->release);
	init_completion(&st->done);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_alloc_off, NULL), 0);
	page_pool_rx_region_kunit_on_alloc(rx_loan_kunit_alloc_stall, st);
	page_pool_rx_region_kunit_config(PAGE_POOL_RX_REGION_READ_MIN, 0,
					 false);

	t = kthread_run(rx_loan_kunit_first_read, st, "rx-loan-first-read");
	KUNIT_ASSERT_FALSE(test, IS_ERR(t));
	if (!wait_for_completion_timeout(&st->entered, 10 * HZ)) {
		complete_all(&st->release);
		wait_for_completion(&st->done);
		page_pool_rx_region_kunit_flush();
		page_pool_rx_region_kunit_remove(true);
		KUNIT_FAIL(test, "the first READ carved no region");
		return;
	}
	locked = page_pool_rx_region_kunit_locked();
	returned = wait_for_completion_timeout(&st->done, 2 * HZ);
	/* Let it go before judging, so a failing case does not hang. */
	complete_all(&st->release);
	if (!returned)
		wait_for_completion(&st->done);
	page_pool_rx_region_kunit_flush();
	KUNIT_EXPECT_FALSE_MSG(test, locked,
			       "the region is allocated under rx_region_mutex");
	KUNIT_EXPECT_TRUE_MSG(test, returned,
			      "a first READ waits for the region's allocation");
	KUNIT_EXPECT_FALSE(test, st->bound);
	page_pool_rx_region_kunit_remove(true);
}

/* A consumer carve that starts while a READ's carve is stalled. */
struct rx_loan_kunit_icreq {
	struct rx_loan_kunit_stall *st;
	struct completion done;
	bool released, early;
};

static int rx_loan_kunit_consumer_carve(void *arg)
{
	struct rx_loan_kunit_icreq *rc = arg;

	rx_loan_region_carve();
	rc->early = !READ_ONCE(rc->released);
	/* complete_all(): the case waits on it more than once. */
	complete_all(&rc->done);
	return 0;
}

/*
 * A consumer that carves while another carve allocates waits for that
 * carve, as it waited on rx_region_mutex before the allocation dropped it,
 * and returns only once it has published or failed: nvmet-tcp decides once,
 * at a queue's ICReq, whether that queue lends (rx_loan_region_lends()
 * right after rx_loan_region_carve()), so a carve that returned with no
 * region left the queue stock for its whole life.  One listed device's
 * pool waits and nvmet-tcp has registered its demand; a first READ's carve
 * (the READ worker) is stalled where it allocates, and nvmet-tcp's carve
 * then runs from another thread, as at an ICReq.  It must still be in the
 * carve when the stall is let go.  On UML the allocation itself fails (no
 * CONTIG_ALLOC), so the case checks the wait, not a region.
 */
static void rx_loan_region_consumer_waits_carve_test(struct kunit *test)
{
	struct page_pool_params params = {
		.order = 0,
		.pool_size = 1024,
		.nid = NUMA_NO_NODE,
	};
	struct rx_loan_kunit_icreq *rc;
	struct rx_loan_kunit_stall *st;
	struct rx_loan_consumer *c;
	struct page_pool *pool;
	struct task_struct *t;
	bool waited;

	if (page_pool_rx_region_exists())
		kunit_skip(test, "a region exists");
	rx_loan_kunit_region_save(test);
	page_pool_rx_region_kunit_config(0, 0, false);
	params.dev = kunit_device_register(test, "rx-loan-race");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, params.dev);
	rx_loan_kunit_dev_list(test, dev_name(params.dev));
	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_EQ(test, rx_loan_consumer_register(c, NULL, "nvmet-tcp",
							1), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_consumer_stop, c), 0);
	pool = page_pool_create(&params);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pool));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_pool_destroy, pool), 0);

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	rc = kunit_kzalloc(test, sizeof(*rc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	KUNIT_ASSERT_NOT_NULL(test, rc);
	init_completion(&st->entered);
	init_completion(&st->release);
	init_completion(&st->done);
	init_completion(&rc->done);
	rc->st = st;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rx_loan_kunit_alloc_off, NULL), 0);
	page_pool_rx_region_kunit_on_alloc(rx_loan_kunit_alloc_stall, st);

	t = kthread_run(rx_loan_kunit_first_read, st, "rx-loan-first-read");
	KUNIT_ASSERT_FALSE(test, IS_ERR(t));
	if (!wait_for_completion_timeout(&st->entered, 10 * HZ)) {
		complete_all(&st->release);
		wait_for_completion(&st->done);
		page_pool_rx_region_kunit_flush();
		KUNIT_FAIL(test, "the first READ carved no region");
		return;
	}
	t = kthread_run(rx_loan_kunit_consumer_carve, rc, "rx-loan-icreq");
	if (IS_ERR(t)) {
		complete_all(&st->release);
		page_pool_rx_region_kunit_flush();
		KUNIT_FAIL(test, "no consumer thread");
		return;
	}
	/* Still in the carve after 2 s (a returned one sets early). */
	wait_for_completion_timeout(&rc->done, 2 * HZ);
	WRITE_ONCE(rc->released, true);
	complete_all(&st->release);
	waited = wait_for_completion_timeout(&rc->done, 10 * HZ);
	wait_for_completion(&st->done);
	page_pool_rx_region_kunit_flush();
	if (!waited)
		/* The carve has ended: rc must outlive the thread. */
		wait_for_completion(&rc->done);
	KUNIT_EXPECT_TRUE_MSG(test, waited,
			      "the consumer did not return once the carve ended");
	KUNIT_EXPECT_FALSE_MSG(test, rc->early,
			       "a consumer carve returned while another carve allocated");
	page_pool_rx_region_kunit_remove(true);
}

#ifdef CONFIG_UML
/*
 * dma_evict() on UML records each call (page_pool_dma_evict_kunit_record());
 * the um value is 3 (F1|F2) under KUnit, so these run the shipped gates.
 * The sites are DMA_EVICT_F1 (rx pool returns) and DMA_EVICT_F2
 * (rx_region_give).  An eviction is looked up by the page address.
 */
static unsigned int rx_loan_kunit_evicts(struct page *page,
					 unsigned int *sites)
{
	return page_pool_dma_evict_kunit_find(page_address(page), sites);
}

/* A page of a starved pool: its put goes straight to the region (G1, F1). */
static struct page *rx_loan_kunit_evict_page(struct kunit *test,
					     struct rx_loan_kunit_pp *pp)
{
	const unsigned long low = RX_LOAN_KUNIT_LOW(
					rx_loan_kunit_pp_shard().cap);
	struct page *page;

	rx_loan_kunit_pp_level(test, pp, low);
	page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_TRUE(test, rx_loan_kunit_pp_in_region(pp, page));
	return page;
}

/*
 * Case 1: exactly one eviction per returned page on each gate: G1 with F1
 * (a pool put, no slot), G2 (a slotted pool's page on its way back), G1
 * with F2 (a give of fewer than a batch) and G3 (a bulk give).
 */
static void rx_loan_dma_evict_once_test(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "rx-loan-evict");
	struct rx_loan_kunit_pp *pp;
	unsigned int n, sites, i;
	struct page *page, *pg[40];

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, dma_coerce_mask_and_coherent(dev,
							   DMA_BIT_MASK(64)), 0);
	pp = rx_loan_kunit_pp_order(test, RX_LOAN_KUNIT_PP_LARGE_ORDER, NULL);

	page = rx_loan_kunit_evict_page(test, pp);
	page_pool_dma_evict_kunit_reset();
	page_pool_put_full_page(pp->pool, page, false);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_evicts(page, &sites), 1U);
	KUNIT_EXPECT_EQ(test, sites, (unsigned int)DMA_EVICT_F1);

	/* G2: a slotted pool parks the page; it is evicted on its way out. */
	rx_loan_kunit_pp_repool(test, pp, dev);
	KUNIT_ASSERT_NE(test, pp->pool->rx_region_dev, 0);
	page = page_pool_alloc_pages(pp->pool, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_TRUE(test, rx_loan_kunit_pp_in_region(pp, page));
	/* Direct put: the page parks in the alloc cache with its slot live. */
	page_pool_put_full_page(pp->pool, page, true);
	page_pool_dma_evict_kunit_reset();
	/* Destroy returns the cache first (G2), then the slot walk. */
	rx_loan_kunit_pp_repool(test, pp, NULL);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_evicts(page, &sites), 1U);
	KUNIT_EXPECT_EQ(test, sites, (unsigned int)DMA_EVICT_F1);

	rx_loan_kunit_pp_level(test, pp, rx_loan_kunit_pp_shard().cap);
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(false, pg,
							     1), 1U);
	page_pool_dma_evict_kunit_reset();
	page_pool_rx_region_give_pages(pg, 1);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_evicts(pg[0], &sites), 1U);
	KUNIT_EXPECT_EQ(test, sites, (unsigned int)DMA_EVICT_F2);

	n = 40;
	KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(false, pg,
							     n), n);
	page_pool_dma_evict_kunit_reset();
	page_pool_rx_region_give_pages(pg, n);
	for (i = 0; i < n; i++) {
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_evicts(pg[i],
							   &sites), 1U);
		KUNIT_EXPECT_EQ(test, sites, (unsigned int)DMA_EVICT_F2);
	}
}

/*
 * Case 3: tiles lent to a pending write (taken, not given) give no
 * eviction; giving them back through rx_loan_tile_give(), as
 * svc_tcp_rx_bounce_done() does, gives one each.
 */
static void rx_loan_dma_evict_tile_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp_order(test,
			RX_LOAN_KUNIT_PP_LARGE_ORDER, NULL);
	struct bio_vec *tiles = kunit_kcalloc(test, 4, sizeof(*tiles),
					      GFP_KERNEL);
	struct page *page[4];
	unsigned int i, sites;

	KUNIT_ASSERT_NOT_NULL(test, tiles);
	rx_loan_kunit_pp_level(test, pp, rx_loan_kunit_pp_shard().cap);
	page_pool_dma_evict_kunit_reset();
	KUNIT_ASSERT_TRUE(test, rx_loan_tile_take(tiles, 4));
	for (i = 0; i < 4; i++) {
		page[i] = tiles[i].bv_page;
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_evicts(page[i], &sites),
				0U);
	}
	/* Giving two leaves the other two lent and unevicted. */
	rx_loan_tile_give(tiles, 2);
	for (i = 0; i < 4; i++) {
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_evicts(page[i], &sites),
				i < 2 ? 1U : 0U);
		if (i < 2)
			KUNIT_EXPECT_EQ(test, sites,
					(unsigned int)DMA_EVICT_F2);
	}
	rx_loan_tile_give(tiles + 2, 2);
	for (i = 2; i < 4; i++) {
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_evicts(page[i], &sites),
				1U);
		KUNIT_EXPECT_EQ(test, sites, (unsigned int)DMA_EVICT_F2);
	}
}

/*
 * Case 4: a frag-shared pool page (pp_ref_count 2) gives no eviction on the
 * first put and one on the last.
 */
static void rx_loan_dma_evict_frag_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp_order(test,
			RX_LOAN_KUNIT_PP_LARGE_ORDER, NULL);
	struct page *page = rx_loan_kunit_evict_page(test, pp);
	unsigned int sites;

	page_pool_fragment_page(page, 2);
	page_pool_dma_evict_kunit_reset();
	page_pool_put_full_page(pp->pool, page, false);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_evicts(page, &sites), 0U);
	page_pool_put_full_page(pp->pool, page, false);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_evicts(page, &sites), 1U);
}

/*
 * Case 5: a page another holder references (ref != 1) escapes with no
 * eviction, in a small give and in a bulk one; the rest of a bulk give is
 * evicted.
 */
static void rx_loan_dma_evict_escaped_test(struct kunit *test)
{
	struct rx_loan_kunit_pp *pp = rx_loan_kunit_pp_order(test,
			RX_LOAN_KUNIT_PP_LARGE_ORDER, NULL);
	unsigned long part[4], escaped;
	unsigned int n, i, sites;
	struct page *pg[40];

	rx_loan_kunit_pp_level(test, pp, rx_loan_kunit_pp_shard().cap);
	for (n = 1; n <= 40; n += 39) {
		KUNIT_ASSERT_EQ(test, page_pool_rx_region_take_pages(false,
				pg, n), n);
		get_page(pg[0]);
		page_pool_rx_region_kunit_part(false, part);
		escaped = part[3];
		page_pool_dma_evict_kunit_reset();
		page_pool_rx_region_give_pages(pg, n);
		page_pool_rx_region_kunit_part(false, part);
		KUNIT_EXPECT_EQ(test, part[3], escaped + 1);
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_evicts(pg[0],
							   &sites), 0U);
		put_page(pg[0]);
		for (i = 1; i < n; i++)
			KUNIT_EXPECT_EQ(test,
					rx_loan_kunit_evicts(pg[i],
							     &sites), 1U);
	}
}
#endif /* CONFIG_UML */

/* READ-partition page waiters over a stand-in partition. */
#define RX_LOAN_KUNIT_TXW_PAGES	16

struct rx_loan_kunit_txw_region {
	struct page	*all[RX_LOAN_KUNIT_TXW_PAGES];
	struct page	*stack[RX_LOAN_KUNIT_TXW_PAGES];
};

struct rx_loan_kunit_txw {
	struct rx_loan_tx_waiter w;
	struct page		*pages[RX_LOAN_KUNIT_TXW_PAGES];
	struct completion	done;
	bool			dying;
	int			pinned;
	int			woken;
	int			order;
};

static bool rx_loan_kunit_txw_pin(struct rx_loan_tx_waiter *w)
{
	struct rx_loan_kunit_txw *tw =
		container_of(w, struct rx_loan_kunit_txw, w);

	if (tw->dying)
		return false;
	tw->pinned++;
	return true;
}

static void rx_loan_kunit_txw_wake(struct rx_loan_tx_waiter *w)
{
	struct rx_loan_kunit_txw *tw =
		container_of(w, struct rx_loan_kunit_txw, w);

	tw->woken++;
	tw->order = ++rx_loan_kunit_seq;
	complete(&tw->done);
}

static const struct rx_loan_tx_waiter_ops rx_loan_kunit_txw_ops = {
	.pin	= rx_loan_kunit_txw_pin,
	.wake	= rx_loan_kunit_txw_wake,
};

static const struct rx_loan_tx_ops rx_loan_kunit_txw_tx_ops = {
	.ubuf.complete	= rx_loan_tx_complete,
	.release	= rx_loan_tx_give,
};

static void rx_loan_kunit_txw_region_free(void *data)
{
	struct rx_loan_kunit_txw_region *r = data;
	int i;

	rx_loan_kunit_tx_region(NULL, 0);
	for (i = 0; i < RX_LOAN_KUNIT_TXW_PAGES; i++)
		if (r->all[i])
			__free_page(r->all[i]);
}

/* A partition of @n free pages. */
static void rx_loan_kunit_txw_region(struct kunit *test, unsigned int n)
{
	struct rx_loan_kunit_txw_region *r = kunit_kzalloc(test, sizeof(*r),
							   GFP_KERNEL);
	int i, ret;

	KUNIT_ASSERT_NOT_NULL(test, r);
	ret = kunit_add_action_or_reset(test, rx_loan_kunit_txw_region_free,
					r);
	KUNIT_ASSERT_EQ(test, ret, 0);
	for (i = 0; i < n; i++) {
		r->all[i] = alloc_page(GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, r->all[i]);
		r->stack[i] = r->all[i];
	}
	rx_loan_kunit_tx_region(r->stack, n);
}

static void rx_loan_kunit_txw_unwait(void *data)
{
	rx_loan_tx_unwait(data);
}

/* A waiter for @need pages, off the list by the end of the test. */
static struct rx_loan_kunit_txw *rx_loan_kunit_txw(struct kunit *test,
						   unsigned int need)
{
	struct rx_loan_kunit_txw *tw = kunit_kzalloc(test, sizeof(*tw),
						     GFP_KERNEL);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, tw);
	INIT_LIST_HEAD(&tw->w.node);
	init_completion(&tw->done);
	tw->w.need = need;
	tw->w.ops = &rx_loan_kunit_txw_ops;
	ret = kunit_add_action_or_reset(test, rx_loan_kunit_txw_unwait,
					&tw->w);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return tw;
}

/* A send of @n pages taken the ordinary way, NULL if they are short. */
static struct rx_loan_tx *rx_loan_kunit_txw_send(unsigned int n)
{
	struct page *pages[RX_LOAN_KUNIT_TXW_PAGES];

	if (rx_loan_tx_take_pages(pages, n) != n)
		return NULL;
	return rx_loan_tx_make(pages, n, &rx_loan_kunit_txw_tx_ops);
}

static struct rx_loan_tx *rx_loan_kunit_txw_sent(struct rx_loan_kunit_txw *tw)
{
	return rx_loan_tx_make(tw->pages, tw->w.need,
			       &rx_loan_kunit_txw_tx_ops);
}

/* A READ that finds the partition short joins, and a give wakes it. */
static void rx_loan_tx_wait_wake_test(struct kunit *test)
{
	struct rx_loan_kunit_txw *a = rx_loan_kunit_txw(test, 4);
	struct rx_loan_tx *s1, *s2;

	rx_loan_kunit_txw_region(test, 8);
	s1 = rx_loan_kunit_txw_send(1);
	s2 = rx_loan_kunit_txw_send(5);
	KUNIT_ASSERT_NOT_NULL(test, s1);
	KUNIT_ASSERT_NOT_NULL(test, s2);
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_waited());
	KUNIT_EXPECT_EQ(test, rx_loan_tx_wait(&a->w, a->pages), 0U);
	KUNIT_EXPECT_TRUE(test, rx_loan_tx_waited());
	/* It holds nothing, and its own failed takes do not wake it. */
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_tx_free(), 2U);
	KUNIT_EXPECT_EQ(test, a->woken, 0);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_retry(&a->w, a->pages), 0U);

	rx_loan_tx_give(s1);
	KUNIT_EXPECT_EQ(test, a->pinned, 1);
	KUNIT_EXPECT_EQ(test, a->woken, 1);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_retry(&a->w, a->pages), 0U);
	KUNIT_EXPECT_EQ(test, a->woken, 1);
	KUNIT_EXPECT_TRUE(test, rx_loan_tx_waited());

	rx_loan_tx_give(s2);
	KUNIT_EXPECT_EQ(test, a->woken, 2);
	KUNIT_ASSERT_EQ(test, rx_loan_tx_retry(&a->w, a->pages), 4U);
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_waited());
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_tx_free(), 4U);

	/* Off the list: nothing more wakes it. */
	rx_loan_tx_give(rx_loan_kunit_txw_sent(a));
	KUNIT_EXPECT_EQ(test, a->woken, 2);
	KUNIT_EXPECT_EQ(test, a->pinned, 2);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_tx_free(), 8U);
}

/*
 * Only the oldest retries: a younger one whose pages are free waits for it,
 * and is woken as it leaves.  An ordinary take that fails wakes the oldest.
 */
static void rx_loan_tx_wait_fifo_test(struct kunit *test)
{
	struct rx_loan_kunit_txw *a = rx_loan_kunit_txw(test, 6);
	struct rx_loan_kunit_txw *b = rx_loan_kunit_txw(test, 1);
	struct rx_loan_tx *s1, *s2;

	rx_loan_kunit_txw_region(test, 8);
	s1 = rx_loan_kunit_txw_send(4);
	s2 = rx_loan_kunit_txw_send(4);
	KUNIT_ASSERT_NOT_NULL(test, s1);
	KUNIT_ASSERT_NOT_NULL(test, s2);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_wait(&a->w, a->pages), 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_wait(&b->w, b->pages), 0U);

	rx_loan_tx_give(s1);
	KUNIT_EXPECT_EQ(test, a->woken, 1);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_retry(&a->w, a->pages), 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_retry(&b->w, b->pages), 0U);
	KUNIT_EXPECT_EQ(test, b->woken, 0);

	KUNIT_EXPECT_NULL(test, rx_loan_kunit_txw_send(5));
	KUNIT_EXPECT_EQ(test, a->woken, 2);
	KUNIT_EXPECT_EQ(test, b->woken, 0);
	/* Woken and yet to retry: not woken again. */
	KUNIT_EXPECT_NULL(test, rx_loan_kunit_txw_send(5));
	KUNIT_EXPECT_EQ(test, a->woken, 2);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_retry(&a->w, a->pages), 0U);

	rx_loan_tx_give(s2);
	KUNIT_EXPECT_EQ(test, a->woken, 3);
	KUNIT_EXPECT_EQ(test, b->woken, 0);
	KUNIT_ASSERT_EQ(test, rx_loan_tx_retry(&a->w, a->pages), 6U);
	KUNIT_EXPECT_EQ(test, b->woken, 1);
	KUNIT_EXPECT_LT(test, a->order, b->order);
	KUNIT_ASSERT_EQ(test, rx_loan_tx_retry(&b->w, b->pages), 1U);
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_waited());
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_tx_free(), 1U);
	rx_loan_tx_give(rx_loan_kunit_txw_sent(a));
	rx_loan_tx_give(rx_loan_kunit_txw_sent(b));
}

/*
 * Every page is held by the sends of READs that have more READs waiting:
 * the waiters hold no pages, so each send that ends lets the oldest go on,
 * and all finish, in order.
 */
static void rx_loan_tx_wait_no_deadlock_test(struct kunit *test)
{
	enum { NR = 8, MAX_STEPS = 64 };
	struct rx_loan_kunit_txw *tw[NR];
	struct rx_loan_tx *sent[NR + 2];
	int i, first = 0, last = 0, next = 0, step;

	rx_loan_kunit_txw_region(test, 16);
	for (i = 0; i < 2; i++) {
		sent[last] = rx_loan_kunit_txw_send(8);
		KUNIT_ASSERT_NOT_NULL(test, sent[last]);
		last++;
	}
	KUNIT_ASSERT_EQ(test, rx_loan_kunit_tx_free(), 0U);
	for (i = 0; i < NR; i++) {
		tw[i] = rx_loan_kunit_txw(test, i % 2 ? 16 : 5);
		KUNIT_EXPECT_EQ(test, rx_loan_tx_wait(&tw[i]->w, tw[i]->pages),
				0U);
	}
	for (step = 0; step < MAX_STEPS && (next < NR || first < last);
	     step++) {
		if (first < last)
			rx_loan_tx_give(sent[first++]);
		/* Whoever is woken retries, until none of them gets pages. */
		while (next < NR) {
			bool woken = try_wait_for_completion(&tw[next]->done);

			for (i = next + 1; i < NR; i++)
				KUNIT_ASSERT_FALSE(test,
						   completion_done(&tw[i]->done));
			if (!woken || !rx_loan_tx_retry(&tw[next]->w,
							tw[next]->pages))
				break;
			sent[last++] = rx_loan_kunit_txw_sent(tw[next++]);
		}
	}
	KUNIT_EXPECT_EQ(test, next, (int)NR);
	KUNIT_EXPECT_EQ(test, first, last);
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_waited());
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_tx_free(), 16U);
}

struct rx_loan_kunit_txw_giver {
	struct completion	go;
	struct rx_loan_tx	*tx;
};

static int rx_loan_kunit_txw_give_fn(void *data)
{
	struct rx_loan_kunit_txw_giver *g = data;

	while (!kthread_should_stop()) {
		struct rx_loan_tx *tx;

		wait_for_completion_timeout(&g->go, HZ);
		tx = xchg(&g->tx, NULL);
		if (tx)
			rx_loan_tx_give(tx);
		cond_resched();
	}
	return 0;
}

/*
 * A give between a failed take and the join finds no waiter to wake: the
 * join takes again.  Racing it on another task, one of the two always sees
 * the other.
 */
static void rx_loan_tx_wait_race_test(struct kunit *test)
{
	struct rx_loan_kunit_txw *a = rx_loan_kunit_txw(test, 4);
	struct rx_loan_kunit_txw_giver g = {};
	struct task_struct *t;
	struct rx_loan_tx *s;
	unsigned int got;
	int i, lost = 0;

	rx_loan_kunit_txw_region(test, 8);
	s = rx_loan_kunit_txw_send(8);
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_EQ(test, rx_loan_tx_take_pages(a->pages, 4), 0U);
	rx_loan_tx_give(s);
	KUNIT_EXPECT_EQ(test, a->woken, 0);
	KUNIT_ASSERT_EQ(test, rx_loan_tx_wait(&a->w, a->pages), 4U);
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_waited());
	rx_loan_tx_give(rx_loan_kunit_txw_sent(a));

	init_completion(&g.go);
	t = kthread_run(rx_loan_kunit_txw_give_fn, &g, "rx_loan_txw");
	KUNIT_ASSERT_FALSE(test, IS_ERR(t));
	for (i = 0; i < 2000 && !lost; i++) {
		s = rx_loan_kunit_txw_send(8);
		if (!s) {
			lost = i + 1;
			break;
		}
		reinit_completion(&a->done);
		WRITE_ONCE(g.tx, s);
		complete(&g.go);
		if (i & 1)
			cond_resched();
		got = rx_loan_tx_wait(&a->w, a->pages);
		while (!got && !lost) {
			if (!wait_for_completion_timeout(&a->done, HZ))
				lost = i + 1;
			else
				got = rx_loan_tx_retry(&a->w, a->pages);
		}
		if (got)
			rx_loan_tx_give(rx_loan_kunit_txw_sent(a));
	}
	complete_all(&g.go);
	kthread_stop(t);
	KUNIT_EXPECT_EQ(test, lost, 0);
	if (g.tx)
		rx_loan_tx_give(g.tx);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_tx_free(), 8U);
}

/*
 * A waiter being torn down wakes the next if it was the oldest and nobody
 * if it was not; one whose pin declines is dropped for the next.
 */
static void rx_loan_tx_unwait_test(struct kunit *test)
{
	struct rx_loan_kunit_txw *a = rx_loan_kunit_txw(test, 8);
	struct rx_loan_kunit_txw *b = rx_loan_kunit_txw(test, 2);
	struct rx_loan_kunit_txw *c = rx_loan_kunit_txw(test, 2);
	struct rx_loan_kunit_txw *d = rx_loan_kunit_txw(test, 2);
	struct rx_loan_tx *s1, *s2;

	rx_loan_kunit_txw_region(test, 8);
	s1 = rx_loan_kunit_txw_send(6);
	KUNIT_ASSERT_NOT_NULL(test, s1);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_wait(&a->w, a->pages), 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_wait(&b->w, b->pages), 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_wait(&c->w, c->pages), 0U);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_wait(&d->w, d->pages), 0U);

	/* b is not the oldest: a is not woken for it. */
	rx_loan_tx_unwait(&b->w);
	KUNIT_EXPECT_TRUE(test, list_empty(&b->w.node));
	KUNIT_EXPECT_EQ(test, a->woken + b->woken + c->woken + d->woken, 0);

	/* a is: c may go on with what is free. */
	rx_loan_tx_unwait(&a->w);
	KUNIT_EXPECT_EQ(test, a->woken, 0);
	KUNIT_EXPECT_EQ(test, c->woken, 1);
	KUNIT_EXPECT_EQ(test, d->woken, 0);
	KUNIT_ASSERT_EQ(test, rx_loan_tx_retry(&c->w, c->pages), 2U);
	KUNIT_EXPECT_EQ(test, d->woken, 1);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_retry(&d->w, d->pages), 0U);

	/* d's release has begun: the give passes it over for a. */
	a->w.need = 6;
	KUNIT_EXPECT_EQ(test, rx_loan_tx_wait(&a->w, a->pages), 0U);
	d->dying = true;
	s2 = rx_loan_kunit_txw_sent(c);
	rx_loan_tx_give(s1);
	KUNIT_EXPECT_EQ(test, d->woken, 1);
	KUNIT_EXPECT_TRUE(test, list_empty(&d->w.node));
	KUNIT_EXPECT_EQ(test, a->woken, 1);
	KUNIT_EXPECT_EQ(test, rx_loan_tx_retry(&d->w, d->pages), 0U);
	KUNIT_ASSERT_EQ(test, rx_loan_tx_retry(&a->w, a->pages), 6U);
	rx_loan_tx_unwait(&d->w);
	KUNIT_EXPECT_FALSE(test, rx_loan_tx_waited());
	rx_loan_tx_give(s2);
	rx_loan_tx_give(rx_loan_kunit_txw_sent(a));
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_tx_free(), 8U);
}

static bool rx_loan_kunit_pin_declined(struct rx_loan_waiter *w)
{
	container_of(w, struct rx_loan_kunit_waiter, w)->pinned++;
	return false;
}

static const struct rx_loan_waiter_ops rx_loan_kunit_declined_ops = {
	.pin	= rx_loan_kunit_pin_declined,
	.wake	= rx_loan_kunit_wake,
};

/*
 * An exact request whose pin declines is not woken and keeps no credit,
 * charge or count, the overrun included; the next is granted instead.
 */
static void rx_loan_exact_pin_declined_test(struct kunit *test)
{
	struct rx_loan_kunit_waiter g, p1, p2, p3;
	struct rx_loan_consumer *c;
	struct rx_loan_budget *lb;
	long base;

	rx_loan_kunit_standin(test, 1024, 0);
	base = rx_loan_region_out();
	lb = rx_loan_kunit_budget(test, 16, 0);
	c = rx_loan_kunit_consumer(test, "declined");
	rx_loan_kunit_waiter_init(&g, true, 16);
	rx_loan_kunit_waiter_init(&p1, true, 8);
	rx_loan_kunit_waiter_init(&p2, true, 32);
	rx_loan_kunit_waiter_init(&p3, true, 10);
	p1.w.ops = &rx_loan_kunit_declined_ops;
	p2.w.ops = &rx_loan_kunit_declined_ops;
	p1.w.budget = lb;
	p2.w.budget = lb;
	KUNIT_ASSERT_EQ(test, rx_loan_grant(lb, c, &g.w), 0);
	rx_loan_park(lb, c, &p1.w);
	rx_loan_park(lb, c, &p2.w);
	rx_loan_park(lb, c, &p3.w);
	KUNIT_EXPECT_EQ(test, p1.pinned + p2.pinned + p3.pinned, 0);

	rx_loan_grant_return(lb, c, g.w.credit, g.w.reserve);
	KUNIT_EXPECT_EQ(test, p1.pinned, 1);
	KUNIT_EXPECT_EQ(test, p1.woken, 0);
	KUNIT_EXPECT_EQ(test, p1.w.credit, 0U);
	KUNIT_EXPECT_FALSE(test, rx_loan_waiting(&p1.w));
	KUNIT_EXPECT_EQ(test, p2.pinned, 1);
	KUNIT_EXPECT_EQ(test, p2.woken, 0);
	KUNIT_EXPECT_EQ(test, p2.w.credit + p2.w.over, 0U);
	KUNIT_EXPECT_FALSE(test, rx_loan_waiting(&p2.w));
	KUNIT_EXPECT_EQ(test, lb->overrun, 0ULL);
	KUNIT_EXPECT_EQ(test, p3.woken, 1);
	KUNIT_EXPECT_EQ(test, p3.w.credit, 10U);
	KUNIT_EXPECT_EQ(test, lb->read_granted, 1ULL);
	KUNIT_EXPECT_EQ(test, rx_loan_read_inflight(lb), 1L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&c->out_write), 10L);
	rx_loan_kunit_expect_out(test, lb, 16, base);

	/* Its release unwaits it, which changes nothing more. */
	rx_loan_unwait(&p1.w);
	rx_loan_unwait(&p2.w);
	rx_loan_grant_return(lb, c, p3.w.credit, p3.w.reserve);
	flush_work(&lb->kick_work);
	KUNIT_EXPECT_EQ(test, rx_loan_read_inflight(lb), 0L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&c->out_write), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 16L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), base);
	rx_loan_consumer_unregister(c);
	rx_loan_kunit_region(0, 0);
}

/*
 * A READ budget sized to a stand-in region's read partition, nothing of it
 * used: rx_loan_read_pool_pages() gives it all @read_pages.
 */
static struct rx_loan_budget *rx_loan_kunit_read_budget(struct kunit *test,
							unsigned long pages,
							unsigned long read_pages)
{
	struct rx_loan_budget *lb;

	rx_loan_kunit_standin(test, pages, read_pages);
	lb = rx_loan_kunit_budget(test, 0, 0);
	lb->read = true;
	rx_loan_budget_request(lb, 0, 0, false);
	KUNIT_ASSERT_EQ(test, lb->budget, (unsigned int)read_pages);
	return lb;
}

/* A READ budget's credit is charged to the region but for avail and reserve. */
static void rx_loan_kunit_expect_read_out(struct kunit *test,
					  struct rx_loan_budget *lb)
{
	long free, budget;

	spin_lock_bh(&lb->lock);
	free = lb->avail + lb->reserve;
	budget = lb->budget;
	spin_unlock_bh(&lb->lock);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), budget - free);
}

static long rx_loan_kunit_stocked(struct rx_loan_budget *lb, int cpu)
{
	return atomic_long_read(&per_cpu_ptr(lb->stock, cpu)->pages);
}

struct rx_loan_kunit_returner {
	struct rx_loan_budget		*lb;
	struct rx_loan_consumer		*c;
	struct rx_loan_kunit_waiter	*g;
	int				n;
};

/* Return each grant to the stock it came from, wherever this runs. */
static long rx_loan_kunit_return_fn(void *arg)
{
	struct rx_loan_kunit_returner *r = arg;
	int i;

	for (i = 0; i < r->n; i++)
		rx_loan_grant_return_cpu(r->lb, r->c, r->g[i].w.credit,
					 r->g[i].w.reserve, r->g[i].w.cpu);
	return 0;
}

/* On online CPU @cpu if there is one (< nr_cpu_ids), else here. */
static void rx_loan_kunit_return_on(struct rx_loan_kunit_returner *r,
				    unsigned int cpu)
{
	if (cpu < nr_cpu_ids)
		work_on_cpu(cpu, rx_loan_kunit_return_fn, r);
	else
		rx_loan_kunit_return_fn(r);
}

/*
 * READ stocks hold region-charged credit: grants on one CPU and returns
 * on another keep the region's total equal to what is out of avail, and
 * at quiesce every charge is refunded and every page is back.
 */
static void rx_loan_read_stock_balance_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_read_budget(test, 512, 256);
	struct rx_loan_kunit_returner r = { .lb = lb, .n = 48 };
	unsigned int a, b;
	int i, bad = 0;

	r.g = kunit_kcalloc(test, r.n, sizeof(*r.g), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r.g);
	migrate_disable();
	a = smp_processor_id();
	for (i = 0; i < r.n; i++) {
		rx_loan_kunit_waiter_init(&r.g[i], true, 4);
		if (rx_loan_grant(lb, NULL, &r.g[i].w) || r.g[i].w.cpu != a)
			bad++;
	}
	migrate_enable();
	KUNIT_ASSERT_EQ(test, bad, 0);
	KUNIT_EXPECT_GT(test, rx_loan_kunit_stocked(lb, a), 0L);
	rx_loan_kunit_expect_read_out(test, lb);

	b = cpumask_any_but(cpu_online_mask, a);
	rx_loan_kunit_return_on(&r, b);
	if (b < nr_cpu_ids)
		KUNIT_EXPECT_EQ(test, rx_loan_kunit_stocked(lb, b), 0L);
	KUNIT_EXPECT_LE(test, rx_loan_kunit_stocked(lb, a),
			(long)RX_LOAN_STOCK_MAX);
	KUNIT_EXPECT_EQ(test, rx_loan_read_inflight(lb), 0L);
	rx_loan_kunit_expect_read_out(test, lb);

	/* Quiesced: the stocks drained, every charge is refunded. */
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 256L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
}

/* A resize with READ credit stocked and in flight balances once it is back. */
static void rx_loan_read_stock_resize_test(struct kunit *test)
{
	struct rx_loan_kunit_returner r = { .n = 8 };
	struct rx_loan_budget *lb;
	int i, bad = 0;

	/* No read partition: the pool is what the write side leaves. */
	rx_loan_kunit_standin(test, 512, 0);
	lb = rx_loan_kunit_budget(test, 0, 0);
	lb->read = true;
	rx_loan_budget_request(lb, 256, 0, false);
	KUNIT_ASSERT_EQ(test, lb->budget, 256U);
	r.lb = lb;

	r.g = kunit_kcalloc(test, r.n, sizeof(*r.g), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r.g);
	for (i = 0; i < r.n; i++) {
		rx_loan_kunit_waiter_init(&r.g[i], true, 4);
		bad += !!rx_loan_grant(lb, NULL, &r.g[i].w);
	}
	KUNIT_ASSERT_EQ(test, bad, 0);
	rx_loan_kunit_expect_read_out(test, lb);

	/* The write side takes 128 more pages: the pool shrinks. */
	rx_loan_budget_request(lb, 384, 0, false);
	KUNIT_EXPECT_EQ(test, lb->budget, 128U);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 32L);
	rx_loan_kunit_expect_read_out(test, lb);

	rx_loan_kunit_return_fn(&r);
	rx_loan_kunit_expect_read_out(test, lb);
	KUNIT_EXPECT_EQ(test, rx_loan_read_inflight(lb), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 128L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
}

/*
 * A consumer holding its share takes no more, though this CPU's stock
 * still holds pre-charged credit; the other consumer's is untouched.
 */
static void rx_loan_read_stock_share_stall_test(struct kunit *test)
{
	struct rx_loan_kunit_returner r = { .n = 0 };
	struct rx_loan_kunit_waiter extra;
	struct rx_loan_budget *lb;
	struct rx_loan_consumer *c;
	unsigned long o;
	long share, stocked;
	int i, bad = 0;

	rx_loan_kunit_standin(test, 1024, 0);
	o = rx_loan_kunit_others(test, 1024);
	rx_loan_kunit_region(128 * (o + 2), 128 * (o + 2));
	lb = rx_loan_kunit_budget(test, 0, 0);
	lb->read = true;
	rx_loan_budget_request(lb, 0, 0, false);
	c = rx_loan_kunit_consumer(test, "stall");
	rx_loan_kunit_consumer(test, "stall-other");
	share = rx_loan_consumer_share(c);
	KUNIT_ASSERT_EQ(test, share, 128L);
	KUNIT_ASSERT_GE(test, (long)lb->budget, 2 * share);
	r.lb = lb;
	r.c = c;
	r.g = kunit_kcalloc(test, share, sizeof(*r.g), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r.g);

	migrate_disable();
	for (i = 0; i < share; i++) {
		rx_loan_kunit_waiter_init(&r.g[i], true, 1);
		bad += !!rx_loan_grant(lb, c, &r.g[i].w);
	}
	r.n = share;
	stocked = rx_loan_kunit_stocked(lb, smp_processor_id());
	rx_loan_kunit_waiter_init(&extra, true, 1);
	KUNIT_EXPECT_EQ(test, rx_loan_grant(lb, c, &extra.w), -EAGAIN);
	migrate_enable();
	KUNIT_EXPECT_EQ(test, bad, 0);
	KUNIT_EXPECT_GT(test, stocked, 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_out(c, true), share);
	rx_loan_kunit_expect_read_out(test, lb);

	rx_loan_kunit_return_fn(&r);
	KUNIT_EXPECT_EQ(test, rx_loan_consumer_out(c, true), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_read_inflight(lb), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), (long)lb->budget);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
}

/*
 * The region refuses a write charge that READ stocks' charge crowds out:
 * the refusal's kick drains them, refunding it, and the charge then fits.
 * A KUnit budget is not on the region's list: its kick is run by hand.
 */
static void rx_loan_read_stock_region_refusal_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_read_budget(test, 256, 128);
	struct rx_loan_budget *wlb = rx_loan_kunit_budget(test, 0, 0);
	long fit = 256 - 1;	/* all but the grant's page */
	struct rx_loan_kunit_waiter g;

	rx_loan_kunit_waiter_init(&g, true, 1);
	KUNIT_ASSERT_EQ(test, rx_loan_grant(lb, NULL, &g.w), 0);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(),
			1L + RX_LOAN_STOCK_BATCH);
	KUNIT_EXPECT_FALSE(test, rx_loan_region_take(fit, wlb, NULL));

	schedule_work(&lb->kick_work);
	flush_work(&lb->kick_work);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 1L);
	KUNIT_EXPECT_TRUE(test, rx_loan_region_take(fit, wlb, NULL));
	rx_loan_region_put(fit, false);

	rx_loan_grant_return_cpu(lb, NULL, g.w.credit, g.w.reserve, g.w.cpu);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 128L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
}

/*
 * Within a batch of the region's end a READ grant is made but stocks
 * nothing, and its declined refill is no waiter: the shortage flags and
 * the refusal count stay as they were.  While the region drains, a refill
 * with room declines too.
 */
static void rx_loan_read_stock_refill_quiet_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_read_budget(test, 256, 128);
	struct rx_loan_budget *wlb = rx_loan_kunit_budget(test, 0, 0);
	long fill = 256 - RX_LOAN_STOCK_BATCH;	/* the page fits, a batch not */
	struct rx_loan_kunit_waiter g;
	long denied, stocked;
	unsigned int cpu;

	rx_loan_kunit_region(256, 128);	/* no shortage flags */
	KUNIT_ASSERT_TRUE(test, rx_loan_region_take(fill, wlb, NULL));
	denied = rx_loan_kunit_region_denied();
	rx_loan_kunit_waiter_init(&g, true, 1);
	migrate_disable();
	cpu = smp_processor_id();
	KUNIT_EXPECT_EQ(test, rx_loan_grant(lb, NULL, &g.w), 0);
	stocked = rx_loan_kunit_stocked(lb, cpu);
	migrate_enable();
	KUNIT_EXPECT_EQ(test, stocked, 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), fill + 1);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_region_denied(), denied);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_region_flags(), 0);
	rx_loan_region_put(fill, false);

	/* A real refusal drains the stocks: no refill until it ends. */
	KUNIT_EXPECT_FALSE(test, rx_loan_region_take(256, wlb, NULL));
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_region_flags() & 2, 2);
	spin_lock_bh(&lb->lock);
	stocked = rx_loan_stock_refill_locked(lb);
	spin_unlock_bh(&lb->lock);
	KUNIT_EXPECT_EQ(test, stocked, 0L);
	rx_loan_kunit_region(256, 128);

	rx_loan_grant_return_cpu(lb, NULL, g.w.credit, g.w.reserve, g.w.cpu);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 128L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
}

/*
 * After a refusal has drained the READ stocks, a READ return refunds the
 * region rather than restock, so the write waiter it was short for is
 * granted; the kick after that charge lets the READ budget stock again.
 * KUnit budgets are not on the region's list: their kicks run by hand.
 */
static void rx_loan_read_return_drain_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_read_budget(test, 256, 128);
	struct rx_loan_budget *wlb = rx_loan_kunit_budget(test, 256, 0);
	struct rx_loan_kunit_waiter g, p;

	rx_loan_kunit_waiter_init(&g, true, 4);
	KUNIT_ASSERT_EQ(test, rx_loan_grant(lb, NULL, &g.w), 0);
	KUNIT_ASSERT_EQ(test, rx_loan_region_out(),
			4L + RX_LOAN_STOCK_BATCH);

	/* A page more than the region less the READ: refused, it parks. */
	rx_loan_kunit_waiter_init(&p, true, 256 - 4 + 1);
	rx_loan_park(wlb, NULL, &p.w);
	KUNIT_EXPECT_EQ(test, p.woken, 0);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_region_flags() & 2, 2);
	schedule_work(&lb->kick_work);
	flush_work(&lb->kick_work);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 4L);

	/* The READ returns while the region drains: no restock. */
	rx_loan_grant_return_cpu(lb, NULL, g.w.credit, g.w.reserve, g.w.cpu);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_stocked(lb, g.w.cpu), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
	schedule_work(&wlb->kick_work);
	flush_work(&wlb->kick_work);
	KUNIT_EXPECT_EQ(test, p.woken, 1);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 253L);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_region_flags() & 2, 0);

	/* The drain is over: the next kick lets the READ budget stock. */
	schedule_work(&lb->kick_work);
	flush_work(&lb->kick_work);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(lb->contended));

	if (!p.woken) {
		rx_loan_unwait(&p.w);
		return;
	}
	rx_loan_grant_return(wlb, NULL, p.w.credit, p.w.reserve);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 128L);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(wlb), 256L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
}

/*
 * The second grant is lockless, from the stock the first one filled on
 * CPU A.  Returned on CPU B, its credit goes back to A's stock, with no
 * lock: avail does not move.  Needs a second online CPU.
 */
static void rx_loan_read_return_origin_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_read_budget(test, 512, 256);
	struct rx_loan_kunit_returner r = { .lb = lb, .n = 2 };
	struct rx_loan_kunit_waiter g[2];
	long stock_a, stock_b, avail;
	unsigned int a, b;

	r.g = g;
	rx_loan_kunit_waiter_init(&g[0], true, 4);
	rx_loan_kunit_waiter_init(&g[1], true, 4);
	migrate_disable();
	a = smp_processor_id();
	KUNIT_EXPECT_EQ(test, rx_loan_grant(lb, NULL, &g[0].w), 0);
	stock_a = rx_loan_kunit_stocked(lb, a);
	avail = lb->avail;
	KUNIT_EXPECT_EQ(test, rx_loan_grant(lb, NULL, &g[1].w), 0);
	migrate_enable();
	KUNIT_EXPECT_EQ(test, stock_a, (long)RX_LOAN_STOCK_BATCH);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_stocked(lb, a), stock_a - 4);
	KUNIT_EXPECT_EQ(test, lb->avail, avail);
	KUNIT_EXPECT_EQ(test, (unsigned int)g[1].w.cpu, a);
	b = cpumask_any_but(cpu_online_mask, a);
	if (b >= nr_cpu_ids) {
		rx_loan_kunit_return_fn(&r);
		kunit_skip(test, "needs a second online CPU");
	}
	stock_a = rx_loan_kunit_stocked(lb, a);
	stock_b = rx_loan_kunit_stocked(lb, b);

	r.g = &g[1];
	r.n = 1;
	rx_loan_kunit_return_on(&r, b);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_stocked(lb, a), stock_a + 4);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_stocked(lb, b), stock_b);
	KUNIT_EXPECT_EQ(test, lb->avail, avail);
	r.g = &g[0];
	rx_loan_kunit_return_fn(&r);
	KUNIT_EXPECT_EQ(test, rx_loan_read_inflight(lb), 0L);
	rx_loan_kunit_expect_read_out(test, lb);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 256L);
	KUNIT_EXPECT_EQ(test, rx_loan_region_out(), 0L);
}

/* A budget is contended, so stocks nothing, until its first apply's kick. */
static void rx_loan_budget_init_contended_test(struct kunit *test)
{
	struct rx_loan_budget *lb = kunit_kzalloc(test, sizeof(*lb),
						  GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, lb);
	KUNIT_ASSERT_EQ(test, rx_loan_budget_init(lb, false), 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(lb->contended));
	rx_loan_budget_request(lb, 64, 0, false);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(lb->contended));
	rx_loan_budget_destroy(lb);
}

/* A parked request never granted is unlinked by rx_loan_unwait(). */
static void rx_loan_park_unwait_test(struct kunit *test)
{
	struct rx_loan_budget *lb = rx_loan_kunit_budget(test, 16, 0);
	struct rx_loan_kunit_waiter g, p;

	rx_loan_kunit_waiter_init(&g, true, 16);
	rx_loan_kunit_waiter_init(&p, true, 1);
	KUNIT_ASSERT_EQ(test, rx_loan_grant(lb, NULL, &g.w), 0);
	KUNIT_EXPECT_EQ(test, rx_loan_grant(lb, NULL, &p.w), -EAGAIN);
	rx_loan_park(lb, NULL, &p.w);
	KUNIT_EXPECT_TRUE(test, rx_loan_waiting(&p.w));
	KUNIT_EXPECT_PTR_EQ(test, p.w.budget, lb);

	/* Its owner is freeing it: unwait first. */
	rx_loan_unwait(&p.w);
	KUNIT_EXPECT_FALSE(test, rx_loan_waiting(&p.w));
	KUNIT_EXPECT_TRUE(test, list_empty(&lb->waiters));

	rx_loan_grant_return(lb, NULL, g.w.credit, g.w.reserve);
	KUNIT_EXPECT_EQ(test, p.woken, 0);
	KUNIT_EXPECT_EQ(test, rx_loan_read_inflight(lb), 0L);
	KUNIT_EXPECT_EQ(test, rx_loan_kunit_avail(lb), 16L);
}

static struct kunit_case rx_loan_test_cases[] = {
#ifdef CONFIG_UML
	KUNIT_CASE(rx_loan_dma_evict_once_test),
	KUNIT_CASE(rx_loan_dma_evict_tile_test),
	KUNIT_CASE(rx_loan_dma_evict_frag_test),
	KUNIT_CASE(rx_loan_dma_evict_escaped_test),
#endif
	KUNIT_CASE(rx_loan_region_write_rings_test),
	KUNIT_CASE(rx_loan_region_write_rings_attach_test),
	KUNIT_CASE(rx_loan_region_write_rings_park_test),
	KUNIT_CASE(rx_loan_region_write_no_rings_test),
	KUNIT_CASE(rx_loan_region_write_rings_held_test),
	KUNIT_CASE(rx_loan_region_write_rings_destroy_test),
	KUNIT_CASE(rx_loan_region_write_rings_listed_test),
	KUNIT_CASE(rx_loan_region_write_default_size_test),
	KUNIT_CASE(rx_loan_region_write_unlisted_size_test),
	KUNIT_CASE_PARAM(rx_loan_region_write_pool_carve_test,
			 rx_loan_kunit_queues_gen_params),
	KUNIT_CASE(rx_loan_region_starved_put_test),
	KUNIT_CASE(rx_loan_region_healthy_put_test),
	KUNIT_CASE(rx_loan_region_starved_frag_test),
	KUNIT_CASE(rx_loan_region_put_boundary_test),
	KUNIT_CASE(rx_loan_region_refill_boundary_test),
	KUNIT_CASE(rx_loan_region_slotted_unchanged_test),
	KUNIT_CASE(rx_loan_region_fallback_healthy_put_test),
	KUNIT_CASE(rx_loan_region_fallback_frag_test),
	KUNIT_CASE(rx_loan_region_fallback_alloc_test),
	KUNIT_CASE(rx_loan_region_fallback_recycle_test),
	KUNIT_CASE(rx_loan_region_fallback_read_test),
	KUNIT_CASE(rx_loan_region_param_test),
	KUNIT_CASE(rx_loan_region_rearm_test),
	KUNIT_CASE(rx_loan_region_publish_lends_test),
	KUNIT_CASE(rx_loan_region_size_for_test),
	KUNIT_CASE(rx_loan_consumer_share_test),
	KUNIT_CASE(rx_loan_other_consumer_test),
	KUNIT_CASE(rx_loan_region_total_concurrent_test),
	KUNIT_CASE(rx_loan_region_binds_concurrent_test),
	KUNIT_CASE(rx_loan_late_consumer_test),
	KUNIT_CASE(rx_loan_stock_region_charge_test),
	KUNIT_CASE(rx_loan_orphan_region_refund_test),
	KUNIT_CASE(rx_loan_grant_region_test),
	KUNIT_CASE(rx_loan_progress_region_test),
	KUNIT_CASE(rx_loan_netns_budget_test),
	KUNIT_CASE(rx_loan_table_alloc_test),
	KUNIT_CASE(rx_loan_table_append_test),
	KUNIT_CASE(rx_loan_table_release_test),
	KUNIT_CASE(rx_loan_table_return_entry_test),
	KUNIT_CASE(rx_loan_skb_region_pages_test),
	KUNIT_CASE(rx_loan_fifo_test),
	KUNIT_CASE(rx_loan_reserve_oldest_test),
	KUNIT_CASE(rx_loan_wake_need_test),
	KUNIT_CASE(rx_loan_orphan_test),
	KUNIT_CASE(rx_loan_orphan_carved_test),
	KUNIT_CASE(rx_loan_orphan_uncarved_test),
	KUNIT_CASE(rx_loan_region_no_resize_control_test),
	KUNIT_CASE(rx_loan_region_resize_returned_control_test),
	KUNIT_CASE(rx_loan_region_resize_orphan_drained_test),
	KUNIT_CASE(rx_loan_region_resize_orphan_late_test),
	KUNIT_CASE(rx_loan_region_retire_consumer_share_test),
	KUNIT_CASE(rx_loan_region_retire_share_once_test),
	KUNIT_CASE(rx_loan_region_retire_share_reregister_test),
	KUNIT_CASE(rx_loan_region_reregister_before_retire_test),
	KUNIT_CASE(rx_loan_consumer_unregister_grace_test),
	KUNIT_CASE(rx_loan_region_no_region_charge_test),
	KUNIT_CASE(rx_loan_region_charge_paths_test),
	KUNIT_CASE(rx_loan_region_set_aside_test),
	KUNIT_CASE(rx_loan_region_lend_uncarved_test),
	KUNIT_CASE(rx_loan_grant_drop_test),
	KUNIT_CASE(rx_loan_reconfigure_test),
	KUNIT_CASE(rx_loan_stock_test),
	KUNIT_CASE(rx_loan_cost_window_test),
	KUNIT_CASE(rx_loan_copies_test),
	KUNIT_CASE(rx_loan_consumer_copies_test),
	KUNIT_CASE(rx_loan_tile_region_test),
	KUNIT_CASE(rx_loan_tile_arena_test),
	KUNIT_CASE(rx_loan_hold_test),
	KUNIT_CASE(rx_loan_hold_overrun_test),
	KUNIT_CASE(rx_loan_region_read_pickup_test),
	KUNIT_CASE(rx_loan_consumer_read_cache_test),
	KUNIT_CASE(rx_loan_region_write_cap_test),
	KUNIT_CASE(rx_loan_region_first_read_carve_test),
	KUNIT_CASE_SLOW(rx_loan_region_consumer_waits_carve_test),
	KUNIT_CASE(rx_loan_tx_bind_transient_failure_test),
	KUNIT_CASE(rx_loan_tx_bind_read_fallback_test),
	KUNIT_CASE(rx_loan_tx_wait_wake_test),
	KUNIT_CASE(rx_loan_tx_wait_fifo_test),
	KUNIT_CASE(rx_loan_tx_wait_no_deadlock_test),
	KUNIT_CASE(rx_loan_tx_wait_race_test),
	KUNIT_CASE(rx_loan_tx_unwait_test),
	KUNIT_CASE(rx_loan_exact_pin_declined_test),
	KUNIT_CASE(rx_loan_read_stock_balance_test),
	KUNIT_CASE(rx_loan_read_stock_resize_test),
	KUNIT_CASE(rx_loan_read_stock_share_stall_test),
	KUNIT_CASE(rx_loan_read_stock_region_refusal_test),
	KUNIT_CASE(rx_loan_read_stock_refill_quiet_test),
	KUNIT_CASE(rx_loan_read_return_drain_test),
	KUNIT_CASE(rx_loan_read_return_origin_test),
	KUNIT_CASE(rx_loan_budget_init_contended_test),
	KUNIT_CASE(rx_loan_park_unwait_test),
	{}
};

static struct kunit_suite rx_loan_test_suite = {
	.name = "rx_loan",
	.test_cases = rx_loan_test_cases,
};

kunit_test_suite(rx_loan_test_suite);

MODULE_DESCRIPTION("KUnit tests for the rx page-loan helper");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
