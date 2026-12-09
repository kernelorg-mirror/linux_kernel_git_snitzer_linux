/* SPDX-License-Identifier: GPL-2.0 */
/*
 * fs/nfs/nfs4session.h
 *
 * Copyright (c) 2012 Trond Myklebust <Trond.Myklebust@netapp.com>
 *
 */
#ifndef __LINUX_FS_NFS_NFS4SESSION_H
#define __LINUX_FS_NFS_NFS4SESSION_H

/* maximum number of slots to use */
/* The ceiling of top: the highest top slotid */
#define NFS4_SLOT_TOP_FIXED 49151U
#define NFS4_DEF_SLOT_TABLE_SIZE 16384U	/* max_session_slots default: CREATE_SESSION's ask, the default in-flight bound */
#define NFS4_DEF_CB_SLOT_TABLE_SIZE (16U)
/*
 * The most slots one session uses, whatever the server grants.  One session
 * moves at most slots / round-trip requests per second (Little's law), so
 * this bounds the IOPS of a single mount.  65536 covers every slot count
 * max_session_slots (an unsigned short) can request and every slotid the
 * server can grant up to nfsd's per-session maximum, also 65536.  Fixed cost
 * per table is the used_slots bitmap and the chunk pointers (16 KiB), so the
 * session is allocated with kvzalloc(); slot structs are allocated one
 * BITS_PER_LONG chunk at a time as the server raises the target
 * (nfs41_set_max_slotid_locked), so memory follows the grant: 4 MiB of slots
 * at a full 65536-slot grant on 64-byte cachelines.
 * Inside that grant the fore channel claims at or below top, the stepped
 * demand bound: once per hold an idle release lowers top toward
 * max(D_prev, D) + max(NFS4_SLOT_TB_K, D / 32), D the slots in use, by at most a fixed
 * NFS4_SLOT_SHRINK_STEP (nfs4_slot_top_shrink); a get whose stripe queues enough
 * raises it by one step max(64, top / 32) up to the ceiling
 * min(NFS4_SLOT_TOP_FIXED, max_slotid) (nfs4_slot_top_grow); claims never go
 * above min(max_slotid, max(top, NFS4_SLOT_TOP_FLOOR)) (nfs4_slot_bound).
 * Below the bound a free id is a clear bit in used_slots and nothing else
 * (the token-bucket count): test_and_set_bit is the only arbiter of a take. A
 * take tries its CPU's hint (the id this CPU last put), one random word of
 * [0, T], the rest of that word's cacheline, a second random line, then the
 * window (T, T + NFS4_SLOT_TB_WIN]; ids are clamped to the bound. T =
 * roundup(count + NFS4_SLOT_TB_K, NFS4_SLOT_TB_Q), count the in-use estimate
 * flushed from a stripe's drift when it reaches +NFS4_SLOT_TB_B (takes) or
 * -NFS4_SLOT_TB_BN (puts); a flush raises T to the formula at once but
 * lowers it only when T is more than Q above it. A FAST take that went to
 * the window or missed raises T: one take per crossing wins the store of T
 * from the value it read to that + Q clamped to [formula, formula + Q]. A
 * miss first recounts, once per value of T: every stripe's drift goes into
 * the count (nfs4_slot_tb_recount), since unflushed takes can leave it up to
 * nws * (B - 1) below inuse, more than K at 64 stripes. T,
 * the hint and the counts are advisory: no correctness rests on them. A sleeper's supply read
 * and its FULL retry use find_first_zero_bit. A take's id stays within
 * nfs4_slot_excess_bound of inuse: only unflushed puts (negative drift) leave
 * the count above inuse.
 */
#define NFS4_MAX_SLOT_TABLE (65536U)
#define NFS4_MAX_SLOTID (NFS4_MAX_SLOT_TABLE - 1U)
/* The lowest top the bound honours: 64 slots */
#define NFS4_SLOT_TOP_FLOOR (63U)
/*
 * One hold lowers top by at most this many ids, so the put-back
 * re-lists at most this many; SETTLE at the 10 ms hold: 24575 -> 96 ~3.83 s
 * (ceil(24479 / 64) holds); from the 49151 ceiling ~7.67 s.
 */
