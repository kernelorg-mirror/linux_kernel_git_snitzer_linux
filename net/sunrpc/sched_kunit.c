// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit test for the rpciod workqueue's CPU binding.
 *
 * rpciod is unbound by default (rpciod_per_cpu=N): a per-CPU rpciod runs
 * every work item on the one CPU that queued it, so a worker's cpus_allowed
 * holds exactly one CPU.  An unbound worker is allowed on every CPU of the
 * workqueue's cpumask.
 *
 * The case asserts the default, so it fails when rpciod_per_cpu=Y is set.
 * It assumes rpciod's own sysfs cpumask and affinity_strict (rpciod is
 * WQ_SYSFS) are at their defaults.  A probe on system_dfl_wq, a plain
 * unbound workqueue, measures what an unbound worker may use here
 * (isolcpus, workqueue.unbound_cpus, the global workqueue cpumask, a
 * single CPU) and the case skips if that is fewer than two CPUs.
 */

#include <kunit/test.h>
#include <kunit/visibility.h>

#include <linux/module.h>
#include <linux/sched.h>
#include <linux/sunrpc/sched.h>
#include <linux/workqueue.h>

struct rpciod_probe {
	struct work_struct work;
	int nr_cpus_allowed;
};

static void rpciod_probe_fn(struct work_struct *work)
{
	struct rpciod_probe *probe = container_of(work, struct rpciod_probe, work);

	probe->nr_cpus_allowed = current->nr_cpus_allowed;
}

/* Run one work item on @wq and return its worker's nr_cpus_allowed. */
static int rpciod_probe_run(struct kunit *test, struct workqueue_struct *wq)
{
	struct rpciod_probe probe = { .nr_cpus_allowed = 0 };

	INIT_WORK_ONSTACK(&probe.work, rpciod_probe_fn);
	KUNIT_ASSERT_TRUE(test, queue_work(wq, &probe.work));
	flush_work(&probe.work);
	destroy_work_on_stack(&probe.work);
	return probe.nr_cpus_allowed;
}

static void rpciod_work_is_not_pinned_to_one_cpu(struct kunit *test)
{
	if (rpciod_probe_run(test, system_dfl_wq) < 2)
		kunit_skip(test, "unbound workers are allowed on fewer than two CPUs");

	KUNIT_EXPECT_GT(test, rpciod_probe_run(test, rpciod_workqueue), 1);
}

/* K-R1 / K-F1: lockless park, sleep commit and wake on fake async tasks. */
static struct rpc_task *lk_task(struct kunit *test)
{
	struct rpc_task *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, t);
	t->tk_flags = RPC_TASK_ASYNC;
	t->tk_runstate = BIT(RPC_TASK_ACTIVE) | BIT(RPC_TASK_RUNNING);
	return t;
}

/* one wake by the first-waiter route; returns the task to start, or NULL */
static struct rpc_task *lk_wake(struct rpc_wait_queue *q, struct rpc_task **got)
{
	struct rpc_task *start = NULL;

	*got = rpc_wake_up_first_deferred(q, NULL, NULL, &start);
	return start;
}

static bool lk_hook_committed;
static void lk_hook_commit(unsigned int point, struct rpc_task *task)
{
	if (point == RPC_SCHED_HOOK_RUNNABLE)
		lk_hook_committed = rpc_task_sleep_commit(task);
}

static void rpc_lockless_commit_vs_wake(struct kunit *test)
{
	struct rpc_wait_queue q;
	struct llist_head in;
	struct rpc_task *t, *got;
	int order;

	rpc_init_lockless_wait_queue(&q, "kunit-lockless", &in);
	for (order = 0; order < 3; order++) {
		unsigned int runs = 0;

		t = lk_task(test);
		rpc_sleep_on_lockless(&q, &in, t, NULL);
		KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(t));
		if (order == 0) {		/* waker first: the commit fails, the parker runs on */
			runs += !!lk_wake(&q, &got);
			runs += !rpc_task_sleep_commit(t);
		} else if (order == 1) {	/* sleeper first: the waker starts it */
			runs += !rpc_task_sleep_commit(t);
			runs += !!lk_wake(&q, &got);
		} else {			/* commit inside the waker, after its RUNNING decision */
			WRITE_ONCE(rpc_sched_kunit_hook, lk_hook_commit);
			runs += !!lk_wake(&q, &got);
			WRITE_ONCE(rpc_sched_kunit_hook, NULL);
			runs += !lk_hook_committed;
		}
		KUNIT_EXPECT_PTR_EQ(test, got, t);
		KUNIT_EXPECT_EQ_MSG(test, runs, 1U, "order %d", order);
		KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(t));
		KUNIT_EXPECT_EQ(test, q.qlen, 0U);
	}
}

