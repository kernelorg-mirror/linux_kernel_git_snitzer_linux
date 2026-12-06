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

#define NFSDBG_FACILITY		NFSDBG_STATE

/* Name of every hand-off stripe's wait queue */
#define NFS4_SLOT_WS_QUEUE "NFS4 slot hand-off"

static void nfs4_slot_ws_one_init(struct nfs4_slot_ws *ws, const char *queue)
{
	rpc_init_wait_queue(&ws->q, queue);	/* plain FIFO: a stripe holds only tasks that found no free slot */
}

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

	if (WARN_ON_ONCE(nws <= NFS4_SLOT_WS_CPU0 || nws > NFS4_SLOT_NWS_MAX))
		return -EINVAL;
	tbl->ws = kcalloc(nws, sizeof(*tbl->ws), GFP_NOFS);
	if (!tbl->ws)
		return -ENOMEM;
	for (i = 0; i < nws; i++)
		nfs4_slot_ws_one_init(&tbl->ws[i], NFS4_SLOT_WS_QUEUE);
	tbl->nws = nws;
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_ws_init);

static void nfs4_slot_ws_destroy(struct nfs4_slot_table *tbl)
{
	u32 i;

	for (i = 0; i < tbl->nws; i++)
		rpc_destroy_wait_queue(&tbl->ws[i].q);
	kfree(tbl->ws);
	tbl->ws = NULL;
	tbl->nws = 0;
}

static int nfs4_init_slot_table(struct nfs4_slot_table *tbl, const char *queue)
{
	spin_lock_init(&tbl->slot_tbl_lock);
	init_waitqueue_head(&tbl->slot_waitq);
	WRITE_ONCE(tbl->top, NFS4_MAX_SLOTID);	/* bound = max_slotid until idle puts shrink it */
	nfs4_slot_ws_one_init(&tbl->drain_ws, queue);
	return nfs4_slot_ws_init(tbl, min_t(u32, NFS4_SLOT_WS_CPU0 + nr_cpu_ids,
					    NFS4_SLOT_NWS_MAX));
}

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
 * Rig counters of the top law, read-only: off unless slot_top_stats is set,
 * then one per-CPU increment per event (no shared line, no atomic).  Read all
 * of them, summed over CPUs, from slot_top_counters; the top store rate is
 * the change of shrinks + grows over the reader's interval.
 */
enum {
	NFS4_SLOT_TS_SHRINK,		/* top lowered by an idle put */
	NFS4_SLOT_TS_SHRINK_LOST,	/* shrink cmpxchg lost, or undone for a waiter */
	NFS4_SLOT_TS_SHRINK_DROP,	/* slots the cascade dropped beyond the one */
	NFS4_SLOT_TS_GROW,		/* top raised by a sleeper */
	NFS4_SLOT_TS_GROW_LOST,		/* grow cmpxchg lost: parked */
	NFS4_SLOT_TS_GROW_BIT_SET,	/* grow found the new slot's bit still set */
	NFS4_SLOT_TS_PUT,		/* nfs4_slot_put calls */
	NFS4_SLOT_TS_PUT_IDLE,		/* puts that found no waiter and no drain */
	NFS4_SLOT_TS_SCAN_CLAIM,	/* lock-free claims that set a bit */
	NFS4_SLOT_TS_GIVE_BACK,		/* B26 give-backs */
	NFS4_SLOT_TS_PARK,		/* tasks parked on a hand-off stripe */
	NFS4_SLOT_TS_REFUSED_TOP,	/* hand-offs refused above the bound */
	NFS4_SLOT_TS_NR,
};
static const char * const nfs4_slot_ts_names[NFS4_SLOT_TS_NR] = {
	"shrinks", "shrink_lost", "shrink_drop", "grows", "grow_lost", "grow_bit_set",
	"puts", "puts_idle", "scan_claims", "give_backs", "parks", "refused_top",
};
static DEFINE_PER_CPU(unsigned long [NFS4_SLOT_TS_NR], nfs4_slot_ts);
static bool slot_top_stats __read_mostly;
module_param(slot_top_stats, bool, 0644);
MODULE_PARM_DESC(slot_top_stats, "Count top-law events (rig only; read slot_top_counters)");
static unsigned int slot_top_now;	/* the last table's top after a counted store */
module_param(slot_top_now, uint, 0444);