#define NFS4_SLOT_SHRINK_STEP (64U)
/* One grow from top @t, the bound's headroom max(64, D / 32) at D = t */
#define NFS4_SLOT_GROW_STEP(t) max(64U, (u32)(t) / 32)
/*
 * T's headroom K over the count, T's quantum Q, the drift flush at
 * +B (takes) and at -BN (puts), the window above T
 */
#define NFS4_SLOT_TB_K		512U
#define NFS4_SLOT_TB_Q		128U
#define NFS4_SLOT_TB_B		20
#define NFS4_SLOT_TB_BN		12
#define NFS4_SLOT_TB_WIN	256U
#define NFS4_NO_SLOT ((u32)-1)
/* NFSv4.0 has no session: its transport slot table is fully populated at setup */
#define NFS40_SLOT_TABLE_SIZE (1024U)

#if IS_ENABLED(CONFIG_NFS_V4)

/* Sessions slot seqid.  Owned by the holder of its used_slots bit. */
struct nfs4_slot {
	struct nfs4_slot_table	*table;
	unsigned long		generation;
	u32			slot_nr;
	u32		 	seq_nr;
	u32		 	seq_nr_last_acked;
	u32		 	seq_nr_highest_sent;
	u8			home;		/* the taker's stripe: the put decs its tb_drift */
	unsigned int		privileged : 1,
				seq_done : 1;
} ____cacheline_aligned;

/* Sessions */
enum nfs4_slot_tbl_state {
	NFS4_SLOT_TBL_DRAINING,
	NFS4_SLOT_TBL_LOWERING,	/* R-lower: a lower is waiting for or inside its grace period */
};

/* The stripe-count maximum; the waiters mask is one word.  Defined once. */
#define NFS4_SLOT_NWS_MAX	BITS_PER_LONG

/*
 * Hand-off stripes: ws[NFS4_SLOT_WS_PRIV] is the privileged one, its waiters
 * bit NFS4_SLOT_WS_PRIV_MASK; the by-CPU stripes start at NFS4_SLOT_WS_CPU0.
 * Defined once.
 */
#define NFS4_SLOT_WS_PRIV	0U
#define NFS4_SLOT_WS_PRIV_MASK	BIT(NFS4_SLOT_WS_PRIV)
#define NFS4_SLOT_WS_CPU0	(NFS4_SLOT_WS_PRIV + 1U)
#define NFS4_SLOT_WS_HANDING	0	/* bit in nfs4_slot_ws.hand */
#define NFS4_SLOT_SWEEP_ARMED	0	/* bit in nfs4_slot_table.sweep_armed */
#define NFS4_SLOT_TB_RECOUNTED	1	/* bit in sweep_armed: a FAST miss recounted at this T */

/*
 * One wait stripe: a plain FIFO whose waiters-mask bit tracks queue emptiness.
 * q.lock is the stripe lock: it guards the waiters bit and the queue together,
 * so a sleep or a hand-off takes one lock, not two.
 */
struct nfs4_slot_ws {
	struct rpc_wait_queue	q;
	/*
	 * Bit NFS4_SLOT_WS_HANDING: an unheld hand-off (nfs4_slot_hand) is in
	 * progress on this stripe. Owned by nfs4session.c, never by sunrpc: a
	 * second offerer that finds it set skips the stripe (no spin on another
	 * offerer); the owner re-checks after it clears it (SB-T).
	 */
	unsigned long		hand;
	/*
	 * CPU stripes' lock-free parks (nfs4_slot_park_task), own line: written
	 * by parkers, absorbed into q under q.lock, on the hot path only by the
	 * hand owner and only when q's FIFO is empty.
	 */
	struct llist_head	in ____cacheline_aligned;
	/*
	 * takes on this stripe less puts of ids whose home is this
	 * stripe, not yet flushed to tbl->tb_count. Own line.
	 */
	atomic_t		tb_drift ____cacheline_aligned;
} ____cacheline_aligned;

#define SLOT_TABLE_SZ DIV_ROUND_UP(NFS4_MAX_SLOT_TABLE, BITS_PER_LONG)