static void rpc_lockless_fifo_and_unpark(struct kunit *test)
{
	struct rpc_wait_queue q;
	struct llist_head in;
	struct rpc_task *t[5], *got, *start;
	int i;

	rpc_init_lockless_wait_queue(&q, "kunit-lockless", &in);
	for (i = 0; i < 5; i++)
		t[i] = lk_task(test);
	for (i = 0; i < 3; i++)
		rpc_sleep_on_lockless(&q, &in, t[i], NULL);
	lk_wake(&q, &got);				/* absorbs A,B,C */
	KUNIT_EXPECT_PTR_EQ(test, got, t[0]);
	rpc_sleep_on_lockless(&q, &in, t[3], NULL);
	rpc_sleep_on_lockless(&q, &in, t[4], NULL);
	KUNIT_EXPECT_TRUE(test, test_bit(RPC_TASK_SLEEP_LOCKLESS, &t[4]->tk_runstate));
	KUNIT_EXPECT_TRUE(test, rpc_unpark_self(&q, t[4]));	/* E takes its park back */
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(t[4]));
	KUNIT_EXPECT_FALSE(test, test_bit(RPC_TASK_SLEEP_LOCKLESS, &t[4]->tk_runstate));
	KUNIT_EXPECT_FALSE(test, rpc_unpark_self(&q, t[0]));	/* A was handed already */
	KUNIT_EXPECT_FALSE(test, test_bit(RPC_TASK_SLEEP_LOCKLESS, &t[0]->tk_runstate));
	for (i = 1; i < 4; i++) {
		start = lk_wake(&q, &got);
		KUNIT_EXPECT_PTR_EQ(test, got, t[i]);
		KUNIT_EXPECT_NULL(test, start);		/* never committed: no start */
	}
	KUNIT_EXPECT_NULL(test, lk_wake(&q, &got));
	KUNIT_EXPECT_NULL(test, got);
	KUNIT_EXPECT_EQ(test, q.qlen, 0U);
	KUNIT_EXPECT_TRUE(test, llist_empty(&in));
}

/*
 * K-M2: a locked sleep onto a lockless queue commits lock-free in
 * __rpc_execute (rpc_task_lockless_sleep). A cancel whose status store lands
 * between the task's action and its QUEUED set reads QUEUED clear and does
 * not wake; the commit must re-read tk_rpc_status and run the task on.
 * order 0: cancel before the QUEUED set; order 1: after it (the cancel wakes).
 * Red on a commit without the re-read: it sleeps a cancelled task forever.
 */