static __always_inline void nfs4_slot_ts_add(unsigned int c, unsigned long n)
{
	if (unlikely(READ_ONCE(slot_top_stats)))
		this_cpu_add(nfs4_slot_ts[c], n);
}

static int nfs4_slot_ts_get(char *buf, const struct kernel_param *kp)
{
	int len = 0, cpu;
	unsigned int c;

	for (c = 0; c < NFS4_SLOT_TS_NR; c++) {
		unsigned long sum = 0;

		for_each_possible_cpu(cpu)
			sum += per_cpu(nfs4_slot_ts, cpu)[c];
		len += sysfs_emit_at(buf, len, "%s%s=%lu", c ? " " : "",
				     nfs4_slot_ts_names[c], sum);
	}
	len += sysfs_emit_at(buf, len, "\n");
	return len;
}
static const struct kernel_param_ops nfs4_slot_ts_ops = {
	.get = nfs4_slot_ts_get,
};
module_param_cb(slot_top_counters, &nfs4_slot_ts_ops, NULL, 0444);
MODULE_PARM_DESC(slot_top_counters, "Top-law counters, summed over CPUs");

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
 * The stripe of @m, non-zero, that a hand-off of @slot serves: the privileged
 * one first; else this CPU's own stripe (a waiter that slept on this CPU, its
 * lines likely local), except every eighth offer of the slot, which rotates
 * from the slot's cursor so that no stripe starves while its CPU's releases
 * keep serving their own. The rotation's start advances one CPU stripe per
 * rotation, so a non-empty stripe is served within 8 * (nws - NFS4_SLOT_WS_CPU0)
 * offers of the slot, at any stripe count.
 */
static __always_inline u32 nfs4_slot_pick_stripe(struct nfs4_slot_table *tbl,
		struct nfs4_slot *slot, unsigned long m)
{
	u32 r, i;

	if (m & NFS4_SLOT_WS_PRIV_MASK)
		return NFS4_SLOT_WS_PRIV;
	r = slot->rr++;
	if (r & 7) {
		i = nfs4_slot_local_stripe(tbl);
		if (test_bit(i, &m))
			return i;
	}
	i = find_next_bit(&m, tbl->nws,
			  NFS4_SLOT_WS_CPU0 + (r >> 3) % (tbl->nws - NFS4_SLOT_WS_CPU0));
	if (i >= tbl->nws)
		i = find_first_bit(&m, tbl->nws);
	return i;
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

	if (slot->slot_nr > nfs4_slot_bound(tbl)) {	/* above top: cleared, never passed down the queue */
		nfs4_slot_ts_add(NFS4_SLOT_TS_REFUSED_TOP, 1);
		return false;
	}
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
 * R-hand. The caller owns @slot's bit. True if a waiter now owns it.
 * @held: the caller holds slot_tbl_lock and every stripe lock (R-event); the woken
 * task is then collected on @woken (through its free tk_wait.list) for
 * nfs4_slot_event_end, else it is started here.
 */
static __always_inline bool nfs41_offer_slot(struct nfs4_slot_table *tbl,
		struct nfs4_slot *slot, bool held, struct list_head *woken)
{
	unsigned long m;

	while ((m = nfs4_slot_eligible(tbl)) != 0) {
		struct rpc_task *task, *start = NULL;
		struct nfs4_slot_ws *ws;
		bool refused;
		u32 i;

		i = nfs4_slot_pick_stripe(tbl, slot, m);
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_AFTER_ELIGIBLE, slot);	/* K14 */
		ws = &tbl->ws[i];
		if (!held)
			spin_lock(&ws->q.lock);
		task = rpc_wake_up_first_deferred_locked(&ws->q, nfs41_assign_slot,
							 slot, &start);
		if (!READ_ONCE(ws->q.qlen))
			clear_bit(i, &tbl->waiters);
		refused = !task && READ_ONCE(ws->q.qlen);
		if (!held)
			spin_unlock(&ws->q.lock);
		if (task) {
			if (start && held)
				list_add_tail(&start->u.tk_wait.list, woken);
			else if (start)
				rpc_wake_up_finish_deferred(start);
			return true;
		}
		if (refused)
			return false;
	}
	return false;
}

