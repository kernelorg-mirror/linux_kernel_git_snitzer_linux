// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the SUNRPC server run-to-completion work item: the offer
 * hook, the hand-back decision, the serialized send queue and teardown.
 */
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/in.h>
#include <linux/net.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/sunrpc/svc.h>
#include <linux/sunrpc/svc_xprt.h>
#include <linux/sunrpc/svcsock.h>
#include <linux/sunrpc/xdr.h>
#include <net/net_namespace.h>
#include <net/tcp.h>

/*
 * A real connection with no hook registered: rtc_real_open()'s service,
 * its thread stopped once it accepted the client's connection, and that
 * connection, given a work item at accept unless the case asks for none.
 */
struct rtc_real;

struct rtc_fixture {
	struct rtc_real *r;
	struct svc_serv *serv;
	struct svc_xprt *xprt;		/* the fixture holds a reference */
};

static struct rtc_fixture *rtc_fixture_new(struct kunit *test, bool attach);
static void rtc_fixture_close(struct rtc_fixture *f);
static void rtc_fixture_done(struct kunit *test, struct rtc_fixture *f);

/* Runs and pool rqsts of @serv in use, exact (svc_rtc_active_read()). */
static long rtc_active(struct svc_serv *serv)
{
	return svc_rtc_active_read(serv);
}

static unsigned int rtc_want_calls;
static bool rtc_want_result;

static bool rtc_want(struct svc_xprt *xprt)
{
	rtc_want_calls++;
	return rtc_want_result;
}

static const struct svc_rtc_ops rtc_ops = {
	.want = rtc_want,
};

/* No hook registered at accept: no work item, svc_xprt_enqueue() unchanged. */
static void rtc_no_work_item_no_divert(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, false);

	KUNIT_ASSERT_EQ(test, svc_rtc_register(f->serv, &rtc_ops), 0);
	KUNIT_EXPECT_FALSE(test, svc_rtc_should_divert(f->xprt));
	KUNIT_EXPECT_EQ(test, rtc_want_calls, 0);
	rtc_fixture_done(test, f);
}

/* Work item but hook gone (unregistered): no divert; a queued run hands back. */
static void rtc_no_hook(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	enum svc_rtc_reason reason = SVC_RTC_NR_REASONS;

	KUNIT_EXPECT_FALSE(test, svc_rtc_should_divert(f->xprt));
	KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(f->xprt, &reason, NULL),
			SVC_RTC_THREAD);
	KUNIT_EXPECT_EQ(test, reason, SVC_RTC_FB_NO_HOOK);
	rtc_fixture_done(test, f);
}

/*
 * A declining hook: asked at enqueue and not diverted.  A run already
 * queued when it starts declining (want() changed in between) asks
 * again and hands the transport to a thread.
 */
static void rtc_hook_declines(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	enum svc_rtc_reason reason = SVC_RTC_NR_REASONS;

	KUNIT_ASSERT_EQ(test, svc_rtc_register(f->serv, &rtc_ops), 0);
	KUNIT_EXPECT_FALSE(test, svc_rtc_should_divert(f->xprt));
	KUNIT_EXPECT_EQ(test, rtc_want_calls, 1);
	rtc_want_result = true;
	KUNIT_EXPECT_TRUE(test, svc_rtc_should_divert(f->xprt));
	rtc_want_result = false;
	KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(f->xprt, &reason, NULL),
			SVC_RTC_THREAD);
	KUNIT_EXPECT_EQ(test, reason, SVC_RTC_FB_DECLINED);
	KUNIT_EXPECT_EQ(test, rtc_want_calls, 3);
	/* XPT_BUSY is still held: it passes to the thread with the xprt. */
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_BUSY, &f->xprt->xpt_flags));
	rtc_fixture_done(test, f);
}

/*
 * A wanting hook whose peek finds the socket empty hands back unread.
 * (Only TCP connections get a work item, and svc_tcp_ops peeks, so no
 * real transport reaches SVC_RTC_FB_NO_PEEK.)
 */
static void rtc_hook_wants_empty_hands_back(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	enum svc_rtc_reason reason = SVC_RTC_NR_REASONS;

	KUNIT_ASSERT_EQ(test, svc_rtc_register(f->serv, &rtc_ops), 0);
	rtc_want_result = true;
	KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(f->xprt, &reason, NULL),
			SVC_RTC_THREAD);
	KUNIT_EXPECT_EQ(test, reason, SVC_RTC_FB_EMPTY);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_BUSY, &f->xprt->xpt_flags));
	rtc_fixture_done(test, f);
}

/* Connect, close, handshake and deferred work never reach the hook. */
static void rtc_xprt_state_goes_to_thread(struct kunit *test)
{
	static const int bits[] = { XPT_CONN, XPT_CLOSE, XPT_HANDSHAKE,
				    XPT_DEFERRED };
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	int i;

	KUNIT_ASSERT_EQ(test, svc_rtc_register(f->serv, &rtc_ops), 0);
	for (i = 0; i < ARRAY_SIZE(bits); i++) {
		enum svc_rtc_reason reason = SVC_RTC_NR_REASONS;

		set_bit(bits[i], &f->xprt->xpt_flags);
		KUNIT_EXPECT_FALSE(test, svc_rtc_should_divert(f->xprt));
		KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(f->xprt, &reason, NULL),
				SVC_RTC_THREAD);
		KUNIT_EXPECT_EQ(test, reason, SVC_RTC_FB_XPRT_STATE);
		clear_bit(bits[i], &f->xprt->xpt_flags);
	}
	KUNIT_EXPECT_EQ(test, rtc_want_calls, 0);
	rtc_fixture_done(test, f);
}

/*
 * A closed (dead) transport is neither diverted nor handed on; XPT_BUSY,
 * which svc_xprt_close() took, stays set.
 */
static void rtc_dead_xprt_idle(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	enum svc_rtc_reason reason = SVC_RTC_NR_REASONS;

	KUNIT_ASSERT_EQ(test, svc_rtc_register(f->serv, &rtc_ops), 0);
	rtc_fixture_close(f);
	KUNIT_ASSERT_TRUE(test, test_bit(XPT_DEAD, &f->xprt->xpt_flags));
	KUNIT_ASSERT_TRUE(test, test_bit(XPT_BUSY, &f->xprt->xpt_flags));
	KUNIT_EXPECT_FALSE(test, svc_rtc_should_divert(f->xprt));
	KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(f->xprt, &reason, NULL),
			SVC_RTC_IDLE);
	KUNIT_EXPECT_EQ(test, reason, SVC_RTC_FB_STOPPING);
	KUNIT_EXPECT_EQ(test, rtc_want_calls, 0);
	rtc_fixture_done(test, f);
}

struct rtc_test_send {
	struct svc_rtc_send send;
	int id;
	int *log;
	int *nlog;
	bool *dead_seen;
	bool *locked_seen;
};

static void rtc_test_send_fn(struct svc_xprt *xprt, struct svc_rtc_send *send,
			     bool dead)
{
	struct rtc_test_send *t = container_of(send, struct rtc_test_send, send);

	t->log[(*t->nlog)++] = t->id;
	t->dead_seen[t->id] = dead;
	t->locked_seen[t->id] = mutex_is_locked(&xprt->xpt_mutex);
}

/* More than SVC_RTC_SEND_BUDGET, less than two batches. */
#define RTC_NSENDS (SVC_RTC_SEND_BUDGET + 2)

struct rtc_send_set {
	struct rtc_test_send sends[RTC_NSENDS];
	int log[RTC_NSENDS];
	int nlog;
	bool dead[RTC_NSENDS];
	bool locked[RTC_NSENDS];
};

static void rtc_send_set_init(struct rtc_send_set *set)
{
	int i;

	memset(set, 0, sizeof(*set));
	for (i = 0; i < RTC_NSENDS; i++) {
		set->sends[i].send.fn = rtc_test_send_fn;
		set->sends[i].id = i;
		set->sends[i].log = set->log;
		set->sends[i].nlog = &set->nlog;
		set->sends[i].dead_seen = set->dead;
		set->sends[i].locked_seen = set->locked;
	}
}

/* Replies go out in queue order, at most a budget per xpt_mutex hold. */
static void rtc_send_fifo_budget(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	struct rtc_send_set *set = kunit_kzalloc(test, sizeof(*set), GFP_KERNEL);
	struct svc_rtc_conn *conn;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, set);
	conn = f->xprt->xpt_rtc;
	rtc_send_set_init(set);
	for (i = 0; i < RTC_NSENDS - 1; i++)
		llist_add(&set->sends[i].send.node, &conn->sendq);
	KUNIT_EXPECT_EQ(test, svc_rtc_drain_sends(conn, false),
			SVC_RTC_SEND_BUDGET);
	KUNIT_EXPECT_NOT_NULL(test, conn->pending);
	/* A reply queued now goes out after the ones already taken. */
	llist_add(&set->sends[RTC_NSENDS - 1].send.node, &conn->sendq);
	KUNIT_EXPECT_EQ(test, svc_rtc_drain_sends(conn, false),
			RTC_NSENDS - SVC_RTC_SEND_BUDGET);
	KUNIT_EXPECT_NULL(test, conn->pending);
	KUNIT_EXPECT_EQ(test, set->nlog, RTC_NSENDS);
	for (i = 0; i < RTC_NSENDS; i++) {
		KUNIT_EXPECT_EQ(test, set->log[i], i);
		KUNIT_EXPECT_FALSE(test, set->dead[i]);
		KUNIT_EXPECT_TRUE(test, set->locked[i]);
	}
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&f->xprt->xpt_mutex));
	KUNIT_EXPECT_EQ(test, svc_rtc_drain_sends(conn, false), 0);
	rtc_fixture_done(test, f);
}

/* svc_rtc_queue_send() runs the work item, which sends and drops its refs. */
static void rtc_queue_send_runs_work(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	struct rtc_send_set *set = kunit_kzalloc(test, sizeof(*set), GFP_KERNEL);
	int i;

	KUNIT_ASSERT_NOT_NULL(test, set);
	rtc_send_set_init(set);
	for (i = 0; i < RTC_NSENDS; i++)
		svc_rtc_queue_send(f->xprt, &set->sends[i].send);
	/* Passes over the budget requeue themselves; wait for the last. */
	for (i = 0; i < 2 * RTC_NSENDS && set->nlog < RTC_NSENDS; i++)
		flush_work(&f->xprt->xpt_rtc->work);
	KUNIT_EXPECT_EQ(test, set->nlog, RTC_NSENDS);
	KUNIT_EXPECT_NULL(test, f->xprt->xpt_rtc->pending);
	for (i = 0; i < RTC_NSENDS; i++) {
		KUNIT_EXPECT_EQ(test, set->log[i], i);
		KUNIT_EXPECT_FALSE(test, set->dead[i]);
	}
	/* Only a receive kick records a CPU; a send kick runs where it is. */
	KUNIT_EXPECT_EQ(test, f->xprt->xpt_rtc->cpu, -1);
	rtc_fixture_done(test, f);
}

/*
 * A pass that starts with a full budget on pending and a reply on sendq
 * sends the budget, leaves pending empty and sendq non-empty, and must
 * re-kick itself: the reply on sendq has no other kick coming.
 */
static void rtc_send_refill_past_budget_rekicks(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	struct rtc_send_set *set = kunit_kzalloc(test, sizeof(*set), GFP_KERNEL);
	struct svc_rtc_conn *conn = f->xprt->xpt_rtc;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, set);
	rtc_send_set_init(set);
	for (i = 0; i < SVC_RTC_SEND_BUDGET; i++)
		llist_add(&set->sends[i].send.node, &conn->sendq);
	conn->pending = llist_reverse_order(llist_del_all(&conn->sendq));
	/* One kick: the work runs one pass with 8 pending + 1 on sendq. */
	svc_rtc_queue_send(f->xprt, &set->sends[SVC_RTC_SEND_BUDGET].send);
	for (i = 0; i < 4 && set->nlog < SVC_RTC_SEND_BUDGET + 1; i++)
		flush_work(&conn->work);
	KUNIT_EXPECT_EQ(test, set->nlog, SVC_RTC_SEND_BUDGET + 1);
	KUNIT_EXPECT_NULL(test, conn->pending);
	KUNIT_EXPECT_TRUE(test, llist_empty(&conn->sendq));
	for (i = 0; i < set->nlog; i++) {
		KUNIT_EXPECT_EQ(test, set->log[i], i);
		KUNIT_EXPECT_FALSE(test, set->dead[i]);
	}
	rtc_fixture_done(test, f);
}

/* Work placement: svc_rtc_place(). */

/* First online CPU and the next two online CPUs on its node, or skip. */
static int rtc_place_cpus(struct kunit *test, int cpus[3])
{
	const struct cpumask *node;
	int cpu, n = 0;

	cpus[0] = cpumask_first(cpu_online_mask);
	node = cpumask_of_node(cpu_to_node(cpus[0]));
	for_each_cpu_and(cpu, node, cpu_online_mask)
		if (cpu != cpus[0] && n < 2)
			cpus[++n] = cpu;
	return n;
}

/*
 * On the real topology: placed on the receive node, and kept across
 * softirq receives from any CPU of that node, the home CPU's own
 * included.  Receives mark nothing, so no receive moves it.
 */
static void rtc_place_conn_stable(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	struct svc_rtc_conn *conn = f->xprt->xpt_rtc;
	struct svc_serv *serv = f->serv;
	int cpus[3], target, i;

	if (rtc_place_cpus(test, cpus) < 2) {
		rtc_fixture_done(test, f);
		kunit_skip(test, "needs three online CPUs on one node");
	}
	target = svc_rtc_place(serv, conn, cpus[0], true);
	KUNIT_EXPECT_EQ(test, READ_ONCE(conn->cpu), target);
	KUNIT_EXPECT_EQ(test, cpu_to_node(target), cpu_to_node(cpus[0]));
	for (i = 0; i < 8; i++)
		KUNIT_EXPECT_EQ(test, svc_rtc_place(serv, conn, cpus[i % 3],
						    true), target);
	KUNIT_EXPECT_EQ(test, svc_rtc_place(serv, conn, target, true), target);
	KUNIT_EXPECT_EQ(test, svc_rtc_place(serv, conn, cpus[0], true), target);
	KUNIT_EXPECT_EQ(test, READ_ONCE(conn->cpu), target);
	rtc_fixture_done(test, f);
}

/*
 * Placement by count: a second connection placed from the same receive
 * CPU goes to another CPU of the node while one holds none, and stays
 * there; freeing a connection drops its CPU's count.
 */
static void rtc_place_count_spreads(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	struct rtc_fixture *g = rtc_fixture_new(test, true);
	int cpus[3], a, b;

	if (rtc_place_cpus(test, cpus) < 2) {
		rtc_fixture_done(test, g);
		rtc_fixture_done(test, f);
		kunit_skip(test, "needs three online CPUs on one node");
	}
	a = svc_rtc_place(f->serv, f->xprt->xpt_rtc, cpus[0], true);
	b = svc_rtc_place(g->serv, g->xprt->xpt_rtc, cpus[0], true);
	KUNIT_EXPECT_NE(test, a, b);
	KUNIT_EXPECT_EQ(test, cpu_to_node(a), cpu_to_node(cpus[0]));
	KUNIT_EXPECT_EQ(test, cpu_to_node(b), cpu_to_node(cpus[0]));
	KUNIT_EXPECT_EQ(test, svc_rtc_place(f->serv, f->xprt->xpt_rtc,
					    cpus[1], true), a);
	KUNIT_EXPECT_EQ(test, svc_rtc_place(g->serv, g->xprt->xpt_rtc,
					    cpus[1], true), b);
	rtc_fixture_done(test, g);
	rtc_fixture_done(test, f);

	/* With @b's connection gone, its CPU holds none again. */
	f = rtc_fixture_new(test, true);
	a = svc_rtc_place(f->serv, f->xprt->xpt_rtc, cpus[0], true);
	g = rtc_fixture_new(test, true);
	KUNIT_EXPECT_NE(test, svc_rtc_place(g->serv, g->xprt->xpt_rtc,
					    cpus[0], true), a);
	rtc_fixture_done(test, g);
	rtc_fixture_done(test, f);
}

/*
 * Enqueues from task context (recvfrom, backlog, write space) place a
 * connection not yet placed, on their own node, and leave a placement
 * alone.
 */
static void rtc_place_task_keeps(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	struct svc_rtc_conn *conn = f->xprt->xpt_rtc;
	struct svc_serv *serv = f->serv;
	int cpus[3], target, i;

	if (rtc_place_cpus(test, cpus) < 2) {
		rtc_fixture_done(test, f);
		kunit_skip(test, "needs three online CPUs on one node");
	}
	/* Before any softirq receive: a task-context receive places it. */
	target = svc_rtc_place(serv, conn, cpus[1], false);
	KUNIT_EXPECT_GE(test, target, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(conn->cpu), target);
	KUNIT_EXPECT_EQ(test, cpu_to_node(target), cpu_to_node(cpus[1]));
	KUNIT_EXPECT_EQ(test, svc_rtc_place(serv, conn, cpus[2], false), target);
	rtc_fixture_done(test, f);

	/* Placed by a softirq receive, then task-context receives. */
	f = rtc_fixture_new(test, true);
	conn = f->xprt->xpt_rtc;
	serv = f->serv;
	target = svc_rtc_place(serv, conn, cpus[0], true);
	/* On the work CPU itself and on another CPU. */
	i = cpus[1] == target ? cpus[2] : cpus[1];
	KUNIT_EXPECT_EQ(test, svc_rtc_place(serv, conn, target, false), target);
	KUNIT_EXPECT_EQ(test, svc_rtc_place(serv, conn, i, false), target);
	KUNIT_EXPECT_EQ(test, READ_ONCE(conn->cpu), target);
	/* The next softirq receive keeps the connection placed. */
	KUNIT_EXPECT_EQ(test, svc_rtc_place(serv, conn, cpus[0], true), target);
	rtc_fixture_done(test, f);
}

struct rtc_cpu_send {
	struct svc_rtc_send send;
	int id;
	int cpu;
	int *log;
	int *nlog;
};

static void rtc_cpu_send_fn(struct svc_xprt *xprt, struct svc_rtc_send *send,
			    bool dead)
{
	struct rtc_cpu_send *t = container_of(send, struct rtc_cpu_send, send);

	t->cpu = raw_smp_processor_id();
	t->log[(*t->nlog)++] = t->id;
}

/*
 * Receives alternate between two RX CPUs while replies queue: every reply
 * goes out in queue order from the one work item on the placed CPU.
 */
static void rtc_place_fifo_rx_moves(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	struct svc_rtc_conn *conn = f->xprt->xpt_rtc;
	struct rtc_cpu_send *s;
	int log[RTC_NSENDS], nlog = 0, cpus[3], rx[2], target, i;

	if (rtc_place_cpus(test, cpus) < 2) {
		rtc_fixture_done(test, f);
		kunit_skip(test, "needs three online CPUs on one node");
	}
	s = kunit_kcalloc(test, RTC_NSENDS, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	for (i = 0; i < RTC_NSENDS; i++) {
		s[i].send.fn = rtc_cpu_send_fn;
		s[i].id = i;
		s[i].cpu = -1;
		s[i].log = log;
		s[i].nlog = &nlog;
	}
	rx[0] = cpus[0];
	target = svc_rtc_place(f->serv, conn, rx[0], true);
	rx[1] = cpus[1] == target ? cpus[2] : cpus[1];
	for (i = 0; i < RTC_NSENDS; i++) {
		KUNIT_EXPECT_EQ(test, svc_rtc_place(f->serv, conn, rx[i & 1],
						    true), target);
		svc_rtc_queue_send(f->xprt, &s[i].send);
	}
	for (i = 0; i < 2 * RTC_NSENDS && READ_ONCE(nlog) < RTC_NSENDS; i++)
		flush_work(&conn->work);
	KUNIT_EXPECT_EQ(test, nlog, RTC_NSENDS);
	for (i = 0; i < RTC_NSENDS; i++) {
		KUNIT_EXPECT_EQ(test, log[i], i);
		KUNIT_EXPECT_EQ(test, s[i].cpu, target);
	}
	rtc_fixture_done(test, f);
}

/* Closing releases queued replies unsent and stops later diversion. */
static void rtc_stop_releases_sends(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	struct rtc_send_set *set = kunit_kzalloc(test, sizeof(*set), GFP_KERNEL);
	int i;

	KUNIT_ASSERT_NOT_NULL(test, set);
	KUNIT_ASSERT_EQ(test, svc_rtc_register(f->serv, &rtc_ops), 0);
	rtc_send_set_init(set);
	for (i = 0; i < RTC_NSENDS; i++)
		llist_add(&set->sends[i].send.node, &f->xprt->xpt_rtc->sendq);
	/* svc_delete_xprt(): XPT_DEAD, then svc_rtc_xprt_stop() */
	rtc_fixture_close(f);
	KUNIT_EXPECT_EQ(test, set->nlog, RTC_NSENDS);
	for (i = 0; i < RTC_NSENDS; i++) {
		KUNIT_EXPECT_TRUE(test, set->dead[i]);
		KUNIT_EXPECT_FALSE(test, set->locked[i]);
	}
	KUNIT_EXPECT_TRUE(test, test_bit(SVC_RTC_STOPPING,
					 &f->xprt->xpt_rtc->flags));
	KUNIT_EXPECT_FALSE(test, svc_rtc_should_divert(f->xprt));
	rtc_fixture_done(test, f);
}

/* A send queued after the close is released by its own pass, not sent. */
static void rtc_send_after_stop_released(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	struct rtc_send_set *set = kunit_kzalloc(test, sizeof(*set), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, set);
	rtc_send_set_init(set);
	rtc_fixture_close(f);
	svc_rtc_queue_send(f->xprt, &set->sends[0].send);
	flush_work(&f->xprt->xpt_rtc->work);
	KUNIT_EXPECT_EQ(test, set->nlog, 1);
	KUNIT_EXPECT_TRUE(test, set->dead[0]);
	rtc_fixture_done(test, f);
}

/* Sends reply @send, then the connection starts to stop. */
static void rtc_test_send_stop_fn(struct svc_xprt *xprt,
				  struct svc_rtc_send *send, bool dead)
{
	rtc_test_send_fn(xprt, send, dead);
	set_bit(SVC_RTC_STOPPING, &xprt->xpt_rtc->flags);
}

/*
 * A connection that starts to stop in the middle of a live batch has
 * the rest of its replies released unsent, without xpt_mutex, in order:
 * svc_rtc_xprt_stop() waits for the batch, and each send may wait out
 * the socket's send timeout.
 */
static void rtc_send_stop_mid_batch(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);
	struct rtc_send_set *set = kunit_kzalloc(test, sizeof(*set), GFP_KERNEL);
	struct svc_rtc_conn *conn;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, set);
	conn = f->xprt->xpt_rtc;
	rtc_send_set_init(set);
	set->sends[1].send.fn = rtc_test_send_stop_fn;
	for (i = 0; i < RTC_NSENDS; i++)
		llist_add(&set->sends[i].send.node, &conn->sendq);
	KUNIT_EXPECT_EQ(test, svc_rtc_drain_sends(conn, false), RTC_NSENDS);
	KUNIT_EXPECT_NULL(test, conn->pending);
	KUNIT_EXPECT_EQ(test, set->nlog, RTC_NSENDS);
	for (i = 0; i < RTC_NSENDS; i++) {
		KUNIT_EXPECT_EQ(test, set->log[i], i);
		KUNIT_EXPECT_EQ(test, set->dead[i], i >= 2);
		KUNIT_EXPECT_EQ(test, set->locked[i], i < 2);
	}
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&f->xprt->xpt_mutex));
	rtc_fixture_done(test, f);
}