/* Per CPU per table: one line, the one inuse already dirties */
struct nfs4_slot_pcpu {
	int	inuse;	/* +1 per bit set, -1 per bit clear, on the CPU that does it */
	u32	hint1;	/* the id this CPU last put + 1, 0 = none (TB-2) */
	u32	rnd;	/* xorshift32 state, never 0 */
};

/*
 * Proof counters (nfs4_slot_pk_key, on only while the
 * nfs4_slot_hold event is enabled; enable it before the mount, or inuse
 * misses the slots held at the enable). inuse: +1 per bit set, -1 per bit
 * clear, one shared atomic; a take inc's it before its T load. Per hold,
 * reset by xchg at the evaluation: peak, max_excess (max of id - (inuse at
 * the take's T load - 1), floor 0), max_id, the takes by source, the drift
 * flushes, the T stores, the ffz runs (FULL takes and supply reads) and the
 * words each take read (w[]: 1, 2, 3-8, 9-16, more; a tried hint is one word,
 * an empty or unused hint none) and the forced T steps (raises).
 */
enum {
	NFS4_SLOT_PK_HINT,	/* the CPU's hint (trace takes_low) */
	NFS4_SLOT_PK_PROBE,	/* random word, its line, second line (takes_high) */
	NFS4_SLOT_PK_WIN,	/* the window above T, or a FULL take's ffz (takes_first) */
	NFS4_SLOT_PK_NTIER
};
#define NFS4_SLOT_PK_NW	5
struct nfs4_slot_pk {
	atomic_t	inuse;
	atomic_t	peak;
	atomic_t	max_excess;
	atomic_t	max_id;
	atomic_t	ntake[NFS4_SLOT_PK_NTIER];
	atomic_t	flushes;
	atomic_t	t_stores;
	atomic_t	ffz;
	atomic_t	w[NFS4_SLOT_PK_NW];
	atomic_t	raises;		/* forced T steps (nfs4_slot_tb_raise) */
};
/* One hold's snapshot, as nfs4_slot_hold emits it */
struct nfs4_slot_pk_snap {
	int		inuse, peak, max_excess, max_id;
	unsigned int	ntake[NFS4_SLOT_PK_NTIER], flushes;
	unsigned int	tb_count;	/* the flushed in-use estimate, floor 0 */
	unsigned int	t_stores, ffz, w[NFS4_SLOT_PK_NW];
	unsigned int	raises;
};
extern int nfs4_slot_pk_reg(void);
extern void nfs4_slot_pk_unreg(void);

struct nfs4_slot_table {
	/* read-mostly */
	struct nfs4_session *session;		/* Parent session */
	u32		max_slotid;		/* Max allowed slotid value */
	u32		target_highest_slotid;	/* Server max_slot target */
	u32		server_highest_slotid;	/* Server highest slotid */
	s32		d_target_highest_slotid; /* Derivative */
	s32		d2_target_highest_slotid; /* 2nd derivative */
	bool		ask_live;		/* fore channel: max_slotid <= max_session_slots - 1, read live (nfs4_slot_ask) */
	unsigned long	generation;		/* Generation counter for
						   target_highest_slotid */
	struct nfs4_slot_pcpu __percpu *pc;	/* per CPU: inuse (D = the sum), hint1, rnd */
	unsigned long	slot_tbl_state;		/* DRAINING, LOWERING */
	u32		nws;			/* stripe count, at most NFS4_SLOT_NWS_MAX */
	u32		nchunks;		/* populated chunks; written under slot_tbl_lock */
	struct nfs4_slot_ws *ws;		/* privileged, then by-CPU stripes (NFS4_SLOT_WS_*) */
	/*
	 * sa_highest_slotid as SEQUENCE sends it (nfs4_slot_sa_highest): raised
	 * by a claim above it, lowered by one exact scan per NFS4_SLOT_SA_HOLD.
	 * Read-mostly, so no encode loads a used_slots line.
	 */
	u32		sa_highest;
	unsigned long	sa_highest_stamp;	/* jiffies of the last scan */
	/* chunk[w]: BITS_PER_LONG slots, the slots of used_slots word w */
	struct nfs4_slot *chunk[SLOT_TABLE_SZ];
	/* waiters and top share this line: waiters written when a stripe goes empty <-> non-empty, top at release/grow rate */
	unsigned long	waiters ____cacheline_aligned; /* bit i: ws[i] may have a sleeper */
	u32		top;			/* max-free-slot law; with waiters: read by every gate, stored by idle puts */
	/* T: ids <= tb_t are a take's probe range; read by every take and put, stored at a flush that moves it */
	u32		tb_t;
	/*
	 * bit NFS4_SLOT_SWEEP_ARMED: sweep queued; set by a gated release that read waiters.
	 * bit NFS4_SLOT_TB_RECOUNTED: set by a FAST miss's recount, cleared by a store of
	 *   tb_t or by a FAST take whose retry also missed.
	 */
	unsigned long	sweep_armed;
	unsigned long	top_stamp;		/* jiffies of the last top change or hold evaluation, at most one store per jiffy: the shrink hold */
	u32		d_prev;			/* D sampled by the previous hold evaluation (nfs4_slot_top_shrink) */
	wait_queue_head_t	slot_waitq;	/* drain and referring-call sleepers */
	bool		by_id;			/* back channel: claimed by id, no counter, no hint */
	/* the flushed in-use estimate; written at the flush rate, never on tb_t's line */
	atomic_t	tb_count ____cacheline_aligned;
	/* own lines: written per op only below a full table */
	unsigned long   used_slots[SLOT_TABLE_SZ] ____cacheline_aligned; /* used/unused bitmap */
	/* cold */
	spinlock_t	slot_tbl_lock ____cacheline_aligned;
	u32		nlowering;		/* lowers waiting for or inside their grace period */
	struct nfs4_slot_ws drain_ws;		/* non-privileged tasks parked by DRAINING */
	struct delayed_work sweep;		/* hand turn gate: serves waiters a gated release left beside a free id */
	/* proof only: written while nfs4_slot_pk_key is on (nfs4_slot_hold enabled); own line */
	struct nfs4_slot_pk pk ____cacheline_aligned;
};

