// SPDX-License-Identifier: GPL-2.0-only
/*
 * linux/net/sunrpc/sched.c
 *
 * Scheduling for synchronous and asynchronous RPC requests.
 *
 * Copyright (C) 1996 Olaf Kirch, <okir@monad.swb.de>
 *
 * TCP NFS related read + write fixes
 * (C) 1999 Dave Airlie, University of Limerick, Ireland <airlied@linux.ie>
 */

#include <linux/module.h>

#include <linux/sched.h>
#include <linux/interrupt.h>
#include <linux/slab.h>
#include <linux/mempool.h>
#include <linux/llist.h>
#include <linux/percpu.h>
#include <linux/topology.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/freezer.h>
#include <linux/sched/mm.h>
#include <linux/sched/task_stack.h>

#include <kunit/visibility.h>
#include <linux/sunrpc/clnt.h>
#include <linux/sunrpc/metrics.h>

#include "sunrpc.h"

#define CREATE_TRACE_POINTS
#include <trace/events/sunrpc.h>

/*
 * RPC slabs and memory pools
 */
#define RPC_BUFFER_MAXSIZE	(2048)
#define RPC_BUFFER_POOLSIZE	(8)
#define RPC_TASK_POOLSIZE	(8)
static struct kmem_cache	*rpc_task_slabp __read_mostly;
static struct kmem_cache	*rpc_buffer_slabp __read_mostly;
static mempool_t	*rpc_task_mempool __read_mostly;
static mempool_t	*rpc_buffer_mempool __read_mostly;

static void			rpc_async_schedule(struct work_struct *);
static bool			 rpc_release_task(struct rpc_task *task, bool hold);
static void __rpc_queue_timer_fn(struct work_struct *);

/*
 * RPC tasks sit here while waiting for conditions to improve.
 */
static struct rpc_wait_queue delay_queue;

/*
 * rpciod-related stuff
 */
struct workqueue_struct *rpciod_workqueue __read_mostly;
EXPORT_SYMBOL_IF_KUNIT(rpciod_workqueue);
struct workqueue_struct *xprtiod_workqueue __read_mostly;
EXPORT_SYMBOL_GPL(xprtiod_workqueue);
/* per-CPU: a slot hand-off's woken task runs on the CPU that freed the slot */
static struct workqueue_struct *rpciod_wake_workqueue __read_mostly;

gfp_t rpc_task_gfp_mask(void)
{
	if (current->flags & PF_WQ_WORKER)
		return GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN;
	return GFP_KERNEL;
}
EXPORT_SYMBOL_GPL(rpc_task_gfp_mask);

bool rpc_task_set_rpc_status(struct rpc_task *task, int rpc_status)
{
	if (cmpxchg(&task->tk_rpc_status, 0, rpc_status) == 0)
		return true;
	return false;
}
EXPORT_SYMBOL_IF_KUNIT(rpc_task_set_rpc_status);