/*
 * S-0: the rtc drain does not wait on xpt_mutex.  The cases drive one
 * reply through a transport with xpo_send_unlock set, so the drain takes
 * the trylock + SVC_RTC_SEND_WANT path.
 */
struct rtc_s0_send {
	struct svc_rtc_send	send;
	atomic_t		calls;
	bool			locked;
};

static void rtc_s0_send_fn(struct svc_xprt *xprt, struct svc_rtc_send *send,
			   bool dead)
{
	struct rtc_s0_send *s = container_of(send, struct rtc_s0_send, send);

	s->locked = !dead && mutex_is_locked(&xprt->xpt_mutex);
	atomic_inc(&s->calls);
}

static void rtc_s0_flush(struct svc_rtc_conn *conn)
{
	flush_work(&conn->work);
	flush_work(&conn->work_alt);
	flush_work(&conn->work);
}

#if IS_ENABLED(CONFIG_SUNRPC_DEBUG)
static void rtc_s0_stats_begin(struct kunit *test, struct svc_s0_stats *st)
{
	KUNIT_ASSERT_EQ(test, svc_s0_stats_set("1", NULL), 0);
	svc_s0_stats_sum(st);
}

/* Counter deltas since @st: drain_miss, self_clear, recheck_hit */
static void rtc_s0_stats_expect(struct kunit *test,
				const struct svc_s0_stats *st, u64 miss,
				u64 self, u64 recheck)
{
	struct svc_s0_stats now;

	svc_s0_stats_sum(&now);
	KUNIT_EXPECT_EQ(test, now.drain_miss - st->drain_miss, miss);
	KUNIT_EXPECT_EQ(test, now.drain_self_clear - st->drain_self_clear,
			self);
	KUNIT_EXPECT_EQ(test, now.drain_recheck_hit - st->drain_recheck_hit,
			recheck);
	KUNIT_EXPECT_EQ(test, svc_s0_stats_set("0", NULL), 0);
}
#else
struct svc_s0_stats { int unused; };
static void rtc_s0_stats_begin(struct kunit *test, struct svc_s0_stats *st) { }
static void rtc_s0_stats_expect(struct kunit *test,
				const struct svc_s0_stats *st, u64 miss,
				u64 self, u64 recheck) { }
#endif

/* One hook per service; unregister returns with no run outstanding. */
static void rtc_register_once(struct kunit *test)
{
	struct rtc_fixture *f = rtc_fixture_new(test, true);

	KUNIT_EXPECT_EQ(test, svc_rtc_register(f->serv, &rtc_ops), 0);
	KUNIT_EXPECT_EQ(test, svc_rtc_register(f->serv, &rtc_ops), -EBUSY);
	svc_rtc_unregister(f->serv);
	KUNIT_EXPECT_NULL(test, rcu_access_pointer(f->serv->sv_rtc));
	KUNIT_EXPECT_FALSE(test, svc_rtc_should_divert(f->xprt));
	KUNIT_EXPECT_EQ(test, svc_rtc_register(f->serv, &rtc_ops), 0);
	rtc_fixture_done(test, f);
}

/*
 * End-to-end: a real svc_serv with a real TCP connection over loopback
 * (rtc_e2e_new()), and a test program whose procedure RTC_PROC_FAST
 * stands in for NFSv3 READ.  The client sends the same call once for
 * the thread path and once for the fast path; the replies it reads must
 * be byte-identical.  The one stand-in left is RTC_M_REGION's RX-region
 * admission (see rtc_proc_func()).
 */
#define RTC_PROG	0x20000999
#define RTC_VERS	3
#define RTC_PROC_SLOW	1
#define RTC_PROC_FAST	6
#define RTC_REPLY_WORDS	16
#define RTC_REPLY_MAX	512

struct rtc_args {
	u32 offset;
	u32 count;
};

struct rtc_res {
	u32 offset;
	u32 count;
};

/* Calls a case's client sends on one connection, at most */
#define RTC_E2E_MAX_CALLS	128

/*
 * One real connection of rtc_real_open()'s service and its client end.
 * The client sends real calls (rtc_e2e_send()) and reads the replies
 * (rtc_e2e_take_reply()); the calls the server has received are read
 * off its socket (rtc_e2e_recvs()).
 */
struct rtc_e2e {
	struct rtc_real *r;		/* the service's owner */
	struct svc_serv *serv;
	struct svc_xprt *xprt;		/* the accepted connection: a ref held */
	struct socket *client;		/* its client end */
	u32 seq0;			/* the server socket's copied_seq at accept */
	unsigned int ncalls;		/* whole calls the client sent */
	u32 call_end[RTC_E2E_MAX_CALLS];	/* stream offset past each */
	u32 proc;			/* the procedure of the calls sent */
	u32 flavor;			/* their cred flavor */
	int arrive;			/* RTC_A_*: what rtc_e2e_kick() sends */
	unsigned int more;		/* calls a kick sends behind the first */
	unsigned int reply_len[2];
	u8 reply[2][RTC_REPLY_MAX];
	int mode;		/* RTC_M_*: what the proc does on a work item */
	struct svc_rqst *pending;	/* async call awaiting completion */
	int region_held;	/* faked RX-region admissions outstanding */
	bool complete_eagain;	/* ops->complete() returns -EAGAIN */
	bool to_thread;		/* rtc_e2e_ops' want() declines */
};

/* What a kick sends: a call, nothing, half a header, or a cut record. */
enum { RTC_A_CALL, RTC_A_NONE, RTC_A_HDR_PART, RTC_A_REC_PART };

static struct rtc_e2e *rtc_e2e_cur;
/* The connections of the case, found by their transport */
static struct rtc_e2e *rtc_e2e_conns[4];

/* The connection @rqstp's call came on; rtc_e2e_cur for any other. */
static struct rtc_e2e *rtc_e2e_of(struct svc_rqst *rqstp)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(rtc_e2e_conns); i++)
		if (rtc_e2e_conns[i] &&
		    rtc_e2e_conns[i]->xprt == rqstp->rq_xprt)
			return rtc_e2e_conns[i];
	return rtc_e2e_cur;
}

enum { RTC_M_SYNC, RTC_M_MISS, RTC_M_ASYNC, RTC_M_EARLY, RTC_M_REGION };

static __be32 rtc_proc_func(struct svc_rqst *rqstp)
{
	struct rtc_e2e *e = rtc_e2e_of(rqstp);
	struct rtc_args *a = rqstp->rq_argp;
	struct rtc_res *r = rqstp->rq_resp;

	r->offset = a->offset;
	r->count = min_t(u32, a->count, RTC_REPLY_WORDS);
	if (!test_bit(RQ_RTC_TRY, &rqstp->rq_flags))
		return rpc_success;
	switch (e->mode) {
	case RTC_M_REGION:
		/*
		 * The one stand-in left: as if svc_rqst_rx_region_read()
		 * admitted the payload.  A loopback connection never gets an
		 * RX region (the xeu NIC's buffers), so the admission is a
		 * count, given back by rtc_region_unconfine().
		 */
		rqstp->rq_rx_region_tx =
			(struct svc_rx_region_tx *)&e->region_held;
		e->region_held++;
		fallthrough;
	case RTC_M_MISS:
		svc_rtc_miss(rqstp, SVC_RTC_FB_MISS);
		break;
	case RTC_M_ASYNC:
		set_bit(RQ_RTC_ASYNC, &rqstp->rq_flags);
		e->pending = rqstp;
		break;
	case RTC_M_EARLY:
		/* Completion before the submitter returns. */
		set_bit(RQ_RTC_ASYNC, &rqstp->rq_flags);
		e->pending = rqstp;
		svc_rtc_complete(rqstp);
		break;
	}
	return rpc_success;
}

static bool rtc_proc_decode(struct svc_rqst *rqstp, struct xdr_stream *xdr)
{
	struct rtc_args *a = rqstp->rq_argp;

	return !xdr_stream_decode_u32(xdr, &a->offset) &&
	       !xdr_stream_decode_u32(xdr, &a->count);
}

static bool rtc_proc_encode(struct svc_rqst *rqstp, struct xdr_stream *xdr)
{
	struct rtc_res *r = rqstp->rq_resp;
	u32 i;

	if (xdr_stream_encode_u32(xdr, r->count) < 0)
		return false;
	for (i = 0; i < r->count; i++)
		if (xdr_stream_encode_u32(xdr, r->offset * 2654435761u + i) < 0)
			return false;
	return true;
}

static int rtc_dispatch(struct svc_rqst *rqstp)
{
	const struct svc_procedure *proc = rqstp->rq_procinfo;

	if (!proc->pc_decode(rqstp, &rqstp->rq_arg_stream)) {
		*rqstp->rq_accept_statp = rpc_garbage_args;
		return 1;
	}
	*rqstp->rq_accept_statp = proc->pc_func(rqstp);
	if (test_bit(RQ_RTC_ASYNC, &rqstp->rq_flags) ||
	    test_bit(RQ_RTC_MISS, &rqstp->rq_flags))
		return 1;
	if (*rqstp->rq_accept_statp != rpc_success)
		return 1;
	return proc->pc_encode(rqstp, &rqstp->rq_res_stream) ? 1 : 0;
}

#define RTC_PROC_ENT {						\
	.pc_func	= rtc_proc_func,			\
	.pc_decode	= rtc_proc_decode,			\
	.pc_encode	= rtc_proc_encode,			\
	.pc_argsize	= sizeof(struct rtc_args),		\
	.pc_argzero	= sizeof(struct rtc_args),		\
	.pc_ressize	= sizeof(struct rtc_res),		\
	.pc_xdrressize	= RTC_REPLY_WORDS + 8,			\
	.pc_name	= "RTC",				\
}

static const struct svc_procedure rtc_procs[RTC_PROC_FAST + 1] = {
	[0 ... RTC_PROC_FAST] = RTC_PROC_ENT,
};

static const struct svc_version rtc_version = {
	.vs_vers	= RTC_VERS,
	.vs_nproc	= ARRAY_SIZE(rtc_procs),
	.vs_proc	= rtc_procs,
	.vs_xdrsize	= 64,
	.vs_dispatch	= rtc_dispatch,
};

static const struct svc_version *rtc_versions[RTC_VERS + 1] = {
	[RTC_VERS] = &rtc_version,
};

static enum svc_auth_status rtc_authenticate(struct svc_rqst *rqstp)
{
	return SVC_OK;
}

static struct svc_program rtc_program = {
	.pg_prog		= RTC_PROG,
	.pg_lovers		= RTC_VERS,
	.pg_hivers		= RTC_VERS,
	.pg_nvers		= ARRAY_SIZE(rtc_versions),
	.pg_vers		= rtc_versions,
	.pg_name		= "rtctest",
	.pg_class		= "rtctest",
	.pg_authenticate	= rtc_authenticate,
	.pg_init_request	= svc_generic_init_request,
	.pg_rpcbind_set		= svc_generic_rpcbind_set,
};

/*
 * The region test's give-back (rtc_e2e_region_handoff_balanced): the real
 * connection's svc_tcp_ops with only xpo_rx_region_unconfine replaced,
 * so that the faked admission (RTC_M_REGION) is returned to its count
 * and never reaches the real region code.
 */
static void rtc_region_unconfine(struct svc_rqst *rqstp, bool served)
{
	rtc_e2e_of(rqstp)->region_held--;
	rqstp->rq_rx_region_tx = NULL;
}

/* Wanted, but for a case's thread-path call (rtc_e2e_thread_call()). */
static bool rtc_e2e_want(struct svc_xprt *xprt)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(rtc_e2e_conns); i++)
		if (rtc_e2e_conns[i] && rtc_e2e_conns[i]->xprt == xprt)
			return !rtc_e2e_conns[i]->to_thread;
	return true;
}

static bool rtc_e2e_want_call(struct svc_xprt *xprt,
			      const struct svc_call_peek *pk)
{
	return pk->prog == RTC_PROG && pk->vers == RTC_VERS &&
	       pk->proc == RTC_PROC_FAST;
}

static int rtc_e2e_complete(struct svc_rqst *rqstp)
{
	if (rtc_e2e_of(rqstp)->complete_eagain)
		return -EAGAIN;
	return rtc_proc_encode(rqstp, &rqstp->rq_res_stream) ? 1 : 0;
}

static unsigned int rtc_e2e_rqst_frees;

static void rtc_e2e_rqst_free(struct svc_rqst *rqstp)
{
	rtc_e2e_rqst_frees++;
}

static const struct svc_rtc_ops rtc_e2e_ops = {
	.flavor		= RPC_AUTH_NULL,
	.complete	= rtc_e2e_complete,
	.rqst_free	= rtc_e2e_rqst_free,
	.want		= rtc_e2e_want,
	.want_call	= rtc_e2e_want_call,
};

/*
 * The send bound on a real service: svc_create() with a thread running
 * svc_recv(), a TCP listener on loopback, and a client whose connection
 * that thread accepts, so that svc_handle_xprt() gives it its work item.
 * Calls and replies cross real TCP: the bound reads the real socket's send
 * queue, svc_tcp_has_wspace() its SOCK_NOSPACE, and the receive held back
 * is resumed by TCP's own write-space callback, svc_write_space().  The
 * version is hidden, so that neither start nor teardown asks rpcbind.
 */
static const struct svc_version rtc_real_version = {
	.vs_vers	= RTC_VERS,
	.vs_nproc	= ARRAY_SIZE(rtc_procs),
	.vs_proc	= rtc_procs,
	.vs_xdrsize	= 64,
	.vs_dispatch	= rtc_dispatch,
	.vs_hidden	= true,
};

static const struct svc_version *rtc_real_versions[RTC_VERS + 1] = {
	[RTC_VERS] = &rtc_real_version,
};

static struct svc_program rtc_real_program = {
	.pg_prog		= RTC_PROG,
	.pg_lovers		= RTC_VERS,
	.pg_hivers		= RTC_VERS,
	.pg_nvers		= ARRAY_SIZE(rtc_real_versions),
	.pg_vers		= rtc_real_versions,
	.pg_name		= "rtctest",
	.pg_class		= "rtctest",
	.pg_authenticate	= rtc_authenticate,
	.pg_init_request	= svc_generic_init_request,
	/* the listener's teardown unregisters; the version is hidden */
	.pg_rpcbind_set		= svc_generic_rpcbind_set,
};

/* Calls each test pipelines: more replies than the client's window holds. */
#define RTC_REAL_CALLS		128
#define RTC_REAL_COUNT		12
/* A call: record marker, then xid, CALL, 2, prog, vers, proc, two NULL auths, args. */
#define RTC_REAL_CALL_WORDS	13
/* A reply: marker, xid, REPLY, accepted, NULL verifier, success, count, words. */
#define RTC_REAL_REPLY_WORDS	(8 + RTC_REAL_COUNT)
/*
 * With the bound at one byte each reply waits for the client's ACK, which
 * a delayed ACK holds back up to TCP_DELACK_MAX (200 ms): the waits are
 * long, and a hold is only a hold once no run comes for longer than that.
 */
#define RTC_REAL_WAIT_MS	20000
#define RTC_REAL_STILL_MS	500

struct rtc_real {
	struct svc_serv *serv;
	struct socket *client;		/* e's */
	struct socket *client2;		/* e2's, when opened with two */
	unsigned int send_max_saved;
	struct rtc_e2e e, e2;	/* rtc_e2e_cur: the procedure's mode */
};

/* The server end of a connection: its svc_sock's socket. */
static struct sock *rtc_e2e_sk(struct rtc_e2e *e)
{
	return container_of(e->xprt, struct svc_sock, sk_xprt)->sk_sk;
}

/* @e as the connection @xprt of @r's service, its client end @client. */
static void rtc_e2e_bind(struct rtc_e2e *e, struct rtc_real *r,
			 struct socket *client, struct svc_xprt *xprt)
{
	e->r = r;
	e->serv = r->serv;
	e->client = client;
	e->xprt = xprt;
	e->seq0 = READ_ONCE(tcp_sk(rtc_e2e_sk(e))->copied_seq);
}

/* nfsd()'s loop: receive and process until told to stop. */
static int rtc_real_thread(void *data)
{
	struct svc_rqst *rqstp = data;

	svc_thread_init_status(rqstp, 0);
	while (!svc_thread_should_stop(rqstp))
		svc_recv(rqstp, 0);
	svc_exit_thread(rqstp);
	return 0;
}

/* nfsd_destroy_serv()'s order, after the threads are stopped. */
static void rtc_real_free(void *data)
{
	struct rtc_real *r = data;

	svc_rtc_kunit_send_max(r->send_max_saved);
	svc_set_num_threads(r->serv, 0, 0);
	if (r->client2)
		sock_release(r->client2);
	if (r->client)
		sock_release(r->client);
	svc_xprt_destroy_all(r->serv, &init_net, false);
	if (rcu_access_pointer(r->serv->sv_rtc))
		svc_rtc_unregister(r->serv);
	svc_destroy(&r->serv);
}

/*
 * The newest accepted connection; NULL until the thread has accepted
 * one.  Once rtc_real_open_n() returns, the first is r->e.xprt.
 */
static struct svc_xprt *rtc_real_conn(struct rtc_real *r)
{
	struct svc_xprt *xprt;

	spin_lock_bh(&r->serv->sv_lock);
	xprt = list_first_entry_or_null(&r->serv->sv_tempsocks,
					struct svc_xprt, xpt_list);
	spin_unlock_bh(&r->serv->sv_lock);
	return xprt;
}

static void rtc_real_lo_down(void *dev)
{
	rtnl_lock();
	dev_close(dev);
	rtnl_unlock();
}

/* A built-in KUnit run starts before anything brings up lo. */
static void rtc_real_lo_up(struct kunit *test)
{
	struct net_device *lo = init_net.loopback_dev;
	int err;

	if (netif_running(lo))
		return;
	rtnl_lock();
	err = dev_open(lo, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtc_real_lo_down,
							lo), 0);
}

/*
 * A real service with one thread, its TCP listener on 127.0.0.1, and one
 * accepted connection from r->client.  @ops: the hook registered before
 * the listener, as nfsd_create_serv() does, so that the connection gets a
 * work item at accept; NULL for none.  @small_window: the client's
 * receive buffer at its smallest, so that replies fill the window.
 * @keep_thread: false to stop the thread once it accepted the
 * connection, which then sees only what the case drives.
 */
static struct rtc_real *rtc_real_open_n(struct kunit *test,
					const struct svc_rtc_ops *ops,
					bool small_window, bool keep_thread,
					unsigned int nconns)
{
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	struct rtc_real *r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	unsigned long deadline;
	int port, ret;

	KUNIT_ASSERT_NOT_NULL(test, r);
	/* Before the service binds 127.0.0.1; closed after it is gone. */
	rtc_real_lo_up(test);
	rtc_e2e_cur = &r->e;
	r->e.mode = RTC_M_SYNC;
	r->serv = svc_create(&rtc_real_program, 65536, rtc_real_thread);
	KUNIT_ASSERT_NOT_NULL(test, r->serv);
	r->send_max_saved = svc_rtc_kunit_send_max(0);
	ret = kunit_add_action_or_reset(test, rtc_real_free, r);
	KUNIT_ASSERT_EQ(test, ret, 0);
	/* As nfsd_create_serv(): the hook before any listener. */
	if (ops)
		KUNIT_ASSERT_EQ(test, svc_rtc_register(r->serv, ops), 0);
	port = svc_xprt_create_from_sa(r->serv, "tcp", &init_net,
				       (struct sockaddr *)&addr,
				       SVC_SOCK_ANONYMOUS, current_cred());
	KUNIT_ASSERT_GT(test, port, 0);
	addr.sin_port = htons(port);
	KUNIT_ASSERT_EQ(test, svc_set_num_threads(r->serv, 0, 1), 0);

	ret = sock_create_kern(&init_net, AF_INET, SOCK_STREAM, IPPROTO_TCP,
			       &r->client);
	KUNIT_ASSERT_EQ(test, ret, 0);
	/* The smallest window: the replies fill it and stay in the send queue. */
	if (small_window)
		sock_set_rcvbuf(r->client->sk, 0);
	ret = kernel_connect(r->client, (struct sockaddr_unsized *)&addr,
			     sizeof(addr), 0);
	KUNIT_ASSERT_EQ(test, ret, 0);
	deadline = jiffies + msecs_to_jiffies(RTC_REAL_WAIT_MS);
	while (!rtc_real_conn(r) && time_before(jiffies, deadline))
		msleep(1);
	KUNIT_ASSERT_NOT_NULL(test, rtc_real_conn(r));
	if (ops)
		KUNIT_ASSERT_NOT_NULL(test, rtc_real_conn(r)->xpt_rtc);
	else
		KUNIT_ASSERT_NULL(test, rtc_real_conn(r)->xpt_rtc);
	rtc_e2e_bind(&r->e, r, r->client, rtc_real_conn(r));
	if (nconns > 1) {
		ret = sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
				       IPPROTO_TCP, &r->client2);
		KUNIT_ASSERT_EQ(test, ret, 0);
		ret = kernel_connect(r->client2,
				     (struct sockaddr_unsized *)&addr,
				     sizeof(addr), 0);
		KUNIT_ASSERT_EQ(test, ret, 0);
		/* The newest connection is first on sv_tempsocks. */
		while (rtc_real_conn(r) == r->e.xprt &&
		       time_before(jiffies, deadline))
			msleep(1);
		KUNIT_ASSERT_PTR_NE(test, rtc_real_conn(r), r->e.xprt);
		rtc_e2e_bind(&r->e2, r, r->client2, rtc_real_conn(r));
	}
	/* It exits after the accept's svc_xprt_received(). */
	if (!keep_thread)
		KUNIT_ASSERT_EQ(test, svc_set_num_threads(r->serv, 0, 0), 0);
	return r;
}

static struct rtc_real *rtc_real_open(struct kunit *test,
				      const struct svc_rtc_ops *ops,
				      bool small_window, bool keep_thread)
{
	return rtc_real_open_n(test, ops, small_window, keep_thread, 1);
}

static struct rtc_real *rtc_real_new(struct kunit *test)
{
	return rtc_real_open(test, &rtc_e2e_ops, true, true);
}

static void rtc_e2e_quiesce(struct kunit *test, struct svc_serv *serv);

static struct rtc_fixture *rtc_fixture_new(struct kunit *test, bool attach)
{
	struct rtc_fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, f);
	/* rtc_ops declines: the accept's enqueue neither diverts nor places. */
	rtc_want_result = false;
	f->r = rtc_real_open(test, attach ? &rtc_ops : NULL, false, false);
	f->serv = f->r->serv;
	f->xprt = rtc_real_conn(f->r);
	svc_xprt_get(f->xprt);
	/* The accept's pass over the empty socket, run out with the hook on. */
	rtc_e2e_quiesce(test, f->serv);
	if (attach)
		svc_rtc_unregister(f->serv);
	/* As svc_xprt_enqueue() leaves it to a work item or a thread. */
	KUNIT_ASSERT_FALSE(test, test_and_set_bit(XPT_BUSY,
						  &f->xprt->xpt_flags));
	set_bit(XPT_DATA, &f->xprt->xpt_flags);
	rtc_want_calls = 0;
	return f;
}

/*
 * Close the connection as svc_xprt_close() does with no thread to hand it
 * to: svc_delete_xprt() marks it XPT_DEAD, stops its work item (releasing
 * queued replies unsent) and closes the socket.  XPT_BUSY, given back
 * first, is taken by the close and stays set.  The fixture's reference
 * keeps the transport and its work item until rtc_fixture_done().
 */
static void rtc_fixture_close(struct rtc_fixture *f)
{
	struct svc_xprt *xprt = f->xprt;

	if (test_bit(XPT_DEAD, &xprt->xpt_flags))
		return;
	clear_bit(XPT_DATA, &xprt->xpt_flags);
	if (test_bit(XPT_BUSY, &xprt->xpt_flags))
		svc_xprt_received(xprt);
	svc_xprt_close(xprt);
}

