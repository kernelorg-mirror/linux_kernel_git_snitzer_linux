// SPDX-License-Identifier: GPL-2.0-only
/*
 * fs/nfs/nfs4session.c
 *
 * Copyright (c) 2012 Trond Myklebust <Trond.Myklebust@netapp.com>
 *
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/percpu.h>
#include <linux/sunrpc/sched.h>
#include <linux/sunrpc/bc_xprt.h>
#include <linux/nfs.h>
#include <linux/nfs4.h>
#include <linux/nfs_fs.h>
#include <linux/module.h>
#include <kunit/visibility.h>

#include "nfs4_fs.h"
#include "internal.h"
#include "nfs4session.h"
#include "callback.h"
#include "nfs4trace.h"
#include <linux/moduleparam.h>
#include <linux/percpu.h>
#include <linux/jiffies.h>
#include <linux/jump_label.h>

#define NFSDBG_FACILITY		NFSDBG_STATE

/* Name of every hand-off stripe's wait queue */
#define NFS4_SLOT_WS_QUEUE "NFS4 slot hand-off"

/* Plain FIFO: a stripe holds only tasks that found no free slot. CPU stripes also take lock-free parks. */
static void nfs4_slot_ws_one_init(struct nfs4_slot_ws *ws, const char *queue, bool lockless)
{
	if (lockless)
		rpc_init_lockless_wait_queue(&ws->q, queue, &ws->in);
	else
		rpc_init_wait_queue(&ws->q, queue);
}

/*
 * A stripe has a waiter: listed in q, or parked lock-free on ws->in and not
 * yet absorbed. ws->in (the parkers' line) is read only when the FIFO is empty.
 */
static __always_inline bool nfs4_slot_ws_busy(struct nfs4_slot_ws *ws)
{
	return READ_ONCE(ws->q.qlen) || !llist_empty(&ws->in);
}

/*
 * C-clear, under @ws->q.lock: clear waiters bit @i when the stripe is empty.
 * SB2: {clear_bit; smp_mb; read in} against a lock-free parker's {llist_add
 * (barrier in rpc_sleep_on_lockless); test/set bit}: a parker pushed after
 * the last absorb either sees the bit clear and sets it, or is seen here and
 * the bit is set again. True when it set the bit again: the bit was not
 * continuously set, so a put in that window may have gone idle with its bit
 * clear; the caller re-checks after its unlock (nfs4_slot_hand's own
 * re-check, else nfs4_slot_park_recheck()).
 */
static __always_inline bool nfs4_slot_ws_clear(struct nfs4_slot_table *tbl,
		struct nfs4_slot_ws *ws, u32 i)
{
	if (READ_ONCE(ws->q.qlen))
		return false;
	clear_bit(i, &tbl->waiters);
	smp_mb__after_atomic();				/* SB2 */
	if (llist_empty(&ws->in))
		return false;
	set_bit(i, &tbl->waiters);
	return true;
}

static void nfs4_slot_park_recheck(struct nfs4_slot_table *tbl, u32 i);
static void nfs4_slot_sweep(struct work_struct *work);
static void nfs4_slot_sweep_cancel(struct nfs4_slot_table *tbl);

/**
 * nfs4_slot_ws_init - allocate and initialise @nws hand-off stripes
 * @tbl: slot table
 * @nws: stripe count: ws[NFS4_SLOT_WS_PRIV] is privileged, from NFS4_SLOT_WS_CPU0 by CPU
 *
 * Called by the table init with min(NFS4_SLOT_WS_CPU0 + nr_cpu_ids, NFS4_SLOT_NWS_MAX), and by
 * KUnit K17 with NFS4_SLOT_NWS_MAX on any CPU count.
 */
int nfs4_slot_ws_init(struct nfs4_slot_table *tbl, u32 nws)
{
	u32 i;

	INIT_DELAYED_WORK(&tbl->sweep, nfs4_slot_sweep);	/* first: a failed init is still destroyed */
	if (WARN_ON_ONCE(nws <= NFS4_SLOT_WS_CPU0 || nws > NFS4_SLOT_NWS_MAX))
		return -EINVAL;
	tbl->ws = kcalloc(nws, sizeof(*tbl->ws), GFP_NOFS);
	if (!tbl->ws)
		return -ENOMEM;
	for (i = 0; i < nws; i++)
		nfs4_slot_ws_one_init(&tbl->ws[i], NFS4_SLOT_WS_QUEUE, i >= NFS4_SLOT_WS_CPU0);
	tbl->nws = nws;
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_ws_init);

static void nfs4_slot_ws_destroy(struct nfs4_slot_table *tbl)
{
	u32 i;

	nfs4_slot_sweep_cancel(tbl);
	for (i = 0; i < tbl->nws; i++) {
		WARN_ON_ONCE(!llist_empty(&tbl->ws[i].in));	/* no parker outlives the table */
		rpc_destroy_wait_queue(&tbl->ws[i].q);
	}
	kfree(tbl->ws);
	tbl->ws = NULL;
	tbl->nws = 0;
}

/*
 * NFS4_SLOT_TOP_FIXED (nfs4session.h) is the ceiling: top never rises above
 * min(it, max_slotid), and on the fore channel max_slotid never rises above
 * the ask, max_session_slots - 1 read live (nfs4_slot_ask), however far the
 * server grows its table: so the ask bounds the claims. top
 * starts at the ceiling with top_stamp at init, so the first hold passes
 * before the first lowering; idle puts then step it down to the demand bound
 * (nfs4_slot_top_shrink) and gets step it back up (nfs4_slot_top_grow).
 */
static int nfs4_init_slot_table(struct nfs4_slot_table *tbl, const char *queue)
{
	int ret, cpu;

	spin_lock_init(&tbl->slot_tbl_lock);
	init_waitqueue_head(&tbl->slot_waitq);
	WRITE_ONCE(tbl->top, NFS4_SLOT_TOP_FIXED);	/* the ceiling: the stepped fall starts here */
	WRITE_ONCE(tbl->top_stamp, jiffies);		/* no lowering within a hold of init */
	nfs4_slot_ws_one_init(&tbl->drain_ws, queue, false);
	/* ws first, so the sweep work is initialised on every return */
	ret = nfs4_slot_ws_init(tbl, min_t(u32, NFS4_SLOT_WS_CPU0 + nr_cpu_ids,
					   NFS4_SLOT_NWS_MAX));
	if (ret)
		return ret;
	tbl->pc = alloc_percpu(struct nfs4_slot_pcpu);
	if (!tbl->pc) {
		nfs4_slot_ws_destroy(tbl);	/* nfs4_alloc_session does not shut down a failed table */
		return -ENOMEM;
	}
	for_each_possible_cpu(cpu)	/* xorshift32 needs a non-zero seed */
		per_cpu_ptr(tbl->pc, cpu)->rnd = (cpu + 1) * 0x9e3779b9U;
	WRITE_ONCE(tbl->tb_t, roundup(NFS4_SLOT_TB_K, NFS4_SLOT_TB_Q));	/* T at count 0 */
	atomic_set(&tbl->tb_count, 0);
	return 0;
}

/* D: the slots in use, summed over CPUs. Racy against concurrent sets and clears. */
/*
 * pk: proof counters, off in prod. The nfs4_slot_hold event's
 * reg/unreg turn the key, so a put or take pays one patched-out jump unless
 * the event is enabled.
 */
static DEFINE_STATIC_KEY_FALSE(nfs4_slot_pk_key);

int nfs4_slot_pk_reg(void)
{
	static_branch_inc(&nfs4_slot_pk_key);
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_pk_reg);

void nfs4_slot_pk_unreg(void)
{
	static_branch_dec(&nfs4_slot_pk_key);
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_pk_unreg);

static void nfs4_slot_pk_raise(atomic_t *a, int v)
{
	int c = atomic_read(a);

	while (v > c && !atomic_try_cmpxchg(a, &c, v))
		;
}

/*
 * A bit set by a take: @src its pk source (hint, probe, window), @s the pk
 * inuse at its T load less the take's own inc; excess = id - s, floor 0.
 */
static __always_inline void nfs4_slot_inuse_take(struct nfs4_slot_table *tbl, u32 id,
						 u32 src, int s)
{
	this_cpu_inc(tbl->pc->inuse);
	if (!static_branch_unlikely(&nfs4_slot_pk_key))
		return;
	nfs4_slot_pk_raise(&tbl->pk.max_excess, (int)id - s);
	nfs4_slot_pk_raise(&tbl->pk.max_id, id);
	atomic_inc(&tbl->pk.ntake[src]);
}

/* pk: a put's dec, after its counter (the put window) */
static __always_inline void nfs4_slot_pk_put(struct nfs4_slot_table *tbl)
{
	if (static_branch_unlikely(&nfs4_slot_pk_key)) {
		smp_mb__before_atomic();
		atomic_dec(&tbl->pk.inuse);
	}
}

/* KUnit builds with a hook installed: a case's PUT_CLEARED hook sleeps, outside the put window */
static __always_inline bool nfs4_slot_kunit_hooked(void)
{
#if IS_ENABLED(CONFIG_KUNIT)
	return READ_ONCE(nfs4_slot_kunit_hook);
#else
	return false;
#endif
}

static __always_inline void nfs4_slot_inuse_inc(struct nfs4_slot_table *tbl)
{
	this_cpu_inc(tbl->pc->inuse);
	if (static_branch_unlikely(&nfs4_slot_pk_key))
		nfs4_slot_pk_raise(&tbl->pk.peak, atomic_inc_return(&tbl->pk.inuse));
}

static __always_inline void nfs4_slot_pk_inc(struct nfs4_slot_table *tbl, atomic_t *a)
{
	if (static_branch_unlikely(&nfs4_slot_pk_key))
		atomic_inc(a);
}

/*
 * pk: the words one take read (a tried hint is one; an empty or unused hint
 * reads none), as w[]: 1, 2, 3-8, 9-16, more
 */
static __always_inline void nfs4_slot_pk_words(struct nfs4_slot_table *tbl, u32 nw)
{
	if (static_branch_unlikely(&nfs4_slot_pk_key))
		atomic_inc(&tbl->pk.w[nw <= 1 ? 0 : nw == 2 ? 1 : nw <= 8 ? 2 : nw <= 16 ? 3 : 4]);
}

/*
 * The hold's snapshot and reset, once per evaluation. peak restarts at the
 * inuse read here: an inc between the read and the xchg is lost to the next
 * hold's peak (at most the concurrent takes, read against d).
 */
static void nfs4_slot_pk_hold(struct nfs4_slot_table *tbl, struct nfs4_slot_pk_snap *p)
{
	u32 i;

	p->inuse = atomic_read(&tbl->pk.inuse);
	p->peak = atomic_xchg(&tbl->pk.peak, p->inuse);
	p->max_excess = atomic_xchg(&tbl->pk.max_excess, 0);
	p->max_id = atomic_xchg(&tbl->pk.max_id, 0);
	for (i = 0; i < NFS4_SLOT_PK_NTIER; i++)
		p->ntake[i] = atomic_xchg(&tbl->pk.ntake[i], 0);
	p->flushes = atomic_xchg(&tbl->pk.flushes, 0);
	p->tb_count = max(atomic_read(&tbl->tb_count), 0);	/* racy: may dip below 0 */
	p->t_stores = atomic_xchg(&tbl->pk.t_stores, 0);
	p->ffz = atomic_xchg(&tbl->pk.ffz, 0);
	for (i = 0; i < NFS4_SLOT_PK_NW; i++)
		p->w[i] = atomic_xchg(&tbl->pk.w[i], 0);
	p->raises = atomic_xchg(&tbl->pk.raises, 0);
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_PK_HOLD, p);
}

VISIBLE_IF_KUNIT u32 nfs4_slot_inuse_sum(const struct nfs4_slot_table *tbl)
{
	int cpu, d = 0;

	for_each_possible_cpu(cpu)
		d += per_cpu_ptr(tbl->pc, cpu)->inuse;
	/*
	 * A read that sees a clear's -1 on one CPU and misses its set's +1 on
	 * another reads low, even below 0; at quiescence the sum is exact.
	 */
	return d > 0 ? d : 0;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_inuse_sum);

/* The slot with id @slotid; the caller has bounded @slotid by max_slotid (Invariant G) */
static struct nfs4_slot *nfs4_slot_at(struct nfs4_slot_table *tbl, u32 slotid)
{
	return &tbl->chunk[slotid / BITS_PER_LONG][slotid % BITS_PER_LONG];
}

/* One chunk: the BITS_PER_LONG slots of one used_slots word. No slot struct is freed before shutdown. */
static struct nfs4_slot *nfs4_slot_chunk_alloc(struct nfs4_slot_table *tbl,
		u32 word, u32 seq_init, gfp_t gfp_mask)
{
	struct nfs4_slot *chunk;
	u32 i;

	chunk = kcalloc(BITS_PER_LONG, sizeof(*chunk), gfp_mask);
	if (!chunk)
		return NULL;
	for (i = 0; i < BITS_PER_LONG; i++) {
		chunk[i].table = tbl;
		chunk[i].slot_nr = word * BITS_PER_LONG + i;
		chunk[i].seq_nr = seq_init;
		chunk[i].seq_nr_highest_sent = seq_init;
		chunk[i].seq_nr_last_acked = seq_init - 1;
	}
	return chunk;
}

/*
 * Chunks are installed in order. The store is plain: readers see the chunk
 * only through a limit that was raised after it (Invariant G, B12 release
 * store, B14 acquire load).
 */
static void nfs4_slot_chunk_install_locked(struct nfs4_slot_table *tbl,
		struct nfs4_slot *chunk)
{
	lockdep_assert_held(&tbl->slot_tbl_lock);
	WRITE_ONCE(tbl->chunk[tbl->nchunks], chunk);
	WRITE_ONCE(tbl->nchunks, tbl->nchunks + 1);	/* nfs4_slot_last_used reads it lock-free */
}

/* A grown or retired slot restarts at this sequence id (upstream's nfs4_alloc_slot value). Defined once. */
#define NFS4_SLOT_SEQ_INIT 1U

/*
 * nfs4_slot_populate_locked - populate chunks without sleeping, for a live raise
 * @last: highest slot id wanted
 *
 * Returns 0 when every id <= @last is populated, else -ENOMEM: the caller
 * raises the limit only as far as BITS_PER_LONG * tbl->nchunks - 1.
 */