/*
 * The per-take excess bound (pk trace excess_bound): a take's id - inuse <
 * K + 3Q + WIN + nws * (BN - 1) + nr_cpu_ids * BN. Every tb_cnt caller runs
 * in task context with preemption off, so a CPU has at most one put in flight.
 * - formula < count + K + Q, and T <= formula + Q once no flush or raise is
 *   in flight; a raise whose count read went stale (flushes landed between its
 *   read and its cmpxchg) leaves T at most one more Q above until it or the
 *   next flush re-stores T (nfs4_slot_tb_raise). A take reaches T + WIN.
 * - count - inuse is the negated sum of the put drifts not yet in the count:
 *   at most BN - 1 on each stripe, and per CPU inside a put's flush (from its
 *   drift add past -BN until its count add) at most BN more, the drift it
 *   carries off and the one put that crossed. A FAST miss's recount
 *   (nfs4_slot_tb_recount) carries one stripe's drift at a time, like a
 *   put's flush, within its CPU's BN: it runs inside a take, so that CPU has
 *   no put in flight; a drift at or past -BN it takes is one a crossing put
 *   would have carried, and that put's xchg then carries none. A positive
 *   drift only lowers it.
 */
static inline u32 nfs4_slot_excess_bound(const struct nfs4_slot_table *tbl)
{
	return NFS4_SLOT_TB_K + 3 * NFS4_SLOT_TB_Q + NFS4_SLOT_TB_WIN +
	       tbl->nws * (NFS4_SLOT_TB_BN - 1) + nr_cpu_ids * NFS4_SLOT_TB_BN;
}

/* top shares the waiters line: the gate already loads it, the shrinking put has just read it (B9) */
static_assert(offsetof(struct nfs4_slot_table, top) / SMP_CACHE_BYTES ==
	      offsetof(struct nfs4_slot_table, waiters) / SMP_CACHE_BYTES);
/* tb_t too: every take and put loads the line already */
static_assert(offsetof(struct nfs4_slot_table, tb_t) / SMP_CACHE_BYTES ==
	      offsetof(struct nfs4_slot_table, waiters) / SMP_CACHE_BYTES);
/* sweep_armed too: the gated release has just read waiters (no spare waiters bit: nws may be BITS_PER_LONG) */
static_assert(offsetof(struct nfs4_slot_table, sweep_armed) / SMP_CACHE_BYTES ==
	      offsetof(struct nfs4_slot_table, waiters) / SMP_CACHE_BYTES);