/*
 * Nothing left queued or running; the connection closed and freed, its
 * work item with it, while the service is up; then the service goes.
 */
static void rtc_fixture_done(struct kunit *test, struct rtc_fixture *f)
{
	struct svc_xprt *xprt = f->xprt;
	struct svc_rtc_conn *conn = xprt->xpt_rtc;
	struct svc_xprt *x;

	if (rcu_access_pointer(f->serv->sv_rtc))
		svc_rtc_unregister(f->serv);
	if (conn) {
		flush_work(&conn->work);
		flush_work(&conn->work_alt);
		flush_work(&conn->work);
		KUNIT_EXPECT_NULL(test, conn->pending);
		KUNIT_EXPECT_TRUE(test, llist_empty(&conn->sendq));
	}
	KUNIT_EXPECT_EQ(test, rtc_active(f->serv), 0);
	/* Handed to a thread queue that no thread serves: take it back. */
	while ((x = lwq_dequeue(&f->serv->sv_pools[0].sp_xprts,
				struct svc_xprt, xpt_ready)))
		KUNIT_EXPECT_PTR_EQ(test, x, xprt);
	rtc_fixture_close(f);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DEAD, &xprt->xpt_flags));
	/* Off the service's list: the fixture's is the last reference. */
	KUNIT_EXPECT_EQ(test, kref_read(&xprt->xpt_ref), 1);
	svc_xprt_put(xprt);
	kunit_release_action(test, rtc_real_free, f->r);
}


/* Track @e by its transport, so that the procedure finds its mode. */
static void rtc_e2e_track(struct kunit *test, struct rtc_e2e *e)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(rtc_e2e_conns); i++)
		if (!rtc_e2e_conns[i]) {
			rtc_e2e_conns[i] = e;
			return;
		}
	KUNIT_FAIL(test, "more connections than rtc_e2e_conns holds");
}

static void rtc_e2e_untrack(struct rtc_e2e *e)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(rtc_e2e_conns); i++)
		if (rtc_e2e_conns[i] == e)
			rtc_e2e_conns[i] = NULL;
}

static void rtc_e2e_serve_xprt(struct kunit *test, struct svc_serv *serv,
			       struct svc_xprt *xprt);

/*
 * The accept set XPT_DATA: its pass (on the work item, or a thread
 * queue the stopped thread left) is run out here, so that a case starts
 * with the connection idle and nothing queued.
 */
static void rtc_e2e_quiesce(struct kunit *test, struct svc_serv *serv)
{
	struct svc_xprt *x;
	unsigned int i;

	for (i = 0; i < 8; i++) {
		drain_workqueue(serv->sv_rtc_wq);
		x = lwq_dequeue(&serv->sv_pools[0].sp_xprts, struct svc_xprt,
				xpt_ready);
		if (!x)
			return;
		rtc_e2e_serve_xprt(test, serv, x);
	}
	KUNIT_FAIL(test, "the accepted connection does not go idle");
}

static void rtc_e2e_setup(struct kunit *test, struct rtc_e2e *e, u32 proc)
{
	e->proc = proc;
	e->flavor = RPC_AUTH_NULL;
	e->mode = RTC_M_SYNC;
	svc_xprt_get(e->xprt);
	rtc_e2e_track(test, e);
}

/*
 * A real service with rtc_e2e_ops registered before its listener and its
 * thread stopped once it accepted the client's connection, as nfsd's
 * threads would be busy elsewhere: the case serves the thread path
 * itself (rtc_e2e_thread_serve()).  The rqst pool is sized by hand.
 */
static struct rtc_e2e *rtc_e2e_new(struct kunit *test, u32 proc)
{
	struct rtc_real *r = rtc_real_open_n(test, &rtc_e2e_ops, false, false,
					     1);

	rtc_e2e_setup(test, &r->e, proc);
	rtc_e2e_cur = &r->e;
	KUNIT_ASSERT_EQ(test, svc_rtc_pool_set(r->serv, 2), 0);
	rtc_e2e_quiesce(test, r->serv);
	KUNIT_ASSERT_FALSE(test, test_bit(XPT_BUSY, &r->e.xprt->xpt_flags));
	return &r->e;
}

/* rtc_e2e_new() with a second connection on the service, in *@e2. */
static struct rtc_e2e *rtc_e2e_new2(struct kunit *test, u32 proc,
				    struct rtc_e2e **e2)
{
	struct rtc_real *r = rtc_real_open_n(test, &rtc_e2e_ops, false, false,
					     2);

	rtc_e2e_setup(test, &r->e, proc);
	rtc_e2e_setup(test, &r->e2, proc);
	rtc_e2e_cur = &r->e;
	KUNIT_ASSERT_EQ(test, svc_rtc_pool_set(r->serv, 2), 0);
	rtc_e2e_quiesce(test, r->serv);
	KUNIT_ASSERT_FALSE(test, test_bit(XPT_BUSY, &r->e.xprt->xpt_flags));
	KUNIT_ASSERT_FALSE(test, test_bit(XPT_BUSY, &r->e2.xprt->xpt_flags));
	*e2 = &r->e2;
	return &r->e;
}

/* A call's words, record marker first: AUTH_NULL or AUTH_UNIX, args 7, 12. */
static unsigned int rtc_e2e_call(__be32 *p, u32 proc, u32 flavor)
{
	unsigned int n = 1, i;

	p[n++] = cpu_to_be32(0x1234abcd);
	p[n++] = cpu_to_be32(RPC_CALL);
	p[n++] = cpu_to_be32(RPC_VERSION);
	p[n++] = cpu_to_be32(RTC_PROG);
	p[n++] = cpu_to_be32(RTC_VERS);
	p[n++] = cpu_to_be32(proc);
	p[n++] = cpu_to_be32(flavor);
	if (flavor == RPC_AUTH_UNIX) {
		/* stamp, empty machine name, uid, gid, no gids */
		p[n++] = cpu_to_be32(5 * 4);
		for (i = 0; i < 5; i++)
			p[n++] = 0;
	} else {
		p[n++] = 0;
	}
	p[n++] = cpu_to_be32(RPC_AUTH_NULL);
	p[n++] = 0;
	p[n++] = cpu_to_be32(7);
	p[n++] = cpu_to_be32(12);
	p[0] = cpu_to_be32(RPC_LAST_STREAM_FRAGMENT | (n - 1) * 4);
	return n;
}

#define RTC_E2E_CALL_MAX_WORDS	18

/*
 * Wait until the server's socket has taken in everything up to @end and
 * its data_ready has run for it.  Loopback delivers in the sender's
 * softirq under the socket's spinlock, or from the backlog in the lock
 * owner's release_sock(): lock_sock() waits out both.
 */
static void rtc_e2e_arrived(struct kunit *test, struct rtc_e2e *e, u32 end)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(RTC_REAL_WAIT_MS);
	struct sock *sk = rtc_e2e_sk(e);

	while ((s32)(READ_ONCE(tcp_sk(sk)->rcv_nxt) - end) < 0 &&
	       time_before(jiffies, deadline))
		msleep(1);
	KUNIT_ASSERT_GE(test, (s32)(READ_ONCE(tcp_sk(sk)->rcv_nxt) - end), 0);
	lock_sock(sk);
	release_sock(sk);
}

/*
 * The client sends @n calls of e->proc and e->flavor, the last cut to
 * its first @cut bytes when @cut is not 0; returns once the server's
 * data_ready has run for them (which enqueues the transport, as a
 * receive does).  A cut call is not counted as sent.
 */
static void rtc_e2e_send(struct kunit *test, struct rtc_e2e *e,
			 unsigned int n, size_t cut)
{
	__be32 *buf = kunit_kcalloc(test, n * RTC_E2E_CALL_MAX_WORDS,
				    sizeof(*buf), GFP_KERNEL);
	struct sock *sk = rtc_e2e_sk(e);
	struct msghdr msg = { };
	struct kvec iov;
	unsigned int i, w = 0;
	size_t len;
	u32 start;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_LE(test, e->ncalls + n, RTC_E2E_MAX_CALLS);
	start = READ_ONCE(tcp_sk(sk)->rcv_nxt);
	for (i = 0; i < n; i++) {
		w += rtc_e2e_call(buf + w, e->proc, e->flavor);
		if (i < n - 1 || !cut)
			e->call_end[e->ncalls++] = start - e->seq0 + w * 4;
	}
	len = w * 4;
	if (cut)
		len -= rtc_e2e_call(buf, e->proc, e->flavor) * 4 - cut;
	iov.iov_base = buf;
	iov.iov_len = len;
	KUNIT_ASSERT_EQ(test, kernel_sendmsg(e->client, &msg, &iov, 1, len),
			(int)len);
	rtc_e2e_arrived(test, e, start + len);
}

/* Whole calls the server has read off the connection. */
static unsigned int rtc_e2e_recvs(struct rtc_e2e *e)
{
	u32 got = READ_ONCE(tcp_sk(rtc_e2e_sk(e))->copied_seq) - e->seq0;
	unsigned int i, n = 0;

	for (i = 0; i < e->ncalls; i++)
		n += e->call_end[i] <= got;
	return n;
}

/* Bytes the client sent that the server has not read. */
static u32 rtc_e2e_unread(struct rtc_e2e *e)
{
	struct tcp_sock *tp = tcp_sk(rtc_e2e_sk(e));

	return READ_ONCE(tp->rcv_nxt) - READ_ONCE(tp->copied_seq);
}

/* Read exactly @len bytes on the client, waiting up to @ms; bytes read. */
static size_t rtc_e2e_client_read(struct rtc_e2e *e, void *buf, size_t len,
				  unsigned int ms)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(ms);
	size_t got = 0;

	while (got < len && time_before(jiffies, deadline)) {
		struct msghdr msg = { .msg_flags = MSG_DONTWAIT };
		struct kvec iov = {
			.iov_base = (u8 *)buf + got,
			.iov_len = len - got,
		};
		int ret = kernel_recvmsg(e->client, &msg, &iov, 1, iov.iov_len,
					 MSG_DONTWAIT);

		if (ret > 0)
			got += ret;
		else if (ret == -EAGAIN)
			msleep(1);
		else
			break;
	}
	return got;
}

/* The client reads the next reply record into reply[@i], marker off. */
static void rtc_e2e_take_reply(struct kunit *test, struct rtc_e2e *e,
			       unsigned int i)
{
	__be32 marker;
	u32 len;

	e->reply_len[i] = 0;
	KUNIT_ASSERT_EQ(test, rtc_e2e_client_read(e, &marker, sizeof(marker),
						  RTC_REAL_WAIT_MS),
			sizeof(marker));
	len = be32_to_cpu(marker) & RPC_FRAGMENT_SIZE_MASK;
	KUNIT_ASSERT_TRUE(test, be32_to_cpu(marker) & RPC_LAST_STREAM_FRAGMENT);
	KUNIT_ASSERT_LE(test, len, RTC_REPLY_MAX);
	KUNIT_ASSERT_EQ(test, rtc_e2e_client_read(e, e->reply[i], len,
						  RTC_REAL_WAIT_MS), len);
	e->reply_len[i] = len;
}

/* No reply byte has reached the client (or the connection is closed). */
static void rtc_e2e_expect_no_reply(struct kunit *test, struct rtc_e2e *e)
{
	struct msghdr msg = { .msg_flags = MSG_DONTWAIT | MSG_PEEK };
	struct kvec iov;
	u8 byte;
	int ret;

	iov.iov_base = &byte;
	iov.iov_len = 1;
	ret = kernel_recvmsg(e->client, &msg, &iov, 1, 1,
			     MSG_DONTWAIT | MSG_PEEK);
	KUNIT_EXPECT_LE(test, ret, 0);
}

/* Serve @xprt (XPT_BUSY held) as a thread would: receive, run, reply. */
static void rtc_e2e_serve_xprt(struct kunit *test, struct svc_serv *serv,
			       struct svc_xprt *xprt)
{
	struct svc_rqst *rqstp;

	rqstp = svc_rqst_alloc(serv, &serv->sv_pools[0], NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, rqstp);
	KUNIT_EXPECT_TRUE(test, svc_rtc_thread_serve(rqstp, xprt));
	svc_rqst_free(rqstp);
}

/* Serve the transport (XPT_BUSY held) on the thread path. */
static void rtc_e2e_thread_serve(struct kunit *test, struct rtc_e2e *e)
{
	rtc_e2e_serve_xprt(test, e->serv, e->xprt);
}

/*
 * Close the connection as svc_xprt_close() does: at once when no one
 * holds XPT_BUSY (svc_delete_xprt(): XPT_DEAD, the work item stopped,
 * the socket closed), else by the holder.  A thread queue that holds it
 * is served here, as a thread would: svc_handle_xprt() sees XPT_CLOSE.
 */
static void rtc_e2e_close(struct kunit *test, struct rtc_e2e *e)
{
	struct svc_xprt *x;

	svc_xprt_close(e->xprt);
	drain_workqueue(e->serv->sv_rtc_wq);
	while ((x = lwq_dequeue(&e->serv->sv_pools[0].sp_xprts,
				struct svc_xprt, xpt_ready)))
		rtc_e2e_serve_xprt(test, e->serv, x);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DEAD, &e->xprt->xpt_flags));
}

/* After the close: the case's reference is the last; free the transport. */
static void rtc_e2e_put(struct kunit *test, struct rtc_e2e *e)
{
	KUNIT_EXPECT_EQ(test, kref_read(&e->xprt->xpt_ref), 1);
	svc_xprt_put(e->xprt);
	rtc_e2e_untrack(e);
}

static void rtc_e2e_end(struct kunit *test, struct rtc_e2e *e)
{
	if (rtc_e2e_cur == e)
		rtc_e2e_cur = NULL;
	kunit_release_action(test, rtc_real_free, e->r);
}

/*
 * Every pool rqst back (none pins the closed connection), the hook gone
 * and the transport freed, then the service.
 */
static void rtc_e2e_done(struct kunit *test, struct rtc_e2e *e)
{
	rtc_e2e_close(test, e);
	drain_workqueue(e->serv->sv_rtc_wq);
	KUNIT_EXPECT_EQ(test, rtc_active(e->serv), 0);
	if (rcu_access_pointer(e->serv->sv_rtc))
		svc_rtc_unregister(e->serv);
	rtc_e2e_put(test, e);
	rtc_e2e_end(test, e);
}

/* rtc_e2e_done() for a service with a second connection @e2. */
static void rtc_e2e_done2(struct kunit *test, struct rtc_e2e *e,
			  struct rtc_e2e *e2)
{
	rtc_e2e_close(test, e2);
	rtc_e2e_close(test, e);
	drain_workqueue(e->serv->sv_rtc_wq);
	KUNIT_EXPECT_EQ(test, rtc_active(e->serv), 0);
	if (rcu_access_pointer(e->serv->sv_rtc))
		svc_rtc_unregister(e->serv);
	rtc_e2e_put(test, e2);
	rtc_e2e_put(test, e);
	rtc_e2e_end(test, e);
}

/*
 * A call served on the thread path: the hook declines it at its
 * data_ready's enqueue, so it goes to a thread queue, and a thread
 * (this case) takes the transport off the queue and serves it.
 */
static void rtc_e2e_thread_call(struct kunit *test, struct rtc_e2e *e)
{
	struct svc_xprt *x;

	e->to_thread = true;
	rtc_e2e_send(test, e, 1, 0);
	drain_workqueue(e->serv->sv_rtc_wq);
	e->to_thread = false;
	x = lwq_dequeue(&e->serv->sv_pools[0].sp_xprts, struct svc_xprt,
			xpt_ready);
	KUNIT_ASSERT_PTR_EQ(test, x, e->xprt);
	rtc_e2e_thread_serve(test, e);
}

/* Thread-path reference reply into reply[0]. */
static void rtc_e2e_ref(struct kunit *test, struct rtc_e2e *e)
{
	rtc_e2e_thread_call(test, e);
	rtc_e2e_take_reply(test, e, 0);
	KUNIT_EXPECT_GT(test, e->reply_len[0], 0);
}

/*
 * A receive kick on the work item: the client sends what e->arrive says,
 * whose data_ready enqueues the transport; with nothing to send, a
 * wakeup with the socket as it is.  Returns with every pass run.
 */
static void rtc_e2e_kick(struct kunit *test, struct rtc_e2e *e,
			 struct svc_rtc_stats *a, struct svc_rtc_stats *b)
{
	svc_rtc_stats_sum(a);
	switch (e->arrive) {
	case RTC_A_CALL:
		rtc_e2e_send(test, e, 1 + e->more, 0);
		break;
	case RTC_A_HDR_PART:
		/* the marker and the xid of the header's eight words */
		rtc_e2e_send(test, e, 1, 2 * 4);
		break;
	case RTC_A_REC_PART:
		/* the whole header, but not the whole record */
		rtc_e2e_send(test, e, 1, 10 * 4);
		break;
	default:
		set_bit(XPT_DATA, &e->xprt->xpt_flags);
		svc_xprt_enqueue(e->xprt);
	}
	drain_workqueue(e->serv->sv_rtc_wq);
	svc_rtc_stats_sum(b);
}

#define RTC_FB(a, b, r)	((b).fallback[r] - (a).fallback[r])

/* The next reply the client reads is the thread path's, byte for byte. */
static void rtc_e2e_expect_identical(struct kunit *test, struct rtc_e2e *e)
{
	rtc_e2e_take_reply(test, e, 1);
	KUNIT_EXPECT_EQ(test, e->reply_len[0], e->reply_len[1]);
	KUNIT_EXPECT_EQ(test, memcmp(e->reply[0], e->reply[1], e->reply_len[0]), 0);
}

/* The transport went to a thread queue with nothing received. */
static void rtc_e2e_expect_thread_unreceived(struct kunit *test,
					     struct rtc_e2e *e)
{
	struct svc_xprt *x;

	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_BUSY, &e->xprt->xpt_flags));
	x = lwq_dequeue(&e->serv->sv_pools[0].sp_xprts, struct svc_xprt,
			xpt_ready);
	KUNIT_EXPECT_PTR_EQ(test, x, e->xprt);
	rtc_e2e_thread_serve(test, e);
	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), 1);
}

/* The fast path's READ reply is the thread path's reply, byte for byte. */
static void rtc_e2e_read_reply_identical(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;

	rtc_e2e_thread_call(test, e);
	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), 1);
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_BUSY, &e->xprt->xpt_flags));
	rtc_e2e_take_reply(test, e, 0);

	rtc_e2e_kick(test, e, &a, &b);
	rtc_e2e_take_reply(test, e, 1);

	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), 2);
	KUNIT_EXPECT_EQ(test, b.read_offered - a.read_offered, 1);
	KUNIT_EXPECT_EQ(test, b.fast_completed - a.fast_completed, 1);
	KUNIT_EXPECT_GT(test, e->reply_len[0], 4 * (RTC_REPLY_WORDS / 2));
	KUNIT_EXPECT_EQ(test, e->reply_len[0], e->reply_len[1]);
	KUNIT_EXPECT_EQ(test, memcmp(e->reply[0], e->reply[1], e->reply_len[0]), 0);
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_BUSY, &e->xprt->xpt_flags));
	rtc_e2e_done(test, e);
}

/* A call the hook does not serve reaches a thread queue unreceived. */
static void rtc_e2e_other_call_to_thread(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_SLOW);
	struct svc_rtc_stats a, b;
	struct svc_xprt *x;

	rtc_e2e_kick(test, e, &a, &b);

	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), 0);
	KUNIT_EXPECT_EQ(test, b.fallback[SVC_RTC_FB_NOT_FAST] -
			      a.fallback[SVC_RTC_FB_NOT_FAST], 1);
	KUNIT_EXPECT_EQ(test, b.read_offered - a.read_offered, 0);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_BUSY, &e->xprt->xpt_flags));
	x = lwq_dequeue(&e->serv->sv_pools[0].sp_xprts, struct svc_xprt,
			xpt_ready);
	KUNIT_EXPECT_PTR_EQ(test, x, e->xprt);

	/* The thread's receive is the only one. */
	rtc_e2e_thread_serve(test, e);
	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), 1);
	rtc_e2e_take_reply(test, e, 0);
	KUNIT_EXPECT_GT(test, e->reply_len[0], 0);
	rtc_e2e_done(test, e);
}

/* A non-AUTH_NULL (here: AUTH_UNIX) call is peeked and left for a thread. */
static void rtc_e2e_auth_to_thread(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;

	e->flavor = RPC_AUTH_UNIX;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_AUTH), 1);
	KUNIT_EXPECT_EQ(test, b.read_offered - a.read_offered, 1);
	rtc_e2e_expect_thread_unreceived(test, e);
	rtc_e2e_done(test, e);
}

/*
 * An empty socket (a wakeup with nothing sent) and a short header (half
 * of it sent) are counted as the reasons they are.
 */
static void rtc_e2e_peek_reason(struct kunit *test, int arrive,
				unsigned int hit,
				unsigned int other)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;

	e->arrive = arrive;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, hit), 1);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, other), 0);
	rtc_e2e_done(test, e);
}

static void rtc_e2e_empty_vs_partial(struct kunit *test)
{
	rtc_e2e_peek_reason(test, RTC_A_NONE, SVC_RTC_FB_EMPTY,
			    SVC_RTC_FB_PARTIAL);
}

static void rtc_e2e_partial_header(struct kunit *test)
{
	rtc_e2e_peek_reason(test, RTC_A_HDR_PART, SVC_RTC_FB_PARTIAL,
			    SVC_RTC_FB_EMPTY);
}

/* No free pool rqst: the call is left for a thread, unreceived. */
static void rtc_e2e_pool_empty(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;

	KUNIT_ASSERT_EQ(test, svc_rtc_pool_set(e->serv, 0), 0);
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_POOL_EMPTY), 1);
	rtc_e2e_expect_thread_unreceived(test, e);
	rtc_e2e_done(test, e);
}

/*
 * S-0 cap (M2), on the real connection: its holders release xpt_mutex
 * through svc_tcp_xpo_send_unlock(), unlock then a full barrier then the
 * WANT test (svc_tcp_mutex_release()).  A call to RTC_PROC_SLOW is the
 * thread fallback's: the peek reads it and the hook does not want it, so
 * it stays unread at the head of the stream for every later peek.
 */
/* Neither of @conn's work items is queued: no pass is left to run. */
static bool rtc_s0_idle(struct svc_rtc_conn *conn)
{
	return !work_pending(&conn->work) && !work_pending(&conn->work_alt);
}

/*
 * One receive kick, a call of e->proc sent (@send) or the socket as it is;
 * true if the pass handed the transport to a thread.
 */
static bool rtc_s0_recv_kick(struct kunit *test, struct rtc_e2e *e,
			     bool send)
{
	struct svc_xprt *x;

	if (send) {
		rtc_e2e_send(test, e, 1, 0);
	} else {
		set_bit(XPT_DATA, &e->xprt->xpt_flags);
		svc_xprt_enqueue(e->xprt);
	}
	rtc_s0_flush(e->xprt->xpt_rtc);
	x = lwq_dequeue(&e->serv->sv_pools[0].sp_xprts, struct svc_xprt,
			xpt_ready);
	if (!x)
		return false;
	/*
	 * As a thread that leaves the call would: the transport is free
	 * again, the call still unread.
	 */
	clear_bit(XPT_BUSY, &x->xpt_flags);
	return x == e->xprt;
}

/*
 * S-0 cap, deterministic (this task holds xpt_mutex): after a miss each
 * call a pass takes counts, on the thread fallback too (an unreadable
 * peek here), and a missed pass does not queue itself again.  At
 * SVC_RTC_MISS_CALLS the next pass takes nothing: RECV stays set and
 * XPT_BUSY held (nothing requeues), WANT set.  The release kicks the
 * pass that wins the drain, zeroes the count and takes the kept call.
 */