static int nfs4_slot_populate_locked(struct nfs4_slot_table *tbl, u32 last)
{
	struct nfs4_slot *chunk;

	lockdep_assert_held(&tbl->slot_tbl_lock);
	while (tbl->nchunks <= last / BITS_PER_LONG) {
		chunk = nfs4_slot_chunk_alloc(tbl, tbl->nchunks,
					      NFS4_SLOT_SEQ_INIT, GFP_NOWAIT);
		if (!chunk)
			return -ENOMEM;
		nfs4_slot_chunk_install_locked(tbl, chunk);
	}
	return 0;
}

/* Setup: populate every chunk for ids <= @last before the limit is set (Invariant G). May sleep. */
static int nfs4_slot_populate(struct nfs4_slot_table *tbl, u32 last, u32 seq_init)
{
	u32 w;

	for (w = 0; w <= last / BITS_PER_LONG; w++) {
		struct nfs4_slot *chunk;
		bool present;

		spin_lock(&tbl->slot_tbl_lock);
		present = w < tbl->nchunks;
		spin_unlock(&tbl->slot_tbl_lock);
		if (present)
			continue;
		chunk = nfs4_slot_chunk_alloc(tbl, w, seq_init, GFP_NOFS);
		if (!chunk)
			return -ENOMEM;
		spin_lock(&tbl->slot_tbl_lock);
		if (w == tbl->nchunks) {
			nfs4_slot_chunk_install_locked(tbl, chunk);
			chunk = NULL;
		}
		spin_unlock(&tbl->slot_tbl_lock);
		kfree(chunk);
	}
	return 0;
}

#if IS_ENABLED(CONFIG_KUNIT)
void (*nfs4_slot_kunit_hook)(struct nfs4_slot_table *tbl, unsigned int point,
			     const void *arg);
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_kunit_hook);
#endif

/*
 * Grow threshold and shrink hold: fixed at 300 per mille, 1 and
 * 10 ms. Only KUnit writes them (static otherwise); production code only
 * reads them, clamped at read: see nfs4_slot_top_grow and
 * nfs4_slot_top_shrink.
 */
VISIBLE_IF_KUNIT unsigned int nfs4_slot_grow_permille __read_mostly = 300;
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_grow_permille);
VISIBLE_IF_KUNIT unsigned int nfs4_slot_grow_min __read_mostly = 1;
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_grow_min);
VISIBLE_IF_KUNIT unsigned int nfs4_slot_shrink_hold_ms __read_mostly = 10;
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_shrink_hold_ms);

/* Stripes with a sleeper that a free slot may serve: all of them, or only the privileged one while DRAINING */
static unsigned long nfs4_slot_eligible(struct nfs4_slot_table *tbl)
{
	unsigned long m = READ_ONCE(tbl->waiters);

	return nfs4_slot_tbl_draining(tbl) ? (m & NFS4_SLOT_WS_PRIV_MASK) : m;
}

/* The hand-off stripe this CPU's sleepers use (nfs4_slot_sleep) */
static __always_inline u32 nfs4_slot_local_stripe(const struct nfs4_slot_table *tbl)
{
	return NFS4_SLOT_WS_CPU0 + raw_smp_processor_id() % (tbl->nws - NFS4_SLOT_WS_CPU0);
}

/*
 * Hand turn gate. A release that sees waiters
 * hands its slot to one only on a turn: every eighth release pass of this CPU
 * (a per-CPU cursor, so no shared line is written to decide), or at once when
 * a privileged waiter is published (never gated). Any other release leaves
 * its bit clear for the next fresh claim and arms the sweep
 * (nfs4_slot_sweep_arm).
 * So at most one release in eight hands and a parked backlog cannot keep every
 * release handing (the PARK mode).
 *
 * The order a hand-off visits the stripes of @m: the privileged stripe first;
 * then from the rotor stripe, which advances one CPU stripe per eight passes,
 * through the published stripes in index order, wrapping.
 *
 * Per-waiter bound: within a stripe the queue is FIFO, so a waiter at
 * depth d is served by the d-th slot handed to its stripe. Each turn of an
 * offering CPU starts at the next CPU stripe, so it starts at any given
 * published stripe within 8 * (nws - NFS4_SLOT_WS_CPU0) of its passes, and a
 * waiter at depth d is served within d * 8 * (nws - NFS4_SLOT_WS_CPU0) passes
 * of one offering CPU while slots are released; when releases stop, within
 * two sweeps.
 */
DEFINE_PER_CPU(u32, nfs4_slot_offer_cursor);
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_offer_cursor);

#if IS_ENABLED(CONFIG_KUNIT)
bool nfs4_slot_kunit_every_turn __read_mostly;	/* set by the legacy slot cases, written before any release */
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_kunit_every_turn);
#define NFS4_SLOT_EVERY_TURN()	READ_ONCE(nfs4_slot_kunit_every_turn)
#else
#define NFS4_SLOT_EVERY_TURN()	false
#endif

/* Count @n release passes of this CPU that saw waiters @m; returns how many are turns, at most ceil(@n / 8) */
static __always_inline u32 nfs4_slot_hand_turn(unsigned long m, u32 n)
{
	u32 p = this_cpu_add_return(nfs4_slot_offer_cursor, n);

	if ((m & NFS4_SLOT_WS_PRIV_MASK) || NFS4_SLOT_EVERY_TURN())
		return n;
	return min(n, (p >> 3) - ((p - n) >> 3));	/* multiples of 8 in (p - n, p] */
}

/*
 * A put's serve: its release already counted its pass in the offer, so the
 * put is a turn only for a privileged waiter. A turn the offer lost (no
 * waiter left, a refusal, a skipped hand bit) leaves the bit clear and arms
 * the sweep.
 */
static __always_inline bool nfs4_slot_hand_turn_now(unsigned long m)
{
	return (m & NFS4_SLOT_WS_PRIV_MASK) || NFS4_SLOT_EVERY_TURN();
}

/* This CPU's rotor stripe */
static __always_inline u32 nfs4_slot_rotor(const struct nfs4_slot_table *tbl)
{
	return NFS4_SLOT_WS_CPU0 + (this_cpu_read(nfs4_slot_offer_cursor) >> 3) %
		(tbl->nws - NFS4_SLOT_WS_CPU0);
}

/* Where a hand-off of @m starts: the privileged stripe if published, else @start */
static __always_inline u32 nfs4_slot_first_stripe(u32 start, unsigned long m)
{
	return (m & NFS4_SLOT_WS_PRIV_MASK) ? NFS4_SLOT_WS_PRIV : start;
}

/* The next stripe of @m at or after @i, wrapping; @m non-zero */
static __always_inline u32 nfs4_slot_next_stripe(const struct nfs4_slot_table *tbl,
		unsigned long m, u32 i)
{
	i = find_next_bit(&m, tbl->nws, i);
	return i < tbl->nws ? i : find_first_bit(&m, tbl->nws);
}

/*
 * R-hand. Under the stripe's queue lock. Refuses a slot above the limit, and a
 * non-privileged waiter during a drain.
 */
static bool nfs41_assign_slot(struct rpc_task *task, void *pslot)
{
	struct nfs4_sequence_args *args = task->tk_msg.rpc_argp;
	struct nfs4_sequence_res *res = task->tk_msg.rpc_resp;
	struct nfs4_slot *slot = pslot;
	struct nfs4_slot_table *tbl = slot->table;

	if (slot->slot_nr > nfs4_slot_bound(tbl))	/* above top: cleared, never passed down the queue */
		return false;
	if (!args->sa_privileged &&
	    test_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state))	/* B20: R-hand, LK2 */
		return false;
	slot->generation = READ_ONCE(tbl->generation);
	args->sa_slot = slot;
	res->sr_timestamp = jiffies;
	res->sr_slot = slot;
	res->sr_status_flags = 0;
	res->sr_status = 1;
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_ASSIGN, task);	/* K2 */
	return true;
}

/*
 * R-hand, held (R-event): the caller holds slot_tbl_lock and every stripe
 * lock and owns @slot's bit. True if a waiter now owns it; the woken task is
 * collected on @woken for nfs4_slot_event_end.
 */
static bool nfs41_offer_slot_held(struct nfs4_slot_table *tbl,
		struct nfs4_slot *slot, struct list_head *woken)
{
	unsigned long m;

	while ((m = nfs4_slot_eligible(tbl)) != 0) {
		struct rpc_task *task, *start = NULL;
		struct nfs4_slot_ws *ws;
		u32 i;

		i = nfs4_slot_next_stripe(tbl, m, nfs4_slot_first_stripe(nfs4_slot_rotor(tbl), m));
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_AFTER_ELIGIBLE, slot);	/* K14 */
		ws = &tbl->ws[i];
		task = rpc_wake_up_first_deferred_locked(&ws->q, nfs41_assign_slot,
							 slot, &start);	/* absorbs ws->in when the FIFO is empty */
		nfs4_slot_ws_clear(tbl, ws, i);	/* a late parker keeps the bit: the loop offers again */
		if (task) {
			if (start)
				list_add_tail(&start->u.tk_wait.list, woken);
			return true;
		}
		if (READ_ONCE(ws->q.qlen))
			return false;			/* refused */
	}
	return false;
}

static struct nfs4_slot *nfs4_slot_take(struct nfs4_slot_table *tbl, bool lockfree, bool full);
static bool nfs4_slot_any_free(struct nfs4_slot_table *tbl, u32 max);
static void nfs4_slot_tb_cnt(struct nfs4_slot_table *tbl, u32 stripe, int delta);

/*
 * The holder's pull (SB-T): a free id (a clear bit) <= bound, FULL mode (the
 * put's hint first, else the lowest), for the stripe whose lock the caller
 * holds; NULL when none, or for a non-privileged stripe during a drain (B23).
 * No hooks: it runs under a stripe lock.
 */
static struct nfs4_slot *nfs4_slot_pull(struct nfs4_slot_table *tbl, u32 i)
{
	struct nfs4_slot *slot = NULL;

	rcu_read_lock();						/* B1 */
	if (i == NFS4_SLOT_WS_PRIV || !(smp_load_acquire(&tbl->slot_tbl_state) &
					BIT(NFS4_SLOT_TBL_DRAINING)))	/* B23 */
		slot = nfs4_slot_take(tbl, false, true);	/* FULL: the put's hint first */
	rcu_read_unlock();						/* B6 */
	return slot;
}

/* Finish the starts a hand-off woke, after the stripe unlocks (W: chained). */
static void nfs4_slot_finish(struct list_head *woken)
{
	if (!list_empty(woken))
		rpc_wake_up_finish_deferred_many(woken, false);
}

/*
 * R-hand, unheld. Hands @slots[0..n), whose bits
 * the caller owns, to waiters in nfs4_slot_first_stripe() order, and returns
 * how many are left, always slots[0..ret). It never spins behind another
 * offerer: a by-CPU stripe whose hand bit (NFS4_SLOT_WS_HANDING, owned by
 * this file) is already set is skipped (TRYLOCK_FAIL). The bit owner takes
 * q.lock with spin_lock, so it waits only for the short holds of a parker, an
 * event, or the sunrpc core (__rpc_execute after a park, rpc_signal_task,
 * rpc_task_try_cancel, rpc_exit), which do not re-check after their unlock
 * and so are never skipped. The owner serves its stripe from the caller's
 * slots; with none (n == 0: P3, the sweep, the event, a privileged serve) it
 * pulls a clear bit <= bound, so a slot an offerer left free reaches a
 * waiter queued on the stripe. A call entered with caller slots
 * (a turn) hands those only, the privileged stripe excepted, and never pulls
 * for a non-privileged stripe: once they are used it stops and arms the sweep
 * if a waiter is still eligible beside a free id <= bound, which then serves
 * what the owner's re-check would have.
 *
 * SB-T (store buffering), the pair is offerer vs bit owner: an offerer {clear
 * its slot's bit; smp_mb__after_atomic (B9); test_bit/test_and_set_bit(HANDING)
 * reads it set}
 * against the owner {unlock; clear_bit(HANDING); smp_mb__after_atomic; read
 * qlen and ws->in, then the bitmap (nfs4_slot_any_free)}: either the
 * offerer sees the bit clear and hands itself, or the owner sees the clear
 * slot bit, retakes it and hands it. So no id stays free while a waiter is
 * queued. A parker re-checks
 * after its unlock (nfs4_slot_park_recheck) against an owner whose re-check
 * read qlen before the park; the event re-checks in nfs4_slot_event_end.
 * nfs4_slot_serve clears the bit before it calls here with n == 0; a caller's
 * leftovers are given back with nfs4_slot_put(), which clears and calls here.
 * A refusing head (above-bound slot, drain) stops the hand-off: a pulled slot
 * is freed again and the drain woken, after this stripe's re-check
 * (n1: an offerer that skipped the stripe relies on it); a caller's slot is
 * left to the caller. The hand bit is held with preemption off (n2).
 * A pull that finds no free id ends the hand-off after this stripe's
 * re-check: no other waiter is owed a slot, and the next put runs its own
 * hand-off. So a hand-off takes at most (slots handed) + 1 stripe locks, plus
 * one per stripe whose waiters bit was stale.
 */
static bool nfs4_slot_hand_trylock(struct nfs4_slot_ws *ws)
{
	preempt_disable();		/* An owner is never preempted holding the bit */
	if (!test_bit(NFS4_SLOT_WS_HANDING, &ws->hand) &&	/* n3: losers only read the q line */
	    !test_and_set_bit(NFS4_SLOT_WS_HANDING, &ws->hand))
		return true;
	preempt_enable();
	return false;
}

static void nfs4_slot_hand_unlock(struct nfs4_slot_ws *ws)
{
	clear_bit(NFS4_SLOT_WS_HANDING, &ws->hand);
	smp_mb__after_atomic();
	preempt_enable();
}

static void nfs4_slot_sweep_arm(struct nfs4_slot_table *tbl);

static unsigned int nfs4_slot_hand(struct nfs4_slot_table *tbl,
		struct nfs4_slot **slots, unsigned int n, u32 start,
		struct list_head *woken)
{
	unsigned long m = nfs4_slot_eligible(tbl);
	/* A turn hands its own slots only; KUnit's every-turn cases keep the pre-gate pull (no sweep) */
	bool skipped = false, spent = false, capped = n && !NFS4_SLOT_EVERY_TURN();
	u32 i;
	u8 home;