/*
 * The claim bound: no claim and no hand-off goes above it.  The floor is
 * applied here, so a raise of max_slotid never leaves the bound below the
 * floor and no raise stores top.  A sleeper reads it after its publish (B10).
 */
static inline u32 nfs4_slot_bound(const struct nfs4_slot_table *tbl)
{
	return min(READ_ONCE(tbl->max_slotid),
		   max(READ_ONCE(tbl->top), NFS4_SLOT_TOP_FLOOR));
}

/*
 * Session related parameters
 */
struct nfs4_session {
	struct nfs4_sessionid		sess_id;
	u32				flags;
	unsigned long			session_state;
	u32				hash_alg;
	u32				ssv_len;

	/* The fore and back channel */
	struct nfs4_channel_attrs	fc_attrs;
	struct nfs4_slot_table		fc_slot_table;
	struct nfs4_channel_attrs	bc_attrs;
	struct nfs4_slot_table		bc_slot_table;
	struct nfs_client		*clp;
};

enum nfs4_session_state {
	NFS4_SESSION_INITING,
	NFS4_SESSION_ESTABLISHED,
};

extern int nfs4_setup_slot_table(struct nfs4_slot_table *tbl,
		unsigned int max_reqs, const char *queue);
extern void nfs4_shutdown_slot_table(struct nfs4_slot_table *tbl);
extern int nfs4_slot_ws_init(struct nfs4_slot_table *tbl, u32 nws);
extern struct nfs4_slot *nfs4_lookup_slot(struct nfs4_slot_table *tbl, u32 slotid);
extern int nfs4_slot_wait_on_seqid(struct nfs4_slot_table *tbl,
		u32 slotid, u32 seq_nr,
		unsigned long timeout);
extern int nfs4_slot_tbl_drain(struct nfs4_slot_table *tbl, bool quiesce_claimers);
extern void nfs4_slot_tbl_end_drain(struct nfs4_slot_table *tbl);

/*
 * K16: KUnit test hook points. Compiles to nothing unless CONFIG_KUNIT; the
 * hook is NULL outside a test.
 */
#if IS_ENABLED(CONFIG_KUNIT)
/* Grow threshold and shrink hold (nfs4session.c): fixed, written only by KUnit */
extern unsigned int nfs4_slot_grow_permille;
extern unsigned int nfs4_slot_grow_min;
extern unsigned int nfs4_slot_shrink_hold_ms;