unsigned long
rpc_task_timeout(const struct rpc_task *task)
{
	unsigned long timeout = READ_ONCE(task->tk_timeout);

	if (timeout != 0) {
		unsigned long now = jiffies;
		if (time_before(now, timeout))
			return timeout - now;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(rpc_task_timeout);

/*
 * Disable the timer for a given RPC task. Should be called with
 * queue->lock and bh_disabled in order to avoid races within
 * rpc_run_timer().
 */
static void
__rpc_disable_timer(struct rpc_wait_queue *queue, struct rpc_task *task)
{
	if (list_empty(&task->u.tk_wait.timer_list))
		return;
	task->tk_timeout = 0;
	list_del(&task->u.tk_wait.timer_list);
	if (list_empty(&queue->timer_list.list))
		cancel_delayed_work(&queue->timer_list.dwork);
}

static void
rpc_set_queue_timer(struct rpc_wait_queue *queue, unsigned long expires)
{
	unsigned long now = jiffies;
	queue->timer_list.expires = expires;
	if (time_before_eq(expires, now))
		expires = 0;
	else
		expires -= now;
	mod_delayed_work(rpciod_workqueue, &queue->timer_list.dwork, expires);
}

/*
 * Set up a timer for the current task.
 */
static void
__rpc_add_timer(struct rpc_wait_queue *queue, struct rpc_task *task,
		unsigned long timeout)
{
	task->tk_timeout = timeout;
	if (list_empty(&queue->timer_list.list) || time_before(timeout, queue->timer_list.expires))
		rpc_set_queue_timer(queue, timeout);
	list_add(&task->u.tk_wait.timer_list, &queue->timer_list.list);
}

static void rpc_set_waitqueue_priority(struct rpc_wait_queue *queue, int priority)
{
	if (queue->priority != priority) {
		queue->priority = priority;
		queue->nr = 1U << priority;
	}
}

static void rpc_reset_waitqueue_priority(struct rpc_wait_queue *queue)
{
	rpc_set_waitqueue_priority(queue, queue->maxpriority);
}

/*
 * Add a request to a queue list
 */
static void
__rpc_list_enqueue_task(struct list_head *q, struct rpc_task *task)
{
	struct rpc_task *t;

	list_for_each_entry(t, q, u.tk_wait.list) {
		if (t->tk_owner == task->tk_owner) {
			list_add_tail(&task->u.tk_wait.links,
					&t->u.tk_wait.links);
			/* Cache the queue head in task->u.tk_wait.list */
			task->u.tk_wait.list.next = q;
			task->u.tk_wait.list.prev = NULL;
			return;
		}
	}
	INIT_LIST_HEAD(&task->u.tk_wait.links);
	list_add_tail(&task->u.tk_wait.list, q);
}

/*
 * Remove request from a queue list
 */
static void
__rpc_list_dequeue_task(struct rpc_task *task)
{
	struct list_head *q;
	struct rpc_task *t;

	if (task->u.tk_wait.list.prev == NULL) {
		list_del(&task->u.tk_wait.links);
		return;
	}
	if (!list_empty(&task->u.tk_wait.links)) {
		t = list_first_entry(&task->u.tk_wait.links,
				struct rpc_task,
				u.tk_wait.links);
		/* Assume __rpc_list_enqueue_task() cached the queue head */
		q = t->u.tk_wait.list.next;
		list_add_tail(&t->u.tk_wait.list, q);
		list_del(&task->u.tk_wait.links);
	}
	list_del(&task->u.tk_wait.list);
}

/*
 * Add new request to a priority queue.
 */
static void __rpc_add_wait_queue_priority(struct rpc_wait_queue *queue,
		struct rpc_task *task,
		unsigned char queue_priority)
{
	if (unlikely(queue_priority > queue->maxpriority))
		queue_priority = queue->maxpriority;
	if (queue->fifo) {
		/* A one-task owner group: __rpc_list_dequeue_task() needs this */
		INIT_LIST_HEAD(&task->u.tk_wait.links);
		list_add_tail(&task->u.tk_wait.list, &queue->tasks[queue_priority]);
		return;
	}
	__rpc_list_enqueue_task(&queue->tasks[queue_priority], task);
}

static void __rpc_absorb_lockless(struct rpc_wait_queue *q);

/*
 * Add new request to wait queue.
 */
static void __rpc_add_wait_queue(struct rpc_wait_queue *queue,
		struct rpc_task *task,
		unsigned char queue_priority)
{
	INIT_LIST_HEAD(&task->u.tk_wait.timer_list);
	__rpc_absorb_lockless(queue);	/* a locked add queues behind every lockless parker: FIFO */
	if (RPC_IS_PRIORITY(queue))
		__rpc_add_wait_queue_priority(queue, task, queue_priority);
	else {
		INIT_LIST_HEAD(&task->u.tk_wait.links);	/* listed: not a lockless parker (links.next != NULL) */
		list_add_tail(&task->u.tk_wait.list, &queue->tasks[0]);
	}
	task->tk_waitqueue = queue;
	WRITE_ONCE(queue->qlen, queue->qlen + 1);	/* nfs4session.c reads it lock-free */
	/* barrier matches the read in rpc_wake_up_task_queue_locked() */
	smp_wmb();
	if (!queue->lockless) {
		rpc_set_queued(task);
		return;
	}
	/*
	 * A locked sleep onto a lockless queue commits lock-free in __rpc_execute
	 * (SLEEP_LOCKLESS, set with QUEUED in one RMW), which re-reads
	 * tk_rpc_status. SB-L: {set QUEUED; smp_mb; read tk_rpc_status} there
	 * against a canceller's {cmpxchg tk_rpc_status (full); read QUEUED} in
	 * rpc_signal_task / rpc_task_try_cancel: one of the two wakes the task.
	 * set_mask_bits() is a cmpxchg loop; the barrier keeps SB-L explicit.
	 */
	set_mask_bits(&task->tk_runstate, 0,
		      BIT(RPC_TASK_QUEUED) | BIT(RPC_TASK_SLEEP_LOCKLESS));
	smp_mb__after_atomic();
}

/*
 * Remove request from a priority queue.
 */
static void __rpc_remove_wait_queue_priority(struct rpc_task *task)
{
	__rpc_list_dequeue_task(task);
}

/*
 * Remove request from queue.
 * Note: must be called with spin lock held.
 */
static void __rpc_remove_wait_queue(struct rpc_wait_queue *queue, struct rpc_task *task)
{
	__rpc_disable_timer(queue, task);
	if (RPC_IS_PRIORITY(queue))
		__rpc_remove_wait_queue_priority(task);
	else
		list_del(&task->u.tk_wait.list);
	WRITE_ONCE(queue->qlen, queue->qlen - 1);
}

static void __rpc_init_priority_wait_queue(struct rpc_wait_queue *queue, const char *qname, unsigned char nr_queues)
{
	int i;

	spin_lock_init(&queue->lock);
	for (i = 0; i < ARRAY_SIZE(queue->tasks); i++)
		INIT_LIST_HEAD(&queue->tasks[i]);
	queue->maxpriority = nr_queues - 1;
	queue->fifo = 0;
	rpc_reset_waitqueue_priority(queue);
	queue->qlen = 0;
	queue->lockless = NULL;
	queue->timer_list.expires = 0;
	INIT_DELAYED_WORK(&queue->timer_list.dwork, __rpc_queue_timer_fn);
	INIT_LIST_HEAD(&queue->timer_list.list);
	rpc_assign_waitqueue_name(queue, qname);
}

void rpc_init_priority_wait_queue(struct rpc_wait_queue *queue, const char *qname)
{
	__rpc_init_priority_wait_queue(queue, qname, RPC_NR_PRIORITY);
}
EXPORT_SYMBOL_GPL(rpc_init_priority_wait_queue);

void rpc_init_wait_queue(struct rpc_wait_queue *queue, const char *qname)
{
	__rpc_init_priority_wait_queue(queue, qname, 1);
}
EXPORT_SYMBOL_GPL(rpc_init_wait_queue);

/*
 * A plain FIFO queue whose parkers enqueue on @head with no lock
 * (rpc_sleep_on_lockless) and commit their sleep with one cmpxchg on
 * tk_runstate (rpc_task_sleep_commit). Every locked wake entry absorbs @head
 * first. @head should sit on a line the queue's consumers do not write.
 */
void rpc_init_lockless_wait_queue(struct rpc_wait_queue *queue,
		const char *qname, struct llist_head *head)
{
	__rpc_init_priority_wait_queue(queue, qname, 1);
	init_llist_head(head);
	queue->lockless = head;
}
EXPORT_SYMBOL_GPL(rpc_init_lockless_wait_queue);

/*
 * Under @q->lock: move the lockless parkers onto tasks[0] in arrival order
 * (llist order reversed), behind every task already there: exact FIFO.
 * INIT_LIST_HEAD(links) marks each as listed (see rpc_sleep_on_lockless).
 */
static void __rpc_absorb_lockless(struct rpc_wait_queue *q)
{
	struct rpc_task *t, *tmp;
	struct llist_node *n;
	unsigned int k = 0;

	if (likely(!q->lockless) || llist_empty(q->lockless))
		return;
	WRITE_ONCE(q->qlen, q->qlen + 1);	/* M1: busy across the del_all (k >= 1 under q.lock) */
	n = llist_reverse_order(llist_del_all(q->lockless));
	llist_for_each_entry_safe(t, tmp, n, u.tk_wait.llnode) {
		INIT_LIST_HEAD(&t->u.tk_wait.links);
		list_add_tail(&t->u.tk_wait.list, &q->tasks[0]);
		k++;
	}
	WRITE_ONCE(q->qlen, q->qlen + k - 1);	/* nfs4session.c reads it lock-free */
}

void rpc_destroy_wait_queue(struct rpc_wait_queue *queue)
{
	cancel_delayed_work_sync(&queue->timer_list.dwork);
}
EXPORT_SYMBOL_GPL(rpc_destroy_wait_queue);

static int rpc_wait_bit_killable(struct wait_bit_key *key, int mode)
{
	schedule();
	if (signal_pending_state(mode, current))
		return -ERESTARTSYS;
	return 0;
}

#if IS_ENABLED(CONFIG_SUNRPC_DEBUG) || IS_ENABLED(CONFIG_TRACEPOINTS)
static void rpc_task_set_debuginfo(struct rpc_task *task)
{
	struct rpc_clnt *clnt = task->tk_client;

	/*
	 * Might be a task carrying a reverse-direction operation; a task
	 * bound to a clnt got its pid from its shard (rpc_task_set_client()).
	 */
	if (!clnt) {
		static atomic_t rpc_pid;

		task->tk_pid = atomic_inc_return(&rpc_pid);
	}
}
#else
static inline void rpc_task_set_debuginfo(struct rpc_task *task)
{
}
#endif

static void rpc_set_active(struct rpc_task *task)
{
	rpc_task_set_debuginfo(task);
	set_bit(RPC_TASK_ACTIVE, &task->tk_runstate);
	/*
	 * The task is listed on its clnt since its bind.  Store-buffering
	 * pair with rpc_killall_tasks()/rpc_cancel_tasks(): we write
	 * RPC_TASK_ACTIVE, then read cl_shutdown (call_start()); they write
	 * cl_shutdown, smp_mb(), then read the lists and RPC_TASK_ACTIVE.
	 * Either they see this task listed and active, or it sees cl_shutdown.
	 */
	smp_mb__after_atomic();
	trace_rpc_task_begin(task, NULL);
}

/*
 * Mark an RPC call as having completed by clearing the 'active' bit
 * and then waking up all tasks that were sleeping.
 */
static int rpc_complete_task(struct rpc_task *task)
{
	void *m = &task->tk_runstate;
	wait_queue_head_t *wq = bit_waitqueue(m, RPC_TASK_ACTIVE);
	struct wait_bit_key k = __WAIT_BIT_KEY_INITIALIZER(m, RPC_TASK_ACTIVE);
	unsigned long flags;
	int ret;

	trace_rpc_task_complete(task, NULL);

	spin_lock_irqsave(&wq->lock, flags);
	clear_bit(RPC_TASK_ACTIVE, &task->tk_runstate);
	ret = atomic_dec_and_test(&task->tk_count);
	if (waitqueue_active(wq))
		__wake_up_locked_key(wq, TASK_NORMAL, &k);
	spin_unlock_irqrestore(&wq->lock, flags);
	return ret;
}

/*
 * Allow callers to wait for completion of an RPC call
 *
 * Note the use of out_of_line_wait_on_bit() rather than wait_on_bit()
 * to enforce taking of the wq->lock and hence avoid races with
 * rpc_complete_task().
 */
int rpc_wait_for_completion_task(struct rpc_task *task)
{
	return out_of_line_wait_on_bit(&task->tk_runstate, RPC_TASK_ACTIVE,
			rpc_wait_bit_killable, TASK_KILLABLE|TASK_FREEZABLE_UNSAFE);
}
EXPORT_SYMBOL_GPL(rpc_wait_for_completion_task);

#if IS_ENABLED(CONFIG_SUNRPC_SCHED_KUNIT_TEST)
void (*rpc_sched_kunit_hook)(unsigned int point, struct rpc_task *task);
EXPORT_SYMBOL_IF_KUNIT(rpc_sched_kunit_hook);
#define RPC_SCHED_KUNIT_HOOK(point, task) do {				\
	void (*__h)(unsigned int, struct rpc_task *) =			\
		READ_ONCE(rpc_sched_kunit_hook);			\
	if (__h)							\
		__h(point, task);					\
} while (0)
#else
#define RPC_SCHED_KUNIT_HOOK(point, task) do { } while (0)
#endif

/*
 * Make an RPC task runnable.
 *
 * Note: If the task is ASYNC, and is being made runnable after sitting on an
 * rpc_wait_queue, this must be called with the queue spinlock held to protect
 * the wait queue operation.
 * RUNNING is set and QUEUED cleared in one cmpxchg (SB-R, in
 * rpc_make_runnable()), so a lockless sleep commit in __rpc_execute() is
 * ordered wholly before this wake (the wake starts the task) or after it
 * (the commit sees QUEUED clear and the task runs on).
 */
static void rpc_queue_runnable(struct workqueue_struct *wq,
		struct rpc_task *task)
{
	INIT_WORK(&task->u.tk_work, rpc_async_schedule);
	queue_work(wq, &task->u.tk_work);
}

/*
 * If @deferred is not NULL an async task that needs starting is left to the
 * caller through it.  A sync task never is: it needs only RPC_TASK_QUEUED
 * clear to run, so it may finish and be freed at any point after that.
 */
static void rpc_make_runnable(struct workqueue_struct *wq,
		struct rpc_task *task, struct rpc_task **deferred)
{
	unsigned long old = READ_ONCE(task->tk_runstate);
	bool need_wakeup;

	/*
	 * SB-R: clear QUEUED and set RUNNING in one step, so a lockless
	 * sleeper's rpc_task_sleep_commit() is ordered wholly before (it saw
	 * RUNNING clear: we start it) or after (it sees QUEUED clear: it runs on).
	 */
	do {
	} while (!try_cmpxchg(&task->tk_runstate, &old,
			      (old & ~(BIT(RPC_TASK_QUEUED) | BIT(RPC_TASK_SLEEP_LOCKLESS))) |
			      BIT(RPC_TASK_RUNNING)));
	need_wakeup = !(old & BIT(RPC_TASK_RUNNING));
	RPC_SCHED_KUNIT_HOOK(RPC_SCHED_HOOK_RUNNABLE, task);
	if (!need_wakeup)
		return;
	if (RPC_IS_ASYNC(task)) {
		if (deferred)
			*deferred = task;
		else
			rpc_queue_runnable(wq, task);
	} else {
		smp_mb__after_atomic();
		wake_up_bit(&task->tk_runstate, RPC_TASK_QUEUED);
	}
}

/*
 * Prepare for sleeping on a wait queue.
 * By always appending tasks to the list we ensure FIFO behavior.
 * NB: An RPC task will only receive interrupt-driven events as long
 * as it's on a wait queue.
 */
static void __rpc_do_sleep_on_priority(struct rpc_wait_queue *q,
		struct rpc_task *task,
		unsigned char queue_priority)
{
	trace_rpc_task_sleep(task, q);

	__rpc_add_wait_queue(q, task, queue_priority);
}

static void __rpc_sleep_on_priority(struct rpc_wait_queue *q,
		struct rpc_task *task,
		unsigned char queue_priority)
{
	if (WARN_ON_ONCE(RPC_IS_QUEUED(task)))
		return;
	__rpc_do_sleep_on_priority(q, task, queue_priority);
}

static void __rpc_sleep_on_priority_timeout(struct rpc_wait_queue *q,
		struct rpc_task *task, unsigned long timeout,
		unsigned char queue_priority)
{
	if (WARN_ON_ONCE(RPC_IS_QUEUED(task)))
		return;
	if (time_is_after_jiffies(timeout)) {
		__rpc_do_sleep_on_priority(q, task, queue_priority);
		__rpc_add_timer(q, task, timeout);
	} else
		task->tk_status = -ETIMEDOUT;
}

static void rpc_set_tk_callback(struct rpc_task *task, rpc_action action)
{
	if (action && !WARN_ON_ONCE(task->tk_callback != NULL))
		task->tk_callback = action;
}

static bool rpc_sleep_check_activated(struct rpc_task *task)
{
	/* We shouldn't ever put an inactive task to sleep */
	if (WARN_ON_ONCE(!RPC_IS_ACTIVATED(task))) {
		task->tk_status = -EIO;
		rpc_put_task_async(task);
		return false;
	}
	return true;
}

void rpc_sleep_on_timeout(struct rpc_wait_queue *q, struct rpc_task *task,
				rpc_action action, unsigned long timeout)
{
	if (!rpc_sleep_check_activated(task))
		return;

	rpc_set_tk_callback(task, action);

	/*
	 * Protect the queue operations.
	 */
	spin_lock(&q->lock);
	__rpc_sleep_on_priority_timeout(q, task, timeout, task->tk_priority);
	spin_unlock(&q->lock);
}
EXPORT_SYMBOL_GPL(rpc_sleep_on_timeout);

void rpc_sleep_on(struct rpc_wait_queue *q, struct rpc_task *task,
				rpc_action action)
{
	if (!rpc_sleep_check_activated(task))
		return;

	rpc_set_tk_callback(task, action);

	WARN_ON_ONCE(task->tk_timeout != 0);
	/*
	 * Protect the queue operations.
	 */
	spin_lock(&q->lock);
	__rpc_sleep_on_priority(q, task, task->tk_priority);
	spin_unlock(&q->lock);
}
EXPORT_SYMBOL_GPL(rpc_sleep_on);

/**
 * rpc_sleep_on_locked - rpc_sleep_on() for a caller that holds @q->lock
 * @q: wait queue; its lock is held
 * @task: task to queue
 * @action: callback, as for rpc_sleep_on()
 *
 * For a caller whose own state is guarded by the queue's lock, so one lock
 * covers both the caller's publish and the queueing.
 */
void rpc_sleep_on_locked(struct rpc_wait_queue *q, struct rpc_task *task,
				rpc_action action)
{
	lockdep_assert_held(&q->lock);
	if (!rpc_sleep_check_activated(task))
		return;

	rpc_set_tk_callback(task, action);

	WARN_ON_ONCE(task->tk_timeout != 0);
	__rpc_sleep_on_priority(q, task, task->tk_priority);
}
EXPORT_SYMBOL_GPL(rpc_sleep_on_locked);

/**
 * rpc_sleep_on_lockless - park @task on @q's lockless list, taking no lock
 * @q: queue set up by rpc_init_lockless_wait_queue()
 * @head: @q->lockless, passed so the parker never loads @q's line
 * @task: task to park; it holds RUNNING until __rpc_execute's sleep commit
 * @action: callback, as for rpc_sleep_on()
 *
 * No timeout: one is warned about and ignored, as for rpc_sleep_on_locked().
 * links.next = NULL marks @task queued but not yet listed; absorb lists it.
 * SB-C: {llist_add; smp_mb; read tk_rpc_status} here against a canceller's
 * {set tk_rpc_status; lock; absorb}: one of the two wakes @task.
 *
 * Cancel a parker only through tk_rpc_status (rpc_signal_task(),
 * rpc_task_try_cancel()). A foreign rpc_exit() on a parker is not supported:
 * it sets no tk_rpc_status, so between rpc_set_queued and llist_add its wake
 * is skipped (links.next == NULL) and no re-read here sees it.
 */
void rpc_sleep_on_lockless(struct rpc_wait_queue *q, struct llist_head *head,
			   struct rpc_task *task, rpc_action action)
{
	if (!rpc_sleep_check_activated(task))
		return;
	rpc_set_tk_callback(task, action);
	WARN_ON_ONCE(task->tk_timeout != 0);
	if (WARN_ON_ONCE(RPC_IS_QUEUED(task)))
		return;
	trace_rpc_task_sleep(task, q);
	INIT_LIST_HEAD(&task->u.tk_wait.timer_list);
	task->u.tk_wait.links.next = NULL;
	task->tk_waitqueue = q;
	/* barrier matches the read in rpc_wake_up_task_on_wq_queue_action_locked() */
	smp_wmb();
	/* QUEUED and SLEEP_LOCKLESS in one RMW: __rpc_execute commits lock-free */
	set_mask_bits(&task->tk_runstate, 0,
		      BIT(RPC_TASK_QUEUED) | BIT(RPC_TASK_SLEEP_LOCKLESS));
	RPC_SCHED_KUNIT_HOOK(RPC_SCHED_HOOK_PRE_ADD, task);
	llist_add(&task->u.tk_wait.llnode, head);
	smp_mb__after_atomic();				/* SB-C, SB2 */
	if (READ_ONCE(task->tk_rpc_status))
		rpc_wake_up_queued_task(q, task);
}
EXPORT_SYMBOL_GPL(rpc_sleep_on_lockless);

/**
 * rpc_unpark_self - take back a park (cold)
 * @q: the queue rpc_sleep_on_lockless() parked @task on
 * @task: the parker, still holding RUNNING
 *
 * True if @task was still queued and is now dequeued (QUEUED and
 * SLEEP_LOCKLESS cleared): it owns nothing and retries. False if a waker
 * dequeued it first.
 */
bool rpc_unpark_self(struct rpc_wait_queue *q, struct rpc_task *task)
{
	bool ret = false;

	spin_lock(&q->lock);
	__rpc_absorb_lockless(q);
	if (RPC_IS_QUEUED(task) && task->tk_waitqueue == q) {
		__rpc_remove_wait_queue(q, task);
		set_mask_bits(&task->tk_runstate,
			      BIT(RPC_TASK_QUEUED) | BIT(RPC_TASK_SLEEP_LOCKLESS), 0);
		ret = true;
	}
	spin_unlock(&q->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(rpc_unpark_self);

/*
 * SB-R: commit a lockless park. Clears RUNNING iff QUEUED is still set, in
 * one cmpxchg against rpc_make_runnable's one cmpxchg. False: already woken,
 * run on. True: an async task must not be touched again.
 */
VISIBLE_IF_KUNIT bool rpc_task_sleep_commit(struct rpc_task *task)
{
	unsigned long old = READ_ONCE(task->tk_runstate);

	do {
		if (!(old & BIT(RPC_TASK_QUEUED)))
			return false;
	} while (!try_cmpxchg(&task->tk_runstate, &old,
			      old & ~BIT(RPC_TASK_RUNNING)));
	return true;
}
EXPORT_SYMBOL_IF_KUNIT(rpc_task_sleep_commit);

/*
 * __rpc_execute's sleep on a lockless queue, with no lock. The task may have
 * queued through rpc_sleep_on_lockless (SB-C re-read tk_rpc_status) or
 * through a locked sleep (rpc_sleep_on_locked), which did not: re-read it
 * here (SB-L, after __rpc_add_wait_queue's barrier) and wake a cancelled
 * task, as the locked tail does. True: committed, an async task must not be
 * touched again. False: run on.
 */
VISIBLE_IF_KUNIT bool rpc_task_lockless_sleep(struct rpc_wait_queue *queue,
					      struct rpc_task *task)
{
	if (READ_ONCE(task->tk_rpc_status)) {
		rpc_wake_up_queued_task(queue, task);
		return false;
	}
	return rpc_task_sleep_commit(task);	/* SB-R */
}
EXPORT_SYMBOL_IF_KUNIT(rpc_task_lockless_sleep);

void rpc_sleep_on_priority_timeout(struct rpc_wait_queue *q,
		struct rpc_task *task, unsigned long timeout, int priority)
{
	if (!rpc_sleep_check_activated(task))
		return;

	priority -= RPC_PRIORITY_LOW;
	/*
	 * Protect the queue operations.
	 */
	spin_lock(&q->lock);
	__rpc_sleep_on_priority_timeout(q, task, timeout, priority);
	spin_unlock(&q->lock);
}
EXPORT_SYMBOL_GPL(rpc_sleep_on_priority_timeout);

void rpc_sleep_on_priority(struct rpc_wait_queue *q, struct rpc_task *task,
		int priority)
{
	if (!rpc_sleep_check_activated(task))
		return;

	WARN_ON_ONCE(task->tk_timeout != 0);
	priority -= RPC_PRIORITY_LOW;
	/*
	 * Protect the queue operations.
	 */
	spin_lock(&q->lock);
	__rpc_sleep_on_priority(q, task, priority);
	spin_unlock(&q->lock);
}
EXPORT_SYMBOL_GPL(rpc_sleep_on_priority);

/**
 * __rpc_do_wake_up_task_on_wq - wake up a single rpc_task
 * @wq: workqueue on which to run task
 * @queue: wait queue
 * @task: task to be woken up
 * @deferred: if not NULL, leave starting an async @task to the caller
 *
 * Caller must hold queue->lock, and have cleared the task queued flag.
 */
static void __rpc_do_wake_up_task_on_wq(struct workqueue_struct *wq,
		struct rpc_wait_queue *queue,
		struct rpc_task *task, struct rpc_task **deferred)
{
	/* Has the task been executed yet? If not, we cannot wake it up! */
	if (!RPC_IS_ACTIVATED(task)) {
		printk(KERN_ERR "RPC: Inactive task (%p) being woken up!\n", task);
		return;
	}

	trace_rpc_task_wakeup(task, queue);

	__rpc_remove_wait_queue(queue, task);

	rpc_make_runnable(wq, task, deferred);
}

/*
 * Wake up a queued task while the queue lock is being held
 */
static struct rpc_task *
rpc_wake_up_task_on_wq_queue_action_locked(struct workqueue_struct *wq,
		struct rpc_wait_queue *queue, struct rpc_task *task,
		bool (*action)(struct rpc_task *, void *), void *data,
		struct rpc_task **deferred)
{
	if (RPC_IS_QUEUED(task)) {
		smp_rmb();
		/*
		 * links.next == NULL: a lockless parker not yet listed. Absorb
		 * (cold: a cancel; the hand-off wakes listed tasks only). Still
		 * NULL after it: the parker is between rpc_set_queued and
		 * llist_add, and its SB-C re-read of tk_rpc_status wakes it.
		 */
		if (queue->lockless && task->tk_waitqueue == queue &&
		    !task->u.tk_wait.links.next)
			__rpc_absorb_lockless(queue);
		if (task->tk_waitqueue == queue &&
		    (!queue->lockless || task->u.tk_wait.links.next)) {
			if (action == NULL || action(task, data)) {
				__rpc_do_wake_up_task_on_wq(wq, queue, task,
							    deferred);
				return task;
			}
		}
	}
	return NULL;
}

/*
 * Wake up a queued task while the queue lock is being held
 */
static void rpc_wake_up_task_queue_locked(struct rpc_wait_queue *queue,
					  struct rpc_task *task)
{
	rpc_wake_up_task_on_wq_queue_action_locked(rpciod_workqueue, queue,
						   task, NULL, NULL, NULL);
}

/*
 * Wake up a task on a specific queue
 */
void rpc_wake_up_queued_task(struct rpc_wait_queue *queue, struct rpc_task *task)
{
	if (!RPC_IS_QUEUED(task))
		return;
	spin_lock(&queue->lock);
	rpc_wake_up_task_queue_locked(queue, task);
	spin_unlock(&queue->lock);
}
EXPORT_SYMBOL_GPL(rpc_wake_up_queued_task);

/**
 * rpc_wake_up_queued_task_deferred - wake a task, leaving an async start to the caller
 * @queue: wait queue the task sleeps on
 * @task: task to wake
 * @deferred: set to @task if it became runnable and the caller must run it
 *	with rpc_execute_deferred(); left alone otherwise
 *
 * As rpc_wake_up_queued_task(), except that an async task is not queued to
 * rpciod: rpc_make_runnable() has set RPC_TASK_RUNNING and cleared
 * RPC_TASK_QUEUED, and only the holder of @deferred may run the task, as with
 * rpc_wake_up_first_deferred().  A sync task is woken as usual.
 */
void rpc_wake_up_queued_task_deferred(struct rpc_wait_queue *queue,
		struct rpc_task *task, struct rpc_task **deferred)
{
	if (!RPC_IS_QUEUED(task))
		return;
	spin_lock(&queue->lock);
	rpc_wake_up_task_on_wq_queue_action_locked(rpciod_workqueue, queue,
						   task, NULL, NULL, deferred);
	spin_unlock(&queue->lock);
}
EXPORT_SYMBOL_GPL(rpc_wake_up_queued_task_deferred);

static bool rpc_task_action_set_status(struct rpc_task *task, void *status)
{
	task->tk_status = *(int *)status;
	return true;
}

static void
rpc_wake_up_task_queue_set_status_locked(struct rpc_wait_queue *queue,
		struct rpc_task *task, int status)
{
	rpc_wake_up_task_on_wq_queue_action_locked(rpciod_workqueue, queue,
			task, rpc_task_action_set_status, &status, NULL);
}

/**
 * rpc_wake_up_queued_task_set_status - wake up a task and set task->tk_status
 * @queue: pointer to rpc_wait_queue
 * @task: pointer to rpc_task
 * @status: integer error value
 *
 * If @task is queued on @queue, then it is woken up, and @task->tk_status is
 * set to the value of @status.  Returns true if @task was woken.
 */
bool
rpc_wake_up_queued_task_set_status(struct rpc_wait_queue *queue,
		struct rpc_task *task, int status)
{
	struct rpc_task *woken;

	if (!RPC_IS_QUEUED(task))
		return false;
	spin_lock(&queue->lock);
	woken = rpc_wake_up_task_on_wq_queue_action_locked(rpciod_workqueue,
			queue, task, rpc_task_action_set_status, &status, NULL);
	spin_unlock(&queue->lock);
	return woken != NULL;
}

/*
 * Wake up the next task on a priority queue.
 */
static struct rpc_task *__rpc_find_next_queued_priority(struct rpc_wait_queue *queue)
{
	struct list_head *q;
	struct rpc_task *task;

	/*
	 * Service the privileged queue.
	 */
	q = &queue->tasks[RPC_NR_PRIORITY - 1];
	if (queue->maxpriority > RPC_PRIORITY_PRIVILEGED && !list_empty(q)) {
		task = list_first_entry(q, struct rpc_task, u.tk_wait.list);
		goto out;
	}

	/*
	 * Service a batch of tasks from a single owner.
	 */
	q = &queue->tasks[queue->priority];
	if (!list_empty(q) && queue->nr) {
		queue->nr--;
		task = list_first_entry(q, struct rpc_task, u.tk_wait.list);
		goto out;
	}

	/*
	 * Service the next queue.
	 */
	do {
		if (q == &queue->tasks[0])
			q = &queue->tasks[queue->maxpriority];
		else
			q = q - 1;
		if (!list_empty(q)) {
			task = list_first_entry(q, struct rpc_task, u.tk_wait.list);
			goto new_queue;
		}
	} while (q != &queue->tasks[queue->priority]);

	rpc_reset_waitqueue_priority(queue);
	return NULL;

new_queue:
	rpc_set_waitqueue_priority(queue, (unsigned int)(q - &queue->tasks[0]));
out:
	return task;
}

static struct rpc_task *__rpc_find_next_queued(struct rpc_wait_queue *queue)
{
	if (RPC_IS_PRIORITY(queue))
		return __rpc_find_next_queued_priority(queue);
	if (!list_empty(&queue->tasks[0]))
		return list_first_entry(&queue->tasks[0], struct rpc_task, u.tk_wait.list);
	return NULL;
}

static struct rpc_task *__rpc_wake_up_first_locked(struct workqueue_struct *wq,
		struct rpc_wait_queue *queue,
		bool (*func)(struct rpc_task *, void *), void *data,
		struct rpc_task **deferred)
{
	struct rpc_task	*task = __rpc_find_next_queued(queue);

	/*
	 * Absorb only when the FIFO ran dry: lockless parkers are newer than
	 * every listed task, so FIFO order holds, and the waker loads the
	 * parkers' line once per absorbed run, not once per wake.
	 */
	if (!task && queue->lockless && !llist_empty(queue->lockless)) {
		__rpc_absorb_lockless(queue);
		task = __rpc_find_next_queued(queue);
	}
	if (task != NULL)
		task = rpc_wake_up_task_on_wq_queue_action_locked(wq, queue,
				task, func, data, deferred);
	return task;
}

static struct rpc_task *__rpc_wake_up_first(struct workqueue_struct *wq,
		struct rpc_wait_queue *queue,
		bool (*func)(struct rpc_task *, void *), void *data,
		struct rpc_task **deferred)
{
	struct rpc_task	*task;

	spin_lock(&queue->lock);
	task = __rpc_wake_up_first_locked(wq, queue, func, data, deferred);
	spin_unlock(&queue->lock);

	return task;
}

/*
 * Wake up the first task on the wait queue.
 */
struct rpc_task *rpc_wake_up_first_on_wq(struct workqueue_struct *wq,
		struct rpc_wait_queue *queue,
		bool (*func)(struct rpc_task *, void *), void *data)
{
	return __rpc_wake_up_first(wq, queue, func, data, NULL);
}

/*
 * Wake up the first task on the wait queue.
 */
struct rpc_task *rpc_wake_up_first(struct rpc_wait_queue *queue,
		bool (*func)(struct rpc_task *, void *), void *data)
{
	return rpc_wake_up_first_on_wq(rpciod_workqueue, queue, func, data);
}
EXPORT_SYMBOL_GPL(rpc_wake_up_first);

/**
 * rpc_wake_up_first_deferred - wake the first task, leaving the queue_work
 * @queue: rpc_wait_queue to wake from
 * @func: called under queue->lock; returns false to refuse the task
 * @data: argument for @func
 * @deferred: if not NULL, set to an async task the caller must pass to
 *	rpc_wake_up_finish_deferred(); left alone if there is none
 *
 * As rpc_wake_up_first(), except that an async task's queue_work() is left
 * to the caller, so it can drop its own locks first.  The task leaves @queue
 * and clears RPC_TASK_QUEUED under queue->lock exactly as in a normal wake,
 * so every other wake route sees an ordinary already-woken task.
 */
struct rpc_task *rpc_wake_up_first_deferred(struct rpc_wait_queue *queue,
		bool (*func)(struct rpc_task *, void *), void *data,
		struct rpc_task **deferred)
{
	return __rpc_wake_up_first(rpciod_workqueue, queue, func, data, deferred);
}
EXPORT_SYMBOL_GPL(rpc_wake_up_first_deferred);

/**
 * rpc_wake_up_first_deferred_locked - rpc_wake_up_first_deferred(), @queue->lock held
 * @queue: rpc_wait_queue to wake from; its lock is held
 * @func: as for rpc_wake_up_first_deferred()
 * @data: argument for @func
 * @deferred: as for rpc_wake_up_first_deferred()
 */
struct rpc_task *rpc_wake_up_first_deferred_locked(struct rpc_wait_queue *queue,
		bool (*func)(struct rpc_task *, void *), void *data,
		struct rpc_task **deferred)
{
	lockdep_assert_held(&queue->lock);
	return __rpc_wake_up_first_locked(rpciod_workqueue, queue, func, data,
					  deferred);
}
EXPORT_SYMBOL_GPL(rpc_wake_up_first_deferred_locked);

/*
 * Queue a deferred wake's work item on the current CPU.  Preemption is off
 * from the CPU read to the queue, so that CPU is online.
 */
static void rpc_queue_wake(struct workqueue_struct *wq, struct rpc_task *task,
			   work_func_t fn)
{
	INIT_WORK(&task->u.tk_work, fn);
	queue_work_on(get_cpu(), wq, &task->u.tk_work);
	put_cpu();
}

/**
 * rpc_wake_up_finish_deferred - queue a task from rpc_wake_up_first_deferred
 * @task: the task it returned through @deferred
 *
 * Touches only @task's work item.  The caller's rpc_make_runnable() set
 * RPC_TASK_RUNNING, and only this queue_work_on() can run the task, so
 * nothing else can run or release it first.  The task runs on the current
 * CPU: the one that freed what it waited for.
 */
void rpc_wake_up_finish_deferred(struct rpc_task *task)
{
	rpc_queue_wake(rpciod_wake_workqueue, task, rpc_async_schedule);
}
EXPORT_SYMBOL_GPL(rpc_wake_up_finish_deferred);

#define RPC_WAKE_CHAIN_MAX	4	/* W: legs one chained work item runs */
static_assert(IS_ENABLED(CONFIG_LOCKDEP) ||
	      sizeof(((struct rpc_task *)0)->u) == sizeof(struct rpc_wait));

/* Followers in wake order, then the carrier: nothing is touched after its leg starts. */
static void rpc_async_schedule_chain(struct work_struct *work)
{
	struct rpc_task *c = container_of(work, struct rpc_task, u.tk_work);
	struct rpc_task *t = c->u.tk_chain.next, *next;	/* before any leg runs */

	for (; t; t = next) {
		next = t->u.tk_chain.next;	/* before t runs: its leg reuses u */
		rpc_execute_deferred(t, false);
	}
	rpc_execute_deferred(c, false);
}

static struct rpc_task *rpc_wake_pop(struct list_head *woken)
{
	struct rpc_task *t = list_first_entry(woken, struct rpc_task, u.tk_wait.list);

	list_del(&t->u.tk_wait.list);
	return t;
}

/* Work items for @n chainable tasks: one each up to two, then at most W legs per item. */
VISIBLE_IF_KUNIT unsigned int rpc_wake_chain_count(unsigned int n, bool own_runs)
{
	if (n <= 1)
		return n;
	return max(own_runs ? 1U : 2U, DIV_ROUND_UP(n, RPC_WAKE_CHAIN_MAX));
}
EXPORT_SYMBOL_IF_KUNIT(rpc_wake_chain_count);

/**
 * rpc_wake_up_finish_deferred_many - queue the tasks of several deferred wakes
 * @woken: tasks from the @deferred of a wake, linked by u.tk_wait.list
 * @own_runs: the caller's context runs one woken leg itself (B-1)
 *
 * Only links and queues: takes no lock and runs no leg, so the caller may hold
 * any lock but an rpc_wait_queue's.  A swapper task, and one whose leg may
 * sleep, is queued alone.  The rest (n) go out as rpc_wake_chain_count() work
 * items of near-equal length in list order, each of which runs its tasks' legs
 * one after the other (rpc_async_schedule_chain); a chain of one is queued as
 * rpc_wake_up_finish_deferred() does.  Every item runs on the current CPU.
 * @woken is empty on return.  Returns the number of work items queued.
 */
unsigned int rpc_wake_up_finish_deferred_many(struct list_head *woken, bool own_runs)
{
	struct workqueue_struct *wq = rpciod_wake_workqueue;
	struct rpc_task *t, *tmp, *first, *prev;
	unsigned int n = 0, k, j, len, queued = 0;

	list_for_each_entry_safe(t, tmp, woken, u.tk_wait.list) {
		if (RPC_IS_SWAPPER(t) || !rpc_leg_nosleep(t)) {
			list_del(&t->u.tk_wait.list);
			rpc_queue_wake(wq, t, rpc_async_schedule);
			queued++;
		} else {
			n++;
		}
	}
	k = rpc_wake_chain_count(n, own_runs);
	for (j = 0; j < k; j++, queued++) {
		len = n / k + (j < n % k);
		t = rpc_wake_pop(woken);
		if (len == 1) {
			rpc_queue_wake(wq, t, rpc_async_schedule);
			continue;
		}
		/* followers linked forward, the carrier last and pointing at the first */
		first = prev = t;
		while (--len > 1) {
			t = rpc_wake_pop(woken);
			prev->u.tk_chain.next = t;
			prev = t;
		}
		prev->u.tk_chain.next = NULL;
		t = rpc_wake_pop(woken);
		t->u.tk_chain.next = first;	/* INIT_WORK leaves it */
		rpc_queue_wake(wq, t, rpc_async_schedule_chain);
	}
	return queued;
}
EXPORT_SYMBOL_GPL(rpc_wake_up_finish_deferred_many);

static bool rpc_wake_up_next_func(struct rpc_task *task, void *data)
{
	return true;
}

/*
 * Wake up the next task on the wait queue.
*/
struct rpc_task *rpc_wake_up_next(struct rpc_wait_queue *queue)
{
	return rpc_wake_up_first(queue, rpc_wake_up_next_func, NULL);
}
EXPORT_SYMBOL_GPL(rpc_wake_up_next);

/**
 * rpc_wake_up_locked - wake up all rpc_tasks
 * @queue: rpc_wait_queue on which the tasks are sleeping
 *
 */
void rpc_wake_up_locked(struct rpc_wait_queue *queue)
{
	struct rpc_task *task;

	__rpc_absorb_lockless(queue);
	for (;;) {
		task = __rpc_find_next_queued(queue);
		if (task == NULL)
			break;
		rpc_wake_up_task_queue_locked(queue, task);
	}
}

/**
 * rpc_wake_up - wake up all rpc_tasks
 * @queue: rpc_wait_queue on which the tasks are sleeping
 *
 * Grabs queue->lock
 */
void rpc_wake_up(struct rpc_wait_queue *queue)
{
	spin_lock(&queue->lock);
	rpc_wake_up_locked(queue);
	spin_unlock(&queue->lock);
}
EXPORT_SYMBOL_GPL(rpc_wake_up);
EXPORT_SYMBOL_GPL(rpc_wake_up_locked);

/**
 * rpc_wake_up_status_locked - wake up all rpc_tasks and set their status value.
 * @queue: rpc_wait_queue on which the tasks are sleeping
 * @status: status value to set
 */
static void rpc_wake_up_status_locked(struct rpc_wait_queue *queue, int status)
{
	struct rpc_task *task;

	__rpc_absorb_lockless(queue);
	for (;;) {
		task = __rpc_find_next_queued(queue);
		if (task == NULL)
			break;
		rpc_wake_up_task_queue_set_status_locked(queue, task, status);
	}
}

/**
 * rpc_wake_up_status - wake up all rpc_tasks and set their status value.
 * @queue: rpc_wait_queue on which the tasks are sleeping
 * @status: status value to set
 *
 * Grabs queue->lock
 */
void rpc_wake_up_status(struct rpc_wait_queue *queue, int status)
{
	spin_lock(&queue->lock);
	rpc_wake_up_status_locked(queue, status);
	spin_unlock(&queue->lock);
}
EXPORT_SYMBOL_GPL(rpc_wake_up_status);

static void __rpc_queue_timer_fn(struct work_struct *work)
{
	struct rpc_wait_queue *queue = container_of(work,
			struct rpc_wait_queue,
			timer_list.dwork.work);
	struct rpc_task *task, *n;
	unsigned long expires, now, timeo;

	spin_lock(&queue->lock);
	expires = now = jiffies;
	list_for_each_entry_safe(task, n, &queue->timer_list.list, u.tk_wait.timer_list) {
		timeo = task->tk_timeout;
		if (time_after_eq(now, timeo)) {
			trace_rpc_task_timeout(task, task->tk_action);
			task->tk_status = -ETIMEDOUT;
			rpc_wake_up_task_queue_locked(queue, task);
			continue;
		}
		if (expires == now || time_after(expires, timeo))
			expires = timeo;
	}
	if (!list_empty(&queue->timer_list.list))
		rpc_set_queue_timer(queue, expires);
	spin_unlock(&queue->lock);
}

static void __rpc_atrun(struct rpc_task *task)
{
	if (task->tk_status == -ETIMEDOUT)
		task->tk_status = 0;
}

/*
 * Run a task at a later time
 */
void rpc_delay(struct rpc_task *task, unsigned long delay)
{
	rpc_sleep_on_timeout(&delay_queue, task, __rpc_atrun, jiffies + delay);
}
EXPORT_SYMBOL_GPL(rpc_delay);

/*
 * Helper to call task->tk_ops->rpc_call_prepare
 */
void rpc_prepare_task(struct rpc_task *task)
{
	task->tk_ops->rpc_call_prepare(task, task->tk_calldata);
}

static void
rpc_init_task_statistics(struct rpc_task *task)
{
	/* Initialize retry counters */
	task->tk_garb_retry = 2;
	task->tk_cred_retry = 2;

	/* starting timestamp */
	task->tk_start = ktime_get();
}

static void
rpc_reset_task_statistics(struct rpc_task *task)
{
	task->tk_timeouts = 0;
	task->tk_flags &= ~(RPC_CALL_MAJORSEEN|RPC_TASK_SENT);
	rpc_init_task_statistics(task);
}

/*
 * Helper that calls task->tk_ops->rpc_call_done if it exists
 */
void rpc_exit_task(struct rpc_task *task)
{
	trace_rpc_task_end(task, task->tk_action);
	task->tk_action = NULL;
	if (task->tk_ops->rpc_count_stats)
		task->tk_ops->rpc_count_stats(task, task->tk_calldata);
	else if (task->tk_client)
		rpc_count_iostats(task, task->tk_client);
	if (task->tk_ops->rpc_call_done != NULL) {
		trace_rpc_task_call_done(task, task->tk_ops->rpc_call_done);
		task->tk_ops->rpc_call_done(task, task->tk_calldata);
		if (task->tk_action != NULL) {
			/* Always release the RPC slot and buffer memory */
			xprt_release(task);
			rpc_reset_task_statistics(task);
		}
	}
}

void rpc_signal_task(struct rpc_task *task)
{
	struct rpc_wait_queue *queue;

	if (!RPC_IS_ACTIVATED(task))
		return;

	if (!rpc_task_set_rpc_status(task, -ERESTARTSYS))
		return;
	trace_rpc_task_signalled(task, task->tk_action);
	queue = READ_ONCE(task->tk_waitqueue);
	if (queue)
		rpc_wake_up_queued_task(queue, task);
}
EXPORT_SYMBOL_IF_KUNIT(rpc_signal_task);

void rpc_task_try_cancel(struct rpc_task *task, int error)
{
	struct rpc_wait_queue *queue;

	if (!rpc_task_set_rpc_status(task, error))
		return;
	queue = READ_ONCE(task->tk_waitqueue);
	if (queue)
		rpc_wake_up_queued_task(queue, task);
}

void rpc_exit(struct rpc_task *task, int status)
{
	task->tk_status = status;
	task->tk_action = rpc_exit_task;
	rpc_wake_up_queued_task(task->tk_waitqueue, task);
}
EXPORT_SYMBOL_GPL(rpc_exit);

void rpc_release_calldata(const struct rpc_call_ops *ops, void *calldata)
{
	if (ops->rpc_release != NULL)
		ops->rpc_release(calldata);
}

static bool xprt_needs_memalloc(struct rpc_xprt *xprt, struct rpc_task *tk)
{
	if (!xprt)
		return false;
	if (!atomic_read(&xprt->swapper))
		return false;
	return test_bit(XPRT_LOCKED, &xprt->state) && xprt->snd_task == tk;
}

/*
 * This is the RPC `scheduler' (or rather, the finite state machine).
 * Returns true only with @hold, when the task is released and its last
 * reference dropped here: the caller frees it (rpc_free_task()).
 */
static bool __rpc_execute(struct rpc_task *task, bool hold)
{
	struct rpc_wait_queue *queue;
	int task_is_async = RPC_IS_ASYNC(task);
	int status = 0;
	unsigned long pflags = current->flags;
	bool held = false;
	/* a receive pass's batch (the pass runs us with @hold): see rpc_leg_batch_get() */
	struct rpc_leg_batch *pb = NULL;

	if (hold && task->tk_xprt && READ_ONCE(task->tk_xprt->leg_batch.owner) == current)
		pb = &task->tk_xprt->leg_batch;

	WARN_ON_ONCE(RPC_IS_QUEUED(task));
	if (RPC_IS_QUEUED(task))
		return false;

	for (;;) {
		void (*do_action)(struct rpc_task *);

		/*
		 * Perform the next FSM step or a pending callback.
		 *
		 * tk_action may be NULL if the task has been killed.
		 */
		do_action = task->tk_action;
		/* Tasks with an RPC error status should exit */
		if (do_action && do_action != rpc_exit_task &&
		    (status = READ_ONCE(task->tk_rpc_status)) != 0) {
			task->tk_status = status;
			do_action = rpc_exit_task;
		}
		/*
		 * An inline first leg ends before the task exits or decodes a
		 * reply, or where a NOWAIT leg would block (LEG_HANDOFF):
		 * rpc_call_done() and rpc_release() never run in the
		 * submitter.  RPC_TASK_RUNNING stays set, so the work item owns
		 * the task (and any pending tk_callback) from here; do not
		 * touch it again.
		 */
		if (rpc_task_in_inline_leg(task) &&
		    ((test_bit(RPC_TASK_LEG_HANDOFF, &task->tk_runstate) &&
		      test_and_clear_bit(RPC_TASK_LEG_HANDOFF,
					 &task->tk_runstate)) ||
		     do_action == rpc_exit_task ||
		     (task->tk_rqstp &&
		      READ_ONCE(task->tk_rqstp->rq_reply_bytes_recvd)))) {
			/* the receive pass owning the socket runs the transmit */
			if (test_bit(RPC_TASK_LEG_SOCKBUSY, &task->tk_runstate) &&
			    test_and_clear_bit(RPC_TASK_LEG_SOCKBUSY,
					       &task->tk_runstate) &&
			    task->tk_rqstp &&
			    xprt_leg_defer(task->tk_rqstp->rq_xprt, task))
				goto out;
			rpc_queue_runnable(rpciod_workqueue, task);
			goto out;
		}
		/* Callbacks override all actions */
		if (task->tk_callback) {
			do_action = task->tk_callback;
			task->tk_callback = NULL;
		}
		if (!do_action)
			break;
		if (RPC_IS_SWAPPER(task) ||
		    xprt_needs_memalloc(task->tk_xprt, task))
			current->flags |= PF_MEMALLOC;

		trace_rpc_task_run_action(task, do_action);
		do_action(task);

		/*
		 * A task whose slot the pass batched leaves the pass's hands
		 * if it restarts, sleeps or gains a holder: hand the batch over
		 * first, so nothing is held across what the task does next.
		 */
		if (pb && pb->cur == task &&
		    (RPC_IS_QUEUED(task) || task->tk_action ||
		     atomic_read(&task->tk_count) != 1))
			rpc_leg_batch_flush(pb);

		/*
		 * Lockless check for whether task is sleeping or not.  Acquire
		 * pairs with rpc_make_runnable(): what the wake action stored
		 * under q->lock is visible to the next tk_action.
		 */
		if (!test_bit_acquire(RPC_TASK_QUEUED, &task->tk_runstate)) {
			if (!rpc_task_in_nowait_leg(task))
				cond_resched();
			continue;
		}

		/*
		 * The queue->lock protects against races with
		 * rpc_make_runnable().
		 *
		 * Note that once we clear RPC_TASK_RUNNING on an asynchronous
		 * rpc_task, rpc_make_runnable() can assign it to a
		 * different workqueue. We therefore cannot assume that the
		 * rpc_task pointer may still be dereferenced.
		 */
		queue = task->tk_waitqueue;
		/*
		 * SLEEP_LOCKLESS, not queue->lockless: the task's own line, so a
		 * lockless parker never loads the queue's (consumer-written)
		 * lines. Set with QUEUED by every sleep onto a lockless queue,
		 * locked or not (M2); cleared with QUEUED by the wake's cmpxchg
		 * and by rpc_unpark_self. A committed sleep keeps it until its wake.
		 */
		if (test_bit(RPC_TASK_SLEEP_LOCKLESS, &task->tk_runstate)) {
			if (!rpc_task_lockless_sleep(queue, task))
				continue;
			if (task_is_async)
				goto out;
			goto sync_sleep;
		}
		spin_lock(&queue->lock);
		if (!RPC_IS_QUEUED(task)) {
			spin_unlock(&queue->lock);
			continue;
		}
		/* Wake up any task that has an exit status */
		if (READ_ONCE(task->tk_rpc_status) != 0) {
			rpc_wake_up_task_queue_locked(queue, task);
			spin_unlock(&queue->lock);
			continue;
		}
		rpc_clear_running(task);
		spin_unlock(&queue->lock);
		if (task_is_async)
			goto out;

sync_sleep:
		/* sync task: sleep here */
		trace_rpc_task_sync_sleep(task, task->tk_action);
		status = out_of_line_wait_on_bit(&task->tk_runstate,
				RPC_TASK_QUEUED, rpc_wait_bit_killable,
				TASK_KILLABLE | TASK_FREEZABLE_UNSAFE);
		if (status < 0) {
			/*
			 * When a sync task receives a signal, it exits with
			 * -ERESTARTSYS. In order to catch any callbacks that
			 * clean up after sleeping on some queue, we don't
			 * break the loop here, but go around once more.
			 */
			rpc_signal_task(task);
		}
		trace_rpc_task_sync_wake(task, task->tk_action);
	}

	/* Release all resources associated with the task */
	held = rpc_release_task(task, hold);
out:
	current_restore_flags(pflags, PF_MEMALLOC);
	return held;
}

/*
 * May an async task of caller class @class run its first leg in the current
 * context, its submitter, instead of on rpciod?  This is the only place that
 * decides; the submitter calls it right before rpc_run_task() and sets
 * RPC_TASK_INLINE_OK on true.
 *
 * Never: a swap task, a TLS
 * transport (its transmit takes the kTLS tx_lock mutex under the caller's
 * locks), a flavor other than AUTH_NULL/AUTH_UNIX (a GSS refresh is an
 * upcall), a context that is not plain process context (preemptible, no RCU
 * read lock, not in reclaim, not a workqueue worker), a submitter inside
 * memalloc_nofs (readahead, an NFS NOFS scope, or an RPC leg: the nesting
 * detector, as __rpc_execute always runs under memalloc_nofs), or less than
 * RPC_INLINE_STACK_MIN of stack left.  Without CONFIG_PREEMPT_COUNT
 * preemptible() is always false and no task runs inline.
 *
 * A NOWAIT task also needs a TCP transport, the only one whose leg cannot
 * sleep: in the leg every allocation is GFP_NOWAIT and the send owns the
 * socket only by lock_sock_try(); any would-block point hands the task to
 * rpciod (RPC_TASK_LEG_HANDOFF).  The transport is the task's own tk_xprt,
 * not known here: rpc_run_task() checks it once chosen (a non-TCP task
 * loses RPC_TASK_INLINE_OK and runs on rpciod), and call_start() again
 * where a MOVEABLE task may move.  The submitter holds no lock the leg
 * takes, so it skips the lock checks below.
 *
 * A page-cache task also needs @invalidate_lock (of the I/O's own inode)
 * and @mmap_lock (current's) unlocked: a fault or a page-cache read issues
 * under them, and the transmit would take the socket lock beneath them.
 * rwsem_is_locked() cannot tell who holds a lock, so another holder costs a
 * trip to rpciod, never safety.  An O_DIRECT submitter holds i_rwsem at most.
 */
VISIBLE_IF_KUNIT bool __rpc_inline_ok(const struct rpc_task_setup *setup,
				      enum rpc_inline_class class,
				      struct rw_semaphore *invalidate_lock,
				      struct rw_semaphore *mmap_lock)
{
	const struct rpc_clnt *clnt = setup->rpc_client;

	if (setup->flags & RPC_TASK_SWAPPER)
		return false;
	if (clnt->cl_xprtsec.policy != RPC_XPRTSEC_NONE)
		return false;
	if (clnt->cl_auth->au_flavor != RPC_AUTH_NULL &&
	    clnt->cl_auth->au_flavor != RPC_AUTH_UNIX)
		return false;
	if (!in_task() || !preemptible() || rcu_preempt_depth() ||
	    (current->flags & (PF_MEMALLOC | PF_MEMALLOC_NOFS)) ||
	    current_work())
		return false;
	if ((unsigned long)__builtin_frame_address(0) -
	    (unsigned long)task_stack_page(current) < RPC_INLINE_STACK_MIN)
		return false;
	if (class == RPC_INLINE_DIRECT || class == RPC_INLINE_NOWAIT)
		return true;
	return !rwsem_is_locked(invalidate_lock) &&
	       !(mmap_lock && rwsem_is_locked(mmap_lock));
}
EXPORT_SYMBOL_IF_KUNIT(__rpc_inline_ok);

bool rpc_inline_ok(struct rpc_task_setup *setup,
		   enum rpc_inline_class class,
		   struct rw_semaphore *invalidate_lock)
{
	struct mm_struct *mm = current->mm;
	bool ok = __rpc_inline_ok(setup, class, invalidate_lock,
				  mm ? &mm->mmap_lock : NULL);

	setup->inline_nowait = ok && class == RPC_INLINE_NOWAIT;
	return ok;
}
EXPORT_SYMBOL_GPL(rpc_inline_ok);

/*
 * User-visible entry point to the scheduler.
 *
 * This may be called recursively if e.g. an async NFS task updates
 * the attributes and finds that dirty pages must be flushed.
 * NOTE: Upon exit of this function the task is guaranteed to be
 *	 released. In particular note that tk_release() will have
 *	 been called, so your task memory may have been freed.
 */
void rpc_execute(struct rpc_task *task)
{
	bool is_async = RPC_IS_ASYNC(task);

	rpc_set_active(task);
	if (is_async && (task->tk_flags & RPC_TASK_INLINE_OK)) {
		/*
		 * The submitter passed rpc_inline_ok() just before
		 * rpc_run_task().  As rpc_make_runnable(), but run here.
		 */
		bool need_run = !rpc_test_and_set_running(task);
		unsigned int pflags;

		rpc_clear_queued(task);
		if (!need_run)
			return;
		pflags = memalloc_nofs_save();
		__rpc_execute(task, false);
		memalloc_nofs_restore(pflags);
		/* rpc_run_task's reference still pins the task */
		if (test_bit(RPC_TASK_LEG_NOWAIT, &task->tk_runstate)) {
			clear_bit(RPC_TASK_LEG_NOWAIT, &task->tk_runstate);
			clear_bit(RPC_TASK_LEG_HANDOFF, &task->tk_runstate);
			clear_bit(RPC_TASK_LEG_SOCKBUSY, &task->tk_runstate);
		}
		return;
	}
	rpc_make_runnable(rpciod_workqueue, task, NULL);
	if (!is_async) {
		unsigned int pflags = memalloc_nofs_save();
		__rpc_execute(task, false);
		memalloc_nofs_restore(pflags);
	}
}

/**
 * rpc_execute_deferred - run the next leg of a task from a deferred wake
 * @task: an async task returned through the @deferred of a wake
 *
 * The one body of rpc_async_schedule(): the caller holds the right to run
 * @task that rpc_make_runnable() gave it, with RPC_TASK_RUNNING set and
 * RPC_TASK_QUEUED clear, and holds no lock the leg can take.  The task may
 * be freed when this returns, except: with @hold_free, a true return means
 * the leg released the task and dropped its last reference, and the caller
 * must free it with rpc_free_task() instead of tk_workqueue doing so.
 * A caller that frees no work item it runs may pass it (see rpc_free_task()).
 */
bool rpc_execute_deferred(struct rpc_task *task, bool hold_free)
{
	unsigned int pflags = memalloc_nofs_save();
	bool held = __rpc_execute(task, hold_free);

	memalloc_nofs_restore(pflags);
	return held;
}
EXPORT_SYMBOL_GPL(rpc_execute_deferred);

static void rpc_async_schedule(struct work_struct *work)
{
	/* The work item is the task's own: it must not free itself */
	rpc_execute_deferred(container_of(work, struct rpc_task, u.tk_work),
			     false);
}

/* Give a buffer back to where it came from: kmalloc, or slab/mempool */
static void rpc_buffer_release(struct rpc_buffer *buf)
{
	if (buf->cap > RPC_BUFFER_MAXSIZE)
		kfree(buf);
	else
		mempool_free(buf, rpc_buffer_mempool);
}

/**
 * rpc_malloc - allocate RPC buffer resources
 * @task: RPC task
 *
 * A single memory region is allocated, which is split between the
 * RPC call and RPC reply that this task is being used for. When
 * this RPC is retired, the memory is released by calling rpc_free.
 *
 * The buffer that rpc_free() left on the request slot is reused when
 * its capacity fits; no allocator is called then.
 *
 * To prevent rpciod from hanging, this allocator never sleeps,
 * returning -ENOMEM and suppressing warning if the request cannot
 * be serviced immediately. The caller can arrange to sleep in a
 * way that is safe for rpciod.
 *
 * Requests up to 2KiB come from a slab backed by a mempool, ensuring
 * that NFS reads and writes can always proceed, and that there is good
 * locality of reference for these buffers. Larger ones up to
 * RPC_BUFFER_KEEP_MAX (4 KiB) are kmalloc()ed at that size so that they can
 * be reused too; bigger ones are kmalloc()ed to size and never kept.
 */
int rpc_malloc(struct rpc_task *task)
{
	struct rpc_rqst *rqst = task->tk_rqstp;
	size_t size = rqst->rq_callsize + rqst->rq_rcvsize;
	struct rpc_buffer *buf = rqst->rq_spare_buf;
	gfp_t gfp = rpc_task_leg_gfp(task);

	size += sizeof(struct rpc_buffer);
	if (buf) {
		rqst->rq_spare_buf = NULL;
		if (buf->cap >= size)
			goto out;
		rpc_buffer_release(buf);
	}
	if (size <= RPC_BUFFER_MAXSIZE) {
		buf = kmem_cache_alloc(rpc_buffer_slabp, gfp);
		/* Reach for the mempool if dynamic allocation fails */
		if (!buf && RPC_IS_ASYNC(task))
			buf = mempool_alloc(rpc_buffer_mempool, GFP_NOWAIT);
		if (buf)
			buf->cap = RPC_BUFFER_MAXSIZE;
	} else {
		size_t cap = max_t(size_t, size, RPC_BUFFER_KEEP_MAX);

		buf = kmalloc(cap, gfp);
		if (buf)
			buf->cap = cap;
	}

	if (!buf)
		return -ENOMEM;
out:
	buf->len = size;
	rqst->rq_buffer = buf->data;
	rqst->rq_rbuffer = (char *)rqst->rq_buffer + rqst->rq_callsize;
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(rpc_malloc);

/**
 * rpc_free - free RPC buffer resources allocated via rpc_malloc
 * @task: RPC task
 *
 * A buffer of up to RPC_BUFFER_KEEP_MAX stays on the request slot for the next
 * RPC, unless it is a slab buffer and the mempool reserve is short,
 * which it refills first. Larger buffers are freed.
 */
void rpc_free(struct rpc_task *task)
{
	struct rpc_rqst *rqst = task->tk_rqstp;
	struct rpc_buffer *buf;

	buf = container_of(rqst->rq_buffer, struct rpc_buffer, data);

	if (buf->cap > RPC_BUFFER_KEEP_MAX ||
	    (buf->cap == RPC_BUFFER_MAXSIZE &&
	     !mempool_is_saturated(rpc_buffer_mempool)) ||
	    rqst->rq_spare_buf)
		rpc_buffer_release(buf);
	else
		/* Next RPC on this slot gets it back, on whichever CPU */
		rqst->rq_spare_buf = buf;
}
EXPORT_SYMBOL_IF_KUNIT(rpc_free);

/* Release the buffer rpc_free() left on a slot that is going away */
void rpc_free_spare_buf(struct rpc_rqst *rqst)
{
	if (rqst->rq_spare_buf)
		rpc_buffer_release(rqst->rq_spare_buf);
}

/*
 * Creation and deletion of RPC task structures
 */
static void rpc_init_task(struct rpc_task *task, const struct rpc_task_setup *task_setup_data)
{
	memset(task, 0, sizeof(*task));
	atomic_set(&task->tk_count, 1);
	task->tk_flags  = task_setup_data->flags;
	task->tk_ops = task_setup_data->callback_ops;
	task->tk_calldata = task_setup_data->callback_data;
	INIT_LIST_HEAD(&task->tk_task);

	task->tk_priority = task_setup_data->priority - RPC_PRIORITY_LOW;
	task->tk_owner = current->tgid;

	/* Initialize workqueue for async tasks */
	task->tk_workqueue = task_setup_data->workqueue;

	task->tk_xprt = rpc_task_get_xprt(task_setup_data->rpc_client,
			xprt_get(task_setup_data->rpc_xprt));
	/* tk_xprt is usually chosen later: rpc_run_task() checks it is TCP */
	if (task_setup_data->inline_nowait)
		__set_bit(RPC_TASK_LEG_NOWAIT, &task->tk_runstate);

	task->tk_op_cred = get_rpccred(task_setup_data->rpc_op_cred);

	if (task->tk_ops->rpc_call_prepare != NULL)
		task->tk_action = rpc_prepare_task;

	rpc_init_task_statistics(task);
}

static struct rpc_task *rpc_alloc_task(void)
{
	struct rpc_task *task;

	task = kmem_cache_alloc(rpc_task_slabp, rpc_task_gfp_mask());
	if (task)
		return task;
	return mempool_alloc(rpc_task_mempool, GFP_NOWAIT);
}

/*
 * Create a new task for the specified client.
 */
struct rpc_task *rpc_new_task(const struct rpc_task_setup *setup_data)
{
	struct rpc_task	*task = setup_data->task;
	unsigned short flags = 0;

	if (task == NULL) {
		task = rpc_alloc_task();
		if (task == NULL) {
			rpc_release_calldata(setup_data->callback_ops,
					     setup_data->callback_data);
			return ERR_PTR(-ENOMEM);
		}
		flags = RPC_TASK_DYNAMIC;
	}

	rpc_init_task(task, setup_data);
	task->tk_flags |= flags;
	return task;
}
EXPORT_SYMBOL_IF_KUNIT(rpc_new_task);

/*
 * rpc_free_task - release rpc task and perform cleanups
 *
 * Note that we free up the rpc_task _after_ rpc_release_calldata()
 * in order to work around a workqueue dependency issue.
 *
 * Tejun Heo states:
 * "Workqueue currently considers two work items to be the same if they're
 * on the same address and won't execute them concurrently - ie. it
 * makes a work item which is queued again while being executed wait
 * for the previous execution to complete.
 *
 * If a work function frees the work item, and then waits for an event
 * which should be performed by another work item and *that* work item
 * recycles the freed work item, it can create a false dependency loop.
 * There really is no reliable way to detect this short of verifying
 * every memory free."
 *
 * Outside this file, only for a task rpc_execute_deferred() held.
 */
static void __rpc_free_task(struct rpc_task *task)
{
	unsigned short tk_flags = task->tk_flags;

	put_rpccred(task->tk_op_cred);
	rpc_release_calldata(task->tk_ops, task->tk_calldata);

	if (tk_flags & RPC_TASK_DYNAMIC)
		mempool_free(task, rpc_task_mempool);
}

/*
 * A slab object freed on a CPU of another NUMA node skips the per-CPU sheaf
 * and takes __slab_free() (list_lock).  A held task is freed by the receive
 * worker, which runs where the reply's IRQ landed, while the task and its
 * calldata (nfs_pgio_header) came from the submitting CPU's node.  The
 * release (completion) of a held task always runs here, on the receive CPU;
 * only the memory of a task, or of the calldata that embeds one
 * (rpc_task_free_owner()), from another node goes, in a batch, to a worker
 * on that node: one list per (CPU, node), filled only by its CPU, and one
 * queue_work_node() per batch, when the list was empty.  A receive pass
 * owes that queue to its rpc_free_batch instead, and queues each owed list
 * once, at its end (rpc_free_batch_flush()).  The drain only frees memory:
 * it runs no release.
 */
struct rpc_free_node {
	struct llist_head	list;
	struct work_struct	work;
	int			nid;
};
static struct rpc_free_node __percpu *rpc_free_nodes __read_mostly;

static void rpc_free_node_work(struct work_struct *work)
{
	struct rpc_free_node *fn = container_of(work, struct rpc_free_node, work);
	struct llist_node *first = llist_del_all(&fn->list);
	struct rpc_task *task, *next;
	unsigned int pflags = memalloc_nofs_save();

	llist_for_each_entry_safe(task, next, first, u.tk_ofree.node) {
		if (task->u.tk_ofree.free)
			task->u.tk_ofree.free(task->tk_calldata);
		else
			mempool_free(task, rpc_task_mempool);
	}
	memalloc_nofs_restore(pflags);
}

static void rpc_free_node_queue(struct rpc_free_node *fn)
{
	queue_work_node(fn->nid, xprtiod_workqueue, &fn->work);
}

/*
 * Free @task's memory on a worker of node @nid: the remote leg of
 * rpc_free_task() and rpc_task_free_owner().
 * A list a task makes non-empty is owed one queue: now, or by @b at its
 * flush.  A task added to a list an owed queue (pending or in @b) already
 * covers needs none; the worker's llist_del_all() takes it too.
 */
VISIBLE_IF_KUNIT void rpc_free_task_on_node(struct rpc_task *task, int nid,
					    struct rpc_free_batch *b)
{
	/* llist_add is multi-producer safe if we migrate */
	struct rpc_free_node *fn = raw_cpu_ptr(rpc_free_nodes) + nid;
	unsigned int i;

	if (!llist_add(&task->u.tk_ofree.node, &fn->list))
		return;
	if (b) {
		for (i = 0; i < b->n; i++)
			if (b->fn[i] == fn)
				return;
		if (b->n < RPC_FREE_BATCH_MAX) {
			b->fn[b->n++] = fn;
			return;
		}
	}
	rpc_free_node_queue(fn);
}
EXPORT_SYMBOL_IF_KUNIT(rpc_free_task_on_node);

/* Queue every list @b owes: the end of a receive pass */
void rpc_free_batch_flush(struct rpc_free_batch *b)
{
	unsigned int i;

	for (i = 0; i < b->n; i++)
		rpc_free_node_queue(b->fn[i]);
	b->n = 0;
}
EXPORT_SYMBOL_IF_KUNIT(rpc_free_batch_flush);

/*
 * Free a held task: release it here, on the receive CPU, then free only its
 * memory on its node.  A held task is async, so never on a stack: it is
 * either the mempool's (RPC_TASK_DYNAMIC), freed here or on its page's
 * node, or embedded in its calldata (the NFS pgio header's hdr->task),
 * which owns it, so sunrpc never touches it after the release; the owner
 * frees it with rpc_task_free_owner().  That needs this free's batch, and
 * xprtiod is WQ_UNBOUND and a release may sleep, so neither per-CPU nor
 * per-thread state can carry it: RPC_TASK_HELD_FREE and @b ride on the dead
 * task.  @b, if not NULL, owes the queues of a remote free until
 * rpc_free_batch_flush().  @remote (KUnit) treats the task as remote.
 */
VISIBLE_IF_KUNIT void rpc_free_task_held(struct rpc_task *task,
					 struct rpc_free_batch *b, bool remote)
{
	unsigned short tk_flags = task->tk_flags;
	int nid;

	put_rpccred(task->tk_op_cred);
	BUILD_BUG_ON(sizeof(task->u.tk_ofree) > sizeof(task->u.tk_work));
	set_bit(RPC_TASK_HELD_FREE, &task->tk_runstate);
	task->u.tk_ofree.free = NULL;
	task->u.tk_ofree.batch = b;
	rpc_release_calldata(task->tk_ops, task->tk_calldata);

	if (!(tk_flags & RPC_TASK_DYNAMIC))
		return;		/* the release freed it, or queued its free */
	nid = page_to_nid(virt_to_page(task));
	if (remote || nid != numa_mem_id())
		rpc_free_task_on_node(task, nid, b);
	else
		mempool_free(task, rpc_task_mempool);
}
EXPORT_SYMBOL_IF_KUNIT(rpc_free_task_held);

void rpc_free_task_batch(struct rpc_task *task, struct rpc_free_batch *b)
{
	rpc_free_task_held(task, b, false);
}

/*
 * rpc_task_free_owner()'s body.  @remote (KUnit) treats @obj as another
 * node's: it is queued on the list of its own node, which any machine has,
 * as rpc_free_task_held()'s @remote.
 */
VISIBLE_IF_KUNIT void __rpc_task_free_owner(struct rpc_task *task, void *obj,
					    void (*free)(void *), bool remote)
{
	struct rpc_free_batch *b;
	int nid;

	if (!test_bit(RPC_TASK_HELD_FREE, &task->tk_runstate))
		goto inline_free;
	nid = page_to_nid(virt_to_page(obj));
	if (!remote && nid == numa_mem_id())
		goto inline_free;
	if (WARN_ON_ONCE(obj != task->tk_calldata ||
			 (task->tk_flags & RPC_TASK_DYNAMIC)))
		goto inline_free;
	b = task->u.tk_ofree.batch;	/* the drain may free @task once added */
	task->u.tk_ofree.free = free;
	rpc_free_task_on_node(task, nid, b);
	return;
inline_free:
	free(obj);
}
EXPORT_SYMBOL_IF_KUNIT(__rpc_task_free_owner);

/**
 * rpc_task_free_owner - free the calldata that embeds a held task
 * @task: the task, embedded in @obj
 * @obj: the task's calldata, to free
 * @free: frees @obj
 *
 * For the release of a task with an embedded rpc_task.  In
 * rpc_free_task_batch()'s release (RPC_TASK_HELD_FREE), a @obj from another
 * node is freed by a worker of that node; otherwise @obj is freed here.
 * Neither @task nor @obj may be touched after this.
 */
void rpc_task_free_owner(struct rpc_task *task, void *obj, void (*free)(void *))
{
	__rpc_task_free_owner(task, obj, free, false);
}
EXPORT_SYMBOL_GPL(rpc_task_free_owner);

/*
 * Wait for every pending node free: before its owner's caches go away.
 * A non-empty list may have no work queued yet, its queue still owed by a
 * running receive pass's on-stack rpc_free_batch, so queue it here first.
 * That pass's later queue then runs the drain on an empty list, in sunrpc
 * text: harmless.
 */
void rpc_free_nodes_sync(void)
{
	struct rpc_free_node *fn;
	int cpu, nid;

	for_each_possible_cpu(cpu)
		for (nid = 0; nid < nr_node_ids; nid++) {
			fn = per_cpu_ptr(rpc_free_nodes, cpu) + nid;
			if (!llist_empty(&fn->list))
				rpc_free_node_queue(fn);
			flush_work(&fn->work);
		}
}
EXPORT_SYMBOL_GPL(rpc_free_nodes_sync);

void rpc_free_task(struct rpc_task *task)
{
	rpc_free_task_batch(task, NULL);
}
EXPORT_SYMBOL_GPL(rpc_free_task);

static int rpc_init_free_nodes(void)
{
	int cpu, nid;

	rpc_free_nodes = __alloc_percpu(nr_node_ids * sizeof(struct rpc_free_node),
					__alignof__(struct rpc_free_node));
	if (!rpc_free_nodes)
		return -ENOMEM;
	for_each_possible_cpu(cpu)
		for (nid = 0; nid < nr_node_ids; nid++) {
			struct rpc_free_node *fn = per_cpu_ptr(rpc_free_nodes, cpu) + nid;

			init_llist_head(&fn->list);
			INIT_WORK(&fn->work, rpc_free_node_work);
			fn->nid = nid;
		}
	return 0;
}

static void rpc_async_release(struct work_struct *work)
{
	unsigned int pflags = memalloc_nofs_save();

	__rpc_free_task(container_of(work, struct rpc_task, u.tk_work));
	memalloc_nofs_restore(pflags);
}

static void rpc_release_resources_task(struct rpc_task *task)
{
	xprt_release(task);
	if (task->tk_msg.rpc_cred) {
		if (!(task->tk_flags & RPC_TASK_CRED_NOREF))
			put_cred(task->tk_msg.rpc_cred);
		task->tk_msg.rpc_cred = NULL;
	}
	rpc_task_release_client(task);
}

static void rpc_final_put_task(struct rpc_task *task,
		struct workqueue_struct *q)
{
	if (q != NULL) {
		INIT_WORK(&task->u.tk_work, rpc_async_release);
		queue_work(q, &task->u.tk_work);
	} else
		__rpc_free_task(task);
}

static void rpc_do_put_task(struct rpc_task *task, struct workqueue_struct *q)
{
	if (atomic_dec_and_test(&task->tk_count)) {
		rpc_release_resources_task(task);
		rpc_final_put_task(task, q);
	}
}

void rpc_put_task(struct rpc_task *task)
{
	rpc_do_put_task(task, NULL);
}
EXPORT_SYMBOL_GPL(rpc_put_task);

void rpc_put_task_async(struct rpc_task *task)
{
	rpc_do_put_task(task, task->tk_workqueue);
}
EXPORT_SYMBOL_GPL(rpc_put_task_async);

/* With @hold, return true instead of freeing the task on its last put */
static bool rpc_release_task(struct rpc_task *task, bool hold)
{
	WARN_ON_ONCE(RPC_IS_QUEUED(task));

	rpc_release_resources_task(task);

	/*
	 * Note: at this point we are no longer on the rpc_clnt's task list,
	 * so it should be safe to use task->tk_count as a test for whether
	 * or not any other processes still hold references to our rpc_task.
	 */
	if (atomic_read(&task->tk_count) != 1 + !RPC_IS_ASYNC(task)) {
		/* Wake up anyone who may be waiting for task completion */
		if (!rpc_complete_task(task))
			return false;
	} else {
		if (!atomic_dec_and_test(&task->tk_count))
			return false;
	}
	if (hold)
		return true;
	rpc_final_put_task(task, task->tk_workqueue);
	return false;
}

int rpciod_up(void)
{
	return try_module_get(THIS_MODULE) ? 0 : -EINVAL;
}

void rpciod_down(void)
{
	module_put(THIS_MODULE);
}

static bool rpciod_per_cpu;
module_param(rpciod_per_cpu, bool, 0444);
MODULE_PARM_DESC(rpciod_per_cpu,
		 "Run rpciod per-CPU (Y) or unbound (N, the default)");

/*
 * Start up the rpciod workqueue.
 */
static int rpciod_start(void)
{
	const unsigned int wq_flags = WQ_MEM_RECLAIM | WQ_UNBOUND | WQ_SYSFS |
				      WQ_FREEZABLE;
	struct workqueue_attrs *attrs;
	struct workqueue_struct *wq;
	int ret;

	/*
	 * Create the rpciod thread and wait for it to start.
	 *
	 * rpciod is unbound by default: the scheduler spreads a CPU's
	 * backlog of tasks over its node.  rpciod_per_cpu=Y selects a
	 * per-CPU rpciod instead: an async task is woken on the CPU that
	 * saw its reply and runs there.  An unbound rpciod shares one
	 * nr_active limit per NUMA node, so with tens of thousands of RPCs
	 * in flight most work items go inactive and every completion must
	 * activate one under the node's lock.  A per-CPU pwq has its own
	 * max_active and never touches the node limit.  WQ_MEM_RECLAIM
	 * gives either a rescuer.
	 */
	wq = alloc_workqueue("rpciod", rpciod_per_cpu ?
			     (wq_flags & ~WQ_UNBOUND) | WQ_PERCPU : wq_flags, 0);
	if (!wq)
		goto out_failed;
	rpciod_workqueue = wq;
	/* a per-CPU rpciod is already the woken tasks' per-CPU queue */
	if (!rpciod_per_cpu)
		wq = alloc_workqueue("rpciod_wake",
				     (wq_flags & ~WQ_UNBOUND) | WQ_PERCPU, 0);
	if (!wq)
		goto free_rpciod;
	rpciod_wake_workqueue = wq;
	/*
	 * The cache affinity scope gives each last level cache one worker pool,
	 * so a work item runs on any CPU sharing the queuing CPU's LLC, not only
	 * that CPU (cpu scope) or its cache shard (the default scope).
	 */
	wq = alloc_workqueue("xprtiod", wq_flags, 0);
	if (!wq)
		goto free_wake;
	attrs = alloc_workqueue_attrs();
	if (!attrs)
		goto free_xprtiod;
	attrs->affn_scope = WQ_AFFN_CACHE;
	ret = apply_workqueue_attrs(wq, attrs);
	free_workqueue_attrs(attrs);
	if (ret)
		goto free_xprtiod;
	xprtiod_workqueue = wq;
	return 1;
free_xprtiod:
	destroy_workqueue(wq);
free_wake:
	if (rpciod_wake_workqueue != rpciod_workqueue)
		destroy_workqueue(rpciod_wake_workqueue);
	rpciod_wake_workqueue = NULL;
free_rpciod:
	wq = rpciod_workqueue;
	rpciod_workqueue = NULL;
	destroy_workqueue(wq);
out_failed:
	return 0;
}

static void rpciod_stop(void)
{
	struct workqueue_struct *wq = NULL;

	if (rpciod_workqueue == NULL)
		return;

	if (rpciod_wake_workqueue != rpciod_workqueue)
		destroy_workqueue(rpciod_wake_workqueue);
	rpciod_wake_workqueue = NULL;
	wq = rpciod_workqueue;
	rpciod_workqueue = NULL;
	destroy_workqueue(wq);
	wq = xprtiod_workqueue;
	xprtiod_workqueue = NULL;
	destroy_workqueue(wq);
}

void
rpc_destroy_mempool(void)
{
	rpciod_stop();	/* drains xprtiod: no rpc_free_node_work runs after */
	free_percpu(rpc_free_nodes);
	rpc_free_nodes = NULL;
	mempool_destroy(rpc_buffer_mempool);
	mempool_destroy(rpc_task_mempool);
	kmem_cache_destroy(rpc_task_slabp);
	kmem_cache_destroy(rpc_buffer_slabp);
	rpc_destroy_wait_queue(&delay_queue);
}

int
rpc_init_mempool(void)
{
	/*
	 * The following is not strictly a mempool initialisation,
	 * but there is no harm in doing it here
	 */
	rpc_init_wait_queue(&delay_queue, "delayq");
	if (!rpciod_start())
		goto err_nomem;

	rpc_task_slabp = kmem_cache_create("rpc_tasks",
					     sizeof(struct rpc_task),
					     0, SLAB_HWCACHE_ALIGN,
					     NULL);
	if (!rpc_task_slabp)
		goto err_nomem;
	rpc_buffer_slabp = kmem_cache_create("rpc_buffers",
					     RPC_BUFFER_MAXSIZE,
					     0, SLAB_HWCACHE_ALIGN,
					     NULL);
	if (!rpc_buffer_slabp)
		goto err_nomem;
	rpc_task_mempool = mempool_create_slab_pool(RPC_TASK_POOLSIZE,
						    rpc_task_slabp);
	if (!rpc_task_mempool)
		goto err_nomem;
	rpc_buffer_mempool = mempool_create_slab_pool(RPC_BUFFER_POOLSIZE,
						      rpc_buffer_slabp);
	if (!rpc_buffer_mempool)
		goto err_nomem;
	if (rpc_init_free_nodes())
		goto err_nomem;
	return 0;
err_nomem:
	rpc_destroy_mempool();
	return -ENOMEM;
}