	if (!m)
		return n;
	i = nfs4_slot_first_stripe(start, m);
	while (m) {
		struct nfs4_slot_ws *ws;
		bool refused = false, dry = false, cleared = false, priv;

		i = nfs4_slot_next_stripe(tbl, m, i);
		__clear_bit(i, &m);
		ws = &tbl->ws[i];
		priv = i == NFS4_SLOT_WS_PRIV;	/* cold: R-priv, spin_lock as before c2, no hand bit */
		if (capped && !n && !priv) {
			spent = true;
			break;
		}
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_AFTER_ELIGIBLE,
				     n ? slots[n - 1] : NULL);			/* K14 */
		if (!priv && !nfs4_slot_hand_trylock(ws)) {
			NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_TRYLOCK_FAIL,
					     (void *)(unsigned long)i);
			skipped = true;
			continue;
		}
again:
		spin_lock(&ws->q.lock);
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_HAND_LOCKED, (void *)(unsigned long)i);
		/*
		 * The hand owner is the only hot absorber of ws->in: the
		 * wake below moves the lock-free parkers into the FIFO only when
		 * the FIFO is empty, so their line is loaded once per absorbed
		 * run and q.lock is not contended by parkers.
		 */
		while (nfs4_slot_ws_busy(ws)) {
			struct rpc_task *task, *start = NULL;
			struct nfs4_slot *slot;

			if (capped && !n && !priv) {
				spent = true;			/* No pull for a turn */
				break;
			}
			slot = n ? slots[n - 1] : nfs4_slot_pull(tbl, i);
			if (!slot) {
				dry = true;			/* The supply is gone */
				break;
			}
			if (!n)
				NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_PULLED, slot);	/* K-T6 */
			task = rpc_wake_up_first_deferred_locked(&ws->q, nfs41_assign_slot,
								 slot, &start);
			if (!task) {
				refused = READ_ONCE(ws->q.qlen);
				if (!n) {			/* Free the pulled slot again */
					NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_SERVE_REFUSED, slot);
					home = slot->home;	/* latch before the clear */
					WARN_ON_ONCE(!test_and_clear_bit(slot->slot_nr, tbl->used_slots));
					this_cpu_dec(tbl->pc->inuse);
					cleared = true;		/* The drain may wait on it */
					nfs4_slot_tb_cnt(tbl, home, -1);
					nfs4_slot_pk_put(tbl);	/* the hand is preempt-off: the put window */
				}
				break;
			}
			if (n)
				n--;
			if (start)
				list_add_tail(&start->u.tk_wait.list, woken);
		}
		nfs4_slot_ws_clear(tbl, ws, i);	/* a re-set bit is served by the owner's re-check below */
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_HAND_UNLOCK, (void *)(unsigned long)i);
		spin_unlock(&ws->q.lock);
		if (priv)
			smp_mb();					/* SB-T */
		else
			nfs4_slot_hand_unlock(ws);			/* SB-T */
		if (cleared)	/* test_and_clear_bit was the full barrier */
			nfs4_slot_waitq_wake(tbl);
		if (refused && n)	/* the caller puts its slots back */
			break;
		if (spent)
			break;
		if (nfs4_slot_ws_busy(ws) &&
		    (priv || !nfs4_slot_tbl_draining(tbl)) &&
		    nfs4_slot_any_free(tbl, nfs4_slot_bound(tbl)) &&	/* owner's re-check */
		    (priv || nfs4_slot_hand_trylock(ws)))
			goto again;
		if (refused || dry)
			break;
	}
	/*
	 * A turn that used its own slots does not pull for the waiters left
	 * (on this stripe after its re-check, or on later stripes): it arms the
	 * sweep when a free id <= bound remains beside an eligible waiter. That
	 * stands in for the owner's re-check (SB-T: the sweep's SW clear+mb and
	 * hand), and for a skipped stripe as before. The last stripe's hand
	 * unlock (or the privileged smp_mb) is the barrier before the reads.
	 */
	if (unlikely(spent)) {
		u32 max = nfs4_slot_bound(tbl);

		if (nfs4_slot_eligible(tbl) &&
		    nfs4_slot_any_free(tbl, max))
			skipped = true;
	}
	if (unlikely(skipped))	/* gate: a skipped stripe is the owner's (SB-T), and the sweep's */
		nfs4_slot_sweep_arm(tbl);
	return n;
}

/*
 * Hand @slot, whose bit the caller owns, to one waiter; false if none took it.
 * Gate: false at once, before any hand bit, when this pass is not a turn; the
 * caller's nfs4_slot_put() then clears the bit and arms the sweep.
 */
bool nfs4_slot_offer(struct nfs4_slot_table *tbl, struct nfs4_slot *slot)
{
	unsigned long m = nfs4_slot_eligible(tbl);
	LIST_HEAD(woken);
	unsigned int left;

	if (!m)
		return false;
	if (!nfs4_slot_hand_turn(m, 1))
		return false;
	left = nfs4_slot_hand(tbl, &slot, 1, nfs4_slot_rotor(tbl), &woken);

	nfs4_slot_finish(&woken);
	return !left;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_offer);

/*
 * Hand @slots[0..n), whose bits the caller owns, to waiters (nfs4_slot_hand).
 * Returns how many slots are left, always slots[0..ret): the caller gives each
 * back with nfs4_slot_put(), as for a false nfs4_slot_offer(). Gate: the
 * batch counts n passes and hands at most its turns, ceil(n / 8).
 *
 * B-1: with @b (a receive pass's batch, b->own_max != 0), the first
 * b->own_max woken starts whose leg the pass may run (nosleep, async,
 * INLINE_OK, not a swapper) go to b->own[0..b->nown) in wake order; the pass
 * runs them. Every start is seen by K18 before any is queued or run.
 */
unsigned int nfs4_slot_offer_many(struct nfs4_slot_table *tbl,
		struct nfs4_slot **slots, unsigned int n, struct rpc_leg_batch *b)
{
	struct rpc_task *start, *next;
	LIST_HEAD(woken);

	if (b)
		b->nown = 0;

	if (n) {
		unsigned long m = nfs4_slot_eligible(tbl);
		u32 t = m ? nfs4_slot_hand_turn(m, n) : 0;	/* gate: n passes, t turns */

		if (t)	/* hand the last t; the rest stay in slots[0..n - t) */
			n = n - t + nfs4_slot_hand(tbl, slots + n - t, t,
						   nfs4_slot_rotor(tbl), &woken);
	}
	list_for_each_entry_safe(start, next, &woken, u.tk_wait.list) {
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_BEFORE_FINISH, start);	/* K18 */
		if (b && b->nown < b->own_max && rpc_leg_nosleep(start) &&
		    RPC_IS_ASYNC(start) && (start->tk_flags & RPC_TASK_INLINE_OK) &&
		    !RPC_IS_SWAPPER(start)) {
			list_del(&start->u.tk_wait.list);
			b->own[b->nown++] = start;
		}
	}
	if (!list_empty(&woken))
		rpc_wake_up_finish_deferred_many(&woken, b && b->nown);
	return n;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_offer_many);

/*
 * The sweep (gate): a gated release leaves its bit clear beside waiters
 * that may have parked before its clear and so missed it at P3, and when
 * traffic stops no later release hands. One table work item, queued 1 jiffy
 * out by the release that test-and-sets NFS4_SLOT_SWEEP_ARMED, hands clear
 * bits <= bound until none is left and re-arms while waiters and a free id
 * <= bound remain.
 * SW (store buffering): an arming release {clear its bit; B9's
 * smp_mb__after_atomic; read waiters; read the armed bit} against the work
 * {clear the armed bit; smp_mb__after_atomic; read waiters, then the bitmap
 * (nfs4_slot_any_free)}: a release that reads the armed bit still set has its
 * clear seen by the running work. A parker after the clear sees it at P3
 * (B-L1), as before the gate. nfsiod_workqueue:
 * WQ_MEM_RECLAIM, since parked tasks may be writeback that frees memory.
 */
static void nfs4_slot_sweep_arm(struct nfs4_slot_table *tbl)
{
	if (NFS4_SLOT_EVERY_TURN())	/* KUnit, the pre-gate cases: every release hands, no sweep */
		return;
	if (test_bit(NFS4_SLOT_SWEEP_ARMED, &tbl->sweep_armed) ||	/* no write when armed */
	    test_and_set_bit(NFS4_SLOT_SWEEP_ARMED, &tbl->sweep_armed))
		return;
	queue_delayed_work(nfsiod_workqueue, &tbl->sweep, 1);
}

static void nfs4_slot_sweep(struct work_struct *work)
{
	struct nfs4_slot_table *tbl = container_of(to_delayed_work(work),
						   struct nfs4_slot_table, sweep);
	LIST_HEAD(w);
	u32 max;

	clear_bit(NFS4_SLOT_SWEEP_ARMED, &tbl->sweep_armed);
	smp_mb__after_atomic();						/* SW */
	nfs4_slot_hand(tbl, NULL, 0, nfs4_slot_rotor(tbl), &w);
	nfs4_slot_finish(&w);
	max = nfs4_slot_bound(tbl);
	if (nfs4_slot_eligible(tbl) &&
	    nfs4_slot_any_free(tbl, max))
		nfs4_slot_sweep_arm(tbl);
}

/* Drain and destroy; may sleep. A re-arm refused while cancelling leaves the bit set: clear it */
static void nfs4_slot_sweep_cancel(struct nfs4_slot_table *tbl)
{
	cancel_delayed_work_sync(&tbl->sweep);
	clear_bit(NFS4_SLOT_SWEEP_ARMED, &tbl->sweep_armed);
}

/*
 * A free id is a clear bit in used_slots, nothing else.
 * test_and_set_bit (B4) is the only arbiter of a take, test_and_clear_bit
 * (B8) the only free. T (tb_t), the per-CPU hint, the stripe drifts and
 * tb_count are advisory: a stale value costs words read or excess, never a
 * double issue or a stranded waiter, because they only select candidates and
 * a FULL take and the supply read (find_first_zero_bit) consult none of them
 * (TB-1). hint1 is touched only by this_cpu_xchg/this_cpu_write from task
 * context, no lock, no barrier (TB-2): a migrated hint is just a candidate.
 *
 * B9 (store buffering), a put {test_and_clear_bit; smp_mb__after_atomic;
 * read waiters} against a sleeper {set its waiters bit; smp_mb (B10, or P2's
 * smp_mb__after_atomic); read the bound, then the bitmap (nfs4_slot_any_free)}:
 * the put sees the waiter (hands or arms the sweep) or the sleeper sees the
 * clear bit (unpublishes and retries FULL).
 */

/* Words per cacheline of used_slots for the line probe */
#define NFS4_SLOT_TB_LW	8U
#define NFS4_SLOT_TB_LINE	(NFS4_SLOT_TB_LW * BITS_PER_LONG)
/* A FULL take's lost races before it reports a miss */
#define NFS4_SLOT_TB_FFZ_RACES	64U

/* T = roundup(max(count, 0) + K, Q): ids <= T are a take's probe range */
static __always_inline u32 nfs4_slot_tb_formula(int c)
{
	return roundup((u32)max(c, 0) + NFS4_SLOT_TB_K, NFS4_SLOT_TB_Q);
}

/*
 * A store of T re-arms the FAST miss's recount (NFS4_SLOT_TB_RECOUNTED), and
 * so does a FAST take whose retry also missed (it then sleeps): at most one
 * recount per value of T between such takes. Unset, the bit is only read.
 */
static __always_inline void nfs4_slot_tb_rearm(struct nfs4_slot_table *tbl)
{
	if (test_bit(NFS4_SLOT_TB_RECOUNTED, &tbl->sweep_armed))
		clear_bit(NFS4_SLOT_TB_RECOUNTED, &tbl->sweep_armed);
}

/*
 * A flush's store of tb_t: T below the formula rises to it, T more than Q
 * above falls to it, T in [formula, formula + Q] stays (a raise's step
 * stands until the count leaves it behind). A store that raced a count
 * change re-reads, so two racing flushers cannot leave a stale T.
 */
static void nfs4_slot_tb_store_t(struct nfs4_slot_table *tbl)
{
	u32 t, o;
	int c;

	for (;;) {
		c = atomic_read(&tbl->tb_count);
		t = nfs4_slot_tb_formula(c);
		o = READ_ONCE(tbl->tb_t);
		if (o >= t && o - t <= NFS4_SLOT_TB_Q)
			return;
		if (cmpxchg(&tbl->tb_t, o, t) != o)
			continue;
		nfs4_slot_tb_rearm(tbl);
		nfs4_slot_pk_inc(tbl, &tbl->pk.t_stores);
		if (atomic_read(&tbl->tb_count) == c)
			return;
	}
}

static noinline void nfs4_slot_tb_flush(struct nfs4_slot_table *tbl, struct nfs4_slot_ws *ws)
{
	int d = atomic_xchg(&ws->tb_drift, 0);

	if (!d)
		return;
	atomic_add(d, &tbl->tb_count);
	nfs4_slot_pk_inc(tbl, &tbl->pk.flushes);
	nfs4_slot_tb_store_t(tbl);
}

/*
 * The counter rule: +1 on the taker's stripe per bit set, -1 on the id's home
 * stripe per bit clear (never the local stripe: a submit-only and a
 * completion-only stripe would each drift one way and flush every B ops).
 * A stripe's drift follows the rise and fall of its own in-flight count, so
 * the window's width (-BN, +B) sets the flush rate: batched submits swing a
 * stripe across a narrow window. An unflushed put (negative drift) leaves
 * the count above inuse and raises T: BN bounds the count's excess at
 * nws * (BN - 1) (nfs4_slot_excess_bound), and a load fall leaves every
 * stripe such a residue, so BN sets the issued ids' excess over inuse
 * (beyond K + Q + WIN). An unflushed take leaves the count below inuse,
 * which only lowers T: the take side's shortfall reaches nws * (B - 1),
 * more than K, so T + WIN can fall below inuse with no flush due: a FAST
 * miss then recounts (nfs4_slot_tb_recount) before it raises. B 20, BN 12
 * halve 16/8's flushes per put in the rate model (slot_tb_flush_rate4_test)
 * while its excess stays within judge C less K + Q + WIN, and its
 * shortfall passes K in under 0.1% of rounds.
 */
static __always_inline void nfs4_slot_tb_cnt(struct nfs4_slot_table *tbl, u32 stripe, int delta)
{
	struct nfs4_slot_ws *ws = &tbl->ws[stripe];
	int v = atomic_add_return(delta, &ws->tb_drift);

	if (unlikely(v >= NFS4_SLOT_TB_B || v <= -NFS4_SLOT_TB_BN))
		nfs4_slot_tb_flush(tbl, ws);
}