/* Hand @slot, whose bit the caller owns, to one waiter; false if none took it. */
bool nfs4_slot_offer(struct nfs4_slot_table *tbl, struct nfs4_slot *slot)
{
	return nfs41_offer_slot(tbl, slot, false, NULL);
}

/*
 * Hand @slots[0..n), whose bits the caller owns, to waiters, taking each
 * stripe's queue lock once for as many as it can serve. Returns how many
 * slots are left, always slots[0..ret): the caller gives each back with
 * nfs4_slot_put(), as for a false nfs4_slot_offer().
 */
unsigned int nfs4_slot_offer_many(struct nfs4_slot_table *tbl,
		struct nfs4_slot **slots, unsigned int n)
{
	unsigned long m;

	while (n && (m = nfs4_slot_eligible(tbl)) != 0) {
		struct rpc_task *task, *start, *next;
		struct nfs4_slot_ws *ws;
		LIST_HEAD(woken);
		bool refused = false;
		u32 i;

		i = nfs4_slot_pick_stripe(tbl, slots[0], m);
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_AFTER_ELIGIBLE, slots[n - 1]);	/* K14 */
		ws = &tbl->ws[i];
		spin_lock(&ws->q.lock);
		while (n) {
			start = NULL;
			task = rpc_wake_up_first_deferred_locked(&ws->q, nfs41_assign_slot,
								 slots[n - 1], &start);
			if (!task) {
				refused = READ_ONCE(ws->q.qlen);
				break;
			}
			n--;
			if (start)
				list_add_tail(&start->u.tk_wait.list, &woken);
		}
		if (!READ_ONCE(ws->q.qlen))
			clear_bit(i, &tbl->waiters);
		spin_unlock(&ws->q.lock);
		list_for_each_entry_safe(start, next, &woken, u.tk_wait.list) {
			NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_BEFORE_FINISH, start);	/* K18 */
			list_del(&start->u.tk_wait.list);
			rpc_wake_up_finish_deferred(start);
		}
		if (refused)
			break;
	}
	return n;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_offer_many);

/*
 * R-claim. Lock-free, also while a lower is pending. Returns a slot or NULL.
 * Non-privileged fore-channel requests and the unheld serve loop only.
 * The limit is read again after the bit is set (B26). A lower stores the limit
 * under slot_tbl_lock at any time relative to a claim, so the scan's limit may
 * be stale at the set; a bit found above the limit is given back before the
 * slot is touched, and the pass starts again from bit 0 under the new limit.
 * The whole claim is inside one RCU section entered with DRAINING clear, so
 * the drain's grace period covers it.
 * One pass per claim: the words are read once in order, and a lost cmpxchg
 * retries in the same word with the returned value.
 */
struct nfs4_slot *nfs4_slot_claim(struct nfs4_slot_table *tbl)
{
	struct nfs4_slot *slot = NULL;
	u32 max, id;

	rcu_read_lock();						/* B1: R-claim, Q, RCU1 */
	if (!(smp_load_acquire(&tbl->slot_tbl_state) &
	      BIT(NFS4_SLOT_TBL_DRAINING))) {				/* B23 (r5, replaces B2): Q, RCU2, RCU3, MP3 */
		for (;;) {
			u32 w;

			NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_CLAIM_SCAN, NULL);	/* K2: once per pass */
			max = nfs4_slot_bound(tbl);
			for (w = 0; w <= max / BITS_PER_LONG; w++) {
				unsigned long v = READ_ONCE(tbl->used_slots[w]);

				do {
					if (v == ~0UL)
						break;			/* witnessed full: next word, same pass */
					id = w * BITS_PER_LONG + __ffs(~v);
					if (id > max)
						goto out;
					NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_AFTER_SCAN, NULL);	/* K16 */
					RCU_LOCKDEP_WARN(!rcu_read_lock_held(),
							 "slot bit set outside RCU");	/* B3: M4 */
					if (try_cmpxchg(&tbl->used_slots[w], &v, v | BIT_MASK(id)))	/* B4: a full barrier; v is fresh on failure */
						goto set;
				} while (1);
			}
			break;
set:
			NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_CLAIM_RECHECK, NULL);	/* K20 */
			/*
			 * B26 stays against max_slotid, not the bound: a bit above
			 * a just-lowered top is legal (the server holds the slot)
			 * and is cleared at its release, never handed on.
			 */
			if (unlikely(id > READ_ONCE(tbl->max_slotid))) {	/* B26: SB3 with B11; lowered since the scan */
				nfs4_slot_ts_add(NFS4_SLOT_TS_GIVE_BACK, 1);
				WARN_ON_ONCE(!test_and_clear_bit(id, tbl->used_slots));	/* never touched, never handed out; full barrier as B8 */
				nfs4_slot_waitq_wake(tbl);		/* a drain or a callback wait may have read the bit */
				/*
				 * A raise between B26 and the clear serves with
				 * this bit still set, so it may leave it free
				 * below the new limit while tasks wait. The new
				 * pass closes that: it starts after the clear's
				 * barrier, reads the raised limit and scans words
				 * in order from 0, so it takes this bit or a lower
				 * one, or finds another party holding it. This
				 * needs the loop to have no exit before the pass:
				 * do not re-test DRAINING (B23) inside it.
				 */
				continue;				/* a new pass from bit 0 (P-low per pass) */
			}
			slot = nfs4_slot_at(tbl, id);			/* R-touch: first touch after the set */
			NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_CLAIM_SET, slot);	/* K2 */
			slot->generation = READ_ONCE(tbl->generation);
			nfs4_slot_ts_add(NFS4_SLOT_TS_SCAN_CLAIM, 1);
			break;						/* kept: Lemma S, id <= limit at B26, after the set */
		}
	}