static void rtc_s0_cap_holds_recv(struct kunit *test)
{
	struct rtc_s0_send *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_xprt *xprt = e->xprt;
	struct svc_rtc_conn *conn = xprt->xpt_rtc;
	struct svc_s0_stats st;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, s);
	/* The fallback's call, at the head from here on. */
	e->proc = RTC_PROC_SLOW;
	KUNIT_EXPECT_TRUE(test, rtc_s0_recv_kick(test, e, true));
	s->send.fn = rtc_s0_send_fn;
	rtc_s0_stats_begin(test, &st);

	mutex_lock(&xprt->xpt_mutex);
	llist_add(&s->send.node, &conn->sendq);
	KUNIT_EXPECT_EQ(test, svc_rtc_drain_sends(conn, false), 0U);
	KUNIT_ASSERT_TRUE(test, conn->drain_missed);
	for (i = 0; i < SVC_RTC_MISS_CALLS; i++) {
		KUNIT_ASSERT_TRUE(test, rtc_s0_recv_kick(test, e, false));
		KUNIT_EXPECT_EQ(test, conn->calls_since_miss, i + 1);
		KUNIT_EXPECT_TRUE(test, rtc_s0_idle(conn));
	}
	KUNIT_EXPECT_TRUE(test, conn->drain_missed);

	/* At the cap: nothing taken, the receive kept for the release. */
	KUNIT_EXPECT_FALSE(test, rtc_s0_recv_kick(test, e, false));
	KUNIT_EXPECT_TRUE(test, test_bit(SVC_RTC_RECV, &conn->flags));
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_BUSY, &xprt->xpt_flags));
	KUNIT_EXPECT_TRUE(test, test_bit(SVC_RTC_SEND_WANT, &conn->flags));
	KUNIT_EXPECT_EQ(test, conn->calls_since_miss, SVC_RTC_MISS_CALLS);
	KUNIT_EXPECT_TRUE(test, rtc_s0_idle(conn));
	KUNIT_EXPECT_EQ(test, atomic_read(&s->calls), 0);
	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), 0U);

	/* The release's pass: drain won, count zeroed, the kept call taken. */
	svc_tcp_xpo_send_unlock(xprt);
	rtc_s0_flush(conn);
	KUNIT_EXPECT_EQ(test, atomic_read(&s->calls), 1);
	KUNIT_EXPECT_TRUE(test, s->locked);
	KUNIT_EXPECT_FALSE(test, conn->drain_missed);
	KUNIT_EXPECT_EQ(test, conn->calls_since_miss, 0U);
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_RECV, &conn->flags));
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_SEND_WANT, &conn->flags));
	KUNIT_EXPECT_PTR_EQ(test,
			    lwq_dequeue(&e->serv->sv_pools[0].sp_xprts,
					struct svc_xprt, xpt_ready),
			    xprt);
	clear_bit(XPT_BUSY, &xprt->xpt_flags);
#if IS_ENABLED(CONFIG_SUNRPC_DEBUG)
	{
		struct svc_s0_stats now;

		svc_s0_stats_sum(&now);
		/* The capped pass and the release's pass before its win */
		KUNIT_EXPECT_EQ(test, now.drain_rx_hold - st.drain_rx_hold, 2ULL);
	}
#endif
	rtc_s0_stats_expect(test, &st, 1, 0, 1);
	rtc_e2e_done(test, e);
}

/*
 * S-0 cap on the FAST path: after a miss the calls a pass serves itself
 * (readable peek, a pool rqst each) count as the thread fallback's do.
 * The first RTC_S0_FAST calls are served on the work item, their replies
 * queued behind the missed drain; the rest go to a thread.  At the cap
 * the receive is kept; the release's pass sends every reply, zeroes the
 * count and takes the kept call.
 */
#define RTC_S0_FAST	2U

static void rtc_s0_cap_counts_fast(struct kunit *test)
{
	struct rtc_s0_send *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_xprt *xprt = e->xprt;
	struct svc_rtc_conn *conn = xprt->xpt_rtc;
	struct svc_rtc_stats a, b;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, s);
	/* A served call holds its pool rqst until its reply is sent. */
	KUNIT_ASSERT_EQ(test, svc_rtc_pool_set(e->serv, RTC_S0_FAST), 0);
	s->send.fn = rtc_s0_send_fn;
	svc_rtc_stats_sum(&a);

	mutex_lock(&xprt->xpt_mutex);
	llist_add(&s->send.node, &conn->sendq);
	KUNIT_EXPECT_EQ(test, svc_rtc_drain_sends(conn, false), 0U);
	KUNIT_ASSERT_TRUE(test, conn->drain_missed);
	for (i = 0; i < SVC_RTC_MISS_CALLS; i++) {
		bool fast = i < RTC_S0_FAST;

		/* the fallback's call is sent once, and stays at the head */
		e->proc = fast ? RTC_PROC_FAST : RTC_PROC_SLOW;
		KUNIT_ASSERT_EQ(test, rtc_s0_recv_kick(test, e,
						       i <= RTC_S0_FAST),
				!fast);
		KUNIT_EXPECT_EQ(test, conn->calls_since_miss, i + 1);
		KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e),
				min_t(unsigned int, i + 1, RTC_S0_FAST));
		KUNIT_EXPECT_TRUE(test, rtc_s0_idle(conn));
	}
	KUNIT_EXPECT_TRUE(test, conn->drain_missed);

	/* At the cap: nothing taken, the receive kept for the release. */
	KUNIT_EXPECT_FALSE(test, rtc_s0_recv_kick(test, e, false));
	KUNIT_EXPECT_TRUE(test, test_bit(SVC_RTC_RECV, &conn->flags));
	KUNIT_EXPECT_EQ(test, conn->calls_since_miss, SVC_RTC_MISS_CALLS);
	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), RTC_S0_FAST);
	KUNIT_EXPECT_EQ(test, atomic_read(&s->calls), 0);
	svc_rtc_stats_sum(&b);
	KUNIT_EXPECT_EQ(test, b.fast_completed - a.fast_completed, 0ULL);

	/* The release's pass: every reply sent, count zeroed, call taken. */
	svc_tcp_xpo_send_unlock(xprt);
	rtc_s0_flush(conn);
	svc_rtc_stats_sum(&b);
	KUNIT_EXPECT_EQ(test, atomic_read(&s->calls), 1);
	KUNIT_EXPECT_EQ(test, b.fast_completed - a.fast_completed,
			(u64)RTC_S0_FAST);
	KUNIT_EXPECT_FALSE(test, conn->drain_missed);
	KUNIT_EXPECT_EQ(test, conn->calls_since_miss, 0U);
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_RECV, &conn->flags));
	KUNIT_EXPECT_PTR_EQ(test,
			    lwq_dequeue(&e->serv->sv_pools[0].sp_xprts,
					struct svc_xprt, xpt_ready),
			    xprt);
	clear_bit(XPT_BUSY, &xprt->xpt_flags);
	rtc_e2e_done(test, e);
}

/*
 * The pool's floor for @nthreads threads, as svc_rtc_pool_floor() sets
 * it: half again as many rqsts, at least SVC_RTC_POOL_STEP more.
 */
static unsigned int rtc_pool_floor(unsigned int nthreads)
{
	return nthreads ? nthreads + max_t(unsigned int, nthreads / 2,
					   SVC_RTC_POOL_STEP) : 0;
}

/*
 * The pool stays empty, whatever the thread count, until a call wants
 * the fast path; that call goes to a thread and the pool then fills.
 */
static void rtc_e2e_pool_lazy(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_pool *pool = e->serv->sv_rtc_pool;
	struct svc_rtc_stats a, b;

	KUNIT_ASSERT_EQ(test, svc_rtc_pool_set(e->serv, 0), 0);
	/* No threads run: stand in their ceiling until the fill has run. */
	e->serv->sv_maxthreads = 2;
	svc_rtc_pool_resize(e->serv);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 0);
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_POOL_ARMED, &pool->flags));

	rtc_e2e_kick(test, e, &a, &b);
	flush_work(&pool->fill);
	e->serv->sv_maxthreads = 0;
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_POOL_EMPTY), 1);
	KUNIT_EXPECT_TRUE(test, test_bit(SVC_RTC_POOL_ARMED, &pool->flags));
	/* The fill work alone sized the pool to its floor, 2 + max(1, 8). */
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), rtc_pool_floor(2));
	rtc_e2e_expect_thread_unreceived(test, e);
	rtc_e2e_done(test, e);
}

/* F6: the pool grows only for calls parked on async I/O. */

/* The transport went to a thread queue; nothing more was received. */
static void rtc_e2e_expect_thread_at(struct kunit *test, struct rtc_e2e *e,
				     unsigned int recvs)
{
	struct svc_xprt *x;

	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), recvs);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_BUSY, &e->xprt->xpt_flags));
	x = lwq_dequeue(&e->serv->sv_pools[0].sp_xprts, struct svc_xprt,
			xpt_ready);
	KUNIT_EXPECT_PTR_EQ(test, x, e->xprt);
	rtc_e2e_thread_serve(test, e);
	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), recvs + 1);
}

/* Park @n calls on async I/O through the fast path; their rqsts in @p. */
static void rtc_e2e_park(struct kunit *test, struct rtc_e2e *e,
			 struct svc_rqst **p, unsigned int n)
{
	struct svc_rtc_stats a, b;
	unsigned int i;

	e->mode = RTC_M_ASYNC;
	for (i = 0; i < n; i++) {
		e->pending = NULL;
		rtc_e2e_kick(test, e, &a, &b);
		KUNIT_ASSERT_NOT_NULL(test, e->pending);
		KUNIT_EXPECT_EQ(test, b.async_submitted - a.async_submitted, 1);
		p[i] = e->pending;
	}
	e->mode = RTC_M_SYNC;
}

/* Complete @n parked calls; their replies go out and the rqsts return. */
static void rtc_e2e_unpark(struct rtc_e2e *e, struct svc_rqst **p,
			   unsigned int n)
{
	while (n)
		svc_rtc_complete(p[--n]);
	drain_workqueue(e->serv->sv_rtc_wq);
}

/* A call that finds no free rqst, served by a thread; the fill has run. */
static void rtc_e2e_kick_empty(struct kunit *test, struct rtc_e2e *e)
{
	struct svc_rtc_pool *pool = e->serv->sv_rtc_pool;
	unsigned int recvs = rtc_e2e_recvs(e);
	struct svc_rtc_stats a, b;

	rtc_e2e_kick(test, e, &a, &b);
	flush_work(&pool->fill);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_POOL_EMPTY), 1);
	rtc_e2e_expect_thread_at(test, e, recvs);
}

/* The decay pass, now. */
static void rtc_pool_decay_pass(struct svc_rtc_pool *pool)
{
	mod_delayed_work(system_dfl_wq, &pool->decay, 0);
	flush_delayed_work(&pool->decay);
}

/*
 * A wanted call arms the empty pool with @nthreads threads counted (none
 * run): the fill work alone sizes it to its floor,
 * rtc_pool_floor(@nthreads).  Leaves sv_maxthreads at @nthreads.
 */
static struct svc_rtc_pool *rtc_pool_armed_n(struct kunit *test,
					     struct rtc_e2e *e,
					     unsigned int nthreads)
{
	struct svc_rtc_pool *pool = e->serv->sv_rtc_pool;
	struct svc_rtc_stats a, b;

	KUNIT_ASSERT_EQ(test, svc_rtc_pool_set(e->serv, 0), 0);
	e->serv->sv_maxthreads = nthreads;
	rtc_e2e_kick(test, e, &a, &b);
	flush_work(&pool->fill);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_POOL_EMPTY), 1);
	rtc_e2e_expect_thread_unreceived(test, e);
	KUNIT_EXPECT_TRUE(test, test_bit(SVC_RTC_POOL_ARMED, &pool->flags));
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr),
			rtc_pool_floor(nthreads));
	return pool;
}

/* The pool's parked calls, summed over the CPUs' shards as the pool does. */
static int rtc_pool_parked(struct svc_rtc_pool *pool)
{
	unsigned int i;
	int n = 0;

	for (i = 0; i < pool->nshard; i++)
		n += atomic_read(&pool->shard[i].parked);
	return n;
}

static struct svc_rtc_pool *rtc_pool_armed(struct kunit *test,
					   struct rtc_e2e *e)
{
	return rtc_pool_armed_n(test, e, 2);
}

/*
 * Every rqst parked on async I/O: the next call misses as pool_empty
 * through the real fast path, and the fill grows the pool to the parked
 * calls' headroom.  With two threads the pool starts at its floor, 10.
 * The second growth, 18 -> 27, is more than one SVC_RTC_POOL_STEP
 * batch: the fill keeps allocating until the target.
 */
static void rtc_e2e_pool_grow_inflight(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_pool *pool;
	struct svc_rqst *p[19];

	BUILD_BUG_ON(SVC_RTC_POOL_STEP != 8 || SVC_RTC_CONN_PARKED < 19);
	pool = rtc_pool_armed(test, e);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 10);
	rtc_e2e_park(test, e, p, 10);
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 10);
	KUNIT_EXPECT_EQ(test, atomic_read(&e->xprt->xpt_rtc->parked), 10);
	KUNIT_EXPECT_TRUE(test, lwq_empty(&pool->free));
	rtc_e2e_kick_empty(test, e);
	/* 10 + max(10 / 2, 8) */
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 18);
	rtc_e2e_park(test, e, &p[10], 8);
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 18);
	KUNIT_EXPECT_TRUE(test, lwq_empty(&pool->free));
	rtc_e2e_kick_empty(test, e);
	/* 18 + max(18 / 2, 8): nine rqsts, two batches */
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 27);
	KUNIT_EXPECT_EQ(test, pool->want, 27);
	/* A grown rqst carries the next call on the fast path. */
	rtc_e2e_park(test, e, &p[18], 1);
	rtc_e2e_unpark(e, p, 19);
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&e->xprt->xpt_rtc->parked), 0);
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done(test, e);
}

/*
 * A call missed (the GROW bit is set by hand here) and a rqst is still
 * free when the fill runs, as under load, where a release on some CPU
 * refills a free list between the miss and the fill (here the free rqst
 * sits on the shared list).  Nine of the floor's twelve rqsts are parked,
 * so the fill grows the pool to the parked calls' headroom; it must not
 * wait for every free list to be empty at once.
 */
static void rtc_e2e_pool_grow_free_elsewhere(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_pool *pool;
	struct svc_rqst *p[10];

	BUILD_BUG_ON(SVC_RTC_POOL_STEP != 8 || SVC_RTC_CONN_PARKED < 10);
	pool = rtc_pool_armed_n(test, e, 4);
	/* floor 4 + max(4 / 2, 8) = 12; 9 parked is 3/4 of it */
	rtc_e2e_park(test, e, p, 9);
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 9);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), rtc_pool_floor(4));
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_POOL_NOGROW, &pool->flags));
	set_bit(SVC_RTC_POOL_GROW, &pool->flags);
	queue_work(system_dfl_wq, &pool->fill);
	flush_work(&pool->fill);
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_POOL_GROW, &pool->flags));
	/* 9 + max(9 / 2, 8) */
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 17);
	KUNIT_EXPECT_EQ(test, pool->want, 17);
	/* A free rqst still carries the next call on the fast path. */
	rtc_e2e_park(test, e, &p[9], 1);
	rtc_e2e_unpark(e, p, 10);
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 0);
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done(test, e);
}

/*
 * A parked call whose completion returns -EAGAIN is handed to a thread:
 * it stops counting as parked (svc_rtc_handoff()) while its rqst waits
 * on sp_rtc_rqsts, and counts as handed instead, which grows the pool
 * with the parked calls (see rtc_e2e_pool_grow_handed).  Three of the
 * floor's ten rqsts are handed off and the other seven park: the pool is
 * empty with all ten held, and grows.
 */
static void rtc_e2e_pool_handoff_grows(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;
	struct svc_rtc_pool *pool;
	struct svc_rqst *p[10], *thr;
	unsigned int i;

	pool = rtc_pool_armed(test, e);
	KUNIT_ASSERT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 10);
	rtc_e2e_park(test, e, p, 3);
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 3);
	KUNIT_EXPECT_EQ(test, atomic_read(&e->xprt->xpt_rtc->parked), 3);
	e->complete_eagain = true;
	svc_rtc_stats_sum(&a);
	for (i = 0; i < 3; i++)
		svc_rtc_complete(p[i]);
	drain_workqueue(e->serv->sv_rtc_wq);
	svc_rtc_stats_sum(&b);
	e->complete_eagain = false;
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_EAGAIN_COMPLETE), 3);
	KUNIT_EXPECT_FALSE(test, lwq_empty(&e->serv->sv_pools[0].sp_rtc_rqsts));
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&e->xprt->xpt_rtc->parked), 0);
	/* The other seven park: 7 parked, 3 handed, all 10 held. */
	rtc_e2e_park(test, e, &p[3], 7);
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 7);
	KUNIT_EXPECT_TRUE(test, lwq_empty(&pool->free));
	rtc_e2e_kick_empty(test, e);
	/* 10 + max(10 / 2, 8) */
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 18);
	KUNIT_EXPECT_EQ(test, pool->want, 18);
	thr = svc_rqst_alloc(e->serv, &e->serv->sv_pools[0], NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, thr);
	for (i = 0; i < 3; i++)
		KUNIT_EXPECT_TRUE(test, svc_rtc_thread_run(thr));
	svc_rqst_free(thr);
	KUNIT_EXPECT_TRUE(test, lwq_empty(&e->serv->sv_pools[0].sp_rtc_rqsts));
	rtc_e2e_unpark(e, &p[3], 7);
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 0);
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done(test, e);
}

/*
 * Stable WRITEs are handed to threads, never parked: every miss comes
 * from calls on threads.  With four threads the pool's floor is 12
 * (4 + 8); all 12 rqsts are handed (and none parked), so a miss grows
 * the pool to their headroom; it must not wait for parked calls.  The
 * count drains as the threads release the rqsts.
 */
static void rtc_e2e_pool_grow_handed(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;
	struct svc_rtc_pool *pool;
	struct svc_rqst *thr;
	unsigned int i;

	BUILD_BUG_ON(SVC_RTC_POOL_STEP != 8 || SVC_RTC_CONN_PARKED < 20);
	pool = rtc_pool_armed_n(test, e, 4);
	KUNIT_ASSERT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 12);
	e->mode = RTC_M_MISS;
	for (i = 0; i < 12; i++) {
		rtc_e2e_kick(test, e, &a, &b);
		KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_MISS), 1);
	}
	e->mode = RTC_M_SYNC;
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 0);
	KUNIT_EXPECT_EQ(test, svc_rtc_kunit_handed(e->serv), 12);
	rtc_e2e_kick_empty(test, e);
	/* 12 + max(12 / 2, 8) */
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 20);
	KUNIT_EXPECT_EQ(test, pool->want, 20);
	thr = svc_rqst_alloc(e->serv, &e->serv->sv_pools[0], NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, thr);
	for (i = 0; i < 12; i++)
		KUNIT_EXPECT_TRUE(test, svc_rtc_thread_run(thr));
	svc_rqst_free(thr);
	KUNIT_EXPECT_EQ(test, svc_rtc_kunit_handed(e->serv), 0);
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done(test, e);
}

/*
 * The service ceiling: one thread counted allows SVC_RTC_CONN_PARKED
 * parked calls across all connections, and caps the pool there.  The
 * pool starts at its floor, 1 + 8.  Two connections park 16 each, the
 * pool growing with them to 32 (headroom 37 capped); the next call on
 * the second connection, itself well under
 * its own ceiling, goes to a thread unreceived as serv_full without
 * asking for growth.  One completion reopens the fast path.
 */
static void rtc_e2e_pool_serv_ceiling(struct kunit *test)
{
	struct rtc_e2e *e2, *e = rtc_e2e_new2(test, RTC_PROC_FAST, &e2);
	struct svc_rqst *pa[16], *pb[17];
	struct svc_rtc_stats a, b;
	struct svc_rtc_pool *pool;
	unsigned int recvs;

	BUILD_BUG_ON(SVC_RTC_POOL_STEP != 8 || SVC_RTC_CONN_PARKED != 32);
	pool = rtc_pool_armed_n(test, e, 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 9);
	rtc_e2e_park(test, e, pa, 9);
	rtc_e2e_kick_empty(test, e);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 17);
	rtc_e2e_cur = e2;
	rtc_e2e_park(test, e2, pb, 8);
	rtc_e2e_cur = e;
	rtc_e2e_kick_empty(test, e);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 25);
	rtc_e2e_cur = e2;
	rtc_e2e_park(test, e2, &pb[8], 8);
	rtc_e2e_cur = e;
	rtc_e2e_kick_empty(test, e);
	/* headroom(25) = 37, capped at 32 x 1 thread */
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr),
			SVC_RTC_CONN_PARKED);
	KUNIT_EXPECT_EQ(test, pool->want, SVC_RTC_CONN_PARKED);
	rtc_e2e_park(test, e, &pa[9], 7);
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), SVC_RTC_CONN_PARKED);
	KUNIT_EXPECT_EQ(test, atomic_read(&e->xprt->xpt_rtc->parked), 16);
	KUNIT_EXPECT_EQ(test, atomic_read(&e2->xprt->xpt_rtc->parked), 16);

	rtc_e2e_cur = e2;
	recvs = rtc_e2e_recvs(e2);
	e2->mode = RTC_M_ASYNC;
	e2->pending = NULL;
	rtc_e2e_kick(test, e2, &a, &b);
	e2->mode = RTC_M_SYNC;
	flush_work(&pool->fill);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_SERV_FULL), 1);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_CONN_FULL), 0);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_POOL_EMPTY), 0);
	KUNIT_EXPECT_NULL(test, e2->pending);
	rtc_e2e_expect_thread_at(test, e2, recvs);
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_POOL_GROW, &pool->flags));
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr),
			SVC_RTC_CONN_PARKED);

	rtc_e2e_cur = e;
	rtc_e2e_unpark(e, &pa[15], 1);
	rtc_e2e_cur = e2;
	rtc_e2e_park(test, e2, &pb[16], 1);
	rtc_e2e_unpark(e2, pb, 17);
	rtc_e2e_cur = e;
	rtc_e2e_unpark(e, pa, 15);
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&e2->xprt->xpt_rtc->parked), 0);
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done2(test, e, e2);
}

/*
 * Handed calls stop growing the pool at the service ceiling as parked
 * calls do.  One thread counted allows SVC_RTC_CONN_PARKED rqsts; with
 * no thread running, calls handed through svc_rtc_handoff() (RTC_M_MISS)
 * fill each growth until the pool reaches that cap.  A further miss
 * finds the pool empty and leaves nr and want at the cap.  Once the
 * threads have run every handed call, two decay passes return the pool
 * to its floor, svc_rtc_pool_headroom(1) = 9.
 */