/*
 * A FAST miss's recount: every stripe's drift into tb_count, then T from
 * that count (nfs4_slot_tb_store_t). Each non-zero drift is taken by one xchg
 * and added at once, so the recount carries one stripe's drift at a time, as
 * a put's flush does (nfs4_slot_excess_bound); a zero drift is only read.
 * Afterwards the count is inuse less the drifts taken since, so the next
 * flush's store of T starts from it, not from the old shortfall.
 */
static noinline void nfs4_slot_tb_recount(struct nfs4_slot_table *tbl)
{
	bool moved = false;
	u32 i;
	int d;

	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_TB_RECOUNT, NULL);
	for (i = 0; i < tbl->nws; i++) {
		if (!atomic_read(&tbl->ws[i].tb_drift))
			continue;
		d = atomic_xchg(&tbl->ws[i].tb_drift, 0);
		if (!d)
			continue;
		atomic_add(d, &tbl->tb_count);
		nfs4_slot_pk_inc(tbl, &tbl->pk.flushes);
		moved = true;
	}
	if (moved)
		nfs4_slot_tb_store_t(tbl);
}

/*
 * A FAST take that went to the window or missed read T = @cur stale low. One
 * raiser per crossing: the store from @cur gates it, so every take still
 * carrying @cur loses. A @miss that still reads @cur first recounts, once per
 * value of T (NFS4_SLOT_TB_RECOUNTED, re-armed by every store of T and by a
 * FAST take that misses twice), so the
 * clamp below is of the true in-use count, not of a count up to
 * nws * (B - 1) short. The winner publishes, with one cmpxchg, @cur + Q
 * clamped to [formula, formula + Q] of tb_count, so steps never stack above
 * one Q over the formula; at the clamp already it stores nothing. A count
 * that moved under the store re-runs the flush's store, as that does itself
 * (nfs4_slot_tb_store_t), so a stale count read leaves T above formula + Q
 * only until then.
 */
static noinline void nfs4_slot_tb_raise(struct nfs4_slot_table *tbl, u32 cur, bool miss)
{
	u32 f, n;
	int c;

	if (READ_ONCE(tbl->tb_t) != cur)
		return;				/* T moved: another take or a flush moved it */
	if (miss && !test_bit(NFS4_SLOT_TB_RECOUNTED, &tbl->sweep_armed) &&
	    !test_and_set_bit(NFS4_SLOT_TB_RECOUNTED, &tbl->sweep_armed))
		nfs4_slot_tb_recount(tbl);	/* may store T: the cmpxchg below then fails */
	c = atomic_read(&tbl->tb_count);
	f = nfs4_slot_tb_formula(c);
	n = clamp_val(cur + NFS4_SLOT_TB_Q, f, f + NFS4_SLOT_TB_Q);
	if (n == cur || !try_cmpxchg(&tbl->tb_t, &cur, n))
		return;
	nfs4_slot_tb_rearm(tbl);
	nfs4_slot_pk_inc(tbl, &tbl->pk.raises);
	if (atomic_read(&tbl->tb_count) != c)
		nfs4_slot_tb_store_t(tbl);
}

/*
 * The supply read of the sleep path, the hand owner's re-check and the sweep:
 * is any id <= @max free. The caller has read @max after its barrier (B10,
 * SB-T, SW), so this pairs with B9 through the bitmap itself.
 */
static bool nfs4_slot_any_free(struct nfs4_slot_table *tbl, u32 max)
{
	nfs4_slot_pk_inc(tbl, &tbl->pk.ffz);
	return find_first_zero_bit(tbl->used_slots, max + 1) <= max;
}

/* xorshift32; @x is never 0 */
static __always_inline u32 nfs4_slot_tb_rnd(struct nfs4_slot_table *tbl)
{
	u32 x = this_cpu_read(tbl->pc->rnd);

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	this_cpu_write(tbl->pc->rnd, x);
	return x;
}

/*
 * Probe used_slots word @w for a clear bit in [@lo, @hi]; the caller passes a
 * word that holds at least one id of the range. A plain load first, the
 * locked op (B4) only on a seen-zero bit; a lost race is normal.
 */
static __always_inline u32 nfs4_slot_tb_word(struct nfs4_slot_table *tbl, u32 w,
					     u32 lo, u32 hi)
{
	u32 base = w * BITS_PER_LONG;
	unsigned long m = ~READ_ONCE(tbl->used_slots[w]);

	if (lo > base)
		m &= ~0UL << (lo - base);
	if (hi - base < BITS_PER_LONG - 1)
		m &= ~0UL >> (BITS_PER_LONG - 1 - (hi - base));
	while (m) {
		u32 id = base + __ffs(m);

		if (!test_and_set_bit(id, tbl->used_slots))	/* B4 */
			return id;
		m &= m - 1;
	}
	return NFS4_NO_SLOT;
}

/* The words of line @l at or below @tt, from word @from of the line, all eight in turn */
static u32 nfs4_slot_tb_line(struct nfs4_slot_table *tbl, u32 l, u32 from, u32 tt, u32 *nw)
{
	u32 j, w, id;

	for (j = 0; j < NFS4_SLOT_TB_LW; j++) {
		w = l * NFS4_SLOT_TB_LW + ((from + j) & (NFS4_SLOT_TB_LW - 1));
		if (w * BITS_PER_LONG > tt)
			continue;
		(*nw)++;
		id = nfs4_slot_tb_word(tbl, w, 0, tt);
		if (id != NFS4_NO_SLOT)
			return id;
	}
	return NFS4_NO_SLOT;
}

/*
 * A FULL take's last resort: the lowest free id <= @max, at most
 * NFS4_SLOT_TB_FFZ_RACES lost races.
 */
static u32 nfs4_slot_tb_ffz(struct nfs4_slot_table *tbl, u32 max, u32 *nw)
{
	u32 id = 0, r, nw0 = *nw;	/* nw0: the hint's word, if tried */

	nfs4_slot_pk_inc(tbl, &tbl->pk.ffz);
	for (r = 0; r < NFS4_SLOT_TB_FFZ_RACES; r++) {
		id = find_next_zero_bit(tbl->used_slots, max + 1, id);
		*nw = nw0 + id / BITS_PER_LONG + 1;
		if (id > max)
			break;
		if (!test_and_set_bit(id, tbl->used_slots))	/* B4 */
			return id;
		id++;
	}
	return NFS4_NO_SLOT;
}

/*
 * Pick and set one id <= @max (B3, B4), preemption off. FAST: the hint, a
 * random word of [0, T'], the rest of its line, a second random line, the
 * window (T, T + WIN]; T' = min(T, @max). FULL: the hint, then the lowest
 * free id. NFS4_NO_SLOT on a miss. @src: the pk source; @s: pk inuse at the
 * T load less the take's own inc (max_excess = id - s); @tp: the T loaded.
 */
static u32 nfs4_slot_tb_pick(struct nfs4_slot_table *tbl, u32 max, bool full,
			     u32 *src, int *s, u32 *nw, u32 *tp)
{
	u32 t = READ_ONCE(tbl->tb_t), tt = min(t, max);
	u32 h, w, l0, l1, nl, id, hi;

	*tp = t;
	if (static_branch_unlikely(&nfs4_slot_pk_key))
		*s = atomic_read(&tbl->pk.inuse) - 1;
	*nw = 0;
	*src = NFS4_SLOT_PK_HINT;
	h = this_cpu_xchg(tbl->pc->hint1, 0);
	if (h && h - 1 <= tt) {		/* only a tried hint reads a word */
		*nw = 1;
		if (!test_and_set_bit(h - 1, tbl->used_slots))	/* B4 */
			return h - 1;
	}
	*src = NFS4_SLOT_PK_WIN;
	if (full)
		return nfs4_slot_tb_ffz(tbl, max, nw);
	*src = NFS4_SLOT_PK_PROBE;
	w = nfs4_slot_tb_rnd(tbl) % (tt / BITS_PER_LONG + 1);
	l0 = w / NFS4_SLOT_TB_LW;
	id = nfs4_slot_tb_line(tbl, l0, w, tt, nw);
	if (id != NFS4_NO_SLOT)
		return id;
	nl = tt / NFS4_SLOT_TB_LINE + 1;
	if (nl > 1) {
		l1 = nfs4_slot_tb_rnd(tbl) % nl;
		if (l1 == l0)
			l1 = (l1 + 1) % nl;
		id = nfs4_slot_tb_line(tbl, l1, 0, tt, nw);
		if (id != NFS4_NO_SLOT)
			return id;
	}
	*src = NFS4_SLOT_PK_WIN;
	if (t >= max)
		return NFS4_NO_SLOT;
	hi = min(t + NFS4_SLOT_TB_WIN, max);
	for (w = (t + 1) / BITS_PER_LONG; w <= hi / BITS_PER_LONG; w++) {
		(*nw)++;
		id = nfs4_slot_tb_word(tbl, w, t + 1, hi);
		if (id != NFS4_NO_SLOT)
			return id;
	}
	return NFS4_NO_SLOT;
}

#if IS_ENABLED(CONFIG_KUNIT)
/*
 * KUnit: set the free bits of [@lo, @hi] as takes on the local stripe would
 * (inuse, drift, home), with no hint, hook or pk; nfs4_slot_put() frees them.
 * The ids must be populated.
 */
void nfs4_slot_kunit_fill(struct nfs4_slot_table *tbl, u32 lo, u32 hi)
{
	u32 id, home;

	preempt_disable();
	home = nfs4_slot_local_stripe(tbl);
	for (id = lo; id <= hi; id++) {
		if (test_and_set_bit(id, tbl->used_slots))
			continue;
		this_cpu_inc(tbl->pc->inuse);
		nfs4_slot_at(tbl, id)->home = home;
		nfs4_slot_tb_cnt(tbl, home, 1);
	}
	preempt_enable();
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_kunit_fill);

/* KUnit: a window take's raise of T, as read at @cur (nfs4_slot_tb_raise, no recount) */
void nfs4_slot_kunit_tb_raise(struct nfs4_slot_table *tbl, u32 cur)
{
	preempt_disable();
	nfs4_slot_tb_raise(tbl, cur, false);
	preempt_enable();
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_kunit_tb_raise);

/* KUnit: one counter-rule step, @delta on @stripe's drift (nfs4_slot_tb_cnt) */
void nfs4_slot_kunit_tb_cnt(struct nfs4_slot_table *tbl, u32 stripe, int delta)
{
	preempt_disable();
	nfs4_slot_tb_cnt(tbl, stripe, delta);
	preempt_enable();
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_kunit_tb_cnt);
#endif

/* Raise sa_highest to at least @id; lock-free, never lowers */
static void nfs4_slot_sa_raise(struct nfs4_slot_table *tbl, u32 id)
{
	u32 h = READ_ONCE(tbl->sa_highest);

	while (h < id && !try_cmpxchg(&tbl->sa_highest, &h, id))
		;
}

/*
 * The only lower of sa_highest: to the exact highest used slot, then a second
 * scan.  SB pair with a claim {test_and_set_bit (B4, full barrier); read
 * sa_highest; raise if below}: here {cmpxchg sa_highest (full barrier); scan}.
 * Either the claim reads the lowered value and raises it, or the second scan
 * reads the claim's bit and raises it.  Lock-free; any context.  An empty
 * table (the reset) scans as 0.
 */
void nfs4_slot_sa_rescan(struct nfs4_slot_table *tbl)
{
	u32 h = READ_ONCE(tbl->sa_highest);
	u32 n = nfs4_slot_last_used(tbl);

	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_SA_SCANNED, NULL);
	if (n == NFS4_MAX_SLOT_TABLE)
		n = 0;
	if (n >= h) {
		nfs4_slot_sa_raise(tbl, n);	/* never taken if every claim raised; cheap cover */
		return;
	}
	if (!try_cmpxchg(&tbl->sa_highest, &h, n))
		return;				/* raised meanwhile: keep it, the next hold lowers */
	n = nfs4_slot_last_used(tbl);
	if (n != NFS4_MAX_SLOT_TABLE)
		nfs4_slot_sa_raise(tbl, n);
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_sa_rescan);

/*
 * The claim core, R-claim and R-priv alike: pick and set an id <= bound
 * (nfs4_slot_tb_pick: B3, B4). NULL when the pick misses: a FAST miss may
 * leave free ids (the get then sleeps, whose supply read sees them and
 * retries FULL); a FULL miss means none <= bound was free, or 64 lost races.
 * Preemption is off from the T load to the counter (the take window); the
 * AFTER_SCAN hook runs after the set, outside it. pk.inuse is inc'd before
 * the window, dec'd on a miss.
 * @lockfree: R-claim; only it fires the K16/K20 hooks, so a
 * hook that takes slot_tbl_lock never runs inside a held serve.
 */
static __always_inline struct nfs4_slot *nfs4_slot_take(struct nfs4_slot_table *tbl,
							bool lockfree, bool full)
{
	struct nfs4_slot *slot;
	u32 id, src, nw, t, home;
	int s = 0;

	WARN_ON_ONCE(!in_task());
	if (static_branch_unlikely(&nfs4_slot_pk_key)) {
		/* pk: inc before the T load; peak from its return */
		nfs4_slot_pk_raise(&tbl->pk.peak, atomic_inc_return(&tbl->pk.inuse));
		smp_mb__after_atomic();
	}
	for (;;) {
		u32 max = nfs4_slot_bound(tbl);

		RCU_LOCKDEP_WARN(!rcu_read_lock_held() &&
				 !lockdep_is_held(&tbl->slot_tbl_lock),
				 "slot bit set outside RCU");	/* B3 */
		preempt_disable();		/* the take window */
		id = nfs4_slot_tb_pick(tbl, max, full, &src, &s, &nw, &t);
		nfs4_slot_pk_words(tbl, nw);
		/*
		 * A FAST window take or miss below the bound raises T once per
		 * crossing, a miss from a recounted tb_count; a FAST miss picks
		 * once more (T moved, or at the bound two new random lines).
		 * A retry that misses too re-arms the recount: the count can go
		 * stale again at an unchanged T (no flush, so no store of T).
		 */
		if (!full && src == NFS4_SLOT_PK_WIN) {
			if (t < max)
				nfs4_slot_tb_raise(tbl, t, id == NFS4_NO_SLOT);
			if (id == NFS4_NO_SLOT) {
				id = nfs4_slot_tb_pick(tbl, max, full, &src, &s, &nw, &t);
				nfs4_slot_pk_words(tbl, nw);
				if (id == NFS4_NO_SLOT)
					nfs4_slot_tb_rearm(tbl);
			}
		}
		if (id == NFS4_NO_SLOT) {
			preempt_enable();
			if (static_branch_unlikely(&nfs4_slot_pk_key))
				atomic_dec(&tbl->pk.inuse);	/* a miss */
			return NULL;
		}
		home = nfs4_slot_local_stripe(tbl);
		nfs4_slot_inuse_take(tbl, id, src, s);
		nfs4_slot_tb_cnt(tbl, home, 1);
		preempt_enable();
		slot = nfs4_slot_at(tbl, id);
		if (lockfree)
			NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_AFTER_SCAN, NULL);	/* K16: after the set */
		if (unlikely(id > READ_ONCE(tbl->sa_highest)))	/* after B4: SB with nfs4_slot_sa_rescan */
			nfs4_slot_sa_raise(tbl, id);
		if (lockfree)
			NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_CLAIM_RECHECK, NULL);	/* K20 */
		/*
		 * B26 stays against max_slotid, not the bound: a bit above a
		 * just-lowered top is legal and is cleared at its release.
		 */
		if (unlikely(id > READ_ONCE(tbl->max_slotid))) {	/* B26: SB3 with B11 */
			preempt_disable();	/* the put window; pk.inuse stays this take's */
			WARN_ON_ONCE(!test_and_clear_bit(id, tbl->used_slots));	/* full barrier as B8 */
			this_cpu_dec(tbl->pc->inuse);
			nfs4_slot_tb_cnt(tbl, home, -1);
			preempt_enable();
			nfs4_slot_waitq_wake(tbl);
			continue;
		}
		slot->home = home;
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_CLAIM_SET, slot);	/* K2 */
		slot->generation = READ_ONCE(tbl->generation);
		return slot;
	}
}