enum nfs4_slot_hook_point {
	NFS4_SLOT_HOOK_AFTER_SCAN,	/* nfs4_slot_claim: between the take of an id and its set */
	NFS4_SLOT_HOOK_AFTER_LOWER_BEGIN,	/* C1c: after nfs4_slot_lower_begin */
	/* K2 oracle points; @arg is the slot or the task named below */
	NFS4_SLOT_HOOK_CLAIM_SCAN,	/* before a claim's scan (B4, B7): the selection snapshot */
	NFS4_SLOT_HOOK_CLAIM_SET,	/* after a claim's bit set (B4, B7), @arg slot: take count, ghost mark, lowest-first check */
	NFS4_SLOT_HOOK_PUBLISH,		/* nfs4_slot_sleep, under ws->q.lock before the behind-a-waiter check and the publish, @arg task: the waiter's snapshot */
	NFS4_SLOT_HOOK_ASSIGN,		/* nfs41_assign_slot success, under ws->q.lock, @arg task: lowest-first at the assign instant, ghost keep */
	NFS4_SLOT_HOOK_SERVE_REFUSED,	/* nfs4_slot_serve: the claimed bit found no waiter, @arg slot: ghost give-up */
	NFS4_SLOT_HOOK_BEFORE_FINISH,	/* K18: nfs4_slot_event_end, a woken task collected and not yet finished, @arg task */
	NFS4_SLOT_HOOK_CLAIM_RECHECK,	/* K20: lock-free claim, bit set, before the limit is read again (B26) */
	NFS4_SLOT_HOOK_AFTER_ELIGIBLE,	/* K14: offer, eligibility read, before the assign; @arg slot */
	NFS4_SLOT_HOOK_GROW_READ,	/* top: nfs4_slot_top_grow read top, before its cmpxchg */
	NFS4_SLOT_HOOK_GROWN,		/* top: nfs4_slot_sleep's grow returned true (raised top, or saw it risen), stripe unlocked, before the retry; @arg task */
	NFS4_SLOT_HOOK_SHRINK_WINDOW,	/* top: nfs4_slot_top_shrink chose a lower top, before its cmpxchg */
	NFS4_SLOT_HOOK_PARK_FIRST,	/* nfs4_slot_sleep parks a task first on its stripe, stripe locked, @arg task */
	NFS4_SLOT_HOOK_TRYLOCK_FAIL,	/* an unheld hand-off skipped a stripe whose hand bit another offerer holds, @arg stripe index */
	NFS4_SLOT_HOOK_HAND_LOCKED,	/* an unheld hand-off holds a stripe lock, before its first wake, @arg stripe index */
	NFS4_SLOT_HOOK_HAND_UNLOCK,	/* an unheld hand-off, its last pull done, before the stripe unlock, @arg stripe index */
	NFS4_SLOT_HOOK_PUT_CLEARED,	/* a put cleared its bit (B8) and woke the drain, before its hint and counter, @arg slot */
	NFS4_SLOT_HOOK_PARK_ADDED,	/* nfs4_slot_park_task pushed @arg task on ws->in, before the publish */
	NFS4_SLOT_HOOK_SERVE_BEFORE_WAITERS,	/* nfs4_slot_serve: id cleared (B8), before the waiters read (B9), @arg slot */
	NFS4_SLOT_HOOK_PARK_PUBLISHED,	/* nfs4_slot_park_task published its waiters bit, before the drain and supply reads, @arg task */
	NFS4_SLOT_HOOK_PULLED,		/* an unheld hand-off pulled @arg slot, stripe locked, before its assign */
	NFS4_SLOT_HOOK_SA_SCANNED,	/* nfs4_slot_sa_rescan's first scan done, before its cmpxchg down */
	NFS4_SLOT_HOOK_PK_HOLD,		/* pk: a hold evaluation took its snapshot, @arg the nfs4_slot_pk_snap */
	NFS4_SLOT_HOOK_PUT_WINDOW,	/* nfs4_slot_serve: inside the put window (preempt off), after the bit clear, before the hint; must not sleep (K-C9), @arg slot */
	NFS4_SLOT_HOOK_TB_RECOUNT,	/* nfs4_slot_tb_recount entry: a FAST miss took the recount gate (take window, preempt off) */
};
DECLARE_PER_CPU(u32, nfs4_slot_offer_cursor);
extern bool nfs4_slot_kunit_every_turn;	/* KUnit only: every release pass is a hand turn */
extern void (*nfs4_slot_kunit_hook)(struct nfs4_slot_table *tbl, unsigned int point,
				    const void *arg);
extern void nfs4_slot_kunit_fill(struct nfs4_slot_table *tbl, u32 lo, u32 hi);
extern void nfs4_slot_kunit_tb_raise(struct nfs4_slot_table *tbl, u32 cur);
extern void nfs4_slot_kunit_tb_cnt(struct nfs4_slot_table *tbl, u32 stripe, int delta);
extern u32 nfs4_slot_inuse_sum(const struct nfs4_slot_table *tbl);
#define NFS4_SLOT_KUNIT_HOOK(tbl, point, arg) do {			\
	void (*__h)(struct nfs4_slot_table *, unsigned int,		\
		    const void *) = READ_ONCE(nfs4_slot_kunit_hook);	\
	if (__h)							\
		__h(tbl, point, arg);					\
} while (0)
#else
#define NFS4_SLOT_KUNIT_HOOK(tbl, point, arg) do { } while (0)
#endif

extern struct nfs4_slot *nfs4_slot_claim(struct nfs4_slot_table *tbl, bool full);
extern struct nfs4_slot *nfs4_slot_claim_locked(struct nfs4_slot_table *tbl);
extern struct nfs4_slot *nfs4_slot_claim_id_locked(struct nfs4_slot_table *tbl, u32 slotid);
extern bool nfs4_slot_offer(struct nfs4_slot_table *tbl, struct nfs4_slot *slot);
struct rpc_leg_batch;
extern unsigned int nfs4_slot_offer_many(struct nfs4_slot_table *tbl,
		struct nfs4_slot **slots, unsigned int n, struct rpc_leg_batch *b);