static void rtc_e2e_pool_handoff_ceiling(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;
	struct svc_rtc_pool *pool;
	struct svc_rqst *thr;
	unsigned int i, last;

	BUILD_BUG_ON(SVC_RTC_POOL_STEP != 8 || SVC_RTC_CONN_PARKED != 32);
	pool = rtc_pool_armed_n(test, e, 1);
	for (i = 0; i < 8; i++) {
		/* Hand off a call per free rqst: the pool is all handed. */
		e->mode = RTC_M_MISS;
		while (svc_rtc_kunit_handed(e->serv) <
		       READ_ONCE(e->serv->sv_rtc_nr))
			rtc_e2e_kick(test, e, &a, &b);
		e->mode = RTC_M_SYNC;
		KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 0);
		last = READ_ONCE(e->serv->sv_rtc_nr);
		rtc_e2e_kick_empty(test, e);
		if (READ_ONCE(e->serv->sv_rtc_nr) == last)
			break;
	}
	/* 9, 17, 25, then headroom(25) = 37 capped at 32 x 1 thread */
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr),
			SVC_RTC_CONN_PARKED);
	KUNIT_EXPECT_EQ(test, pool->want, SVC_RTC_CONN_PARKED);
	KUNIT_EXPECT_EQ(test, svc_rtc_kunit_handed(e->serv),
			SVC_RTC_CONN_PARKED);
	/* Misses at the cap give pool_empty and no growth. */
	rtc_e2e_kick_empty(test, e);
	rtc_e2e_kick_empty(test, e);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr),
			SVC_RTC_CONN_PARKED);
	KUNIT_EXPECT_EQ(test, pool->want, SVC_RTC_CONN_PARKED);

	thr = svc_rqst_alloc(e->serv, &e->serv->sv_pools[0], NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, thr);
	for (i = 0; i < SVC_RTC_CONN_PARKED; i++)
		KUNIT_EXPECT_TRUE(test, svc_rtc_thread_run(thr));
	svc_rqst_free(thr);
	KUNIT_EXPECT_EQ(test, svc_rtc_kunit_handed(e->serv), 0);
	rtc_pool_decay_pass(pool);
	rtc_pool_decay_pass(pool);
	/* The pool shrank back by all it grew: the floor. */
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), rtc_pool_floor(1));
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done(test, e);
}

/*
 * A connection with SVC_RTC_CONN_PARKED calls parked sends its next call
 * to a thread, unreceived, as conn_full, with free rqsts left and no
 * growth asked; one completion reopens the fast path.
 */
static void rtc_e2e_pool_conn_ceiling(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_pool *pool = e->serv->sv_rtc_pool;
	struct svc_rtc_stats a, b;
	struct svc_rqst **p;
	unsigned int recvs;

	p = kunit_kcalloc(test, SVC_RTC_CONN_PARKED, sizeof(*p), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_EQ(test, svc_rtc_pool_set(e->serv,
					       SVC_RTC_CONN_PARKED + 4), 0);
	rtc_e2e_park(test, e, p, SVC_RTC_CONN_PARKED);
	KUNIT_EXPECT_EQ(test, atomic_read(&e->xprt->xpt_rtc->parked),
			SVC_RTC_CONN_PARKED);
	recvs = rtc_e2e_recvs(e);
	e->mode = RTC_M_ASYNC;
	e->pending = NULL;
	rtc_e2e_kick(test, e, &a, &b);
	e->mode = RTC_M_SYNC;
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_CONN_FULL), 1);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_POOL_EMPTY), 0);
	KUNIT_EXPECT_NULL(test, e->pending);
	rtc_e2e_expect_thread_at(test, e, recvs);
	KUNIT_EXPECT_FALSE(test, lwq_empty(&pool->free));
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_POOL_GROW, &pool->flags));
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr),
			SVC_RTC_CONN_PARKED + 4);
	rtc_e2e_unpark(e, &p[SVC_RTC_CONN_PARKED - 1], 1);
	rtc_e2e_park(test, e, &p[SVC_RTC_CONN_PARKED - 1], 1);
	rtc_e2e_unpark(e, p, SVC_RTC_CONN_PARKED);
	KUNIT_EXPECT_EQ(test, atomic_read(&e->xprt->xpt_rtc->parked), 0);
	rtc_e2e_done(test, e);
}

/*
 * A growth whose allocation fails (the injection counts the attempt)
 * keeps the pool, lowers the target to it and backs off: a later miss
 * makes no attempt.  The decay pass lifts the back-off; the next miss
 * grows.
 */
static void rtc_e2e_pool_grow_fail(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_pool *pool;
	struct svc_rqst *p[11];
	unsigned int hits;

	pool = rtc_pool_armed(test, e);
	rtc_e2e_park(test, e, p, 10);
	svc_rtc_kunit_no_grow_hits = 0;
	WRITE_ONCE(svc_rtc_kunit_no_grow, true);
	rtc_e2e_kick_empty(test, e);
	hits = READ_ONCE(svc_rtc_kunit_no_grow_hits);
	KUNIT_EXPECT_GT(test, hits, 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 10);
	KUNIT_EXPECT_EQ(test, pool->want, 10);
	KUNIT_EXPECT_TRUE(test, test_bit(SVC_RTC_POOL_NOGROW, &pool->flags));
	rtc_e2e_kick_empty(test, e);
	KUNIT_EXPECT_EQ(test, READ_ONCE(svc_rtc_kunit_no_grow_hits), hits);
	WRITE_ONCE(svc_rtc_kunit_no_grow, false);
	rtc_pool_decay_pass(pool);
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_POOL_NOGROW, &pool->flags));
	rtc_e2e_kick_empty(test, e);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr),
			10 + SVC_RTC_POOL_STEP);
	rtc_e2e_park(test, e, &p[10], 1);
	rtc_e2e_unpark(e, p, 11);
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done(test, e);
}

/*
 * Decay: the period that saw the floor's ten parked keeps the grown pool;
 * a period with none parked frees the idle rqsts back to the floor.
 */
static void rtc_e2e_pool_grow_decay(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_pool *pool;
	struct svc_rqst *p[10];

	pool = rtc_pool_armed(test, e);
	rtc_e2e_park(test, e, p, 10);
	rtc_e2e_kick_empty(test, e);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr),
			10 + SVC_RTC_POOL_STEP);
	rtc_e2e_unpark(e, p, 10);
	rtc_pool_decay_pass(pool);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr),
			10 + SVC_RTC_POOL_STEP);
	rtc_pool_decay_pass(pool);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 10);
	KUNIT_EXPECT_EQ(test, pool->want, 0);
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done(test, e);
}

/*
 * The connection dies with a grown pool, ten calls parked and one handed
 * to a thread that never runs it: the completions release theirs,
 * unregister releases the hand-off, and every rqst is freed once.
 */
static void rtc_e2e_pool_grow_teardown(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;
	struct svc_rqst *p[10];
	unsigned int nr;

	rtc_pool_armed(test, e);
	rtc_e2e_park(test, e, p, 10);
	rtc_e2e_kick_empty(test, e);
	nr = READ_ONCE(e->serv->sv_rtc_nr);
	KUNIT_EXPECT_EQ(test, nr, 10 + SVC_RTC_POOL_STEP);
	e->mode = RTC_M_MISS;
	rtc_e2e_kick(test, e, &a, &b);
	e->mode = RTC_M_SYNC;
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_MISS), 1);
	KUNIT_EXPECT_EQ(test, rtc_active(e->serv), 11);
	rtc_e2e_close(test, e);
	rtc_e2e_unpark(e, p, 10);
	KUNIT_EXPECT_EQ(test, rtc_active(e->serv), 1);
	e->serv->sv_maxthreads = 0;
	rtc_e2e_rqst_frees = 0;
	svc_rtc_unregister(e->serv);
	KUNIT_EXPECT_EQ(test, rtc_active(e->serv), 0);
	KUNIT_EXPECT_EQ(test, rtc_e2e_rqst_frees, nr);
	rtc_e2e_put(test, e);
	rtc_e2e_end(test, e);
}

/*
 * The rtc pool sizes from the thread ceiling (svc_serv_maxthreads()), not
 * from the threads running: a self-sized service runs one per pool while
 * READ load never wakes a thread.  None runs in these cases.
 */

/*
 * A resize with no thread running keeps the armed pool at the ceiling, not
 * at the running count (0).  That is all this case adds: rtc_pool_armed_n()
 * already checks the arm sizes the pool to the ceiling.
 */
static void rtc_e2e_pool_floor_ceiling(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);

	rtc_pool_armed_n(test, e, 4);
	KUNIT_ASSERT_EQ(test, e->serv->sv_nrthreads, 0U);
	svc_rtc_pool_resize(e->serv);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr),
			rtc_pool_floor(4));
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done(test, e);
}

/* The pool_rqsts key of the stats file, or UINT_MAX when it is absent. */
static unsigned int rtc_pool_rqsts(struct kunit *test)
{
	struct seq_file m = { .size = PAGE_SIZE };
	unsigned int v = UINT_MAX;
	char *p;

	m.buf = kunit_kzalloc(test, m.size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, m.buf);
	svc_rtc_stats_show(&m);
	p = strstr(m.buf, "pool_rqsts ");
	if (p)
		KUNIT_ASSERT_EQ(test, sscanf(p, "pool_rqsts %u", &v), 1);
	return v;
}

/*
 * pool_rqsts is the sum of sv_rtc_nr over the servers: it moves by the
 * sized count and returns to its start at teardown.
 */
static void rtc_e2e_pool_rqsts_key(struct kunit *test)
{
	unsigned int base = rtc_pool_rqsts(test);
	struct rtc_e2e *e;

	KUNIT_ASSERT_NE(test, base, UINT_MAX);
	e = rtc_e2e_new(test, RTC_PROC_FAST);
	rtc_pool_armed_n(test, e, 4);
	svc_rtc_pool_resize(e->serv);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), rtc_pool_floor(4));
	KUNIT_EXPECT_EQ(test, rtc_pool_rqsts(test) - base, rtc_pool_floor(4));
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done(test, e);
	KUNIT_EXPECT_EQ(test, rtc_pool_rqsts(test), base);
}

/*
 * The fill's grow test reads the ceiling: a pool below a raised ceiling
 * (a per-pool write does not resize it) is brought up to the ceiling,
 * with no parked-call target and no decay pass, though all of it is
 * parked.
 */
static void rtc_e2e_pool_grow_ceiling(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_pool *pool;
	struct svc_rqst *p[10];

	BUILD_BUG_ON(SVC_RTC_POOL_STEP != 8 || SVC_RTC_CONN_PARKED < 10);
	pool = rtc_pool_armed(test, e);
	e->serv->sv_maxthreads = 16;
	/* The whole 2-thread floor, 2 + max(2 / 2, 8) = 10, is parked. */
	rtc_e2e_park(test, e, p, rtc_pool_floor(2));
	KUNIT_EXPECT_TRUE(test, lwq_empty(&pool->free));
	rtc_e2e_kick_empty(test, e);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), rtc_pool_floor(16));
	KUNIT_EXPECT_EQ(test, pool->want, 0);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&pool->decay));
	rtc_e2e_unpark(e, p, rtc_pool_floor(2));
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done(test, e);
}

/*
 * The parked ceiling (the per-call serv_full gate) is SVC_RTC_CONN_PARKED
 * per thread of the ceiling: with a ceiling of 2 and no thread running,
 * a second connection parks the 33rd call.  The ceiling dropped to one
 * thread under the larger pool, the 34th goes to a thread unreceived as
 * serv_full, though rqsts are free: near the ceiling the gate sums every
 * CPU's parked calls, not the shared count, which 33 parks under the
 * batch leave at 0.
 */
static void rtc_e2e_pool_parked_ceiling(struct kunit *test)
{
	struct rtc_e2e *e2, *e = rtc_e2e_new2(test, RTC_PROC_FAST, &e2);
	struct svc_rtc_pool *pool = e->serv->sv_rtc_pool;
	struct svc_rtc_stats a, b;
	struct svc_rqst **p, *p33;
	unsigned int recvs;

	p = kunit_kcalloc(test, SVC_RTC_CONN_PARKED, sizeof(*p), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_EQ(test, svc_rtc_pool_set(e->serv,
					       SVC_RTC_CONN_PARKED + 4), 0);
	e->serv->sv_maxthreads = 2;
	rtc_e2e_park(test, e, p, SVC_RTC_CONN_PARKED);
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), SVC_RTC_CONN_PARKED);

	rtc_e2e_cur = e2;
	recvs = rtc_e2e_recvs(e2);
	e2->mode = RTC_M_ASYNC;
	e2->pending = NULL;
	rtc_e2e_kick(test, e2, &a, &b);
	e2->mode = RTC_M_SYNC;
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_SERV_FULL), 0);
	KUNIT_EXPECT_NOT_NULL(test, e2->pending);
	p33 = e2->pending;
	if (!p33) {
		rtc_e2e_expect_thread_at(test, e2, recvs);
		goto unpark;
	}

	e->serv->sv_maxthreads = 1;
	recvs = rtc_e2e_recvs(e2);
	e2->mode = RTC_M_ASYNC;
	e2->pending = NULL;
	rtc_e2e_kick(test, e2, &a, &b);
	e2->mode = RTC_M_SYNC;
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_SERV_FULL), 1);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_POOL_EMPTY), 0);
	KUNIT_EXPECT_NULL(test, e2->pending);
	if (e2->pending)
		rtc_e2e_unpark(e2, &e2->pending, 1);
	else
		rtc_e2e_expect_thread_at(test, e2, recvs);
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr),
			SVC_RTC_CONN_PARKED + 4);
	rtc_e2e_unpark(e2, &p33, 1);
unpark:
	rtc_e2e_cur = e;
	rtc_e2e_unpark(e, p, SVC_RTC_CONN_PARKED);
	KUNIT_EXPECT_EQ(test, rtc_pool_parked(pool), 0);
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done2(test, e, e2);
}

/*
 * The decay pass stops re-arming once the pool is at the ceiling, though
 * no thread runs: else it would run for the life of an idle service.
 */
static void rtc_e2e_pool_decay_ceiling(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_pool *pool;

	pool = rtc_pool_armed(test, e);
	KUNIT_EXPECT_EQ(test, pool->want, 0);
	rtc_pool_decay_pass(pool);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&pool->decay));
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), rtc_pool_floor(2));
	e->serv->sv_maxthreads = 0;
	rtc_e2e_done(test, e);
}

/*
 * svc_set_pool_threads() keeps sv_maxthreads the sum of the pools'
 * sp_nrthrmax through grow, shrink and stop.  Each pool's running count
 * is set inside its new range, so no thread starts or stops.
 */
static void rtc_serv_maxthreads_tracks(struct kunit *test)
{
	struct svc_serv *serv = svc_create_pooled(&rtc_program, 1, NULL, &init_net,
						  65536, NULL);
	struct svc_pool *p0, *pn;
	unsigned int nrpools;

	KUNIT_ASSERT_NOT_NULL(test, serv);
	nrpools = svc_serv_nrpools(serv);
	p0 = &serv->sv_pools[0];
	pn = &serv->sv_pools[nrpools - 1];
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 0U);

	p0->sp_nrthreads = 1;
	KUNIT_EXPECT_EQ(test, svc_set_pool_threads(serv, p0, 1, 4), 0);
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 4U);
	KUNIT_EXPECT_EQ(test, svc_set_pool_threads(serv, p0, 1, 8), 0);
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 8U);
	if (pn != p0) {
		pn->sp_nrthreads = 1;
		KUNIT_EXPECT_EQ(test, svc_set_pool_threads(serv, pn, 1, 3), 0);
		KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 11U);
		KUNIT_EXPECT_EQ(test, svc_set_pool_threads(serv, pn, 1, 1), 0);
		KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 9U);
		pn->sp_nrthreads = 0;
		KUNIT_EXPECT_EQ(test, svc_set_pool_threads(serv, pn, 0, 0), 0);
	}
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 8U);
	KUNIT_EXPECT_EQ(test, svc_set_pool_threads(serv, p0, 1, 2), 0);
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 2U);
	p0->sp_nrthreads = 0;
	KUNIT_EXPECT_EQ(test, svc_set_pool_threads(serv, p0, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 0U);
	svc_destroy(&serv);
}

/* A pooled service's thread: up until told to stop. */
static int rtc_ceiling_thread(void *data)
{
	struct svc_rqst *rqstp = data;

	svc_thread_init_status(rqstp, 0);
	while (!svc_thread_should_stop(rqstp))
		msleep(1);
	svc_exit_thread(rqstp);
	return 0;
}

struct rtc_ceiling_env {
	struct svc_serv	*serv;
	char		mode[16];
};

static void rtc_ceiling_free(void *data)
{
	struct rtc_ceiling_env *env = data;

	svc_set_num_threads(env->serv, 0, 0);
	svc_destroy(&env->serv);
	sunrpc_set_pool_mode(env->mode);
}

/* A per-cpu pooled service with threads, of at least two pools. */
static struct svc_serv *rtc_ceiling_serv(struct kunit *test)
{
	struct rtc_ceiling_env *env;

	env = kunit_kzalloc(test, sizeof(*env), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);
	sunrpc_get_pool_mode(env->mode, sizeof(env->mode));
	if (sunrpc_set_pool_mode("percpu"))
		kunit_skip(test, "the pool mode is held");
	env->serv = svc_create_pooled(&rtc_program, 1, NULL, &init_net, 65536,
				      rtc_ceiling_thread);
	if (!env->serv) {
		sunrpc_set_pool_mode(env->mode);
		kunit_skip(test, "no pooled server");
	}
	if (kunit_add_action_or_reset(test, rtc_ceiling_free, env))
		kunit_skip(test, "no cleanup");
	if (svc_serv_nrpools(env->serv) < 2)
		kunit_skip(test, "one pool: needs two cpus");
	return env->serv;
}

static unsigned int rtc_ceiling_pool_sum(struct svc_serv *serv)
{
	unsigned int i, sum = 0;

	for (i = 0; i < svc_serv_nrpools(serv); i++)
		sum += serv->sv_pools[i].sp_nrthrmax;
	return sum;
}

/*
 * svc_set_num_threads() publishes every pool's maximum, so the ceiling is
 * their sum after it: a fixed count, a self-sized range's split, a lower
 * count, and stop.  A thread-count write never leaves it 0 or stale.
 */
static void rtc_serv_maxthreads_after_set_num_threads(struct kunit *test)
{
	struct svc_serv *serv = rtc_ceiling_serv(test);
	unsigned int nrpools = svc_serv_nrpools(serv);

	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 0U);
	KUNIT_ASSERT_EQ(test, svc_set_num_threads(serv, 0, 4 * nrpools), 0);
	KUNIT_EXPECT_EQ(test, rtc_ceiling_pool_sum(serv), 4 * nrpools);
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 4 * nrpools);
	KUNIT_ASSERT_EQ(test, svc_set_num_threads(serv, nrpools, 2 * nrpools),
			0);
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 2 * nrpools);
	/* fewer threads than pools: some pools get none */
	KUNIT_ASSERT_EQ(test, svc_set_num_threads(serv, 0, nrpools - 1), 0);
	KUNIT_EXPECT_EQ(test, rtc_ceiling_pool_sum(serv), nrpools - 1);
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), nrpools - 1);
	KUNIT_ASSERT_EQ(test, svc_set_num_threads(serv, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 0U);
}

/*
 * nfsd_set_nrthreads() with several counts publishes the vector, then sets
 * each pool: the ceiling is the vector's sum once published and stays it
 * as each pool is set, with the maxima unchanged by the delta update.
 */
static void rtc_serv_maxthreads_after_per_pool_publish(struct kunit *test)
{
	struct svc_serv *serv = rtc_ceiling_serv(test);
	unsigned int nrpools = min_t(unsigned int, svc_serv_nrpools(serv), 8);
	unsigned int i, total = 0, running = 0;
	int counts[8];

	/* above the 3 per pool that run, so the vector sum is never theirs */
	for (i = 0; i < nrpools; i++) {
		counts[i] = i + 4;
		total += counts[i];
	}
	/* a stale prior ceiling: the publish replaces it */
	KUNIT_ASSERT_EQ(test, svc_set_num_threads(serv, 0, 3 * nrpools), 0);
	svc_pools_publish_threads(serv, 0, counts, nrpools, false);
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), total);
	/*
	 * the thread-start-failure re-publish: the maxima are the vector and
	 * the pools run a different sum, so only a re-publish sets the
	 * ceiling to what runs
	 */
	for (i = 0; i < svc_serv_nrpools(serv); i++)
		running += serv->sv_pools[i].sp_nrthreads;
	KUNIT_ASSERT_NE(test, running, total);
	svc_pools_publish_threads(serv, 0, NULL, 0, true);
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), running);
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv),
			rtc_ceiling_pool_sum(serv));
	/* the vector again, then each pool set in turn */
	svc_pools_publish_threads(serv, 0, counts, nrpools, false);
	for (i = 0; i < nrpools; i++) {
		KUNIT_ASSERT_EQ(test, svc_set_pool_threads(serv,
					&serv->sv_pools[i], 0, counts[i]), 0);
		KUNIT_EXPECT_EQ_MSG(test, svc_serv_maxthreads(serv),
				    rtc_ceiling_pool_sum(serv), "pool %u", i);
	}
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), total);
	/* a write of one count after the vector: the split's sum */
	KUNIT_ASSERT_EQ(test, svc_set_num_threads(serv, 0, 2 * nrpools), 0);
	KUNIT_EXPECT_EQ(test, svc_serv_maxthreads(serv), 2 * nrpools);
}

/* The receive finds no record: the pool rqst goes straight back. */
static void rtc_e2e_recv_empty(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;

	/* The header in, the rest of the record not: nothing to receive. */
	e->arrive = RTC_A_REC_PART;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_EXPECT_EQ(test, b.recv_empty - a.recv_empty, 1);
	rtc_e2e_expect_no_reply(test, e);
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_BUSY, &e->xprt->xpt_flags));
	rtc_e2e_done(test, e);
}

/*
 * Six calls queued on the connection: each receive's svc_xprt_received()
 * re-diverts it from inside the pass, and the pass takes the next call
 * itself, four to a pass (SVC_RTC_RECV_BUDGET in svc_xprt.c), so two
 * passes serve the six.  The budget's leftover mark is kicked: the
 * second pass runs and nothing is left pinned or busy.
 */
#define RTC_E2E_RECV_BUDGET	4

static void rtc_e2e_pass_takes_next(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	const unsigned int calls = 6;
	struct svc_rtc_stats a, b;
	unsigned int i;

	/* A call's rqst is held until the pass sends its reply. */
	KUNIT_ASSERT_EQ(test, svc_rtc_pool_set(e->serv, RTC_E2E_RECV_BUDGET), 0);
	e->more = calls - 1;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), calls);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_POOL_EMPTY), 0);
	KUNIT_EXPECT_EQ(test, rtc_e2e_unread(e), 0U);
	KUNIT_EXPECT_EQ(test, b.diverted - a.diverted, calls);
	KUNIT_EXPECT_EQ(test, b.runs - a.runs,
			DIV_ROUND_UP(calls, RTC_E2E_RECV_BUDGET));
	KUNIT_EXPECT_EQ(test, b.read_offered - a.read_offered, calls);
	KUNIT_EXPECT_EQ(test, b.fast_completed - a.fast_completed, calls);
	KUNIT_EXPECT_EQ(test, b.sends - a.sends, calls);
	for (i = 0; i < calls; i++)
		rtc_e2e_take_reply(test, e, 1);
	KUNIT_EXPECT_GT(test, e->reply_len[1], 0);
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_DATA, &e->xprt->xpt_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_BUSY, &e->xprt->xpt_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_AGAIN,
					  &e->xprt->xpt_rtc->flags));
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_RECV,
					  &e->xprt->xpt_rtc->flags));
	rtc_e2e_done(test, e);
}

/* A miss after receive: a thread reruns the received call, same reply. */
static void rtc_e2e_miss_handoff(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;
	struct svc_rqst *thr;

	rtc_e2e_ref(test, e);
	e->mode = RTC_M_MISS;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), 2);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_MISS), 1);
	rtc_e2e_expect_no_reply(test, e);
	KUNIT_EXPECT_FALSE(test, lwq_empty(&e->serv->sv_pools[0].sp_rtc_rqsts));

	thr = svc_rqst_alloc(e->serv, &e->serv->sv_pools[0], NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, thr);
	KUNIT_EXPECT_TRUE(test, svc_rtc_thread_run(thr));
	KUNIT_EXPECT_FALSE(test, svc_rtc_thread_run(thr));
	svc_rqst_free(thr);
	/* No second receive: the thread ran the record the work item took. */
	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), 2);
	rtc_e2e_expect_identical(test, e);
	rtc_e2e_done(test, e);
}