/*
 * R-claim. Refuses during a drain (B23) and on a miss: @full false is a get's
 * first try (FAST: may miss beside free ids), true a retry after the sleep
 * path saw a free id (FULL: misses only when none <= bound is free).
 */
struct nfs4_slot *nfs4_slot_claim(struct nfs4_slot_table *tbl, bool full)
{
	struct nfs4_slot *slot = NULL;

	rcu_read_lock();						/* B1 */
	if (!(smp_load_acquire(&tbl->slot_tbl_state) &
	      BIT(NFS4_SLOT_TBL_DRAINING)))				/* B23 */
		slot = nfs4_slot_take(tbl, true, full);
	rcu_read_unlock();						/* B6 */
	return slot;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_claim);

/* R-priv; the caller holds slot_tbl_lock (or the event freeze: m3). */
static struct nfs4_slot *__nfs4_slot_claim_locked(struct nfs4_slot_table *tbl)
{
	lockdep_assert_held(&tbl->slot_tbl_lock);
	return nfs4_slot_take(tbl, false, true);
}

/* R-bc. The back channel's set: the slot the server named; caller holds slot_tbl_lock. */
struct nfs4_slot *nfs4_slot_claim_id_locked(struct nfs4_slot_table *tbl, u32 slotid)
{
	struct nfs4_slot *slot;

	lockdep_assert_held(&tbl->slot_tbl_lock);
	if (slotid > tbl->max_slotid || test_and_set_bit(slotid, tbl->used_slots))	/* B24 */
		return NULL;
	nfs4_slot_inuse_inc(tbl);
	slot = nfs4_slot_at(tbl, slotid);
	slot->generation = tbl->generation;
	return slot;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_claim_id_locked);

struct nfs4_slot *nfs4_slot_claim_locked(struct nfs4_slot_table *tbl)
{
	struct nfs4_slot *slot;

	spin_lock(&tbl->slot_tbl_lock);
	slot = __nfs4_slot_claim_locked(tbl);
	spin_unlock(&tbl->slot_tbl_lock);
	return slot;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_claim_locked);

/*
 * R-put, R-serve. The only clear of a slot that was handed out (B26 gives back
 * a bit no one was given). @held: the caller holds
 * slot_tbl_lock and every stripe lock (R-event) and @id is NFS4_NO_SLOT;
 * @woken collects the tasks the held serve wakes. __always_inline into its two
 * callers, so @held is a constant.
 *
 * Returns idle: true only when the first pass, right after the caller's own
 * clear (B8), read the raw waiters word as 0 and the table not DRAINING.  The
 * eligible mask cannot decide it: during a drain it hides the parked stripes.
 * A later pass (after a refused offer) never returns true.
 */
static __always_inline bool nfs4_slot_serve(struct nfs4_slot_table *tbl,
		u32 id, bool held, struct list_head *woken)
{
	struct nfs4_slot *slot;
	unsigned long m;
	bool draining, hooked;
	u8 home;

	if (id != NFS4_NO_SLOT) {
		WARN_ON_ONCE(!in_task());
		slot = nfs4_slot_at(tbl, id);
		home = slot->home;		/* latch before the clear: a retake rewrites it */
		/*
		 * The put window: preemption off from the bit clear to the hint
		 * and the counter. A KUnit
		 * PUT_CLEARED hook sleeps (drain, slot table setup), so in KUnit
		 * builds the window opens after it when a hook is installed.
		 */
		hooked = nfs4_slot_kunit_hooked();
		if (!hooked)
			preempt_disable();
		WARN_ON_ONCE(!test_and_clear_bit(id, tbl->used_slots));	/* B8 */
		smp_mb__after_atomic();		/* B9: the clear before the waiters read; pairs with B10 */
		this_cpu_dec(tbl->pc->inuse);
		if (!held)
			nfs4_slot_waitq_wake(tbl);	/* held: after the stripe unlocks (m14) */
		if (hooked) {
			NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_PUT_CLEARED, slot);	/* K-T4 */
			preempt_disable();
			NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_PUT_WINDOW, slot);	/* K-C9: no sleep */
		}
		if (tbl->by_id) {			/* No counter, no hint */
			preempt_enable();
			nfs4_slot_pk_put(tbl);
			m = READ_ONCE(tbl->waiters);
			return !m && !nfs4_slot_tbl_draining(tbl);
		}
		if (id <= READ_ONCE(tbl->tb_t))	/* TB-2: this CPU's next take tries it first */
			this_cpu_write(tbl->pc->hint1, id + 1);
		nfs4_slot_tb_cnt(tbl, home, -1);
		nfs4_slot_pk_put(tbl);
		preempt_enable();
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_SERVE_BEFORE_WAITERS, slot);	/* K-L2 */
		m = READ_ONCE(tbl->waiters);
		draining = nfs4_slot_tbl_draining(tbl);
		if (!m && !draining)
			return true;
	} else {
		m = READ_ONCE(tbl->waiters);
		draining = nfs4_slot_tbl_draining(tbl);
	}
	if (draining)
		m &= NFS4_SLOT_WS_PRIV_MASK;	/* as nfs4_slot_eligible() */
	if (!m)
		return false;
	if (!held) {
		/*
		 * The freed id is a clear bit. Gate: on a turn hand it (the pull's hint),
		 * never spinning behind an offerer (SB-T); else leave it for a
		 * fresh claim and arm the sweep (SW, after B9's barrier).
		 */
		LIST_HEAD(w);

		if (!nfs4_slot_hand_turn_now(m)) {
			nfs4_slot_sweep_arm(tbl);
			return false;
		}
		nfs4_slot_hand(tbl, NULL, 0, nfs4_slot_rotor(tbl), &w);
		nfs4_slot_finish(&w);
		return false;
	}
	while (m) {
		slot = __nfs4_slot_claim_locked(tbl);
		if (!slot)
			return false;
		if (!nfs41_offer_slot_held(tbl, slot, woken)) {
			/* Refused: free it again and stop, never loop on a refusing head */
			NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_SERVE_REFUSED, slot);	/* K2 */
			preempt_disable();		/* the put window */
			home = slot->home;		/* latch before the clear */
			WARN_ON_ONCE(!test_and_clear_bit(slot->slot_nr, tbl->used_slots));
			this_cpu_dec(tbl->pc->inuse);
			nfs4_slot_tb_cnt(tbl, home, -1);
			nfs4_slot_pk_put(tbl);
			preempt_enable();
			return false;
		}
		m = nfs4_slot_eligible(tbl);	/* serve while a free id <= bound remains */
	}
	return false;
}

/*
 * R-put. Never entered with slot_tbl_lock held (R-lock). Returns true when the
 * put found no waiter and no drain (nfs4_slot_serve); the v4.1 fore-channel
 * callers then call nfs4_slot_top_shrink(). The back channel and v4.0 ignore it.
 */
bool nfs4_slot_put(struct nfs4_slot_table *tbl, u32 slotid)
{
	return nfs4_slot_serve(tbl, slotid, false, NULL);
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_put);

/*
 * Shrink, the stepped demand bound: an idle release of
 * @slotid, a slot at or below te = min(top, max_slotid), evaluates top at
 * most once per hold. D is the slots in use (nfs4_slot_inuse_sum, one sum
 * per evaluation) and D_prev the previous evaluation's D, so one sample's
 * dip lowers nothing. The target is
 *   max(NFS4_SLOT_TOP_FLOOR, max(D_prev, D) + max(NFS4_SLOT_TB_K, D / 32))
 * (the headroom is at least T's K, so a tight top never closes
 * the take's window (T, T + NFS4_SLOT_TB_WIN] while D <= 16384)
 * and the new top max(target, te - NFS4_SLOT_SHRINK_STEP) (a
 * fixed 64, not the grow step): a lowering removes at most 64 ids; top
 * stays 63 mod 64. A free id is a clear bit, so a lowered
 * top moves nothing: the ids above it stay clear bits, which no take sets
 * (every take is clamped to the bound).
 * SETTLE at the 10 ms hold: 24575 -> 96 ~3.83 s (ceil(24479 / 64) = 383
 * holds); from the 49151 ceiling ~7.67 s (767 holds).
 * top never falls under the floor and never rises here except by the
 * put-back. Claims take a free id (a clear bit) <= bound; a claim that read
 * the bound before the lowering may set one id above it, which its release
 * clears and does not hand on. A lost
 * cmpxchg does nothing: the next hold tries again. No shrink for a slot
 * above the bound (the shrink that excluded it paid).
 *
 * Hold (nfs4_slot_shrink_hold_ms, 10 ms, clamped at 10000; 0, set only
 * by KUnit, = the unheld shrink, which evaluates on every idle put): the
 * evaluation returns first, before D is read, while jiffies - top_stamp <
 * hold (unsigned: wrap-safe). Then it claims the stamp by cmpxchg; losing it returns (one
 * evaluation per hold, table-wide). A claimed stamp spends the hold whether
 * top falls or not. A grow stamps top too, so a dip of demand within a hold
 * of a burst keeps top.
 *
 * top never falls while a task is parked. The put's serve pass read no
 * waiter, but a get may park after it. After the cmpxchg the shrink re-reads
 * the waiters word; a successful cmpxchg is a full barrier, pairing with the
 * sleeper's barrier (publish its waiters bit, smp_mb, read the bound). Store
 * buffering is excluded: either this load sees the bit, and top goes back up
 * to at least t (a concurrent shrink may have lowered it further, a grow may
 * have raised it; nothing to re-list: the ids above the lowered top stayed
 * clear bits, which the restored bound uncovers), or the sleeper's bound read
 * sees the lowered top, so top fell before it parked. A sleeper that parked
 * against the lowered bound is served by the parker's re-check, run per
 * eligible stripe after the restore.
 */
void nfs4_slot_top_shrink(struct nfs4_slot_table *tbl, u32 slotid)
{
	u32 t = READ_ONCE(tbl->top);
	u32 te = min(t, READ_ONCE(tbl->max_slotid));
	u32 d, dp, n, ret;
	unsigned long hold, s;
	struct nfs4_slot_pk_snap pk, *pkp = NULL;

	if (te <= NFS4_SLOT_TOP_FLOOR)
		return;
	if (slotid > te)
		return;
	hold = msecs_to_jiffies(min(READ_ONCE(nfs4_slot_shrink_hold_ms), 10000U));
	s = READ_ONCE(tbl->top_stamp);
	if (hold && jiffies - s < hold)
		return;			/* top moved or was evaluated within the hold: keep it */
	if (hold && cmpxchg(&tbl->top_stamp, s, jiffies) != s)
		return;			/* another put took this hold */
	d = nfs4_slot_inuse_sum(tbl);
	if (static_branch_unlikely(&nfs4_slot_pk_key)) {
		nfs4_slot_pk_hold(tbl, &pk);
		pkp = &pk;
	}
	dp = READ_ONCE(tbl->d_prev);
	WRITE_ONCE(tbl->d_prev, d);
	n = max(NFS4_SLOT_TOP_FLOOR, max(dp, d) + max(NFS4_SLOT_TB_K, d / 32));
	n = max(n, te - NFS4_SLOT_SHRINK_STEP);	/* te > floor 63, so te >= 64: no underflow */
	n |= 63;	/* top = 63 mod 64, a whole bitmap word; (te - 64) | 63 < te */
	ret = t;
	if (n >= te)
		goto out;		/* demand reaches te: keep top */
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_SHRINK_WINDOW, NULL);	/* target chosen, before the cmpxchg */
	if (cmpxchg(&tbl->top, t, n) != t) {
		ret = READ_ONCE(tbl->top);
		goto out;
	}
	if (unlikely(READ_ONCE(tbl->waiters))) {	/* after the cmpxchg's barrier: pairs with the sleeper's smp_mb */
		u32 cur = n;
		unsigned long m;

		/*
		 * A concurrent shrink may have lowered top under n
		 * before this raise; the raise replaces that lower value.
		 * Nothing to re-list here. An id above the
		 * lowered top stayed a clear bit, which the restored bound
		 * uncovers at once.
		 */
		while (cur < t && !try_cmpxchg(&tbl->top, &cur, t))
			;
		smp_mb();	/* the restored top before the re-checks' supply reads */
		/*
		 * m3: a sleeper may have parked against the lowered bound; serve
		 * it from the uncovered ids now (the parker's re-check, per
		 * eligible stripe), not at the next release or the sweep.
		 */
		m = nfs4_slot_eligible(tbl);
		while (m) {
			u32 i = __ffs(m);

			m &= m - 1;
			nfs4_slot_park_recheck(tbl, i);
		}
		ret = READ_ONCE(tbl->top);
		goto out;
	}
	ret = n;
out:
	trace_nfs4_slot_hold(tbl, t, ret, d, dp, pkp);	/* last_used is read only when enabled */
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_top_shrink);