extern bool nfs4_slot_put(struct nfs4_slot_table *tbl, u32 slotid);
extern void nfs4_slot_top_shrink(struct nfs4_slot_table *tbl, u32 slotid);
extern bool nfs4_slot_sleep(struct nfs4_slot_table *tbl, struct rpc_task *task,
		const struct nfs4_sequence_args *args, bool *may_grow);
extern struct nfs4_slot *nfs4_slot_get(struct nfs4_slot_table *tbl,
		struct rpc_task *task, const struct nfs4_sequence_args *args);
extern void nfs4_slot_event_begin(struct nfs4_slot_table *tbl);
extern void nfs4_slot_event_end(struct nfs4_slot_table *tbl);
extern void nfs4_slot_tbl_wake_all(struct nfs4_slot_table *tbl);
/*
 * The one waker for slot_waitq (drain and referring-call sleepers). Precondition: the
 * caller has executed a full barrier after the change the waiter tests (used_slots or a
 * seq_nr), so the plain waiter check cannot be ordered before that change; this pairs
 * with the sleeper's queue-then-test in wait_event (SB pair). The barrier per caller:
 * nfs4_slot_serve B8, nfs4_slot_event_end B13 then B8, nfs41_release_slot B26,
 * nfs4_slot_hand's refusal clear (test_and_clear_bit).
 */
static inline void nfs4_slot_waitq_wake(struct nfs4_slot_table *tbl)
{
	if (waitqueue_active(&tbl->slot_waitq))
		wake_up_all(&tbl->slot_waitq);
}
/* C1c: lower/retire */
extern void nfs4_slot_lower_begin(struct nfs4_slot_table *tbl);
extern void nfs4_slot_lower_end(struct nfs4_slot_table *tbl);

static inline bool nfs4_slot_tbl_draining(struct nfs4_slot_table *tbl)
{
	return !!test_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
}

static inline bool nfs4_test_locked_slot(const struct nfs4_slot_table *tbl,
		u32 slotid)
{
	return !!test_bit(slotid, tbl->used_slots);
}

/*
 * The scans of used_slots. Lock-free claims and puts change these words with atomic
 * RMWs while a scan runs, so each word is read once with READ_ONCE() (LKMM marked
 * access; the litmus tests' READ_ONCE(*slot), the model's find_first_zero()/find_last()).
 * The lowest bit in [@start, @nbits) that is @used, else @nbits: find_next_bit() and
 * find_next_zero_bit(), same loop.
 */
static inline u32 nfs4_slot_find(const struct nfs4_slot_table *tbl, u32 start,
		u32 nbits, bool used)
{
	unsigned long flip = used ? 0UL : ~0UL;
	u32 w = start / BITS_PER_LONG;
	unsigned long v;

	if (start >= nbits)
		return nbits;
	v = (READ_ONCE(tbl->used_slots[w]) ^ flip) & BITMAP_FIRST_WORD_MASK(start);
	while (!v) {
		if (++w * BITS_PER_LONG >= nbits)
			return nbits;
		v = READ_ONCE(tbl->used_slots[w]) ^ flip;
	}
	return min_t(u32, w * BITS_PER_LONG + __ffs(v), nbits);
}

/* The lowest free slot in [0, @max], else a value above @max. */
static inline u32 nfs4_slot_first_free(const struct nfs4_slot_table *tbl, u32 max)
{
	return nfs4_slot_find(tbl, 0, max + 1, false);
}

static inline bool nfs4_slot_tbl_empty(const struct nfs4_slot_table *tbl)
{
	return nfs4_slot_find(tbl, 0, NFS4_MAX_SLOT_TABLE, true) == NFS4_MAX_SLOT_TABLE;
}