/*
 * A call handed back to a pool that has lost its threads: a thread of the
 * pool serving it steals and runs it, with the same reply.
 */
static void rtc_e2e_miss_steal(struct kunit *test)
{
	static const unsigned int threads[] = { 1, 0 };
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;
	struct svc_rtc_rqst *r;
	struct svc_pool_ext *ext;
	struct svc_pool *pools;
	struct svc_serv *serv;
	struct svc_rqst *thr;
	unsigned int i;

	rtc_e2e_ref(test, e);
	e->mode = RTC_M_MISS;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_MISS), 1);

	/* An unpooled service has no sibling to take the call from. */
	thr = svc_rqst_alloc(e->serv, &e->serv->sv_pools[0], NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, thr);
	KUNIT_EXPECT_FALSE(test, svc_rtc_thread_steal(thr));
	svc_rqst_free(thr);

	/* Two pools on one node; pool 1 has no threads, pool 0 serves it. */
	pools = kunit_kcalloc(test, 2, sizeof(*pools), GFP_KERNEL);
	ext = kunit_kcalloc(test, 2, sizeof(*ext), GFP_KERNEL);
	serv = kunit_kzalloc(test, sizeof(*serv), GFP_KERNEL);
	thr = kunit_kzalloc(test, sizeof(*thr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pools);
	KUNIT_ASSERT_NOT_NULL(test, ext);
	KUNIT_ASSERT_NOT_NULL(test, serv);
	KUNIT_ASSERT_NOT_NULL(test, thr);
	for (i = 0; i < 2; i++) {
		pools[i].sp_id = i;
		pools[i].sp_nrthrmax = threads[i];
		lwq_init(&pools[i].sp_xprts);
		lwq_init(&pools[i].sp_rtc_rqsts);
		init_llist_head(&pools[i].sp_idle_threads);
		KUNIT_ASSERT_EQ(test, percpu_counter_init(&ext[i].steals, 0,
							  GFP_KERNEL), 0);
	}
	svc_pool_ext_layout(pools, ext, 2);
	serv->sv_is_pooled = true;
	serv->sv_pools = pools;
	serv->sv_pool_ext = ext;
	thr->rq_server = serv;
	thr->rq_pool = &pools[0];

	r = lwq_dequeue(&e->serv->sv_pools[0].sp_rtc_rqsts,
			struct svc_rtc_rqst, qnode);
	KUNIT_ASSERT_NOT_NULL(test, r);
	lwq_enqueue(&r->qnode, &pools[1].sp_rtc_rqsts);
	KUNIT_EXPECT_TRUE(test, svc_rtc_thread_steal(thr));
	KUNIT_EXPECT_FALSE(test, svc_rtc_thread_steal(thr));
	KUNIT_EXPECT_TRUE(test, lwq_empty(&pools[1].sp_rtc_rqsts));
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&ext[0].steals), 1);
	for (i = 0; i < 2; i++)
		percpu_counter_destroy(&ext[i].steals);
	/* No second receive: the thief ran the record the work item took. */
	KUNIT_EXPECT_EQ(test, rtc_e2e_recvs(e), 2);
	rtc_e2e_expect_identical(test, e);
	rtc_e2e_done(test, e);
}

/* Async: no reply until the completion; then the thread path's bytes. */
static void rtc_e2e_async_complete(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b, c;

	rtc_e2e_ref(test, e);
	e->mode = RTC_M_ASYNC;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_EXPECT_EQ(test, b.async_submitted - a.async_submitted, 1);
	rtc_e2e_expect_no_reply(test, e);
	KUNIT_ASSERT_NOT_NULL(test, e->pending);
	KUNIT_EXPECT_EQ(test, rtc_active(e->serv), 1);

	svc_rtc_complete(e->pending);
	drain_workqueue(e->serv->sv_rtc_wq);
	svc_rtc_stats_sum(&c);
	KUNIT_EXPECT_EQ(test, c.fast_completed - a.fast_completed, 1);
	rtc_e2e_expect_identical(test, e);
	rtc_e2e_done(test, e);
}

static unsigned long rtc_vs_count(struct rtc_e2e *e)
{
	unsigned long n = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		n += per_cpu_ptr(e->serv->sv_stats->vs_count[RTC_VERS],
				 cpu)[RTC_PROC_FAST];
	return n;
}

/* vs_count: once per call, whichever path or paths it took. */
static void rtc_e2e_vs_count_once(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_stat *st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	struct svc_rtc_stats a, b;
	struct svc_rqst *thr;

	KUNIT_ASSERT_NOT_NULL(test, st);
	st->program = &rtc_real_program;
	KUNIT_ASSERT_EQ(test, svc_stat_alloc_counts(st), 0);
	e->serv->sv_stats = st;

	rtc_e2e_ref(test, e);			/* thread path */
	KUNIT_EXPECT_EQ(test, rtc_vs_count(e), 1);
	rtc_e2e_kick(test, e, &a, &b);		/* synchronous fast hit */
	KUNIT_EXPECT_EQ(test, b.fast_completed - a.fast_completed, 1);
	KUNIT_EXPECT_EQ(test, rtc_vs_count(e), 2);

	e->mode = RTC_M_MISS;			/* hand-off: the rerun counts */
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_MISS), 1);
	KUNIT_EXPECT_EQ(test, rtc_vs_count(e), 2);
	thr = svc_rqst_alloc(e->serv, &e->serv->sv_pools[0], NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, thr);
	KUNIT_EXPECT_TRUE(test, svc_rtc_thread_run(thr));
	svc_rqst_free(thr);
	KUNIT_EXPECT_EQ(test, rtc_vs_count(e), 3);

	e->mode = RTC_M_ASYNC;			/* counted when it is sent */
	e->pending = NULL;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_EXPECT_EQ(test, rtc_vs_count(e), 3);
	KUNIT_ASSERT_NOT_NULL(test, e->pending);
	svc_rtc_complete(e->pending);
	drain_workqueue(e->serv->sv_rtc_wq);
	KUNIT_EXPECT_EQ(test, rtc_vs_count(e), 4);

	rtc_e2e_done(test, e);
	svc_stat_free_counts(st);
}

/* A completion that beats its submitter's return is ordered after it. */
static void rtc_e2e_early_complete(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;

	rtc_e2e_ref(test, e);
	e->mode = RTC_M_EARLY;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_EXPECT_EQ(test, b.async_submitted - a.async_submitted, 1);
	KUNIT_EXPECT_EQ(test, b.fast_completed - a.fast_completed, 1);
	rtc_e2e_expect_identical(test, e);
	rtc_e2e_done(test, e);
}

/* Submitted, then the connection closes, then the I/O completes. */
static void rtc_e2e_teardown_inflight(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b, c;

	e->mode = RTC_M_ASYNC;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_ASSERT_NOT_NULL(test, e->pending);
	rtc_e2e_close(test, e);
	svc_rtc_complete(e->pending);
	drain_workqueue(e->serv->sv_rtc_wq);
	svc_rtc_stats_sum(&c);
	/* Released unsent; the pool rqst and its xprt ref are returned. */
	rtc_e2e_expect_no_reply(test, e);
	KUNIT_EXPECT_EQ(test, c.fast_completed - a.fast_completed, 0);
	rtc_e2e_done(test, e);
}

/*
 * A connection stops with more than a batch of replies on its FIFO and
 * a call parked on I/O that completes after the stop.  Every reply is
 * released unsent, the completed call's too, and the work item does not
 * queue itself again once the connection is dead.
 */
static void rtc_e2e_stop_full(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct rtc_send_set *set = kunit_kzalloc(test, sizeof(*set), GFP_KERNEL);
	struct svc_rtc_stats a, b, c, d;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, set);
	e->mode = RTC_M_ASYNC;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_ASSERT_NOT_NULL(test, e->pending);
	rtc_send_set_init(set);
	for (i = 0; i < RTC_NSENDS; i++)
		llist_add(&set->sends[i].send.node, &e->xprt->xpt_rtc->sendq);

	svc_rtc_stats_sum(&c);
	/* svc_delete_xprt(): XPT_DEAD, then svc_rtc_xprt_stop() */
	rtc_e2e_close(test, e);
	KUNIT_EXPECT_EQ(test, set->nlog, RTC_NSENDS);
	svc_rtc_complete(e->pending);
	drain_workqueue(e->serv->sv_rtc_wq);
	svc_rtc_stats_sum(&d);

	for (i = 0; i < RTC_NSENDS; i++) {
		KUNIT_EXPECT_EQ(test, set->log[i], i);
		KUNIT_EXPECT_TRUE(test, set->dead[i]);
		KUNIT_EXPECT_FALSE(test, set->locked[i]);
	}
	rtc_e2e_expect_no_reply(test, e);
	KUNIT_EXPECT_EQ(test, d.fast_completed - a.fast_completed, 0);
	KUNIT_EXPECT_EQ(test, d.budget_exhausted - c.budget_exhausted, 0);
	KUNIT_EXPECT_NULL(test, e->xprt->xpt_rtc->pending);
	KUNIT_EXPECT_TRUE(test, llist_empty(&e->xprt->xpt_rtc->sendq));
	KUNIT_EXPECT_TRUE(test, llist_empty(&e->xprt->xpt_rtc->done));
	rtc_e2e_done(test, e);
}

static void rtc_real_send_calls(struct kunit *test, struct rtc_real *r,
				u32 first, unsigned int n)
{
	__be32 *buf = kunit_kcalloc(test, n * RTC_REAL_CALL_WORDS,
				    sizeof(*buf), GFP_KERNEL);
	struct msghdr msg = { };
	struct kvec iov;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	for (i = 0; i < n; i++) {
		__be32 *p = buf + i * RTC_REAL_CALL_WORDS;
		const u32 w[RTC_REAL_CALL_WORDS] = {
			RPC_LAST_STREAM_FRAGMENT |
				(RTC_REAL_CALL_WORDS - 1) * 4,
			first + i, RPC_CALL, RPC_VERSION, RTC_PROG, RTC_VERS,
			RTC_PROC_FAST, RPC_AUTH_NULL, 0, RPC_AUTH_NULL, 0,
			first + i, RTC_REAL_COUNT,
		};
		unsigned int j;

		for (j = 0; j < RTC_REAL_CALL_WORDS; j++)
			p[j] = cpu_to_be32(w[j]);
	}
	iov.iov_base = buf;
	iov.iov_len = n * RTC_REAL_CALL_WORDS * sizeof(*buf);
	KUNIT_ASSERT_EQ(test, kernel_sendmsg(r->client, &msg, &iov, 1,
					     iov.iov_len), (int)iov.iov_len);
}

/* Read @n replies to calls @first on, and check each one's every word. */
static void rtc_real_read_replies(struct kunit *test, struct rtc_real *r,
				  u32 first, unsigned int n)
{
	const size_t len = n * RTC_REAL_REPLY_WORDS * sizeof(__be32);
	__be32 *buf = kunit_kzalloc(test, len, GFP_KERNEL);
	unsigned long deadline = jiffies + msecs_to_jiffies(RTC_REAL_WAIT_MS);
	size_t got = 0;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	while (got < len && time_before(jiffies, deadline)) {
		struct msghdr msg = { .msg_flags = MSG_DONTWAIT };
		struct kvec iov = {
			.iov_base = (u8 *)buf + got,
			.iov_len = len - got,
		};
		int ret = kernel_recvmsg(r->client, &msg, &iov, 1, iov.iov_len,
					 MSG_DONTWAIT);

		if (ret > 0)
			got += ret;
		else if (ret == -EAGAIN)
			msleep(1);
		else
			break;
	}
	KUNIT_ASSERT_EQ(test, got, len);
	for (i = 0; i < n; i++) {
		const __be32 *p = buf + i * RTC_REAL_REPLY_WORDS;
		const u32 x = first + i;
		unsigned int j;

		KUNIT_EXPECT_EQ(test, be32_to_cpu(p[0]),
				RPC_LAST_STREAM_FRAGMENT |
				(RTC_REAL_REPLY_WORDS - 1) * 4);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(p[1]), x);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(p[2]), (u32)RPC_REPLY);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(p[3]), (u32)RPC_MSG_ACCEPTED);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(p[6]), (u32)RPC_SUCCESS);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(p[7]), RTC_REAL_COUNT);
		for (j = 0; j < RTC_REAL_COUNT; j++)
			KUNIT_EXPECT_EQ(test, be32_to_cpu(p[8 + j]),
					x * 2654435761u + j);
	}
}

/*
 * TCP flat combining (svcsock.c), on rtc_real_new()'s accepted
 * connection: a real svc_sock with svc_tcp_ops, of a real service.  Each
 * reply sender holds its own svc_rqst, from svc_rqst_alloc() with its
 * pages from svc_alloc_arg(), its reply in rq_res as svc_process() sets
 * it up.  Every record goes out on the socket, and the client reads them
 * back.  The svc_tcp_kunit_hooks send hook only watches (which sender
 * sent each record, and that it held xpt_mutex); the wait hook marks a
 * queued sender parked.
 */
#define RTC_TCP_NSENDERS	(3 * SVC_TCP_SEND_BATCH + 1)
/* So long that a sender left to its timeout shows in the elapsed time. */
#define RTC_TCP_WAIT_MS		30000
/* A record sent by a task that is not one of the senders */
#define RTC_TCP_NOBODY		UINT_MAX

struct rtc_tcp_set;

struct rtc_tcp_sender {
	struct work_struct	work;
	struct rtc_tcp_set	*set;
	struct svc_rqst		*rqstp;		/* NULL: a backchannel Call */
	struct xdr_buf		*xdr;		/* rqstp's rq_res, or bc_xdr */
	struct xdr_buf		bc_xdr;		/* a backchannel Call's */
	/* The kworker running this sender, while it runs */
	struct task_struct	*running;
	/* Its trylock failed and it is about to sleep (the wait hook ran) */
	bool			parked;
	int			result;
};

struct rtc_tcp_set {
	struct rtc_real		*r;
	struct svc_sock		*svsk;		/* r's connection */
	struct rtc_tcp_sender	senders[RTC_TCP_NSENDERS];
	unsigned int		nsenders;
	/* Written by the send hook, under xpt_mutex, in send order */
	unsigned int		log[RTC_TCP_NSENDERS];	/* whose record */
	unsigned int		by[RTC_TCP_NSENDERS];	/* sent by sender */
	unsigned int		nlog;
	unsigned int		bad;
};

static struct rtc_tcp_set *rtc_tcp_cur;

/* The sender running in this task, if any: one sender per kworker at a time. */
static unsigned int rtc_tcp_sender_id(struct rtc_tcp_set *set)
{
	unsigned int i;

	for (i = 0; i < set->nsenders; i++)
		if (READ_ONCE(set->senders[i].running) == current)
			return i;
	return RTC_TCP_NOBODY;
}

/*
 * Log each record about to be sent on the current test's svc_sock, then
 * let it be sent (return false): the hook watches and replaces nothing.
 * The senders run in kworkers, where kunit_get_current_test() is NULL,
 * so the test is found through rtc_tcp_cur rather than through current.
 */
static bool rtc_tcp_sendmsg(struct svc_sock *svsk, struct svc_rqst *rqstp,
			    struct xdr_buf *xdr, rpc_fraghdr marker, int *sent)
{
	struct rtc_tcp_set *set = READ_ONCE(rtc_tcp_cur);
	unsigned int i;

	if (!set || svsk != set->svsk)
		return false;
	for (i = 0; i < set->nsenders; i++)
		if (set->senders[i].xdr == xdr)
			break;
	if (i == set->nsenders ||
	    !mutex_is_locked(&svsk->sk_xprt.xpt_mutex) ||
	    set->senders[i].rqstp != rqstp ||
	    marker != cpu_to_be32(RPC_LAST_STREAM_FRAGMENT | xdr->len) ||
	    set->nlog >= RTC_TCP_NSENDERS) {
		set->bad++;
	} else {
		set->log[set->nlog] = i;
		set->by[set->nlog] = rtc_tcp_sender_id(set);
		set->nlog++;
	}
	return false;
}

/*
 * Called by a sender whose trylock failed, just before it sleeps: from
 * here on it sends nothing until it is handed the role, its record is
 * sent, or its wait times out.
 */
static unsigned long rtc_tcp_wait_jiffies(const struct svc_sock *svsk)
{
	struct rtc_tcp_set *set = READ_ONCE(rtc_tcp_cur);
	unsigned int id;

	if (!set || svsk != set->svsk)
		return 0;
	id = rtc_tcp_sender_id(set);
	if (id != RTC_TCP_NOBODY)
		WRITE_ONCE(set->senders[id].parked, true);
	return msecs_to_jiffies(RTC_TCP_WAIT_MS);
}

static const struct svc_tcp_kunit_hooks rtc_tcp_hooks = {
	.sendmsg	= rtc_tcp_sendmsg,
	.wait		= rtc_tcp_wait_jiffies,
};

static void rtc_tcp_sender_fn(struct work_struct *work)
{
	struct rtc_tcp_sender *s = container_of(work, struct rtc_tcp_sender,
						work);

	WRITE_ONCE(s->running, current);
	s->result = __svc_tcp_send(s->set->svsk, s->rqstp, s->xdr,
				   cpu_to_be32(RPC_LAST_STREAM_FRAGMENT |
					       s->xdr->len));
	WRITE_ONCE(s->running, NULL);
}

/*
 * Start the senders one at a time, each parked (queued, trylock failed,
 * about to sleep) before the next starts, so that queue order is index
 * order and no sender's trylock can still win after the caller's
 * release.  The caller holds xpt_mutex.  False if one did not park.
 */
static bool rtc_tcp_start(struct rtc_tcp_set *set)
{
	unsigned int i, tries;

	for (i = 0; i < set->nsenders; i++) {
		queue_work(system_unbound_wq, &set->senders[i].work);
		for (tries = 0; !READ_ONCE(set->senders[i].parked); tries++) {
			if (tries == 20000)
				return false;
			usleep_range(200, 500);
		}
	}
	return true;
}

/*
 * Wait for every sender to return, then disarm the hooks.  Runs on the
 * pass path before the checks, and again as a kunit action at test exit
 * (harmless twice), so a failed assertion cannot leave them armed.
 */
static void rtc_tcp_cleanup(void *data)
{
	struct rtc_tcp_set *set = data;
	unsigned int i;

	for (i = 0; i < set->nsenders; i++)
		flush_work(&set->senders[i].work);
	RCU_INIT_POINTER(svc_tcp_kunit_hooks, NULL);
	WRITE_ONCE(rtc_tcp_cur, NULL);
	/* No caller is left inside the hooks, or reading set, after this. */
	synchronize_rcu();
}

/* Sender @i's record: i + 1 words, word j being (i << 16) | j. */
static unsigned int rtc_tcp_record_len(unsigned int i)
{
	return (i + 1) * sizeof(__be32);
}

static void rtc_tcp_record_fill(__be32 *p, unsigned int i)
{
	unsigned int j;

	for (j = 0; j <= i; j++)
		p[j] = cpu_to_be32(i << 16 | j);
}

static void rtc_tcp_rqst_free(void *data)
{
	svc_rqst_free(data);
}

/*
 * A reply of @len bytes on @set's connection, from a request as a server
 * thread holds one: rq_res as svc_process() sets it up, the reply in its
 * head, in rq_respages[0].
 */
static struct svc_rqst *rtc_tcp_reply_new(struct kunit *test,
					  struct rtc_tcp_set *set,
					  unsigned int i)
{
	struct svc_serv *serv = set->r->serv;
	struct svc_rqst *rqstp;
	struct xdr_buf *res;

	rqstp = svc_rqst_alloc(serv, &serv->sv_pools[0], NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, rqstp);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				rtc_tcp_rqst_free, rqstp), 0);
	KUNIT_ASSERT_TRUE(test, svc_alloc_arg(rqstp));
	rqstp->rq_xprt = &set->svsk->sk_xprt;
	res = &rqstp->rq_res;
	rqstp->rq_next_page = &rqstp->rq_respages[1];
	res->head[0].iov_base = page_address(rqstp->rq_respages[0]);
	res->head[0].iov_len = rtc_tcp_record_len(i);
	res->pages = rqstp->rq_next_page;
	res->page_base = 0;
	res->page_len = 0;
	res->buflen = PAGE_SIZE;
	res->tail[0].iov_base = NULL;
	res->tail[0].iov_len = 0;
	res->len = rtc_tcp_record_len(i);
	rtc_tcp_record_fill(res->head[0].iov_base, i);
	return rqstp;
}

/*
 * @nsenders senders on a real connection: every third one a backchannel
 * Call (its message in a kmalloc'd buffer, as an rpc_rqst's is), the rest
 * replies.  The client's window is the default: the records fit in it.
 */
static struct rtc_tcp_set *rtc_tcp_set_new(struct kunit *test,
					   unsigned int nsenders)
{
	struct rtc_tcp_set *set = kunit_kzalloc(test, sizeof(*set), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, set);
	set->r = rtc_real_open(test, &rtc_e2e_ops, false, true);
	set->svsk = container_of(rtc_real_conn(set->r), struct svc_sock,
				 sk_xprt);
	set->nsenders = nsenders;
	for (i = 0; i < nsenders; i++) {
		struct rtc_tcp_sender *s = &set->senders[i];

		INIT_WORK(&s->work, rtc_tcp_sender_fn);
		s->set = set;
		if (i % 3) {
			s->rqstp = rtc_tcp_reply_new(test, set, i);
			s->xdr = &s->rqstp->rq_res;
		} else {
			__be32 *buf = kunit_kzalloc(test, rtc_tcp_record_len(i),
						    GFP_KERNEL);

			KUNIT_ASSERT_NOT_NULL(test, buf);
			rtc_tcp_record_fill(buf, i);
			s->bc_xdr.head[0].iov_base = buf;
			s->bc_xdr.head[0].iov_len = rtc_tcp_record_len(i);
			s->bc_xdr.len = rtc_tcp_record_len(i);
			s->bc_xdr.buflen = rtc_tcp_record_len(i);
			s->xdr = &s->bc_xdr;
		}
	}
	/* Registered after the allocations, so it runs before they go. */
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, rtc_tcp_cleanup, set),
			0);
	WRITE_ONCE(rtc_tcp_cur, set);
	rcu_assign_pointer(svc_tcp_kunit_hooks, &rtc_tcp_hooks);
	return set;
}

/*
 * The client reads every record, in queue order, each whole: the bytes
 * on the stream are the ones each sender queued.
 */
static void rtc_tcp_read_records(struct kunit *test, struct rtc_tcp_set *set)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(RTC_REAL_WAIT_MS);
	size_t len = 0, got = 0, off = 0;
	unsigned int i, j;
	__be32 *buf;

	for (i = 0; i < set->nsenders; i++)
		len += sizeof(__be32) + rtc_tcp_record_len(i);
	if (!len)
		return;
	buf = kunit_kzalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	while (got < len && time_before(jiffies, deadline)) {
		struct msghdr msg = { .msg_flags = MSG_DONTWAIT };
		struct kvec iov = {
			.iov_base = (u8 *)buf + got,
			.iov_len = len - got,
		};
		int ret = kernel_recvmsg(set->r->client, &msg, &iov, 1,
					 iov.iov_len, MSG_DONTWAIT);

		if (ret > 0)
			got += ret;
		else if (ret == -EAGAIN)
			msleep(1);
		else
			break;
	}
	KUNIT_ASSERT_EQ(test, got, len);
	for (i = 0; i < set->nsenders; i++) {
		const __be32 *p = buf + off;

		KUNIT_EXPECT_EQ(test, be32_to_cpu(p[0]),
				RPC_LAST_STREAM_FRAGMENT |
				rtc_tcp_record_len(i));
		for (j = 0; j <= i; j++)
			KUNIT_EXPECT_EQ(test, be32_to_cpu(p[1 + j]),
					i << 16 | j);
		off += 1 + i + 1;
	}
}