/*
 * R-event. The caller holds slot_tbl_lock and writes its change (the raised
 * max_slotid, B12, or the cleared DRAINING, B16) between begin and end.
 */
void nfs4_slot_event_begin(struct nfs4_slot_table *tbl)
{
	u32 i;

	for (i = 0; i < tbl->nws; i++)
		spin_lock_nest_lock(&tbl->ws[i].q.lock, &tbl->slot_tbl_lock);	/* B19: R-lock, LK2 */
}

void nfs4_slot_event_end(struct nfs4_slot_table *tbl)
{
	struct rpc_task *task;
	LIST_HEAD(woken);
	u32 i, max;

	smp_mb();							/* B13: SB2, SB6 */
	nfs4_slot_serve(tbl, NFS4_NO_SLOT, true, &woken);
	for (i = tbl->nws; i-- > 0; )
		spin_unlock(&tbl->ws[i].q.lock);
	/*
	 * SB-T, the event (and a drain's end): an offerer that skipped a stripe
	 * on its hand bit may rely on an owner that re-checked before the held
	 * serve's last pull. After the unlocks: smp_mb, then if a stripe still
	 * has waiters and an id <= bound is free (a clear bit), hand it.
	 */
	smp_mb();							/* SB-T */
	max = nfs4_slot_bound(tbl);
	if (nfs4_slot_eligible(tbl) &&
	    nfs4_slot_any_free(tbl, max))
		nfs4_slot_hand(tbl, NULL, 0, nfs4_slot_local_stripe(tbl), &woken);
	list_for_each_entry(task, &woken, u.tk_wait.list)	/* m14: after the stripe unlocks */
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_BEFORE_FINISH, task);	/* K18 */
	if (!list_empty(&woken))
		rpc_wake_up_finish_deferred_many(&woken, false);
	nfs4_slot_waitq_wake(tbl);	/* the event's change (barrier B13), the held serve's clears (B8) */
}

/* A top change for the shrink hold: at most one store per jiffy on the top line. */
static __always_inline void nfs4_slot_top_stamp(struct nfs4_slot_table *tbl)
{
	unsigned long now = jiffies;

	if (READ_ONCE(tbl->top_stamp) != now)
		WRITE_ONCE(tbl->top_stamp, now);
}

/*
 * Grow, under the sleeper's stripe lock, for a non-privileged get that found
 * no slot at or below the bound (site 1: its rescan; site 2: behind a waiter
 * or a full stripe, against the bound): proportional per-stripe grow, by one step.
 * With t = max(top, floor) below the ceiling
 * c = min(NFS4_SLOT_TOP_FIXED, max_slotid) | 63 (its bitmap word end: top
 * is always 63 mod 64) and no privileged waiter parked, the step is
 * s = max(64, t / 32) and the new top min((t + s) | 63, c). The get grows
 * when its own stripe @ws, the get included, holds at least
 *   n = max(slot_grow_min, ceil(s x slot_grow_permille / (1000 x CPU stripes)))
 * the threshold on the step, not on top. Only @ws->q.qlen is read, under the
 * lock held: no other stripe's state. Site 1 (own stripe empty) grows only
 * when n is 1. permille 0 with min 1 (KUnit only) is grow on the miss. Both
 * are 300 and 1 outside KUnit, and are clamped at read (permille <= 8000,
 * 1 <= min <= 4096); s <= 2048, so the product fits u32. One load of top: a second could see it moved by a step.
 * A lost cmpxchg that saw top risen counts as grown (another get raised it):
 * the get retries its claim instead of parking. Both stamp top for the
 * shrink hold (nfs4_slot_top_shrink). Nothing is re-listed: the ids of the
 * step (t, new] are clear bits, which the raised bound uncovers. No
 * bit is set here: the caller returns false and the task retries through
 * nfs4_slot_claim(), which carries every guard of a set and takes a free
 * slot <= bound (no lowest-first order).
 */
/*
 * The grow's cheap refusals, no bitmap read: false at the ceiling, with a
 * privileged waiter, or with the own stripe below the threshold (park).
 * Else true with the top read (@raw) and the new top (@nt).
 */
static bool nfs4_slot_top_may_grow(struct nfs4_slot_table *tbl, struct nfs4_slot_ws *ws,
				   u32 *raw, u32 *nt)
{
	unsigned long m = READ_ONCE(tbl->waiters);
	u32 r = READ_ONCE(tbl->top);
	u32 t = max(r, NFS4_SLOT_TOP_FLOOR);
	/* The ceiling's word end, so top is always 63 mod 64 */
	u32 c = min(NFS4_SLOT_TOP_FIXED, READ_ONCE(tbl->max_slotid)) | 63;
	u32 n, step;

	if (t >= c || (m & NFS4_SLOT_WS_PRIV_MASK))
		return false;		/* at the ceiling, or a privileged waiter */
	lockdep_assert_held(&ws->q.lock);
	step = NFS4_SLOT_GROW_STEP(t);	/* the bound's headroom, so a grow never overshoots it */
	n = DIV_ROUND_UP(step * min(READ_ONCE(nfs4_slot_grow_permille), 8000U),
			 1000 * (tbl->nws - NFS4_SLOT_WS_CPU0));
	if (ws->q.qlen + 1 < max(clamp(READ_ONCE(nfs4_slot_grow_min), 1U, 4096U), n))
		return false;		/* own stripe below the threshold: park */
	*raw = r;
	*nt = min((t + step) | 63, c);	/* top = 63 mod 64 */
	return true;
}

static bool nfs4_slot_top_grow(struct nfs4_slot_table *tbl, struct nfs4_slot_ws *ws)
{
	u32 raw, nt, cur;

	if (!nfs4_slot_top_may_grow(tbl, ws, &raw, &nt))
		return false;
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_GROW_READ, NULL);	/* top read, before the cmpxchg */
	cur = cmpxchg(&tbl->top, raw, nt);
	if (cur != raw) {
		if (cur > raw)
			nfs4_slot_top_stamp(tbl);
		return cur > raw;	/* raised by another get: retry the claim */
	}
	nfs4_slot_top_stamp(tbl);
	trace_nfs4_slot_grow(tbl, raw, nt, 0);	/* ids above the old bound are clear bits: nothing to re-list */
	return true;
}

/*
 * SB-T, the parker: an offerer waits for this park's hold (spin_lock), but one
 * that skipped stripe @i on its hand bit relies on the bit owner, whose
 * re-check may have read qlen before this park queued. After the unlock:
 * smp_mb, then if the stripe still has waiters and an id <= bound is free
 * (a clear bit), hand it.
 */
static void nfs4_slot_park_recheck(struct nfs4_slot_table *tbl, u32 i)
{
	u32 max;
	LIST_HEAD(w);

	smp_mb();							/* SB-T */
	max = nfs4_slot_bound(tbl);
	if (!nfs4_slot_ws_busy(&tbl->ws[i]) ||
	    !nfs4_slot_any_free(tbl, max))
		return;
	nfs4_slot_hand(tbl, NULL, 0, i, &w);
	nfs4_slot_finish(&w);
}

/*
 * No grow can follow a park: top at the ceiling min(NFS4_SLOT_TOP_FIXED,
 * max_slotid) | 63 (t < max_slotid iff t < its word end: t is 63 mod 64),
 * so the get takes the lock-free park. Lock-free, racy by
 * design: a stale true only sends the get to the locked park.
 */
static __always_inline bool nfs4_slot_grow_room(struct nfs4_slot_table *tbl)
{
	u32 t = max(READ_ONCE(tbl->top), NFS4_SLOT_TOP_FLOOR);

	return t < READ_ONCE(tbl->max_slotid) && t < NFS4_SLOT_TOP_FIXED;
}

/*
 * R-park, lock-free. Park non-privileged @task on CPU stripe @i with no
 * lock and no load of the stripe's consumer lines (q); no grow is possible,
 * so nothing is decided under q.lock. Per park: QUEUED|SLEEP_LOCKLESS (one
 * RMW), llist_add on ws->in (one RMW), the waiters word, DRAINING, the bound
 * and the bitmap up to it (nfs4_slot_any_free); then __rpc_execute's commit
 * cmpxchg.
 *   P1 rpc_sleep_on_lockless: QUEUED, llist_add, smp_mb__after_atomic (SB-C).
 *   P2 publish the waiters bit only when it reads clear; then
 *      smp_mb__after_atomic. Bit read set: P1's barrier already orders the
 *      llist_add before every read below, and SB2 (nfs4_slot_ws_clear) sets a
 *      concurrently cleared bit again and re-checks for this park.
 *   P3 supply check, no qlen read (this task is on the stripe): the bitmap
 *      up to the bound (nfs4_slot_any_free). B-L1 against a put {clear its
 *      bit; smp_mb__after_atomic (B9); read waiters}; SB-T against a hand
 *      owner {clear HANDING; smp_mb; read qlen/in, the bitmap}.
 *      Supply seen: never a take-back. nfs4_slot_hand(NULL, 0, i) serves the
 *      stripe head, whoever it is, with a FULL pull (FIFO kept, no member
 *      stranded beside a free slot); a lost hand bit leaves it to the owner's
 *      re-check, which reads ws->in after this park's llist_add.
 *   A drain seen after P1: take the park back (cold, q.lock) and return false;
 *   the retry parks on the drain queue, as the locked park's B10 re-check.
 * A hand to @task itself before __rpc_execute's commit clears QUEUED; the
 * commit then fails and the task runs on with its slot.
 * True if parked (or handed), false if the caller retries its claim.
 */
static bool nfs4_slot_park_task(struct nfs4_slot_table *tbl, struct rpc_task *task, u32 i)
{
	struct nfs4_slot_ws *ws = &tbl->ws[i];
	LIST_HEAD(w);
	u32 max;

	rpc_sleep_on_lockless(&ws->q, &ws->in, task, NULL);	/* P1 */
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_PARK_ADDED, task);	/* K-C1 */
	if (!test_bit(i, &tbl->waiters)) {
		set_bit(i, &tbl->waiters);			/* P2 */
		smp_mb__after_atomic();
	}
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_PARK_PUBLISHED, task);
	if (unlikely(nfs4_slot_tbl_draining(tbl))) {
		bool reset;

		if (!rpc_unpark_self(&ws->q, task))		/* handed or cancelled first */
			goto parked;
		spin_lock(&ws->q.lock);
		reset = nfs4_slot_ws_clear(tbl, ws, i);
		spin_unlock(&ws->q.lock);
		if (unlikely(reset))
			nfs4_slot_park_recheck(tbl, i);
		return false;
	}
	max = nfs4_slot_bound(tbl);				/* after P1/P2, never hoisted (m1) */
	if (unlikely(nfs4_slot_any_free(tbl, max))) {	/* P3 */
		nfs4_slot_hand(tbl, NULL, 0, i, &w);
		nfs4_slot_finish(&w);
	}
parked:
	return true;
}

/*
 * R-sleep. Park @task: on the drain queue when DRAINING parks it, else on this
 * CPU's hand-off stripe. Returns true if queued, false if the caller must retry
 * its claim (a slot was seen free, a drain ended, or top was raised).
 * top is raised only when @may_grow is non-NULL and true, and a raise clears
 * it: one grow per get, and a retry that then finds no slot parks (m7).
 */
bool nfs4_slot_sleep(struct nfs4_slot_table *tbl, struct rpc_task *task,
		const struct nfs4_sequence_args *args, bool *may_grow)
{
	bool priv = args->sa_privileged;
	struct nfs4_slot_ws *ws;
	u32 i, max, graw, gnt;	/* graw, gnt: site 2's refusal check only */

	if (!priv && nfs4_slot_tbl_draining(tbl)) {	/* parked by the drain, not by a full table */
		bool queued;

		spin_lock(&tbl->drain_ws.q.lock);		/* B18: LK1 */
		queued = nfs4_slot_tbl_draining(tbl);
		if (queued)
			rpc_sleep_on_locked(&tbl->drain_ws.q, task, NULL);
		spin_unlock(&tbl->drain_ws.q.lock);
		return queued;
	}
	i = priv ? NFS4_SLOT_WS_PRIV : nfs4_slot_local_stripe(tbl);
	if (!priv && !(may_grow && *may_grow && nfs4_slot_grow_room(tbl)))
		return nfs4_slot_park_task(tbl, task, i);	/* no grow to try: lock-free */
	ws = &tbl->ws[i];
	spin_lock(&ws->q.lock);
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_PUBLISH, task);	/* K2 */
	/*
	 * Behind a waiter, park with no rescan. A non-empty stripe
	 * has its waiters bit set and its first member parked by the rescan below,
	 * so no slot <= max was available to this task. Gate: a slot freed while
	 * the stripe is non-empty reaches the queue by a turn's hand (one release
	 * pass in eight), the sweep (a non-turn release clears its bit and arms
	 * it), the event's re-check, or a later parker's P3; else a fresh get
	 * takes the clear bit.
	 * The privileged stripe keeps the rescan: its waiters gate no claim (a
	 * privileged get always claims first), so a privileged waiter proves nothing.
	 */
	if (!priv && nfs4_slot_ws_busy(ws)) {	/* queued, or parked lock-free */
		/*
		 * TB: a FAST miss is not I-full (it may miss beside clear bits), so
		 * a grow first reads the supply: with a free id <= bound the get
		 * retries FULL instead of raising top. Only a get whose grow
		 * passes the cheap refusals pays this ffz; a get that would park
		 * anyway parks scan-free (its park_recheck reads the supply).
		 */
		if (may_grow && *may_grow && nfs4_slot_top_may_grow(tbl, ws, &graw, &gnt)) {
			if (nfs4_slot_any_free(tbl, nfs4_slot_bound(tbl))) {
				spin_unlock(&ws->q.lock);
				return false;
			}
			if (nfs4_slot_top_grow(tbl, ws)) {	/* site 2: the stripe stays published */
				*may_grow = false;
				goto grown;
			}
		}
		rpc_sleep_on_locked(&ws->q, task, NULL);
		spin_unlock(&ws->q.lock);
		nfs4_slot_park_recheck(tbl, i);
		return true;
	}
	if (!test_bit(i, &tbl->waiters))
		set_bit(i, &tbl->waiters);	/* publish; no write when already set */
	smp_mb();							/* B10: SB1, SB2 */
	max = nfs4_slot_bound(tbl);					/* after B10, never hoisted (m1) */
	if ((!priv && nfs4_slot_tbl_draining(tbl)) ||
	    nfs4_slot_any_free(tbl, max)) {	/* B-L1 */
		bool reset = nfs4_slot_ws_clear(tbl, ws, i);

		spin_unlock(&ws->q.lock);
		if (unlikely(reset))
			nfs4_slot_park_recheck(tbl, i);		/* SB2 */
		return false;
	}
	if (!priv && may_grow && *may_grow && nfs4_slot_top_grow(tbl, ws)) {	/* site 1: unpublish as above */
		*may_grow = false;
		if (nfs4_slot_ws_clear(tbl, ws, i)) {
			spin_unlock(&ws->q.lock);
			nfs4_slot_park_recheck(tbl, i);		/* SB2 */
			NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_GROWN, task);
			return false;
		}
		goto grown;
	}
	/*
	 * First park: the work since the lock was the waiters bit
	 * (RMW only when clear), B10, the bound, and one find_first_zero_bit
	 * over the bitmap up to the bound (nfs4_slot_any_free, B-L1).
	 */
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_PARK_FIRST, task);
	rpc_sleep_on_locked(&ws->q, task, NULL);
	spin_unlock(&ws->q.lock);
	nfs4_slot_park_recheck(tbl, i);
	return true;