/*
 * The highest used slot (sa_highest_slotid), else NFS4_MAX_SLOT_TABLE: find_last_bit().
 * Only populated words can hold a set bit, so the scan starts at nchunks, not at the
 * table maximum.  A bit is set only in a chunk the setter saw installed (Invariant G):
 * nfs4_slot_chunk_install_locked() stores nchunks before nfs41_set_max_slotid_locked()
 * publishes the raised limit with smp_store_release() (B12), and a setter claims only
 * below a limit it loaded.  Every setter of used_slots is test_and_set_bit() (B4, B7,
 * B24), a value-returning atomic RMW and so fully ordered on every architecture; no
 * set_bit() sets one.  The setter's and the caller's own sets thus order the nchunks
 * store before this load, so a bit the word reads below could observe lies in a chunk
 * this read of nchunks already counts.
 */
static_assert(NFS4_MAX_SLOT_TABLE % BITS_PER_LONG == 0);	/* whole words, as find_last_bit() */
static inline u32 nfs4_slot_last_used(const struct nfs4_slot_table *tbl)
{
	u32 w = READ_ONCE(tbl->nchunks);

	while (w-- > 0) {
		unsigned long v = READ_ONCE(tbl->used_slots[w]);

		if (v)
			return w * BITS_PER_LONG + __fls(v);
	}
	return NFS4_MAX_SLOT_TABLE;
}

/*
 * sa_highest_slotid for a SEQUENCE on slot @own.  nfs4_slot_last_used() reads
 * the top used_slots word, a line every claim and put of its 512 slots
 * writes: at a full table with puts running each encode took that line from
 * another CPU.  The cached value is at or above every bit a claim set: the
 * claim raises it after its test_and_set_bit() (B4), and the one lower per
 * hold is followed by a second scan (nfs4_slot_sa_rescan).  So the value sent
 * is the exact highest used slot of some instant in the last hold, or a slot
 * claimed since; never below @own.
 */
#define NFS4_SLOT_SA_HOLD	max(1UL, (unsigned long)HZ / 100)
extern void nfs4_slot_sa_rescan(struct nfs4_slot_table *tbl);
static inline u32 nfs4_slot_sa_highest(struct nfs4_slot_table *tbl, u32 own)
{
	unsigned long s = READ_ONCE(tbl->sa_highest_stamp);

	if (unlikely(time_after(jiffies, s + NFS4_SLOT_SA_HOLD)) &&
	    try_cmpxchg(&tbl->sa_highest_stamp, &s, jiffies))
		nfs4_slot_sa_rescan(tbl);
	return max(READ_ONCE(tbl->sa_highest), own);
}

static inline struct nfs4_session *nfs4_get_session(const struct nfs_client *clp)
{
	return clp->cl_session;
}

extern void nfs41_set_target_slotid(struct nfs4_slot_table *tbl,
		u32 target_highest_slotid);
extern void nfs41_update_target_slotid(struct nfs4_slot_table *tbl,
		struct nfs4_slot *slot,
		struct nfs4_sequence_res *res);

extern int nfs4_setup_session_slot_tables(struct nfs4_session *ses);

extern struct nfs4_session *nfs4_alloc_session(struct nfs_client *clp);
extern void nfs4_destroy_session(struct nfs4_session *session);
extern int nfs4_init_session(struct nfs_client *clp);
extern int nfs4_init_ds_session(struct nfs_client *clp, unsigned long lease_time,
				bool tightly_coupled);

/*
 * Determine if sessions are in use.
 */
static inline int nfs4_has_session(const struct nfs_client *clp)
{
	if (clp->cl_session)
		return 1;
	return 0;
}

static inline int nfs4_has_persistent_session(const struct nfs_client *clp)
{
	if (nfs4_has_session(clp))
		return (clp->cl_session->flags & SESSION4_PERSIST);
	return 0;
}

static inline void nfs4_copy_sessionid(struct nfs4_sessionid *dst,
		const struct nfs4_sessionid *src)
{
	memcpy(dst->data, src->data, NFS4_MAX_SESSIONID_LEN);
}

/*
 * nfs_session_id_hash - calculate the crc32 hash for the session id
 * @session - pointer to session
 */
#define nfs_session_id_hash(sess_id) \
	(~crc32_le(0xFFFFFFFF, &(sess_id)->data[0], sizeof((sess_id)->data)))

#endif /* IS_ENABLED(CONFIG_NFS_V4) */
#endif /* __LINUX_FS_NFS_NFS4SESSION_H */