/*
 * Every rtc pass on the connection flushed: no reply left queued,
 * xpt_mutex free, and no run or rqst of the service in use.
 */
static void rtc_tcp_set_done(struct kunit *test, struct rtc_tcp_set *set)
{
	struct svc_xprt *xprt = &set->svsk->sk_xprt;
	struct svc_rtc_conn *conn = xprt->xpt_rtc;

	rtc_tcp_cleanup(set);
	flush_work(&conn->work);
	flush_work(&conn->work_alt);
	flush_work(&conn->work);
	KUNIT_EXPECT_NULL(test, conn->pending);
	KUNIT_EXPECT_TRUE(test, llist_empty(&conn->sendq));
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&xprt->xpt_mutex));
	KUNIT_EXPECT_EQ(test, rtc_active(set->r->serv), 0);
}

/*
 * Every record sent once, under xpt_mutex, in queue order; every sender
 * got its own result; no sender sent more than its bound; the mutex ends
 * free with nothing queued.
 */
static void rtc_tcp_expect_done(struct kunit *test, struct rtc_tcp_set *set,
				u64 start)
{
	struct svc_sock *svsk = set->svsk;
	unsigned int i, k, n;

	KUNIT_EXPECT_EQ(test, set->bad, 0U);
	KUNIT_EXPECT_EQ(test, set->nlog, set->nsenders);
	for (k = 0; k < set->nlog; k++)
		KUNIT_EXPECT_EQ(test, set->log[k], k);
	for (i = 0; i < set->nsenders; i++) {
		struct rtc_tcp_sender *s = &set->senders[i];
		unsigned int max = SVC_TCP_SEND_BATCH;

		KUNIT_EXPECT_EQ(test, s->result,
				(int)(s->xdr->len + sizeof(__be32)));
		if (s->rqstp)
			max += SVC_TCP_COMBINE_BUDGET;
		for (n = 0, k = 0; k < set->nlog; k++)
			n += set->by[k] == i;
		KUNIT_EXPECT_LE(test, n, max);
	}
	/* Nothing waited out its timeout: the role was handed on each time. */
	KUNIT_EXPECT_LT(test, ktime_get_ns() - start,
			(u64)RTC_TCP_WAIT_MS * NSEC_PER_MSEC / 2);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&svsk->sk_xprt.xpt_mutex));
	KUNIT_EXPECT_TRUE(test, llist_empty(&svsk->sk_send_queue));
	KUNIT_EXPECT_NULL(test, svsk->sk_send_held);
	rtc_tcp_read_records(test, set);
}

/*
 * Senders queued behind a holder: the holder's release hands the role to
 * the oldest, and each combiner sends a bounded run before handing on.
 */
static void rtc_tcp_combine_fifo(struct kunit *test)
{
	struct rtc_tcp_set *set = rtc_tcp_set_new(test, RTC_TCP_NSENDERS);
	struct svc_xprt *xprt = &set->svsk->sk_xprt;
	unsigned int k;
	bool queued;
	u64 start;

	mutex_lock(&xprt->xpt_mutex);
	queued = rtc_tcp_start(set);
	start = ktime_get_ns();
	svc_tcp_xpo_send_unlock(xprt);
	rtc_tcp_cleanup(set);
	KUNIT_EXPECT_TRUE(test, queued);
	rtc_tcp_expect_done(test, set, start);
	/* The releasing holder (this task) sent none of them. */
	for (k = 0; k < set->nlog; k++)
		KUNIT_EXPECT_NE(test, set->by[k], RTC_TCP_NOBODY);
	rtc_tcp_set_done(test, set);
}

struct rtc_tcp_gate {
	struct svc_rtc_send	send;
	struct rtc_tcp_set	*set;
	bool			locked;
	bool			queued;
};

/* An rtc FIFO reply whose "send" queues the TCP senders behind it. */
static void rtc_tcp_gate_fn(struct svc_xprt *xprt, struct svc_rtc_send *send,
			    bool dead)
{
	struct rtc_tcp_gate *g = container_of(send, struct rtc_tcp_gate, send);

	g->locked = !dead && mutex_is_locked(&xprt->xpt_mutex);
	g->queued = !dead && rtc_tcp_start(g->set);
}

/*
 * The rtc FIFO's release, with senders queued during its batch, sends
 * none of them (the work item stays within its own budget) and hands the
 * role to the oldest, which sends its own record first.
 */
static void rtc_tcp_rtc_release_hands_off(struct kunit *test)
{
	struct rtc_tcp_gate *g = kunit_kzalloc(test, sizeof(*g), GFP_KERNEL);
	struct rtc_tcp_set *set;
	struct svc_xprt *xprt;
	unsigned int k;
	u64 start;

	KUNIT_ASSERT_NOT_NULL(test, g);
	set = rtc_tcp_set_new(test, SVC_TCP_SEND_BATCH + 2);
	xprt = &set->svsk->sk_xprt;
	g->send.fn = rtc_tcp_gate_fn;
	g->set = set;
	llist_add(&g->send.node, &xprt->xpt_rtc->sendq);
	start = ktime_get_ns();
	KUNIT_EXPECT_EQ(test, svc_rtc_drain_sends(xprt->xpt_rtc, false), 1U);
	rtc_tcp_cleanup(set);
	KUNIT_EXPECT_TRUE(test, g->locked);
	KUNIT_EXPECT_TRUE(test, g->queued);
	rtc_tcp_expect_done(test, set, start);
	/* The rtc release (this task) sent none of them. */
	for (k = 0; k < set->nlog; k++)
		KUNIT_EXPECT_NE(test, set->by[k], RTC_TCP_NOBODY);
	if (set->nlog)
		KUNIT_EXPECT_EQ(test, set->by[0], 0U);
	rtc_tcp_set_done(test, set);
}

/*
 * A drain that misses xpt_mutex sends nothing, sets WANT and returns;
 * the holder's release clears WANT and kicks the work item, whose pass
 * sends the reply exactly once, under the mutex.  Deterministic order:
 * this task is the holder.
 */
static void rtc_s0_miss_release_kicks(struct kunit *test)
{
	struct rtc_s0_send *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct rtc_tcp_set *set;
	struct svc_rtc_conn *conn;
	struct svc_xprt *xprt;
	struct svc_s0_stats st;

	KUNIT_ASSERT_NOT_NULL(test, s);
	set = rtc_tcp_set_new(test, 0);
	xprt = &set->svsk->sk_xprt;
	conn = xprt->xpt_rtc;
	s->send.fn = rtc_s0_send_fn;
	rtc_s0_stats_begin(test, &st);

	mutex_lock(&xprt->xpt_mutex);
	llist_add(&s->send.node, &conn->sendq);
	KUNIT_EXPECT_EQ(test, svc_rtc_drain_sends(conn, false), 0U);
	KUNIT_EXPECT_TRUE(test, conn->drain_missed);
	KUNIT_EXPECT_TRUE(test, test_bit(SVC_RTC_SEND_WANT, &conn->flags));
	KUNIT_EXPECT_EQ(test, atomic_read(&s->calls), 0);
	svc_tcp_xpo_send_unlock(xprt);
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_SEND_WANT, &conn->flags));
	rtc_s0_flush(conn);

	KUNIT_EXPECT_EQ(test, atomic_read(&s->calls), 1);
	KUNIT_EXPECT_TRUE(test, s->locked);
	KUNIT_EXPECT_FALSE(test, conn->drain_missed);
	KUNIT_EXPECT_EQ(test, conn->calls_since_miss, 0U);
	KUNIT_EXPECT_NULL(test, conn->pending);
	KUNIT_EXPECT_TRUE(test, llist_empty(&conn->sendq));
	rtc_s0_stats_expect(test, &st, 1, 0, 1);
	rtc_tcp_set_done(test, set);
}

/*
 * The holder unlocks, the drain's next trylock wins before the holder
 * tests WANT: the win clears WANT (self_clear) and the holder's late
 * test finds it clear and kicks nothing.  Deterministic order: this task
 * plays both sides, the holder's unlock and its WANT test split.
 */
static void rtc_s0_win_clears_want(struct kunit *test)
{
	struct rtc_s0_send *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct rtc_tcp_set *set;
	struct svc_rtc_conn *conn;
	struct svc_xprt *xprt;
	struct svc_s0_stats st;

	KUNIT_ASSERT_NOT_NULL(test, s);
	set = rtc_tcp_set_new(test, 0);
	xprt = &set->svsk->sk_xprt;
	conn = xprt->xpt_rtc;
	s->send.fn = rtc_s0_send_fn;
	rtc_s0_stats_begin(test, &st);

	mutex_lock(&xprt->xpt_mutex);
	llist_add(&s->send.node, &conn->sendq);
	KUNIT_EXPECT_EQ(test, svc_rtc_drain_sends(conn, false), 0U);
	KUNIT_EXPECT_TRUE(test, test_bit(SVC_RTC_SEND_WANT, &conn->flags));
	mutex_unlock(&xprt->xpt_mutex);
	KUNIT_EXPECT_EQ(test, svc_rtc_drain_sends(conn, false), 1U);
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_SEND_WANT, &conn->flags));
	KUNIT_EXPECT_FALSE(test, conn->drain_missed);
	smp_mb();
	svc_rtc_send_released(xprt);
	rtc_s0_flush(conn);

	KUNIT_EXPECT_EQ(test, atomic_read(&s->calls), 1);
	KUNIT_EXPECT_TRUE(test, s->locked);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&xprt->xpt_mutex));
	rtc_s0_stats_expect(test, &st, 1, 1, 0);
	rtc_tcp_set_done(test, set);
}

struct rtc_s0_holder {
	struct work_struct	work;
	struct svc_xprt		*xprt;
	struct completion	locked;
	unsigned int		hold_us;
};

/* Take xpt_mutex, hold it a while, release through the S-0 helper. */
static void rtc_s0_holder_fn(struct work_struct *work)
{
	struct rtc_s0_holder *h = container_of(work, struct rtc_s0_holder,
					       work);

	mutex_lock(&h->xprt->xpt_mutex);
	complete(&h->locked);
	if (h->hold_us)
		udelay(h->hold_us);
	svc_tcp_xpo_send_unlock(h->xprt);
}

#define RTC_S0_RACE_ITERS	2000

/*
 * No lost reply when a release races the miss: two kworkers, racing
 * (not a fixed order).  Odd rounds wait until the holder has the mutex
 * (the drain then misses, and the release lands somewhere in or after
 * the miss sequence); even rounds do not wait.  Each round a holder kworker takes and releases
 * xpt_mutex while a reply is queued with svc_rtc_queue_send(), whose
 * pass drains it.  After the holder and every pass are flushed the
 * reply must have been sent exactly once: a miss whose release kick
 * was lost would leave it queued (the pass does not kick itself after a
 * miss).  At the end WANT is clear and, with counters, every miss's
 * WANT was cleared once.
 */
static void rtc_s0_release_races_miss(struct kunit *test)
{
	struct rtc_s0_send *sends;
	struct rtc_s0_holder h;
	struct rtc_tcp_set *set;
	struct svc_rtc_conn *conn;
	struct svc_xprt *xprt;
	struct svc_s0_stats st;
	unsigned int i, lost = 0, twice = 0;

	sends = kunit_kcalloc(test, RTC_S0_RACE_ITERS, sizeof(*sends),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sends);
	set = rtc_tcp_set_new(test, 0);
	xprt = &set->svsk->sk_xprt;
	conn = xprt->xpt_rtc;
	h.xprt = xprt;
	init_completion(&h.locked);
	INIT_WORK_ONSTACK(&h.work, rtc_s0_holder_fn);
	rtc_s0_stats_begin(test, &st);

	for (i = 0; i < RTC_S0_RACE_ITERS; i++) {
		struct rtc_s0_send *s = &sends[i];

		s->send.fn = rtc_s0_send_fn;
		h.hold_us = get_random_u32_below(i & 1 ? 200 : 20);
		reinit_completion(&h.locked);
		queue_work(system_unbound_wq, &h.work);
		if (i & 1)
			wait_for_completion(&h.locked);
		svc_rtc_queue_send(xprt, &s->send);
		flush_work(&h.work);
		rtc_s0_flush(conn);
		lost += atomic_read(&s->calls) == 0;
		twice += atomic_read(&s->calls) > 1;
		if (atomic_read(&s->calls) == 0)
			break;
	}
	destroy_work_on_stack(&h.work);
	KUNIT_EXPECT_EQ(test, lost, 0U);
	KUNIT_EXPECT_EQ(test, twice, 0U);
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_SEND_WANT, &conn->flags));
	KUNIT_EXPECT_NULL(test, conn->pending);
	KUNIT_EXPECT_TRUE(test, llist_empty(&conn->sendq));
#if IS_ENABLED(CONFIG_SUNRPC_DEBUG)
	{
		struct svc_s0_stats now;

		svc_s0_stats_sum(&now);
		KUNIT_EXPECT_EQ(test, now.drain_miss - st.drain_miss,
				(now.drain_self_clear - st.drain_self_clear) +
				(now.drain_recheck_hit - st.drain_recheck_hit));
		kunit_info(test, "misses %llu second_win %llu\n",
			   now.drain_miss - st.drain_miss,
			   now.drain_second_win - st.drain_second_win);
		KUNIT_EXPECT_EQ(test, svc_s0_stats_set("0", NULL), 0);
	}
#endif
	/* A stranded reply is released unsent when the service goes. */
	rtc_tcp_set_done(test, set);
}

/*
 * The first call arms the work items' rqst pool and goes to the thread
 * while it fills (svc_rtc_pool_arm()); one call at a time until a reply
 * comes from a work item.
 */
static void rtc_real_warm(struct kunit *test, struct rtc_real *r, u32 *xid)
{
	struct svc_rtc_stats a, b;
	unsigned int i;

	svc_rtc_stats_sum(&a);
	for (i = 0; i < 100; i++) {
		rtc_real_send_calls(test, r, *xid, 1);
		rtc_real_read_replies(test, r, *xid, 1);
		(*xid)++;
		svc_rtc_stats_sum(&b);
		if (b.fast_completed != a.fast_completed)
			return;
		msleep(10);
	}
	KUNIT_FAIL(test, "no call was served on the work item");
}

/*
 * A receive held back for a full send queue releases the transport, and
 * the write-space callback resumes it.  With the bound at one byte, a
 * work item takes no call while a reply is unacknowledged.  The client
 * sends more calls than its window has room for replies and reads none:
 * the window closes, the replies stay in the server's send queue, and
 * the receive is held back with calls left unread.  The transport must
 * then be free (no XPT_BUSY), or no enqueue reaches it again, and the
 * service's teardown waits forever.  The client then reads: the window
 * opens, ACKs shrink the queue, and every call is answered, in order.
 */
static void rtc_real_send_full_resumed(struct kunit *test)
{
	struct rtc_real *r = rtc_real_new(test);
	struct svc_xprt *xprt = rtc_real_conn(r);
	unsigned long deadline, still;
	struct svc_rtc_stats a, b;
	unsigned int i;
	u64 held, ran;
	u32 xid = 1;

	rtc_real_warm(test, r, &xid);
	svc_rtc_stats_sum(&a);
	held = svc_rtc_kunit_send_full();
	svc_rtc_kunit_send_max(1);
	rtc_real_send_calls(test, r, xid, RTC_REAL_CALLS);

	/* Held back once the window is shut: no run for RTC_REAL_STILL_MS. */
	deadline = jiffies + msecs_to_jiffies(RTC_REAL_WAIT_MS);
	still = jiffies;
	ran = a.runs;
	do {
		msleep(10);
		svc_rtc_stats_sum(&b);
		if (b.runs != ran) {
			ran = b.runs;
			still = jiffies;
		}
	} while (time_before(jiffies, still +
				     msecs_to_jiffies(RTC_REAL_STILL_MS)) &&
		 time_before(jiffies, deadline));
	KUNIT_ASSERT_TRUE(test, time_after_eq(jiffies, still +
				msecs_to_jiffies(RTC_REAL_STILL_MS)));
	KUNIT_EXPECT_GT(test, svc_rtc_kunit_send_full() - held, 0ULL);
	KUNIT_EXPECT_LT(test, b.fast_completed - a.fast_completed,
			(u64)RTC_REAL_CALLS);
	KUNIT_EXPECT_TRUE(test, test_bit(XPT_DATA, &xprt->xpt_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(XPT_BUSY, &xprt->xpt_flags));

	rtc_real_read_replies(test, r, xid, RTC_REAL_CALLS);
	svc_rtc_stats_sum(&b);
	KUNIT_EXPECT_EQ(test, b.fast_completed - a.fast_completed,
			(u64)RTC_REAL_CALLS);
	/*
	 * A header that comes in split waits on the work item for the rest
	 * (partial): counted with the fallbacks, but not one to a thread.
	 */
	for (i = 0; i < SVC_RTC_NR_REASONS; i++)
		if (i != SVC_RTC_FB_PARTIAL)
			KUNIT_EXPECT_EQ_MSG(test, RTC_FB(a, b, i), 0ULL,
					    "fallback reason %u of enum svc_rtc_reason",
					    i);
}

/* M2: a miss hands off with its region credit returned; the rerun admits. */
static void rtc_e2e_region_handoff_balanced(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	const struct svc_xprt_ops *real_ops = e->xprt->xpt_ops;
	struct svc_xprt_ops *ops = kunit_kmalloc(test, sizeof(*ops),
						 GFP_KERNEL);
	struct svc_rtc_stats a, b;
	struct svc_rqst *thr;

	KUNIT_ASSERT_NOT_NULL(test, ops);
	rtc_e2e_ref(test, e);
	/*
	 * The faked admission (RTC_M_REGION) is given back to its count,
	 * not to svc_tcp_ops' region code: its ops with that one replaced.
	 */
	*ops = *real_ops;
	ops->xpo_rx_region_unconfine = rtc_region_unconfine;
	e->xprt->xpt_ops = ops;
	e->mode = RTC_M_REGION;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_MISS), 1);
	/* Released before the thread could see it: no double admission. */
	KUNIT_EXPECT_EQ(test, e->region_held, 0);
	thr = svc_rqst_alloc(e->serv, &e->serv->sv_pools[0], NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, thr);
	KUNIT_EXPECT_TRUE(test, svc_rtc_thread_run(thr));
	svc_rqst_free(thr);
	KUNIT_EXPECT_EQ(test, e->region_held, 0);
	e->xprt->xpt_ops = real_ops;
	rtc_e2e_expect_identical(test, e);
	rtc_e2e_done(test, e);
}

/* Receive pages not available (GFP_NOWAIT): a thread takes it, unreceived. */
static void rtc_e2e_no_mem(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;

	WRITE_ONCE(svc_rtc_kunit_no_mem, true);
	rtc_e2e_kick(test, e, &a, &b);
	WRITE_ONCE(svc_rtc_kunit_no_mem, false);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_NO_MEM), 1);
	rtc_e2e_expect_thread_unreceived(test, e);
	rtc_e2e_done(test, e);
}

/* Per-connection request limit reached: a thread takes it, unreceived. */
static void rtc_e2e_no_slot(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_stats a, b;

	WRITE_ONCE(svc_rtc_kunit_no_slot, true);
	rtc_e2e_kick(test, e, &a, &b);
	WRITE_ONCE(svc_rtc_kunit_no_slot, false);
	KUNIT_EXPECT_EQ(test, RTC_FB(a, b, SVC_RTC_FB_NO_SLOT), 1);
	rtc_e2e_expect_thread_unreceived(test, e);
	rtc_e2e_done(test, e);
}

static struct {
	int n;
	long active;
	unsigned int ref;
} rtc_pub;

static void rtc_pub_hook(struct svc_xprt *xprt)
{
	rtc_pub.active = rtc_active(xprt->xpt_server);
	rtc_pub.ref = kref_read(&xprt->xpt_ref);
	rtc_pub.n++;
}

static void rtc_pub_unhook(void *unused)
{
	WRITE_ONCE(svc_rtc_kunit_published, NULL);
}

static void rtc_pub_send_fn(struct svc_xprt *xprt, struct svc_rtc_send *send,
			    bool dead)
{
}

/*
 * M1, deterministic: from the instant svc_rtc_complete() or
 * svc_rtc_queue_send() publishes to conn->done or conn->sendq, a pass may
 * consume the entry and release the rqst's xprt ref and its active count.
 * The publisher's own pin must already be held at that instant.
 */
static void rtc_e2e_publish_pinned(struct kunit *test)
{
	struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
	struct svc_rtc_send send = { .fn = rtc_pub_send_fn };
	struct svc_rtc_stats a, b;
	unsigned int ref;
	long active;

	rtc_e2e_ref(test, e);
	e->mode = RTC_M_ASYNC;
	rtc_e2e_kick(test, e, &a, &b);
	KUNIT_ASSERT_NOT_NULL(test, e->pending);
	drain_workqueue(e->serv->sv_rtc_wq);
	memset(&rtc_pub, 0, sizeof(rtc_pub));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtc_pub_unhook,
							NULL), 0);
	WRITE_ONCE(svc_rtc_kunit_published, rtc_pub_hook);

	active = rtc_active(e->serv);
	ref = kref_read(&e->xprt->xpt_ref);
	svc_rtc_complete(e->pending);
	KUNIT_EXPECT_EQ(test, rtc_pub.n, 1);
	KUNIT_EXPECT_EQ(test, rtc_pub.active, active + 1);
	KUNIT_EXPECT_EQ(test, rtc_pub.ref, ref + 1);
	drain_workqueue(e->serv->sv_rtc_wq);

	active = rtc_active(e->serv);
	ref = kref_read(&e->xprt->xpt_ref);
	svc_rtc_queue_send(e->xprt, &send);
	KUNIT_EXPECT_EQ(test, rtc_pub.n, 2);
	KUNIT_EXPECT_EQ(test, rtc_pub.active, active + 1);
	KUNIT_EXPECT_EQ(test, rtc_pub.ref, ref + 1);
	drain_workqueue(e->serv->sv_rtc_wq);
	WRITE_ONCE(svc_rtc_kunit_published, NULL);

	rtc_e2e_expect_identical(test, e);
	rtc_e2e_done(test, e);
}

struct rtc_race {
	struct work_struct work;
	struct svc_rqst *rqstp;
};

static void rtc_race_complete(struct work_struct *work)
{
	svc_rtc_complete(container_of(work, struct rtc_race, work)->rqstp);
}

/*
 * M1: svc_rtc_complete() on another CPU races a work pass (a receive
 * kick) and, every other round, connection teardown.  Every pin is
 * balanced and the transport is freed exactly once (rtc_e2e_done()).
 */