grown:
	spin_unlock(&ws->q.lock);
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_GROWN, task);
	return false;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_sleep);

/*
 * R-get. A slot for @task, or NULL when @task is queued (on a hand-off stripe, or
 * on the drain queue). No get gate: every get claims first (a FAST take:
 * hint, random word and lines, window), whatever waiters are published, so a
 * free id never sits idle beside a get; a retry after the sleep path saw a
 * free id is a FULL take (lowest clear bit). Only a get that finds no id <= bound goes to
 * nfs4_slot_sleep(); behind a sleeper on its own stripe it queues at once,
 * else it publishes, B10, and re-reads the supply (B-L1) before parking.
 * Waiters are served by the hand turns of releases (one pass in eight per
 * CPU, or any pass for a privileged waiter) and the sweep (nfs4_slot_hand),
 * not by holding back the gets: a non-turn release leaves its bit clear for
 * the next get.
 */
struct nfs4_slot *nfs4_slot_get(struct nfs4_slot_table *tbl, struct rpc_task *task,
		const struct nfs4_sequence_args *args)
{
	bool priv = args->sa_privileged;
	bool may_grow = true;	/* one top grow per get (m7: keep the raise, park) */
	bool full = false;	/* FAST first; FULL after the sleep path saw a free id (no live-lock) */

	for (;;) {
		struct nfs4_slot *slot;

		slot = priv ? nfs4_slot_claim_locked(tbl) : nfs4_slot_claim(tbl, full);
		if (slot)
			return slot;
		if (nfs4_slot_sleep(tbl, task, args, &may_grow))
			return NULL;
		full = true;
	}
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_get);

/*
 * nfs4_lookup_slot - Find a slot; slots are never allocated here
 *
 * Note: must be called with the slot_tbl_lock held.
 */
struct nfs4_slot *nfs4_lookup_slot(struct nfs4_slot_table *tbl, u32 slotid)
{
	lockdep_assert_held(&tbl->slot_tbl_lock);
	if (slotid <= tbl->max_slotid)
		return nfs4_slot_at(tbl, slotid);
	return ERR_PTR(-E2BIG);
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_lookup_slot);

/*
 * nfs4_slot_seqid_in_use - test if a slot sequence id is still in use
 *
 * Given a slot table, slot id and sequence number, determine if the
 * RPC call in question is still in flight. This function is mainly
 * intended for use by the callback channel. Lock-free.
 */
static bool nfs4_slot_seqid_in_use(struct nfs4_slot_table *tbl,
		u32 slotid, u32 seq_nr)
{
	if (slotid > smp_load_acquire(&tbl->max_slotid))	/* B14: G, MP2 */
		return false;
	return READ_ONCE(nfs4_slot_at(tbl, slotid)->seq_nr) == seq_nr &&
	       test_bit(slotid, tbl->used_slots);
}

/*
 * nfs4_slot_wait_on_seqid - wait until a slot sequence id is complete
 *
 * Given a slot table, slot id and sequence number, wait until the
 * corresponding RPC call completes. This function is mainly
 * intended for use by the callback channel.
 */
int nfs4_slot_wait_on_seqid(struct nfs4_slot_table *tbl,
		u32 slotid, u32 seq_nr,
		unsigned long timeout)
{
	if (wait_event_timeout(tbl->slot_waitq,
			!nfs4_slot_seqid_in_use(tbl, slotid, seq_nr),
			timeout) == 0)
		return -ETIMEDOUT;
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_wait_on_seqid);

/*
 * The fore channel's ask: max_session_slots - 1, read live (0644), clamped to
 * [0, NFS4_SLOT_TOP_FIXED] (0 asks for one slot, as 1 does), so max_slotid
 * stays below max_session_slots whatever its value.  nfsd grows a session's
 * table by a fifth each time the client uses its top slot, whatever
 * CREATE_SESSION asked; max_slotid never follows it above the ask, so the
 * client never uses a slot past it and the server stops growing one step
 * above it.  Every other table (back channel, NFSv4.0) has no ask.  A changed
 * ask applies at the next reply's locked update, through the raise or the
 * lower protocol.
 */
static u32 nfs4_slot_ask(const struct nfs4_slot_table *tbl)
{
	if (!READ_ONCE(tbl->ask_live))
		return NFS4_MAX_SLOTID;
	return clamp_t(u32, READ_ONCE(max_session_slots), 1,
		       NFS4_SLOT_TOP_FIXED + 1) - 1;
}

/*
 * Rule Q: the table is drained (or not yet published) and every bit is set
 * only under slot_tbl_lock. Rewrites the sequence ids of every populated slot.
 */
static void nfs4_reset_slot_table(struct nfs4_slot_table *tbl,
		u32 server_highest_slotid,
		u32 ivalue)
{
	u32 w, i;

	lockdep_assert_held(&tbl->slot_tbl_lock);
	WARN_ON_ONCE(server_highest_slotid / BITS_PER_LONG >= tbl->nchunks);
	WARN_ON_ONCE(!nfs4_slot_tbl_empty(tbl));
	for (w = 0; w < tbl->nchunks; w++) {
		for (i = 0; i < BITS_PER_LONG; i++) {
			struct nfs4_slot *slot = &tbl->chunk[w][i];

			WRITE_ONCE(slot->seq_nr, ivalue);	/* nfs4_slot_seqid_in_use reads it lock-free */
			slot->seq_nr_highest_sent = ivalue;
			slot->seq_nr_last_acked = ivalue - 1;
		}
	}
	WRITE_ONCE(tbl->target_highest_slotid, server_highest_slotid);
	WRITE_ONCE(tbl->server_highest_slotid, server_highest_slotid);
	WRITE_ONCE(tbl->d_target_highest_slotid, 0);
	WRITE_ONCE(tbl->d2_target_highest_slotid, 0);
	/*
	 * The bitmap is the whole free state, so a drained table needs no
	 * rebuild. tb_count and the stripe drifts are kept: tb_count + the sum
	 * of the drifts == the set bits holds across the reset (zeroing only
	 * the count would bias T by the kept drifts), and T follows at the
	 * next flush.
	 */
	WRITE_ONCE(tbl->max_slotid, min(server_highest_slotid, nfs4_slot_ask(tbl)));
	nfs4_slot_sa_rescan(tbl);	/* a new session: nothing stale goes into its first SEQUENCE */
}

/*
 * (re)Initialise a slot table
 */
static int nfs4_realloc_slot_table(struct nfs4_slot_table *tbl,
		u32 max_reqs, u32 ivalue)
{
	int ret;

	dprintk("--> %s: max_reqs=%u, tbl->nchunks %u\n", __func__,
		max_reqs, tbl->nchunks);

	if (WARN_ON_ONCE(!max_reqs))
		return -EINVAL;
	if (max_reqs > NFS4_MAX_SLOT_TABLE)
		max_reqs = NFS4_MAX_SLOT_TABLE;

	ret = nfs4_slot_populate(tbl, max_reqs - 1, ivalue);
	if (ret)
		goto out;

	spin_lock(&tbl->slot_tbl_lock);
	nfs4_reset_slot_table(tbl, max_reqs - 1, ivalue);
	spin_unlock(&tbl->slot_tbl_lock);
out:
	dprintk("<-- %s: return %d\n", __func__, ret);
	return ret;
}

static bool nfs4_slot_tbl_quiesced(struct nfs4_slot_table *tbl)
{
	bool empty;

	spin_lock(&tbl->slot_tbl_lock);
	empty = nfs4_slot_tbl_empty(tbl);
	spin_unlock(&tbl->slot_tbl_lock);
	return empty;
}

/**
 * nfs4_slot_tbl_drain - quiesce a slot table; state manager, may sleep
 * @tbl: slot table
 * @quiesce_claimers: wait out lock-free claimers (fore channel, NFSv4.0); not the back channel, whose sets are all under the lock
 *
 * Returns 0 once the bitmap is empty, or -ERESTARTSYS.
 */
int nfs4_slot_tbl_drain(struct nfs4_slot_table *tbl, bool quiesce_claimers)
{
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	/*
	 * DRAINING set. A releaser that read DRAINING clear before the set may
	 * still arm the sweep after this cancel: harmless, the sweep's hand is
	 * drain-aware (nfs4_slot_eligible, B23) and serves only the privileged
	 * stripe, and destroy cancels again.
	 */
	nfs4_slot_sweep_cancel(tbl);
	if (quiesce_claimers)
		synchronize_rcu();	/* B15: rule Q, RCU1 */
	return wait_event_interruptible(tbl->slot_waitq,
					nfs4_slot_tbl_quiesced(tbl));
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_tbl_drain);

/**
 * nfs4_slot_tbl_end_drain - clear DRAINING; the state manager is its only writer
 * @tbl: slot table
 */
void nfs4_slot_tbl_end_drain(struct nfs4_slot_table *tbl)
{
	if (!test_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state))
		return;
	spin_lock(&tbl->slot_tbl_lock);
	nfs4_slot_event_begin(tbl);	/* R-event */
	WARN_ON_ONCE(!test_and_clear_bit(NFS4_SLOT_TBL_DRAINING,
					 &tbl->slot_tbl_state));	/* B16: MP3, LK1, SB7 */
	nfs4_slot_event_end(tbl);
	spin_unlock(&tbl->slot_tbl_lock);
	spin_lock(&tbl->drain_ws.q.lock);		/* B17: LK1 */
	rpc_wake_up_locked(&tbl->drain_ws.q);
	spin_unlock(&tbl->drain_ws.q.lock);
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_tbl_end_drain);

/*
 * pNFS: an error path that wakes every queued task, each stripe under its own
 * lock; the emptied stripe's waiters bit is cleared in the same hold (R-serve).
 */
void nfs4_slot_tbl_wake_all(struct nfs4_slot_table *tbl)
{
	bool reset;
	u32 i;

	for (i = 0; i < tbl->nws; i++) {
		spin_lock(&tbl->ws[i].q.lock);
		rpc_wake_up_locked(&tbl->ws[i].q);	/* absorbs ws->in first */
		reset = nfs4_slot_ws_clear(tbl, &tbl->ws[i], i);
		spin_unlock(&tbl->ws[i].q.lock);
		if (unlikely(reset))
			nfs4_slot_park_recheck(tbl, i);	/* SB2: no one holds a slot for the late parker */
	}
	spin_lock(&tbl->drain_ws.q.lock);
	rpc_wake_up_locked(&tbl->drain_ws.q);
	spin_unlock(&tbl->drain_ws.q.lock);
}
EXPORT_SYMBOL_GPL(nfs4_slot_tbl_wake_all);

/**
 * nfs4_shutdown_slot_table - release resources attached to a slot table
 * @tbl: slot table to shut down
 *
 * The only place slot structs are freed.
 */
void nfs4_shutdown_slot_table(struct nfs4_slot_table *tbl)
{
	u32 w;

	nfs4_slot_sweep_cancel(tbl);	/* first: the sweep reads the bitmap and the chunks */
	for (w = 0; w < tbl->nchunks; w++) {
		kfree(tbl->chunk[w]);
		tbl->chunk[w] = NULL;
	}
	tbl->nchunks = 0;
	free_percpu(tbl->pc);	/* NULL after a failed init */
	tbl->pc = NULL;
	nfs4_slot_ws_destroy(tbl);
	rpc_destroy_wait_queue(&tbl->drain_ws.q);
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_shutdown_slot_table);

/**
 * nfs4_setup_slot_table - prepare a stand-alone slot table for use
 * @tbl: slot table to set up
 * @max_reqs: maximum number of requests allowed
 * @queue: name to give RPC wait queue
 *
 * Returns zero on success, or a negative errno.
 */
int nfs4_setup_slot_table(struct nfs4_slot_table *tbl, unsigned int max_reqs,
		const char *queue)
{
	int ret = nfs4_init_slot_table(tbl, queue);

	if (ret)
		return ret;
	return nfs4_realloc_slot_table(tbl, max_reqs, 0);
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_setup_slot_table);

/*
 * R-lower. The caller holds slot_tbl_lock; it is dropped across the grace
 * period by the two lower-capable entry points. Claims do not test LOWERING:
 * they stay lock-free and read the limit again after their set (B26).
 */
void nfs4_slot_lower_begin(struct nfs4_slot_table *tbl)
{
	lockdep_assert_held(&tbl->slot_tbl_lock);
	tbl->nlowering++;
	set_bit(NFS4_SLOT_TBL_LOWERING, &tbl->slot_tbl_state);
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_lower_begin);

void nfs4_slot_lower_end(struct nfs4_slot_table *tbl)
{
	lockdep_assert_held(&tbl->slot_tbl_lock);
	trace_nfs4_slot_lower(tbl);		/* the limit after the lower's apply */
	if (!--tbl->nlowering)
		clear_bit_unlock(NFS4_SLOT_TBL_LOWERING,
				 &tbl->slot_tbl_state);		/* B22: R-lower, MP3 */
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_lower_end);

/*
 * The limit: min(target, server highest, populated chunks, table maximum).
 * A raise is one event hold with the release store (B12, G); a lower is a
 * plain store, made only inside nfs4_slot_lower_begin/end (R-lower).
 */