out:
	rcu_read_unlock();						/* B6: the only unlock */
	return slot;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_claim);

/* R-priv. The only other set; the caller holds slot_tbl_lock. */
static struct nfs4_slot *__nfs4_slot_claim_locked(struct nfs4_slot_table *tbl)
{
	struct nfs4_slot *slot;
	u32 max, id;

	lockdep_assert_held(&tbl->slot_tbl_lock);
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_CLAIM_SCAN, NULL);	/* K2 */
	max = nfs4_slot_bound(tbl);
	do
		id = nfs4_slot_first_free(tbl, max);
	while (id <= max && test_and_set_bit(id, tbl->used_slots));	/* B7: by lock */
	if (id > max)
		return NULL;
	slot = nfs4_slot_at(tbl, id);
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_CLAIM_SET, slot);	/* K2 */
	slot->generation = tbl->generation;
	return slot;
}

/* R-bc. The back channel's set: the slot the server named; caller holds slot_tbl_lock. */
struct nfs4_slot *nfs4_slot_claim_id_locked(struct nfs4_slot_table *tbl, u32 slotid)
{
	struct nfs4_slot *slot;

	lockdep_assert_held(&tbl->slot_tbl_lock);
	if (slotid > tbl->max_slotid || test_and_set_bit(slotid, tbl->used_slots))	/* B24 */
		return NULL;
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
	bool first = true;

	for (;;) {
		struct nfs4_slot *slot;
		unsigned long m;
		bool draining;

		if (id != NFS4_NO_SLOT) {
			WARN_ON_ONCE(!test_and_clear_bit(id, tbl->used_slots));	/* B8: SB1, SB4-SB7 */
			if (!held)
				nfs4_slot_waitq_wake(tbl);	/* full barrier: B8 (SB4); held: after the stripe unlocks (m14) */
		}
		id = NFS4_NO_SLOT;
		m = READ_ONCE(tbl->waiters);				/* B9: SB1, SB7 */
		draining = nfs4_slot_tbl_draining(tbl);
		if (!m && first && !draining)
			return true;
		first = false;
		if (draining)
			m &= NFS4_SLOT_WS_PRIV_MASK;	/* as nfs4_slot_eligible() */
		if (!m)
			return false;
		if (held)
			slot = __nfs4_slot_claim_locked(tbl);		/* r5: every waiter; the event holds the lock */
		else
			slot = (m & NFS4_SLOT_WS_PRIV_MASK) ? nfs4_slot_claim_locked(tbl) :
					 nfs4_slot_claim(tbl);
		if (!slot)
			return false;		/* every in-range bit read set, or draining */
		if (!nfs41_offer_slot(tbl, slot, held, woken)) {
			NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_SERVE_REFUSED, slot);	/* K2 */
			id = slot->slot_nr;	/* refused: cleared by the next pass */
		}
	}
}