static void rtc_e2e_complete_race(struct kunit *test)
{
	unsigned int round, other;

	other = cpumask_next(raw_smp_processor_id(), cpu_online_mask);
	if (other >= nr_cpu_ids)
		other = cpumask_first(cpu_online_mask);
	for (round = 0; round < 64; round++) {
		struct rtc_e2e *e = rtc_e2e_new(test, RTC_PROC_FAST);
		struct svc_rtc_stats a, b;
		struct rtc_race race;

		e->mode = RTC_M_ASYNC;
		rtc_e2e_kick(test, e, &a, &b);
		KUNIT_ASSERT_NOT_NULL(test, e->pending);
		e->mode = RTC_M_SYNC;
		race.rqstp = e->pending;
		INIT_WORK_ONSTACK(&race.work, rtc_race_complete);
		queue_work_on(other, system_highpri_wq, &race.work);
		set_bit(XPT_DATA, &e->xprt->xpt_flags);
		svc_xprt_enqueue(e->xprt);
		if (round & 1)
			rtc_e2e_close(test, e);
		flush_work(&race.work);
		destroy_work_on_stack(&race.work);
		drain_workqueue(e->serv->sv_rtc_wq);
		/* A thread-queued receive (busy pass) is served there. */
		if (!(round & 1) && test_bit(XPT_BUSY, &e->xprt->xpt_flags) &&
		    lwq_dequeue(&e->serv->sv_pools[0].sp_xprts, struct svc_xprt,
				xpt_ready))
			rtc_e2e_thread_serve(test, e);
		rtc_e2e_done(test, e);
	}
}

/*
 * The in-use count per service (serv->sv_rtc_ref) and svc_rtc_unregister()'s
 * exact wait on it.  Rqsts are taken and put through svc_rtc_fast()'s own
 * get and put, on the CPU a case chooses.
 */
struct rtc_pc_op {
	struct svc_serv *serv;
	struct svc_rtc_rqst *r;
	struct svc_xprt *xprt;
	bool stopping;
};

/* Take as svc_rtc_fast() does, on the calling CPU. */
static struct svc_rtc_rqst *rtc_pc_take(struct svc_serv *serv)
{
	bool stopping;

	return svc_rtc_pool_take(serv, &stopping);
}

static long rtc_pc_pin_fn(void *arg)
{
	svc_rtc_kunit_pin(((struct rtc_pc_op *)arg)->xprt);
	return 0;
}

static long rtc_pc_unpin_fn(void *arg)
{
	svc_rtc_kunit_unpin(((struct rtc_pc_op *)arg)->xprt);
	return 0;
}

/* Pin @xprt on @cpu as a run pass does: percpu_ref_get, even when dying. */
static void rtc_pc_pin_on(struct svc_xprt *xprt, int cpu)
{
	struct rtc_pc_op op = { .xprt = xprt };

	work_on_cpu(cpu, rtc_pc_pin_fn, &op);
}

/* Drop that pin on @cpu as the pass's end does. */
static void rtc_pc_unpin_on(struct svc_xprt *xprt, int cpu)
{
	struct rtc_pc_op op = { .xprt = xprt };

	work_on_cpu(cpu, rtc_pc_unpin_fn, &op);
}

/* Any rqst idle on a free list of @pool, read without moving any. */
static bool rtc_pc_pool_has_idle(struct svc_rtc_pool *pool)
{
	unsigned int i;

	if (!lwq_empty(&pool->free))
		return true;
	for (i = 0; i < pool->nshard; i++)
		if (!lwq_empty(&pool->shard[i].free))
			return true;
	return false;
}

static long rtc_pc_take_fn(void *arg)
{
	struct rtc_pc_op *op = arg;

	op->r = svc_rtc_pool_take(op->serv, &op->stopping);
	return 0;
}

static long rtc_pc_give_fn(void *arg)
{
	struct rtc_pc_op *op = arg;

	svc_rtc_pool_give(op->r);
	return 0;
}

/* Take a free rqst of @serv on @cpu, as that CPU's work item would. */
static struct svc_rtc_rqst *rtc_pc_take_on(struct svc_serv *serv, int cpu)
{
	struct rtc_pc_op op = { .serv = serv };

	work_on_cpu(cpu, rtc_pc_take_fn, &op);
	return op.r;
}

/* Release @r on @cpu, as a call finishing there would. */
static void rtc_pc_give_on(struct svc_rtc_rqst *r, int cpu)
{
	struct rtc_pc_op op = { .r = r };

	work_on_cpu(cpu, rtc_pc_give_fn, &op);
}

/* Whether @r is on @pool's free list for shard @i (the list is put back). */
static bool rtc_pc_shard_holds(struct svc_rtc_pool *pool, unsigned int i,
			       struct svc_rtc_rqst *r)
{
	struct llist_node *n = lwq_dequeue_all(&pool->shard[i].free);
	struct svc_rtc_rqst *x;
	bool found = false;

	llist_for_each_entry(x, n, qnode.node)
		found |= x == r;
	if (n)
		lwq_enqueue_batch(n, &pool->shard[i].free);
	return found;
}

/*
 * A rqst taken on CPU b and released on CPU a (a call handed to a thread
 * there) goes back to b's free list, not a's: otherwise the free rqsts
 * collect on the thread CPUs' lists and every receiving CPU takes them
 * from there.  b is never CPU 0, so a rqst whose home the take did not
 * set (0, as allocated) is not on b's list either.
 */
static void rtc_pc_free_goes_home(struct kunit *test)
{
	struct svc_rtc_pool *pool;
	struct svc_rtc_rqst *r;
	struct rtc_e2e *e;
	int a, b;

	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two online CPUs");
	e = rtc_e2e_new(test, RTC_PROC_FAST);
	pool = e->serv->sv_rtc_pool;
	a = cpumask_first(cpu_online_mask);
	b = cpumask_next(a, cpu_online_mask);
	r = rtc_pc_take_on(e->serv, b);
	KUNIT_ASSERT_NOT_NULL(test, r);
	rtc_pc_give_on(r, a);
	KUNIT_EXPECT_TRUE(test, rtc_pc_shard_holds(pool, b % pool->nshard, r));
	KUNIT_EXPECT_FALSE(test, rtc_pc_shard_holds(pool, a % pool->nshard, r));
	rtc_e2e_done(test, e);
}

/*
 * svc_rtc_unregister() in a kthread bound to @cpu, so the test can watch
 * it.  The thread completes @done once, then exits; a deferred action
 * joins it (kthread_stop() on a held task reference) before KUnit frees
 * @u, on every exit path of the case.
 */
struct rtc_pc_unreg {
	struct svc_serv *serv;
	struct completion done;
	struct task_struct *task;
};

static void rtc_pc_unreg_join(void *arg)
{
	struct rtc_pc_unreg *u = arg;

	kthread_stop(u->task);
	put_task_struct(u->task);
}

static int rtc_pc_unreg_fn(void *arg)
{
	struct rtc_pc_unreg *u = arg;

	svc_rtc_unregister(u->serv);
	complete(&u->done);
	while (!kthread_should_stop()) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (kthread_should_stop()) {
			__set_current_state(TASK_RUNNING);
			break;
		}
		schedule();
	}
	return 0;
}

/*
 * Rqsts and a pin a case holds while unregister waits.  rtc_pc_hold_arm()
 * registers their release after the kthread join, so KUnit (which runs
 * cleanup in reverse order of registration) releases them first if the
 * case aborts: unregister then returns and the join completes.  A case
 * clears each slot when it puts that count itself.
 */
struct rtc_pc_hold {
	struct svc_rtc_rqst *r[2];
	struct svc_xprt *pin;
};

static void rtc_pc_hold_release(void *arg)
{
	struct rtc_pc_hold *h = arg;
	int i;

	for (i = 0; i < ARRAY_SIZE(h->r); i++)
		if (h->r[i])
			svc_rtc_pool_give(h->r[i]);
	if (h->pin)
		svc_rtc_kunit_unpin(h->pin);
}

/* Call right after rtc_pc_unreg_start(). */
static void rtc_pc_hold_arm(struct kunit *test, struct rtc_pc_hold *h)
{
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				rtc_pc_hold_release, h), 0);
}

/* Unregister returned early and freed the pool: leak, do not put. */
static void rtc_pc_hold_drop(struct rtc_pc_hold *h)
{
	memset(h, 0, sizeof(*h));
}

static struct rtc_pc_unreg *rtc_pc_unreg_start(struct kunit *test,
					       struct svc_serv *serv, int cpu)
{
	struct rtc_pc_unreg *u = kunit_kzalloc(test, sizeof(*u), GFP_KERNEL);
	struct task_struct *t;

	KUNIT_ASSERT_NOT_NULL(test, u);
	u->serv = serv;
	init_completion(&u->done);
	t = kthread_create(rtc_pc_unreg_fn, u, "rtc-unreg");
	KUNIT_ASSERT_FALSE(test, IS_ERR(t));
	get_task_struct(t);
	u->task = t;
	kthread_bind(t, cpu);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtc_pc_unreg_join,
							u), 0);
	wake_up_process(t);
	return u;
}

/*
 * svc_rtc_unregister() waits for an rqst held on another CPU and returns
 * once it is put there.  Without the drain wait it returns at once (and
 * frees the pool under the held rqst, which this case then leaks).
 */
static void rtc_pc_unregister_waits_remote(struct kunit *test)
{
	struct rtc_pc_hold *h;
	struct rtc_pc_unreg *u;
	struct rtc_e2e *e;
	int a, b;

	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two online CPUs");
	h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, h);
	e = rtc_e2e_new(test, RTC_PROC_FAST);
	a = cpumask_first(cpu_online_mask);
	b = cpumask_next(a, cpu_online_mask);
	h->r[0] = rtc_pc_take_on(e->serv, b);
	KUNIT_ASSERT_NOT_NULL(test, h->r[0]);
	u = rtc_pc_unreg_start(test, e->serv, a);
	rtc_pc_hold_arm(test, h);
	if (wait_for_completion_timeout(&u->done, HZ)) {
		rtc_pc_hold_drop(h);
		KUNIT_FAIL(test, "unregister returned with an rqst in use");
		return;
	}
	KUNIT_EXPECT_EQ(test, rtc_active(e->serv), 1);
	rtc_pc_give_on(h->r[0], b);
	h->r[0] = NULL;
	if (!wait_for_completion_timeout(&u->done, 5 * HZ)) {
		/* The join blocks on the leaked count: reported first. */
		KUNIT_FAIL(test, "unregister did not return after the last put");
		return;
	}
	KUNIT_EXPECT_NULL(test, e->serv->sv_rtc_pool);
	rtc_e2e_done(test, e);
}

/*
 * A release left over from a run pinned and done on the dead ref after
 * the previous unregister does not end the next wait: unregister clears
 * the flag before its kill.  Without that it returns at once with an
 * rqst in use (and frees the pool under it, which this case then leaks).
 */
static void rtc_pc_unregister_stale_release(struct kunit *test)
{
	struct rtc_pc_hold *h;
	struct rtc_pc_unreg *u;
	struct rtc_e2e *e;
	int cpu;

	h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, h);
	e = rtc_e2e_new(test, RTC_PROC_FAST);
	cpu = cpumask_first(cpu_online_mask);
	h->r[0] = rtc_pc_take_on(e->serv, cpu);
	KUNIT_ASSERT_NOT_NULL(test, h->r[0]);
	/* What such a late release leaves on the revived ref. */
	WRITE_ONCE(e->serv->sv_rtc_ref_released, true);
	u = rtc_pc_unreg_start(test, e->serv, cpu);
	rtc_pc_hold_arm(test, h);
	if (wait_for_completion_timeout(&u->done, HZ)) {
		rtc_pc_hold_drop(h);
		KUNIT_FAIL(test, "unregister returned on a stale release");
		return;
	}
	rtc_pc_give_on(h->r[0], cpu);
	h->r[0] = NULL;
	if (!wait_for_completion_timeout(&u->done, 5 * HZ)) {
		KUNIT_FAIL(test, "unregister did not return after the last put");
		return;
	}
	KUNIT_EXPECT_TRUE(test, e->serv->sv_rtc_ref_released);
	KUNIT_EXPECT_NULL(test, e->serv->sv_rtc_pool);
	rtc_e2e_done(test, e);
}

/*
 * Two services count separately: one holding an rqst does not show in
 * the other's count or hold up the other's unregister (nfsd in two
 * network namespaces, one stopping while the other is busy).
 */
static void rtc_pc_serv_counts_independent(struct kunit *test)
{
	struct rtc_pc_hold *h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	struct rtc_pc_unreg *u;
	struct rtc_e2e *e1, *e2;

	KUNIT_ASSERT_NOT_NULL(test, h);
	e1 = rtc_e2e_new(test, RTC_PROC_FAST);
	e2 = rtc_e2e_new(test, RTC_PROC_FAST);
	h->r[0] = rtc_pc_take(e1->serv);
	KUNIT_ASSERT_NOT_NULL(test, h->r[0]);
	KUNIT_EXPECT_EQ(test, rtc_active(e1->serv), 1);
	KUNIT_EXPECT_EQ(test, rtc_active(e2->serv), 0);
	u = rtc_pc_unreg_start(test, e2->serv, raw_smp_processor_id());
	rtc_pc_hold_arm(test, h);
	/* One complete(), one wait: e2's unregister must not wait on e1. */
	if (!wait_for_completion_timeout(&u->done, 5 * HZ)) {
		/* Cleanup puts e1's rqst, then joins. */
		KUNIT_FAIL(test, "one service's unregister waited on another");
		return;
	}
	svc_rtc_pool_give(h->r[0]);
	h->r[0] = NULL;
	KUNIT_EXPECT_EQ(test, rtc_active(e1->serv), 0);
	rtc_e2e_done(test, e2);
	rtc_e2e_done(test, e1);
}

/*
 * Unregister keeps waiting while counts migrate between CPUs during the
 * wait.  r1 is held on CPU a when unregister starts; then a run pass pins
 * the connection on CPU b (svc_rtc_pin(): percpu_ref_get() on the dying,
 * nonzero ref, as a completion does after the hook is cleared) and r1 is
 * put on CPU b, so a's count is released on b while b's is still held.
 * Unregister must still be waiting, and return once the pin is dropped.
 * A deterministic case cannot force the window in which a sum over
 * per-CPU counters reads CPU a, then sees a get on a and a put of a
 * different, older count on b, then reads b; exactness rests on
 * percpu_ref_kill() folding the counts into one atomic after an RCU grace
 * period, not on this case.
 */
static void rtc_pc_unregister_transfer(struct kunit *test)
{
	struct rtc_pc_hold *h;
	struct rtc_pc_unreg *u;
	struct rtc_e2e *e;
	int a, b;

	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two online CPUs");
	h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, h);
	e = rtc_e2e_new(test, RTC_PROC_FAST);
	a = cpumask_first(cpu_online_mask);
	b = cpumask_next(a, cpu_online_mask);
	h->r[0] = rtc_pc_take_on(e->serv, a);
	KUNIT_ASSERT_NOT_NULL(test, h->r[0]);
	u = rtc_pc_unreg_start(test, e->serv, a);
	rtc_pc_hold_arm(test, h);
	if (wait_for_completion_timeout(&u->done, HZ)) {
		rtc_pc_hold_drop(h);
		KUNIT_FAIL(test, "unregister returned with an rqst in use");
		return;
	}
	h->pin = e->xprt;
	rtc_pc_pin_on(e->xprt, b);
	rtc_pc_give_on(h->r[0], b);
	h->r[0] = NULL;
	KUNIT_EXPECT_EQ(test, rtc_active(e->serv), 1);
	KUNIT_EXPECT_EQ(test, wait_for_completion_timeout(&u->done, HZ / 5), 0);
	rtc_pc_unpin_on(e->xprt, a);
	h->pin = NULL;
	if (!wait_for_completion_timeout(&u->done, 5 * HZ)) {
		/* The join blocks on the leaked count: reported first. */
		KUNIT_FAIL(test, "unregister did not return after the last put");
		return;
	}
	KUNIT_EXPECT_NULL(test, e->serv->sv_rtc_pool);
	rtc_e2e_done(test, e);
}

/*
 * Once unregister has killed the count, svc_rtc_fast()'s pool get
 * (svc_rtc_pool_take() runs the same helper) fails with the STOPPING
 * fallback: the rqst goes back on a free list, nr is unchanged, the
 * in-use count does not grow, and unregister still returns once the held
 * rqst is put.  A real receive cannot reach the fast path here: after
 * unregister's synchronize_rcu() the receive sees no hook.
 */
static void rtc_pc_fast_after_kill_falls_back(struct kunit *test)
{
	struct svc_rtc_pool *pool;
	struct rtc_pc_hold *h;
	struct rtc_pc_unreg *u;
	struct rtc_e2e *e;
	bool stopping;

	h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, h);
	e = rtc_e2e_new(test, RTC_PROC_FAST);
	pool = e->serv->sv_rtc_pool;
	h->r[0] = rtc_pc_take(e->serv);
	KUNIT_ASSERT_NOT_NULL(test, h->r[0]);
	u = rtc_pc_unreg_start(test, e->serv, raw_smp_processor_id());
	rtc_pc_hold_arm(test, h);
	if (wait_for_completion_timeout(&u->done, HZ)) {
		rtc_pc_hold_drop(h);
		KUNIT_FAIL(test, "unregister returned with an rqst in use");
		return;
	}
	KUNIT_ASSERT_TRUE(test, percpu_ref_is_dying(&e->serv->sv_rtc_ref));
	KUNIT_EXPECT_NULL(test, svc_rtc_pool_take(e->serv, &stopping));
	KUNIT_EXPECT_TRUE(test, stopping);
	/*
	 * Before reading the pool: a failed get that released a count (a
	 * stray put) lets unregister free the pool under this case.
	 */
	if (wait_for_completion_timeout(&u->done, HZ / 5)) {
		rtc_pc_hold_drop(h);
		KUNIT_FAIL(test, "a failed pool get released a count");
		return;
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(e->serv->sv_rtc_nr), 2);
	KUNIT_EXPECT_TRUE(test, rtc_pc_pool_has_idle(pool));
	KUNIT_EXPECT_EQ(test, rtc_active(e->serv), 1);
	svc_rtc_pool_give(h->r[0]);
	h->r[0] = NULL;
	if (!wait_for_completion_timeout(&u->done, 5 * HZ)) {
		/* The join blocks on the leaked count: reported first. */
		KUNIT_FAIL(test, "unregister did not return after the last put");
		return;
	}
	rtc_e2e_done(test, e);
}

static struct kunit_case svc_rtc_test_cases[] = {
	KUNIT_CASE(rtc_no_work_item_no_divert),
	KUNIT_CASE(rtc_no_hook),
	KUNIT_CASE(rtc_hook_declines),
	KUNIT_CASE(rtc_hook_wants_empty_hands_back),
	KUNIT_CASE(rtc_xprt_state_goes_to_thread),
	KUNIT_CASE(rtc_dead_xprt_idle),
	KUNIT_CASE(rtc_send_fifo_budget),
	KUNIT_CASE(rtc_queue_send_runs_work),
	KUNIT_CASE(rtc_send_refill_past_budget_rekicks),
	KUNIT_CASE(rtc_stop_releases_sends),
	KUNIT_CASE(rtc_send_after_stop_released),
	KUNIT_CASE(rtc_send_stop_mid_batch),
	KUNIT_CASE(rtc_tcp_combine_fifo),
	KUNIT_CASE(rtc_tcp_rtc_release_hands_off),
	KUNIT_CASE(rtc_s0_miss_release_kicks),
	KUNIT_CASE(rtc_s0_win_clears_want),
	KUNIT_CASE(rtc_s0_release_races_miss),
	KUNIT_CASE(rtc_register_once),
	KUNIT_CASE(rtc_place_conn_stable),
	KUNIT_CASE(rtc_place_count_spreads),
	KUNIT_CASE(rtc_place_task_keeps),
	KUNIT_CASE(rtc_place_fifo_rx_moves),
	KUNIT_CASE(rtc_e2e_read_reply_identical),
	KUNIT_CASE(rtc_e2e_other_call_to_thread),
	KUNIT_CASE(rtc_e2e_auth_to_thread),
	KUNIT_CASE(rtc_e2e_pool_empty),
	KUNIT_CASE(rtc_s0_cap_holds_recv),
	KUNIT_CASE(rtc_s0_cap_counts_fast),
	KUNIT_CASE(rtc_e2e_pool_lazy),
	KUNIT_CASE(rtc_e2e_pool_grow_inflight),
	KUNIT_CASE(rtc_e2e_pool_grow_free_elsewhere),
	KUNIT_CASE(rtc_e2e_pool_handoff_grows),
	KUNIT_CASE(rtc_e2e_pool_grow_handed),
	KUNIT_CASE(rtc_e2e_pool_conn_ceiling),
	KUNIT_CASE(rtc_e2e_pool_serv_ceiling),
	KUNIT_CASE(rtc_e2e_pool_handoff_ceiling),
	KUNIT_CASE(rtc_e2e_pool_grow_fail),
	KUNIT_CASE(rtc_e2e_pool_grow_decay),
	KUNIT_CASE(rtc_e2e_pool_grow_teardown),
	KUNIT_CASE(rtc_e2e_pool_floor_ceiling),
	KUNIT_CASE(rtc_e2e_pool_rqsts_key),
	KUNIT_CASE(rtc_e2e_pool_grow_ceiling),
	KUNIT_CASE(rtc_e2e_pool_parked_ceiling),
	KUNIT_CASE(rtc_e2e_pool_decay_ceiling),
	KUNIT_CASE(rtc_e2e_recv_empty),
	KUNIT_CASE(rtc_e2e_empty_vs_partial),
	KUNIT_CASE(rtc_e2e_partial_header),
	KUNIT_CASE(rtc_e2e_pass_takes_next),
	KUNIT_CASE(rtc_e2e_miss_handoff),
	KUNIT_CASE(rtc_e2e_miss_steal),
	KUNIT_CASE(rtc_e2e_async_complete),
	KUNIT_CASE(rtc_e2e_early_complete),
	KUNIT_CASE(rtc_e2e_vs_count_once),
	KUNIT_CASE(rtc_e2e_teardown_inflight),
	KUNIT_CASE(rtc_e2e_stop_full),
	KUNIT_CASE_SLOW(rtc_real_send_full_resumed),
	KUNIT_CASE(rtc_e2e_region_handoff_balanced),
	KUNIT_CASE(rtc_e2e_no_mem),
	KUNIT_CASE(rtc_e2e_no_slot),
	KUNIT_CASE(rtc_e2e_publish_pinned),
	KUNIT_CASE_SLOW(rtc_e2e_complete_race),
	KUNIT_CASE(rtc_pc_unregister_waits_remote),
	KUNIT_CASE(rtc_pc_unregister_stale_release),
	KUNIT_CASE(rtc_pc_serv_counts_independent),
	KUNIT_CASE(rtc_pc_unregister_transfer),
	KUNIT_CASE(rtc_pc_fast_after_kill_falls_back),
	KUNIT_CASE(rtc_pc_free_goes_home),
	KUNIT_CASE(rtc_serv_maxthreads_tracks),
	KUNIT_CASE(rtc_serv_maxthreads_after_set_num_threads),
	KUNIT_CASE(rtc_serv_maxthreads_after_per_pool_publish),
	{}
};

/*
 * The suite runs on a host's live sunrpc, whose settings may bound the
 * send queue.  svc_rtc_sk_full() reads the transport as a struct
 * svc_sock, which only rtc_real_new()'s connection is, so the bound is
 * off for the whole suite (rtc_real_new() and the cases that raise it
 * put back what they found) and restored after it.
 */
static unsigned int rtc_send_max_saved;

static int rtc_suite_init(struct kunit_suite *suite)
{
	rtc_send_max_saved = svc_rtc_kunit_send_max(0);
	return 0;
}

static void rtc_suite_exit(struct kunit_suite *suite)
{
	svc_rtc_kunit_send_max(rtc_send_max_saved);
}

static struct kunit_suite svc_rtc_test_suite = {
	.name = "sunrpc_svc_rtc",
	.suite_init = rtc_suite_init,
	.suite_exit = rtc_suite_exit,
	.test_cases = svc_rtc_test_cases,
};

kunit_test_suite(svc_rtc_test_suite);

MODULE_DESCRIPTION("KUnit tests for the SUNRPC server run-to-completion work item");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
