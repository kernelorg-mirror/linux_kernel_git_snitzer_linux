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
#define NFS4_DEF_SLOT_TABLE_SIZE (64U)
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
 * Inside that grant the fore channel claims at or below top, the max-free-slot
 * law (card 1913): a release that finds no waiter lowers top by one, a sleeper
 * behind a queue of at least top / 32 raises it by one, and claims never go
 * above min(max_slotid, max(top, NFS4_SLOT_TOP_FLOOR)) (nfs4_slot_bound).
 */
#define NFS4_MAX_SLOT_TABLE (65536U)
#define NFS4_MAX_SLOTID (NFS4_MAX_SLOT_TABLE - 1U)
/* The lowest top the bound honours: 512 slots (card 1913) */
#define NFS4_SLOT_TOP_FLOOR (511U)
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
	u32			rr;		/* holder-written stripe cursor */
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

/*
 * One wait stripe: a plain FIFO whose waiters-mask bit tracks queue emptiness.
 * q.lock is the stripe lock: it guards the waiters bit and the queue together,
 * so a sleep or a hand-off takes one lock, not two.
 */
struct nfs4_slot_ws {
	struct rpc_wait_queue	q;
} ____cacheline_aligned;

#define SLOT_TABLE_SZ DIV_ROUND_UP(NFS4_MAX_SLOT_TABLE, BITS_PER_LONG)
struct nfs4_slot_table {
	/* read-mostly */
	struct nfs4_session *session;		/* Parent session */
	u32		max_slotid;		/* Max allowed slotid value */
	u32		target_highest_slotid;	/* Server max_slot target */
	u32		server_highest_slotid;	/* Server highest slotid */
	s32		d_target_highest_slotid; /* Derivative */
	s32		d2_target_highest_slotid; /* 2nd derivative */
	unsigned long	generation;		/* Generation counter for
						   target_highest_slotid */
	unsigned long	slot_tbl_state;		/* DRAINING, LOWERING */
	u32		nws;			/* stripe count, at most NFS4_SLOT_NWS_MAX */
	u32		nchunks;		/* populated chunks; written under slot_tbl_lock */
	struct nfs4_slot_ws *ws;		/* privileged, then by-CPU stripes (NFS4_SLOT_WS_*) */
	/* chunk[w]: BITS_PER_LONG slots, the slots of used_slots word w */
	struct nfs4_slot *chunk[SLOT_TABLE_SZ];
	/* waiters and top share this line: waiters written when a stripe goes empty <-> non-empty, top at release/grow rate */
	unsigned long	waiters ____cacheline_aligned; /* bit i: ws[i] may have a sleeper */
	u32		top;			/* max-free-slot law; with waiters: read by every gate, stored by idle puts */
	wait_queue_head_t	slot_waitq;	/* drain and referring-call sleepers */
	/* own lines: written per op only below a full table */
	unsigned long   used_slots[SLOT_TABLE_SZ] ____cacheline_aligned; /* used/unused bitmap */
	/* cold */
	spinlock_t	slot_tbl_lock ____cacheline_aligned;
	u32		nlowering;		/* lowers waiting for or inside their grace period */
	struct nfs4_slot_ws drain_ws;		/* non-privileged tasks parked by DRAINING */
};

/* top shares the waiters line: the gate already loads it, the shrinking put has just read it (B9) */
static_assert(offsetof(struct nfs4_slot_table, top) / SMP_CACHE_BYTES ==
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
enum nfs4_slot_hook_point {
	NFS4_SLOT_HOOK_AFTER_SCAN,	/* nfs4_slot_claim: between the scan and the set */
	NFS4_SLOT_HOOK_AFTER_LOWER_BEGIN,	/* C1c: after nfs4_slot_lower_begin */
	/* K2 oracle points; @arg is the slot or the task named below */
	NFS4_SLOT_HOOK_CLAIM_SCAN,	/* before a claim's scan (B4, B7): the selection snapshot */
	NFS4_SLOT_HOOK_CLAIM_SET,	/* after a claim's bit set (B4, B7), @arg slot: take count, ghost mark, P-low check */
	NFS4_SLOT_HOOK_PUBLISH,		/* nfs4_slot_sleep, under ws->q.lock before the B-3a check and the publish, @arg task: the waiter's snapshot */
	NFS4_SLOT_HOOK_ASSIGN,		/* nfs41_assign_slot success, under ws->q.lock, @arg task: P-low at the assign instant, ghost keep */
	NFS4_SLOT_HOOK_SERVE_REFUSED,	/* nfs4_slot_serve: the claimed bit found no waiter, @arg slot: ghost give-up */
	NFS4_SLOT_HOOK_BEFORE_FINISH,	/* K18: nfs4_slot_event_end, a woken task collected and not yet finished, @arg task */
	NFS4_SLOT_HOOK_CLAIM_RECHECK,	/* K20: lock-free claim, bit set, before the limit is read again (B26) */
	NFS4_SLOT_HOOK_AFTER_ELIGIBLE,	/* K14: offer, eligibility read, before the assign; @arg slot */
	NFS4_SLOT_HOOK_PUT_IDLE,	/* top: nfs4_slot_put found no waiter at B9, before the caller's shrink */
	NFS4_SLOT_HOOK_GROWN,		/* top: nfs4_slot_sleep raised top, stripe unlocked, before the retry; @arg task */
};
extern void (*nfs4_slot_kunit_hook)(struct nfs4_slot_table *tbl, unsigned int point,
				    const void *arg);
#define NFS4_SLOT_KUNIT_HOOK(tbl, point, arg) do {			\
	void (*__h)(struct nfs4_slot_table *, unsigned int,		\
		    const void *) = READ_ONCE(nfs4_slot_kunit_hook);	\
	if (__h)							\
		__h(tbl, point, arg);					\
} while (0)
#else
#define NFS4_SLOT_KUNIT_HOOK(tbl, point, arg) do { } while (0)
#endif

extern struct nfs4_slot *nfs4_slot_claim(struct nfs4_slot_table *tbl);
extern struct nfs4_slot *nfs4_slot_claim_locked(struct nfs4_slot_table *tbl);
extern struct nfs4_slot *nfs4_slot_claim_id_locked(struct nfs4_slot_table *tbl, u32 slotid);
extern bool nfs4_slot_offer(struct nfs4_slot_table *tbl, struct nfs4_slot *slot);
extern unsigned int nfs4_slot_offer_many(struct nfs4_slot_table *tbl,
		struct nfs4_slot **slots, unsigned int n);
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
 * nfs4_slot_serve B8, nfs4_slot_event_end B13 then B8, nfs41_release_slot B26.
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