/*
 * R-put. Never entered with slot_tbl_lock held (R-lock). Returns true when the
 * put found no waiter and no drain (nfs4_slot_serve); the v4.1 fore-channel
 * callers then call nfs4_slot_top_shrink(). The back channel and v4.0 ignore it.
 */
bool nfs4_slot_put(struct nfs4_slot_table *tbl, u32 slotid)
{
	bool idle = nfs4_slot_serve(tbl, slotid, false, NULL);

	nfs4_slot_ts_add(NFS4_SLOT_TS_PUT, 1);
	if (idle) {
		nfs4_slot_ts_add(NFS4_SLOT_TS_PUT_IDLE, 1);
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_PUT_IDLE, NULL);	/* between B9 and the shrink */
	}
	return idle;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_put);

/*
 * Shrink: one idle release lowers top by one, from min(top, max_slotid), then
 * past the free slots just below in the same bitmap word, never under the
 * floor. A lost cmpxchg does nothing: the next idle release tries again. A bit
 * read transiently clear (a put between B8 and a re-claim) may let top fall
 * below a slot in flight; that slot is cleared at its release, not handed on.
 *
 * top never falls while a task is parked (M3). The put's serve pass read no
 * waiter, but a get may park after it. After the cmpxchg the shrink re-reads
 * the waiters word; a successful cmpxchg is a full barrier, pairing with the
 * sleeper's B10 (publish its waiters bit, smp_mb, read the bound). Store
 * buffering is excluded: either this load sees the bit, and top goes back up
 * to at least t (a concurrent shrink may have lowered it further, a grow may
 * have raised it), or the sleeper's bound read sees the lowered top, so top
 * fell before it parked. A sleeper that parked against the lowered bound had
 * every slot at or below it in flight; each is handed on at its release.
 */
void nfs4_slot_top_shrink(struct nfs4_slot_table *tbl)
{
	u32 t = READ_ONCE(tbl->top);
	u32 te = min(t, READ_ONCE(tbl->max_slotid));
	unsigned long v;
	u32 n, w;

	if (te <= NFS4_SLOT_TOP_FLOOR)
		return;
	n = te - 1;
	w = n / BITS_PER_LONG;
	v = READ_ONCE(tbl->used_slots[w]) & BITMAP_LAST_WORD_MASK(n + 1);
	if (!v)
		n = w * BITS_PER_LONG;
	else
		n = min(n, w * BITS_PER_LONG + __fls(v) + 1);
	n = max(n, NFS4_SLOT_TOP_FLOOR);	/* 511 is bit 63 of word 7 */
	if (cmpxchg(&tbl->top, t, n) != t) {
		nfs4_slot_ts_add(NFS4_SLOT_TS_SHRINK_LOST, 1);
		return;
	}
	if (unlikely(READ_ONCE(tbl->waiters))) {	/* after the cmpxchg's barrier: pairs with B10 */
		u32 cur = n;

		while (cur < t && !try_cmpxchg(&tbl->top, &cur, t))
			;
		nfs4_slot_ts_add(NFS4_SLOT_TS_SHRINK_LOST, 1);
		return;
	}
	nfs4_slot_ts_add(NFS4_SLOT_TS_SHRINK, 1);
	nfs4_slot_ts_add(NFS4_SLOT_TS_SHRINK_DROP, te - 1 - n);
	if (unlikely(READ_ONCE(slot_top_stats)))
		WRITE_ONCE(slot_top_now, n);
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
	struct rpc_task *task, *n;
	LIST_HEAD(woken);
	u32 i;

	smp_mb();							/* B13: SB2, SB6 */
	nfs4_slot_serve(tbl, NFS4_NO_SLOT, true, &woken);
	for (i = tbl->nws; i-- > 0; )
		spin_unlock(&tbl->ws[i].q.lock);
	list_for_each_entry_safe(task, n, &woken, u.tk_wait.list) {	/* m14: after the stripe unlocks */
		NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_BEFORE_FINISH, task);	/* K18 */
		list_del(&task->u.tk_wait.list);
		rpc_wake_up_finish_deferred(task);
	}
	nfs4_slot_waitq_wake(tbl);	/* the event's change (barrier B13), the held serve's clears (B8) */
}