static void nfs41_set_max_slotid_locked(struct nfs4_slot_table *tbl,
		u32 target_highest_slotid, u32 abort_bound)
{
	u32 max_slotid;

	lockdep_assert_held(&tbl->slot_tbl_lock);
	max_slotid = min(NFS4_MAX_SLOT_TABLE - 1, target_highest_slotid);
	if (max_slotid > tbl->server_highest_slotid)
		max_slotid = tbl->server_highest_slotid;
	if (max_slotid > tbl->target_highest_slotid)
		max_slotid = tbl->target_highest_slotid;
	max_slotid = min(max_slotid, abort_bound);
	if (max_slotid > tbl->max_slotid) {
		/* grow: GFP_NOWAIT; a shortfall raises the limit only as far as the populated chunks */
		if (nfs4_slot_populate_locked(tbl, max_slotid))
			max_slotid = min(max_slotid,
					 (u32)(BITS_PER_LONG * tbl->nchunks - 1));
	}
	if (max_slotid > tbl->max_slotid) {
		/* the ids the raise uncovers are clear bits: nothing to re-list */
		nfs4_slot_event_begin(tbl);
		smp_store_release(&tbl->max_slotid, max_slotid);	/* B12: G, R-event, MP1, MP2, SB2, SB6 */
		nfs4_slot_event_end(tbl);
	} else {
		WRITE_ONCE(tbl->max_slotid, max_slotid);	/* a lower: inside R-lower */
	}
}

/* Update the client's idea of target_highest_slotid */
static void nfs41_set_target_slotid_locked(struct nfs4_slot_table *tbl,
		u32 target_highest_slotid)
{
	if (tbl->target_highest_slotid == target_highest_slotid)
		return;
	WRITE_ONCE(tbl->target_highest_slotid, target_highest_slotid);
	/* WRITE_ONCE: nfs4_slot_claim and nfs41_assign_slot read the generation lock-free. */
	WRITE_ONCE(tbl->generation, tbl->generation + 1);
}

/* CB_RECALL_SLOT. Process context, no lock held. */
void nfs41_set_target_slotid(struct nfs4_slot_table *tbl,
		u32 target_highest_slotid)
{
	u32 ask = nfs4_slot_ask(tbl);	/* once: the lowering test and the limit agree */
	bool lowering;

	might_sleep();						/* m21 */
	spin_lock(&tbl->slot_tbl_lock);
	lowering = min(target_highest_slotid, ask) < tbl->max_slotid;
	if (lowering) {
		nfs4_slot_lower_begin(tbl);
		spin_unlock(&tbl->slot_tbl_lock);
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_AFTER_LOWER_BEGIN, NULL);	/* K16 */
		synchronize_rcu();				/* B21: RCU2 */
		spin_lock(&tbl->slot_tbl_lock);
	}
	nfs41_set_target_slotid_locked(tbl, target_highest_slotid);
	WRITE_ONCE(tbl->d_target_highest_slotid, 0);
	WRITE_ONCE(tbl->d2_target_highest_slotid, 0);
	nfs41_set_max_slotid_locked(tbl, target_highest_slotid, ask);
	if (lowering)
		nfs4_slot_lower_end(tbl);
	spin_unlock(&tbl->slot_tbl_lock);
}
EXPORT_SYMBOL_IF_KUNIT(nfs41_set_target_slotid);

/*
 * Retire: lower the limit, full barrier, read-only scan above @highest_slotid.
 * A slot above it in use aborts: server_highest_slotid is unchanged and the
 * limit stays at or below @highest_slotid for this invocation. Returns the
 * bound the caller's limit recomputation must keep: @highest_slotid on abort,
 * else NFS4_MAX_SLOTID.
 */
static u32 nfs41_set_server_slotid_locked(struct nfs4_slot_table *tbl,
		u32 highest_slotid)
{
	u32 w, i;

	lockdep_assert_held(&tbl->slot_tbl_lock);
	if (tbl->server_highest_slotid == highest_slotid)
		return NFS4_MAX_SLOTID;
	if (highest_slotid < tbl->server_highest_slotid) {
		WRITE_ONCE(tbl->max_slotid,
			   min(tbl->max_slotid, highest_slotid));	/* a lower: inside R-lower */
		smp_mb();					/* B11: SB3 */
		if (nfs4_slot_find(tbl, highest_slotid + 1, NFS4_MAX_SLOT_TABLE,
				   true) < NFS4_MAX_SLOT_TABLE)
			return highest_slotid;		/* abort: a slot above is in use */
		/* retire: restart the sequence ids of the populated slots above */
		for (w = (highest_slotid + 1) / BITS_PER_LONG; w < tbl->nchunks; w++) {
			for (i = 0; i < BITS_PER_LONG; i++) {
				struct nfs4_slot *slot = &tbl->chunk[w][i];

				if (slot->slot_nr <= highest_slotid)
					continue;
				WRITE_ONCE(slot->seq_nr, NFS4_SLOT_SEQ_INIT);	/* lock-free reader: nfs4_slot_seqid_in_use */
				slot->seq_nr_highest_sent = NFS4_SLOT_SEQ_INIT;
				slot->seq_nr_last_acked = NFS4_SLOT_SEQ_INIT - 1;
			}
		}
	}
	WRITE_ONCE(tbl->server_highest_slotid, highest_slotid);
	return NFS4_MAX_SLOTID;
}

static s32 nfs41_derivative_target_slotid(s32 s1, s32 s2)
{
	s1 -= s2;
	if (s1 == 0)
		return 0;
	if (s1 < 0)
		return (s1 - 1) >> 1;
	return (s1 + 1) >> 1;
}

static int nfs41_sign_s32(s32 s1)
{
	if (s1 > 0)
		return 1;
	if (s1 < 0)
		return -1;
	return 0;
}

static bool nfs41_same_sign_or_zero_s32(s32 s1, s32 s2)
{
	if (!s1 || !s2)
		return true;
	return nfs41_sign_s32(s1) == nfs41_sign_s32(s2);
}

/* Try to eliminate outliers by checking for sharp changes in the
 * derivatives and second derivatives
 */
static bool nfs41_is_outlier_target_slotid(struct nfs4_slot_table *tbl,
		u32 new_target)
{
	s32 d_target, d2_target;
	bool ret = true;

	d_target = nfs41_derivative_target_slotid(new_target,
			tbl->target_highest_slotid);
	d2_target = nfs41_derivative_target_slotid(d_target,
			tbl->d_target_highest_slotid);
	/* Is first derivative same sign? */
	if (nfs41_same_sign_or_zero_s32(d_target, tbl->d_target_highest_slotid))
		ret = false;
	/* Is second derivative same sign? */
	if (nfs41_same_sign_or_zero_s32(d2_target, tbl->d2_target_highest_slotid))
		ret = false;
	WRITE_ONCE(tbl->d_target_highest_slotid, d_target);
	WRITE_ONCE(tbl->d2_target_highest_slotid, d2_target);
	return ret;
}

/*
 * Would the locked update in nfs41_update_target_slotid() change nothing?
 * With the target unchanged d_target computes to 0, and d2_target to
 * derivative(0, d_old), so both stay 0 only if both already are.  The
 * generation check only gates a server_highest_slotid write, which equality
 * here rules out.  target_highest_slotid is clamped to NFS4_MAX_SLOTID, so
 * nfs41_set_max_slotid_locked() would set min(target, highest, ask).
 *
 * max_slotid staying put means this reply makes no slot allocatable, so
 * there is nothing to hand out: a task sleeps only with no free slot under
 * max_slotid, a freed slot is offered to waiters first, and the only refusal
 * is a drain, whose end serves the table.
 *
 * The max_slotid test cannot fail on its own today: every locked update that
 * leaves d and d2 at zero had the reply equal to the target, and set
 * max_slotid to min(target, server).  It states the condition directly.
 *
 * The reads are not one snapshot.  A concurrent reply may land between them;
 * that only orders this no-op reply before it, as if it had taken the lock
 * first.  Replies have no order of their own to preserve.
 */
static bool nfs41_slotid_update_is_noop(const struct nfs4_slot_table *tbl,
		u32 target_highest_slotid, u32 highest_slotid, u32 ask)
{
	return READ_ONCE(tbl->target_highest_slotid) == target_highest_slotid &&
	       READ_ONCE(tbl->d_target_highest_slotid) == 0 &&
	       READ_ONCE(tbl->d2_target_highest_slotid) == 0 &&
	       READ_ONCE(tbl->server_highest_slotid) == highest_slotid &&
	       READ_ONCE(tbl->max_slotid) == min3(target_highest_slotid,
						  highest_slotid, ask);
}

void nfs41_update_target_slotid(struct nfs4_slot_table *tbl,
		struct nfs4_slot *slot,
		struct nfs4_sequence_res *res)
{
	u32 target_highest_slotid = min(res->sr_target_highest_slotid,
					NFS4_MAX_SLOTID);
	u32 highest_slotid = min(res->sr_highest_slotid, NFS4_MAX_SLOTID);

	u32 ask = nfs4_slot_ask(tbl);	/* once: the no-op test, the lowering test and the limit agree */
	u32 abort_bound = ask;
	bool lowering;

	might_sleep();						/* m21 */
	if (nfs41_slotid_update_is_noop(tbl, target_highest_slotid,
					highest_slotid, ask))
		return;

	spin_lock(&tbl->slot_tbl_lock);
	lowering = min3(target_highest_slotid, highest_slotid, ask) < tbl->max_slotid;	/* may lower: conservative */
	if (lowering) {
		nfs4_slot_lower_begin(tbl);
		spin_unlock(&tbl->slot_tbl_lock);
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_AFTER_LOWER_BEGIN, NULL);	/* K16 */
		synchronize_rcu();				/* B21: RCU2 */
		spin_lock(&tbl->slot_tbl_lock);
	}
	if (!nfs41_is_outlier_target_slotid(tbl, target_highest_slotid))
		nfs41_set_target_slotid_locked(tbl, target_highest_slotid);
	if (tbl->generation == slot->generation)
		abort_bound = min(ask, nfs41_set_server_slotid_locked(tbl, highest_slotid));
	nfs41_set_max_slotid_locked(tbl, target_highest_slotid, abort_bound);
	if (lowering)
		nfs4_slot_lower_end(tbl);
	spin_unlock(&tbl->slot_tbl_lock);
}
EXPORT_SYMBOL_IF_KUNIT(nfs41_update_target_slotid);

/*
 * Initialize or reset the forechannel and backchannel tables
 */
int nfs4_setup_session_slot_tables(struct nfs4_session *ses)
{
	struct nfs4_slot_table *tbl;
	int status;

	dprintk("--> %s\n", __func__);
	/* Fore channel */
	tbl = &ses->fc_slot_table;
	tbl->session = ses;
	WRITE_ONCE(tbl->ask_live, true);	/* before the reset applies the ask */
	status = nfs4_realloc_slot_table(tbl, ses->fc_attrs.max_reqs, NFS4_SLOT_SEQ_INIT);
	if (status || !(ses->flags & SESSION4_BACK_CHAN)) /* -ENOMEM */
		return status;
	/* Back channel */
	tbl = &ses->bc_slot_table;
	tbl->session = ses;
	tbl->by_id = true;
	return nfs4_realloc_slot_table(tbl, ses->bc_attrs.max_reqs, 0);
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_setup_session_slot_tables);

struct nfs4_session *nfs4_alloc_session(struct nfs_client *clp)
{
	struct nfs4_session *session;

	session = kvzalloc(sizeof(*session), GFP_NOFS);
	if (!session)
		return NULL;

	if (nfs4_init_slot_table(&session->fc_slot_table, "ForeChannel Slot table"))
		goto out_free;
	if (nfs4_init_slot_table(&session->bc_slot_table, "BackChannel Slot table"))
		goto out_fc;
	session->session_state = 1<<NFS4_SESSION_INITING;

	session->clp = clp;
	return session;
out_fc:
	nfs4_shutdown_slot_table(&session->fc_slot_table);
out_free:
	kvfree(session);
	return NULL;
}

static void nfs4_destroy_session_slot_tables(struct nfs4_session *session)
{
	nfs4_shutdown_slot_table(&session->fc_slot_table);
	nfs4_shutdown_slot_table(&session->bc_slot_table);
}

void nfs4_destroy_session(struct nfs4_session *session)
{
	struct rpc_xprt *xprt;
	const struct cred *cred;

	cred = nfs4_get_clid_cred(session->clp);
	nfs4_proc_destroy_session(session, cred);
	put_cred(cred);

	rcu_read_lock();
	xprt = rcu_dereference(session->clp->cl_rpcclient->cl_xprt);
	rcu_read_unlock();
	dprintk("%s Destroy backchannel for xprt %p\n",
		__func__, xprt);
	xprt_destroy_backchannel(xprt, NFS41_BC_MIN_CALLBACKS);
	nfs4_destroy_session_slot_tables(session);
	kvfree(session);
}

/*
 * With sessions, the client is not marked ready until after a
 * successful EXCHANGE_ID and CREATE_SESSION.
 *
 * Map errors cl_cons_state errors to EPROTONOSUPPORT to indicate
 * other versions of NFS can be tried.
 */
static int nfs41_check_session_ready(struct nfs_client *clp)
{
	int ret;
	
	if (clp->cl_cons_state == NFS_CS_SESSION_INITING) {
		ret = nfs4_client_recover_expired_lease(clp);
		if (ret)
			return ret;
	}
	if (clp->cl_cons_state < NFS_CS_READY)
		return -EPROTONOSUPPORT;
	smp_rmb();
	return 0;
}

int nfs4_init_session(struct nfs_client *clp)
{
	if (!nfs4_has_session(clp))
		return 0;

	clear_bit(NFS4_SESSION_INITING, &clp->cl_session->session_state);
	return nfs41_check_session_ready(clp);
}

int nfs4_init_ds_session(struct nfs_client *clp, unsigned long lease_time,
			 bool tightly_coupled)
{
	struct nfs4_session *session = clp->cl_session;
	int ret;

	spin_lock(&clp->cl_lock);
	/*
	 * Do not set NFS_CS_CHECK_LEASE_TIME instead set the
	 * DS lease to be equal to the MDS lease.
	 *
	 * A v4.0 DS has no session, so seed the lease every time.
	 */
	if (!session ||
	    test_and_clear_bit(NFS4_SESSION_INITING, &session->session_state)) {
		clp->cl_lease_time = lease_time;
		do_renew_lease(clp, jiffies);	/* lock-free: forward only */
	}
	spin_unlock(&clp->cl_lock);

	if (!session)
		return 0;

	ret = nfs41_check_session_ready(clp);
	if (ret)
		return ret;
	/* Test for the DS role */
	if (tightly_coupled && !is_ds_client(clp))
		return -ENODEV;
	return 0;
}
EXPORT_SYMBOL_GPL(nfs4_init_ds_session);