static void rpc_lockless_locked_sleep_cancel(struct kunit *test)
{
	struct rpc_wait_queue q;
	struct llist_head in;
	struct rpc_task *t;
	int order;

	rpc_init_lockless_wait_queue(&q, "kunit-lockless", &in);
	for (order = 0; order < 2; order++) {
		t = lk_task(test);
		if (order == 0)
			rpc_signal_task(t);		/* QUEUED clear: sets status, no wake */
		spin_lock(&q.lock);
		rpc_sleep_on_locked(&q, t, NULL);
		spin_unlock(&q.lock);
		if (order == 1)
			rpc_signal_task(t);		/* QUEUED set: the cancel wakes it */
		KUNIT_EXPECT_EQ(test, READ_ONCE(t->tk_rpc_status), -ERESTARTSYS);
		KUNIT_EXPECT_FALSE_MSG(test, rpc_task_lockless_sleep(&q, t),
				       "order %d: cancelled task committed its sleep", order);
		KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(t));
		KUNIT_EXPECT_FALSE(test, test_bit(RPC_TASK_SLEEP_LOCKLESS, &t->tk_runstate));
		KUNIT_EXPECT_TRUE(test, test_bit(RPC_TASK_RUNNING, &t->tk_runstate));
		KUNIT_EXPECT_EQ(test, q.qlen, 0U);
	}
	/* no status: the commit still sleeps the task */
	t = lk_task(test);
	spin_lock(&q.lock);
	rpc_sleep_on_locked(&q, t, NULL);
	spin_unlock(&q.lock);
	/* M2: __rpc_execute picks the lock-free commit from the task's own bit */
	KUNIT_EXPECT_TRUE(test, test_bit(RPC_TASK_SLEEP_LOCKLESS, &t->tk_runstate));
	KUNIT_EXPECT_TRUE(test, rpc_task_lockless_sleep(&q, t));
	KUNIT_EXPECT_FALSE(test, test_bit(RPC_TASK_RUNNING, &t->tk_runstate));
}

/*
 * K-M2b: a locked sleep onto a lockless queue absorbs the lock-free parkers
 * first, so it queues behind them (FIFO) and qlen counts them.
 */
static void rpc_lockless_locked_sleep_fifo(struct kunit *test)
{
	struct rpc_wait_queue q;
	struct llist_head in;
	struct rpc_task *a, *b, *got;

	rpc_init_lockless_wait_queue(&q, "kunit-lockless", &in);
	a = lk_task(test);
	b = lk_task(test);
	rpc_sleep_on_lockless(&q, &in, a, NULL);
	spin_lock(&q.lock);
	rpc_sleep_on_locked(&q, b, NULL);
	spin_unlock(&q.lock);
	KUNIT_EXPECT_EQ(test, q.qlen, 2U);
	KUNIT_EXPECT_TRUE(test, llist_empty(&in));
	lk_wake(&q, &got);
	KUNIT_EXPECT_PTR_EQ(test, got, a);
	lk_wake(&q, &got);
	KUNIT_EXPECT_PTR_EQ(test, got, b);
	KUNIT_EXPECT_EQ(test, q.qlen, 0U);
}

/*
 * W: rpc_wake_up_finish_deferred_many() cuts n chainable tasks into this many
 * work items (W = 4). Without own_runs, n >= 2 is never one item; with it,
 * n in 2..W is one chain and W + 1 is two.
 */
static void rpc_wake_chain_count_cut(struct kunit *test)
{
	static const unsigned int n[] = { 0, 1, 2, 3, 4, 5, 7, 8, 9, 33 };
	static const unsigned int k[] = { 0, 1, 2, 2, 2, 2, 2, 2, 3, 9 };
	static const unsigned int k_own[] = { 0, 1, 1, 1, 1, 2, 2, 2, 3, 9 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(n); i++) {
		KUNIT_EXPECT_EQ(test, rpc_wake_chain_count(n[i], false), k[i]);
		KUNIT_EXPECT_EQ(test, rpc_wake_chain_count(n[i], true), k_own[i]);
	}
}

static struct kunit_case rpciod_test_cases[] = {
	KUNIT_CASE(rpc_lockless_locked_sleep_cancel),
	KUNIT_CASE(rpc_lockless_locked_sleep_fifo),
	KUNIT_CASE(rpc_lockless_commit_vs_wake),
	KUNIT_CASE(rpc_lockless_fifo_and_unpark),
	KUNIT_CASE(rpciod_work_is_not_pinned_to_one_cpu),
	KUNIT_CASE(rpc_wake_chain_count_cut),
	{}
};

static struct kunit_suite rpciod_test_suite = {
	.name = "sunrpc_rpciod",
	.test_cases = rpciod_test_cases,
};

kunit_test_suite(rpciod_test_suite);

MODULE_DESCRIPTION("KUnit test for the SUNRPC rpciod workqueue CPU binding");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