/*
 * Grow, under @ws's lock, for a non-privileged sleeper that found no slot at or
 * below the bound (site 1: its rescan; site 2: B-3a, I-full against the bound).
 * Raise top by one when the estimated queue is at least max(1, top / 32), top
 * is below max_slotid, and no privileged waiter is parked. One load of top: a
 * second could see it lowered or raised by more than one. No bit is set here:
 * the caller returns false and the task retries through nfs4_slot_claim(),
 * which carries every guard of a set and takes the lowest free slot.
 */
static bool nfs4_slot_top_grow(struct nfs4_slot_table *tbl, struct nfs4_slot_ws *ws)
{
	unsigned long m = READ_ONCE(tbl->waiters);
	u32 raw = READ_ONCE(tbl->top);
	u32 t = max(raw, NFS4_SLOT_TOP_FLOOR);

	if (t >= READ_ONCE(tbl->max_slotid) || (m & NFS4_SLOT_WS_PRIV_MASK))
		return false;
	if ((u32)(ws->q.qlen + 1) * hweight_long(m) < t / 32)
		return false;
	if (cmpxchg(&tbl->top, raw, t + 1) != raw) {
		nfs4_slot_ts_add(NFS4_SLOT_TS_GROW_LOST, 1);
		return false;
	}
	nfs4_slot_ts_add(NFS4_SLOT_TS_GROW, 1);
	if (unlikely(READ_ONCE(slot_top_stats))) {
		if (test_bit(t + 1, tbl->used_slots))
			nfs4_slot_ts_add(NFS4_SLOT_TS_GROW_BIT_SET, 1);
		WRITE_ONCE(slot_top_now, t + 1);
	}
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
	u32 i, max;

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
	ws = &tbl->ws[i];
	spin_lock(&ws->q.lock);
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_PUBLISH, task);	/* K2 */
	/*
	 * B-3a: behind a waiter, park with no rescan. I-full: a non-empty stripe
	 * has its waiters bit set and its first member parked by the rescan below,
	 * so no slot <= max was available to this task: a slot freed while the
	 * stripe is non-empty is re-claimed lowest-first and handed down the queue.
	 * The privileged stripe keeps the rescan: its waiters gate no claim (a
	 * privileged get always claims first), so a privileged waiter proves nothing.
	 */
	if (!priv && ws->q.qlen) {
		if (may_grow && *may_grow && nfs4_slot_top_grow(tbl, ws)) {	/* site 2: the stripe stays published */
			*may_grow = false;
			goto grown;
		}
		rpc_sleep_on_locked(&ws->q, task, NULL);
		spin_unlock(&ws->q.lock);
		nfs4_slot_ts_add(NFS4_SLOT_TS_PARK, 1);
		return true;
	}
	if (!test_bit(i, &tbl->waiters))
		set_bit(i, &tbl->waiters);	/* publish; no write when already set */
	smp_mb();							/* B10: SB1, SB2 */
	max = nfs4_slot_bound(tbl);					/* after B10, never hoisted (m1) */
	if ((!priv && nfs4_slot_tbl_draining(tbl)) ||
	    nfs4_slot_first_free(tbl, max) <= max) {
		if (!READ_ONCE(ws->q.qlen))
			clear_bit(i, &tbl->waiters);
		spin_unlock(&ws->q.lock);
		return false;
	}
	if (!priv && may_grow && *may_grow && nfs4_slot_top_grow(tbl, ws)) {	/* site 1: unpublish as above */
		*may_grow = false;
		if (!READ_ONCE(ws->q.qlen))
			clear_bit(i, &tbl->waiters);
		goto grown;
	}
	rpc_sleep_on_locked(&ws->q, task, NULL);
	spin_unlock(&ws->q.lock);
	nfs4_slot_ts_add(NFS4_SLOT_TS_PARK, 1);
	return true;
grown:
	spin_unlock(&ws->q.lock);
	NFS4_SLOT_KUNIT_HOOK(tbl, NFS4_SLOT_HOOK_GROWN, task);
	return false;
}
EXPORT_SYMBOL_IF_KUNIT(nfs4_slot_sleep);

/*
 * R-get. A slot for @task, or NULL when @task is queued (on a hand-off stripe, or
 * on the drain queue). A non-privileged request that sees a sleeper does not
 * scan: it goes to nfs4_slot_sleep(). If its stripe already has a sleeper it
 * queues at once, with no barrier and no rescan (B-3a, I-full). Otherwise the
 * rescan after publishing (B10) either queues it, or finds a slot <= max free
 * (the waiters bit was stale, or a release cleared a bit), and then the claim
 * runs ungated. So a new arrival that finds the table full queues behind the
 * sleepers and pays at most one scan, none behind a sleeper on its own stripe.
 * Once its rescan has seen a slot free, its ungated claim may take a bit a
 * release has just cleared, ahead of a sleeper on another stripe, as on BASE.
 * When the waiters bit is set but a slot is free and the stripe is empty, the
 * gate costs the stripe lock, a full barrier and the rescan before the claim.
 * A privileged request always claims first.
 */
struct nfs4_slot *nfs4_slot_get(struct nfs4_slot_table *tbl, struct rpc_task *task,
		const struct nfs4_sequence_args *args)
{
	bool priv = args->sa_privileged;
	bool gate = !priv;
	bool may_grow = true;	/* one top grow per get (m7: keep the raise, park) */

	for (;;) {
		struct nfs4_slot *slot;

		if (!gate || !READ_ONCE(tbl->waiters)) {
			slot = priv ? nfs4_slot_claim_locked(tbl) : nfs4_slot_claim(tbl);
			if (slot)
				return slot;
		}
		if (nfs4_slot_sleep(tbl, task, args, &may_grow))
			return NULL;
		gate = false;	/* the rescan saw a free slot <= max, or a drain ended */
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
	WRITE_ONCE(tbl->max_slotid, server_highest_slotid);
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
	u32 i;

	for (i = 0; i < tbl->nws; i++) {
		spin_lock(&tbl->ws[i].q.lock);
		rpc_wake_up_locked(&tbl->ws[i].q);
		if (!READ_ONCE(tbl->ws[i].q.qlen))
			clear_bit(i, &tbl->waiters);
		spin_unlock(&tbl->ws[i].q.lock);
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

	for (w = 0; w < tbl->nchunks; w++) {
		kfree(tbl->chunk[w]);
		tbl->chunk[w] = NULL;
	}
	tbl->nchunks = 0;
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
	bool lowering;

	might_sleep();						/* m21 */
	spin_lock(&tbl->slot_tbl_lock);
	lowering = target_highest_slotid < tbl->max_slotid;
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
	nfs41_set_max_slotid_locked(tbl, target_highest_slotid, NFS4_MAX_SLOTID);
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
 * nfs41_set_max_slotid_locked() would set min(target, highest).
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
		u32 target_highest_slotid, u32 highest_slotid)
{
	return READ_ONCE(tbl->target_highest_slotid) == target_highest_slotid &&
	       READ_ONCE(tbl->d_target_highest_slotid) == 0 &&
	       READ_ONCE(tbl->d2_target_highest_slotid) == 0 &&
	       READ_ONCE(tbl->server_highest_slotid) == highest_slotid &&
	       READ_ONCE(tbl->max_slotid) == min(target_highest_slotid,
						 highest_slotid);
}

void nfs41_update_target_slotid(struct nfs4_slot_table *tbl,
		struct nfs4_slot *slot,
		struct nfs4_sequence_res *res)
{
	u32 target_highest_slotid = min(res->sr_target_highest_slotid,
					NFS4_MAX_SLOTID);
	u32 highest_slotid = min(res->sr_highest_slotid, NFS4_MAX_SLOTID);

	u32 abort_bound = NFS4_MAX_SLOTID;
	bool lowering;

	might_sleep();						/* m21 */
	if (nfs41_slotid_update_is_noop(tbl, target_highest_slotid,
					highest_slotid))
		return;

	spin_lock(&tbl->slot_tbl_lock);
	lowering = min(target_highest_slotid, highest_slotid) < tbl->max_slotid;	/* may lower: conservative */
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
		abort_bound = nfs41_set_server_slotid_locked(tbl, highest_slotid);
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
	status = nfs4_realloc_slot_table(tbl, ses->fc_attrs.max_reqs, NFS4_SLOT_SEQ_INIT);
	if (status || !(ses->flags & SESSION4_BACK_CHAN)) /* -ENOMEM */
		return status;
	/* Back channel */
	tbl = &ses->bc_slot_table;
	tbl->session = ses;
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
