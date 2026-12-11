/* SPDX-License-Identifier: GPL-2.0 */
/*
 * linux/include/linux/sunrpc/svc_xprt.h
 *
 * RPC server transport I/O
 */

#ifndef SUNRPC_SVC_XPRT_H
#define SUNRPC_SVC_XPRT_H

#include <linux/sunrpc/svc.h>
#include <linux/percpu_counter.h>
#include <linux/llist.h>
#include <linux/workqueue.h>

struct module;

struct svc_call_peek;

struct svc_xprt_ops {
	struct svc_xprt	*(*xpo_create)(struct svc_serv *,
				       struct net *net,
				       struct sockaddr *, int,
				       int);
	struct svc_xprt	*(*xpo_accept)(struct svc_xprt *);
	int		(*xpo_has_wspace)(struct svc_xprt *);
	int		(*xpo_recvfrom)(struct svc_rqst *);
	int		(*xpo_sendto)(struct svc_rqst *);
	/* xpo_sendto() for a caller that holds xpt_mutex (rtc send FIFO) */
	int		(*xpo_sendto_locked)(struct svc_rqst *);
	/*
	 * Send several replies, in order, with xpt_mutex held, putting
	 * each one's result (bytes sent or a negative errno) in the
	 * array.  Optional: the rtc send FIFO otherwise sends each with
	 * xpo_sendto_locked().
	 */
	void		(*xpo_sendto_batch)(struct svc_xprt *xprt,
					    struct svc_rqst **rqstps,
					    unsigned int n, bool more_on,
					    bool more, int *status);
	/*
	 * Release xpt_mutex taken for xpo_sendto_locked().  A transport
	 * whose other senders queue records for the mutex holder (TCP
	 * flat combining) sends none of them here: it hands the holder's
	 * role to the oldest queued sender.  Optional: without it the
	 * caller does mutex_unlock().
	 */
	void		(*xpo_send_unlock)(struct svc_xprt *);
	int		(*xpo_result_payload)(struct svc_rqst *, unsigned int,
					      unsigned int);
	void		(*xpo_release_ctxt)(struct svc_xprt *xprt, void *ctxt);
	void		(*xpo_release_payload)(struct svc_rqst *rqstp);
	int		(*xpo_bounce_payload)(struct svc_rqst *rqstp,
					      const struct xdr_buf *payload,
					      unsigned int align,
					      unsigned int mem_align,
					      struct bio_vec *bvec,
					      unsigned int bvec_size);
	void		(*xpo_bounce_done)(struct svc_rqst *rqstp,
					   struct bio_vec *bvec,
					   unsigned int nvecs);
	int		(*xpo_rx_region_read)(struct svc_rqst *rqstp,
					      unsigned int pages);
	void		(*xpo_rx_region_unconfine)(struct svc_rqst *rqstp,
						   bool served);
	void		(*xpo_rx_region_park_free)(struct svc_rx_region_park *park);
	void		(*xpo_detach)(struct svc_xprt *);
	void		(*xpo_free)(struct svc_xprt *);
	void		(*xpo_kill_temp_xprt)(struct svc_xprt *);
	void		(*xpo_handshake)(struct svc_xprt *xprt);
	/*
	 * Let the transport's socket reuse the pages of sent replies once
	 * the device has sent them (tcp_sock_set_tx_volatile()).  Returns
	 * the socket, or NULL if it cannot.  May sleep.
	 */
	struct sock	*(*xpo_tx_volatile)(struct svc_xprt *xprt);
	/*
	 * Read the next call's header (struct svc_call_peek) without
	 * consuming it.  Called with XPT_BUSY held; must not sleep.
	 * Returns 0; -ENODATA when the socket holds nothing, or
	 * -EINPROGRESS when a fresh record has not all of its header in
	 * yet, either with XPT_DATA cleared unless more data came since,
	 * so that the arrival of the rest enqueues the transport again; or
	 * -EAGAIN when the header is not at hand otherwise.
	 */
	int		(*xpo_peek_call)(struct svc_xprt *xprt,
					 struct svc_call_peek *pk);
};

/*
 * A call's header as xpo_peek_call() reads it.  For an NFSv4 COMPOUND
 * (prog 100003, vers 4, proc 1) the transport also reads the COMPOUND
 * header after the credential, verifier and tag, and the first opnums
 * it can place without decoding an op's arguments: op[1] only after a
 * SEQUENCE (fixed-size arguments), op[2] only after SEQUENCE, PUTFH.
 * An opnum not read is 0, which no operation has.
 */
struct svc_call_peek {
	u32	prog;
	u32	vers;
	u32	proc;
	u32	flavor;
	u32	minorversion;
	u32	opcnt;
	u32	ops[3];
};

/*
 * A TCP peek reads a call header's words; for an NFSv4 COMPOUND only, it
 * reads again up to the window that holds a usual AUTH_UNIX credential,
 * an empty tag, SEQUENCE and a PUTFH with an nfsd file handle.
 */
#define SVC_TCP_PEEK_HDR_WORDS	8
#define SVC_TCP_PEEK_WORDS	64

/* Also classifies a call a thread received (svc_rtc_note_call()) */
int svc_tcp_peek_parse(const __be32 *w, unsigned int len,
		       struct svc_call_peek *pk);

struct svc_xprt_class {
	const char		*xcl_name;
	struct module		*xcl_owner;
	const struct svc_xprt_ops *xcl_ops;
	struct list_head	xcl_list;
	u32			xcl_max_payload;
	int			xcl_ident;
	u32			xcl_flags;
/* Set only on classes whose xpo_has_wspace() reads xpt_reserved */
#define SVC_XPRT_FLAG_WSPACE_RESERVE	BIT(0)
};

/*
 * This is embedded in an object that wants a callback before deleting
 * an xprt; intended for use by NFSv4.1, which needs to know when a
 * client's tcp connection (and hence possibly a backchannel) goes away.
 */
struct svc_xpt_user {
	struct list_head list;
	void (*callback)(struct svc_xpt_user *);
};

struct svc_xprt {
	struct svc_xprt_class	*xpt_class;
	const struct svc_xprt_ops *xpt_ops;
	struct kref		xpt_ref;
	ktime_t			xpt_qtime;
	struct list_head	xpt_list;
	struct lwq_node		xpt_ready;
	unsigned long		xpt_flags;

	struct svc_serv		*xpt_server;	/* service for transport */
	atomic_t		xpt_reserved;	/* outq space rsvd, UDP only */
	atomic_t		xpt_nr_rqsts;	/* Number of requests */
	struct mutex		xpt_mutex;	/* to serialize sending data */
	spinlock_t		xpt_lock;	/* protects sk_deferred
						 * and xpt_auth_cache */
	void			*xpt_auth_cache;/* auth cache */
	struct list_head	xpt_deferred;	/* deferred requests that need
						 * to be revisted */
	struct sockaddr_storage	xpt_local;	/* local address */
	size_t			xpt_locallen;	/* length of address */
	struct sockaddr_storage	xpt_remote;	/* remote peer's address */
	size_t			xpt_remotelen;	/* length of address */
	char			xpt_remotebuf[INET6_ADDRSTRLEN + 10];
	struct list_head	xpt_users;	/* callbacks on free */

	struct net		*xpt_net;
	netns_tracker		ns_tracker;
	const struct cred	*xpt_cred;
	struct rpc_xprt		*xpt_bc_xprt;	/* NFSv4.1 backchannel */
	struct rpc_xprt_switch	*xpt_bc_xps;	/* NFSv4.1 backchannel */
	struct svc_rtc_conn	*xpt_rtc;	/* run-to-completion work item */
	atomic64_t		xpt_nfsd4_conn_gen; /* nfsd4_conn_bound() hit */
	int			xpt_home_cpu;	/* CPU whose pool takes its work, or -1 */
};

/*
 * Run-to-completion (rtc) offer hook.
 *
 * An upper layer (nfsd) may register one hook per svc_serv.  While it is
 * registered, each connected TCP transport gets a per-connection work item
 * that runs on the CPU that received its data.  svc_xprt_enqueue() queues
 * that work item instead of waking a thread; the work item offers the
 * transport to the hook and, when the hook declines, hands the transport to
 * a thread exactly as svc_xprt_enqueue() would have.  A call the hook
 * serves is received, decoded and submitted (lookup-only, IOCB_NOWAIT) on
 * the work item; its reply is encoded on the work item after
 * svc_rtc_complete() and sent through the per-connection FIFO, one
 * xpt_mutex hold per batch.  A lookup miss or -EAGAIN hands the received
 * call to an nfsd thread (svc_pool.sp_rtc_rqsts), which reruns it.
 */
enum svc_rtc_reason {
	SVC_RTC_FB_NO_HOOK,		/* no hook registered */
	SVC_RTC_FB_XPRT_STATE,		/* close, conn, handshake, deferred */
	SVC_RTC_FB_STOPPING,		/* transport being torn down */
	SVC_RTC_FB_DECLINED,		/* hook declined the transport */
	SVC_RTC_FB_NO_PEEK,		/* call header not peekable (partial, TLS) */
	SVC_RTC_FB_NOT_FAST,		/* hook does not serve this call */
	SVC_RTC_FB_POOL_EMPTY,		/* every pool rqst is in use */
	SVC_RTC_FB_NO_SLOT,		/* per-connection request limit */
	SVC_RTC_FB_NO_MEM,		/* receive pages not allocated (GFP_NOWAIT) */
	SVC_RTC_FB_AUTH,		/* peeked cred flavor not the hook's */
	SVC_RTC_FB_MISS,		/* cache lookup would upcall or wait */
	SVC_RTC_FB_FILE_MISS,		/* no open file in the file cache */
	SVC_RTC_FB_UNALIGNED,		/* not a direct-I/O-able READ */
	SVC_RTC_FB_EAGAIN_SUBMIT,	/* IOCB_NOWAIT submit said -EAGAIN */
	SVC_RTC_FB_EAGAIN_COMPLETE,	/* async completion said -EAGAIN */
	SVC_RTC_FB_REGION_PARK,		/* READ payload region would park */
	SVC_RTC_FB_WRITE_MODE,		/* WRITE the thread path does differently */
	SVC_RTC_FB_NOWAIT_ERR,		/* NOWAIT I/O error or short write */
	SVC_RTC_FB_SB_FROZEN,		/* WRITE: sb_start_write_trylock() failed */
	SVC_RTC_FB_NO_DIO_WQ,		/* no superblock DIO completion workqueue */
	SVC_RTC_FB_STABLE,		/* WRITE: DATA_SYNC/FILE_SYNC (IOCB_DSYNC) */
	SVC_RTC_FB_CONN_FULL,		/* SVC_RTC_CONN_PARKED calls parked */
	SVC_RTC_FB_SERV_FULL,		/* svc_rtc_parked_max() calls parked */
	SVC_RTC_FB_DIR_OFF,		/* its direction switched off after peek */
	SVC_RTC_FB_PARTIAL,		/* header not all in: wait for the rest */
	SVC_RTC_FB_READ_MODE,		/* READ with io_cache_read not direct */
	SVC_RTC_FB_V4_SHAPE,		/* COMPOUND not a fast shape, or an op failed */
	SVC_RTC_FB_V4_STATEID,		/* READ/WRITE with a special stateid */
	SVC_RTC_FB_V4_SEQ,		/* SEQUENCE claimed no slot (error, replay) */
	SVC_RTC_FB_EMPTY,		/* socket empty: wait for the next call */
	SVC_RTC_FB_ALLOCATING,		/* WRITE: file has holes, NOWAIT would -EAGAIN */
	SVC_RTC_NR_REASONS
};

enum svc_rtc_verdict {
	SVC_RTC_THREAD,			/* hand the transport to a thread */
	SVC_RTC_IDLE,			/* nothing more to do */
	SVC_RTC_REQUEUE,		/* budget used up: run again */
	SVC_RTC_FAST,			/* serve the next call on a work item */
	SVC_RTC_WAIT,			/* release; the rest's arrival enqueues */
};

struct svc_rtc_ops {
	/* RPC auth flavor the hook serves; others go to a thread unreceived */
	u32	flavor;
	/*
	 * Called from svc_xprt_enqueue() (any context, under RCU) and again
	 * on the work item with XPT_BUSY held, nothing read from the
	 * transport either time.  Returns true to take the next record on
	 * the fast path.  Must not sleep and must have no side effect.
	 */
	bool	(*want)(struct svc_xprt *xprt);
	/*
	 * Called after want() with the peeked call header.  Returns true
	 * to receive and process the call on the work item.  Must not sleep.
	 */
	bool	(*want_call)(struct svc_xprt *xprt,
			     const struct svc_call_peek *pk);
	/* Set up / tear down a pool rqst's upper-layer state (may sleep). */
	int	(*rqst_init)(struct svc_rqst *rqstp);
	void	(*rqst_free)(struct svc_rqst *rqstp);
	/* After processing on a work item or thread, before release. */
	void	(*rqst_done)(struct svc_rqst *rqstp);
	/*
	 * On the work item, after svc_rtc_complete(): finish an
	 * RQ_RTC_ASYNC call.  Returns the dispatch result (1 send, 0 drop),
	 * or -EAGAIN to hand the call to a thread.
	 */
	int	(*complete)(struct svc_rqst *rqstp);
};

struct svc_rtc_send;
typedef void (*svc_rtc_send_fn)(struct svc_xprt *xprt,
				struct svc_rtc_send *send, bool dead);

/*
 * One queued reply.  @fn sends it with xpt_mutex held, checking
 * svc_xprt_is_dead() under the mutex as svc_tcp_sendto() does, or, when
 * @dead is true, releases it without sending (no mutex held).
 */
struct svc_rtc_send {
	struct llist_node	node;
	svc_rtc_send_fn		fn;
};

#define SVC_RTC_SEND_BUDGET	8
#define SVC_RTC_IO_WORK_BUDGET	64

void svc_reply_tx_discard_mark(struct svc_rqst *rqstp);
bool svc_reply_tx_discard_enabled(void);
struct svc_reply_sent;

struct svc_rtc_conn {
	struct work_struct	work;
	/*
	 * A move to another CPU alternates between @work and @work_alt:
	 * @active is the one kicks queue (svc_rtc_move()).
	 */
	struct work_struct	work_alt;
	struct work_struct	*active;
	struct svc_xprt		*xprt;
	int			cpu;	/* work CPU, set by svc_rtc_place() */
	unsigned long		flags;
	struct llist_head	sendq;
	/* FIFO replies taken from @sendq not yet sent; work item only */
	struct llist_node	*pending;
	/* async calls completed (svc_rtc_complete(), any context) */
	struct llist_head	done;
	/* calls parked on async I/O; raised only by the work item */
	atomic_t		parked;
	/* their replies' bytes (rq_reserved at park), for svc_rtc_send_max */
	atomic_long_t		parked_bytes;
	/*
	 * svc_reply_tx_volatile: the socket, and its sent replies' pages in
	 * the order they were released, each with the socket's write_seq at
	 * its release, until tcp_tx_done_seq() passes it.
	 */
	struct sock		*tx_sk;
	spinlock_t		sent_lock;
	unsigned int		sent_head;
	unsigned int		sent_count;
	struct svc_reply_sent	*sent;
	/*
	 * S-0, work item only: a drain missed xpt_mutex and has not won it
	 * since, and the calls taken since that miss (svc_rtc_pass() takes
	 * none at SVC_RTC_MISS_CALLS).
	 */
	bool			drain_missed;
	unsigned int		calls_since_miss;
};

/* Calls a connection takes after a drain miss before it holds receive */
#define SVC_RTC_MISS_CALLS	(4 * SVC_RTC_SEND_BUDGET)

/*
 * Pool rqsts per service.  Once armed the pool holds half again as many
 * rqsts as nfsd threads (nfsd threads + max(nfsd threads / 2,
 * SVC_RTC_POOL_STEP)), so that each CPU keeps spare rqsts of its own.
 * It grows past that only for calls in flight: parked on async I/O (an
 * RQ_RTC_ASYNC call is parked from its submit until its rqst is
 * released or handed to a thread) or handed to a thread (counted in the
 * shard's handed count from the hand-off until the thread releases the
 * rqst).  A call that finds no free rqst while at least 3/4 of the pool
 * is held by such calls lets the fill raise the target to
 * (parked + handed) + max((parked + handed) / 2, SVC_RTC_POOL_STEP).
 * Two ceilings send the next call to a thread unreceived instead: a
 * connection parks at most
 * SVC_RTC_CONN_PARKED calls (conn_full), and the service at most
 *	svc_rtc_parked_max() = SVC_RTC_CONN_PARKED * max(nfsd threads, 1)
 * (serv_full), as many as the threads would hold if each carried one
 * connection's ceiling.  The target is capped at the same value, so an
 * armed pool grows to at most SVC_RTC_CONN_PARKED * max(nfsd threads, 1)
 * rqsts whatever the number of connections; after the thread count
 * drops, idle rqsts above the new ceiling are freed at once and busy
 * ones at a later resize or decay pass.  Growth allocates at most
 * SVC_RTC_POOL_STEP rqsts per svc_rtc_mutex hold.  Every
 * SVC_RTC_POOL_DECAY after a growth the target drops to the parked high
 * water of the period just ended, and idle rqsts above it are freed.  A
 * failed growth keeps what it allocated, lowers the target to it and
 * does not grow again until the next decay pass.
 */
#define SVC_RTC_POOL_STEP	8
#define SVC_RTC_CONN_PARKED	32
#define SVC_RTC_POOL_DECAY	(5 * HZ)

struct svc_rtc_rqst {
	struct lwq_node		qnode;	/* pool free list or sp_rtc_rqsts */
	struct llist_node	node;	/* conn->done */
	struct svc_rtc_send	send;	/* reply on conn->sendq */
	struct svc_rtc_conn	*conn;	/* while in use on a connection */
	struct svc_rqst		*rqstp;
	struct list_head	all;
	bool			queued;	/* reply on the send FIFO */
	bool			parked;	/* counted in conn and pool ->parked */
	unsigned int		promised;	/* in conn->parked_bytes */
	unsigned int		home;	/* pool shard it was taken from */
};

/*
 * One CPU's free rqsts, on a line of their own: the CPU's calls take
 * their rqst from it and the rqst goes back to it when released, on
 * whichever CPU (a release on another CPU writes this line once), and
 * neighbouring CPUs' lists would otherwise share a line and take it from
 * each other.
 * @parked is the pool's parked count as this CPU moved it: a call parks
 * on the CPU that took its rqst and unparks on the one that puts it
 * back, and each writes only its own shard's count.
 * @handed is the same for calls handed to threads whose rqsts are still
 * held.  One CPU's count can go below 0; the pool's is their sum.
 */
struct svc_rtc_shard {
	struct lwq		free;
	atomic_t		parked;
	atomic_t		handed;
} ____cacheline_aligned_in_smp;

struct svc_rtc_pool {
	const struct svc_rtc_ops *ops;
	struct lwq		free;
	/* per-CPU free lists; the shared list serves fill and resize */
	struct svc_rtc_shard	*shard;
	unsigned int		nshard;
	struct list_head	all;
	unsigned int		nr;
	unsigned int		want;	/* target from parked calls */
	unsigned long		flags;
	struct svc_serv		*serv;
	struct work_struct	fill;	/* svc_rtc_pool_arm() */
	struct delayed_work	decay;	/* SVC_RTC_POOL_DECAY after growth */
	/* parked high water this period, taken at growth and decay */
	unsigned int		hw;
	struct delayed_work	rebalance;	/* svc_rtc_rebalance() */
};

/* svc_rtc_pool.flags */
enum {
	SVC_RTC_POOL_ARMED,		/* a call wanted the fast path */
	SVC_RTC_POOL_GROW,		/* a call found no free rqst */
	SVC_RTC_POOL_NOGROW,		/* growth failed: wait for decay */
};

/* svc_rtc_conn.flags */
enum {
	SVC_RTC_RECV,			/* work item owns XPT_BUSY */
	SVC_RTC_STOPPING,		/* svc_rtc_xprt_stop() ran */
	SVC_RTC_THREAD_CALLS,		/* its last call peeked was not served */
	SVC_RTC_SEND_MORE,		/* the reply being sent has more after it */
	SVC_RTC_AGAIN,			/* re-diverted from its own pass */
	SVC_RTC_SEND_WANT,		/* drain missed xpt_mutex: kick on release */
};

#if IS_ENABLED(CONFIG_SUNRPC_DEBUG)
/* S-0 drain counters (sunrpc.svc_s0_stats=1), summed over CPUs */
struct svc_s0_stats {
	u64	drain_miss;		/* SVC_RTC_SEND_WANT newly set */
	u64	drain_self_clear;	/* a winning drain cleared it */
	u64	drain_recheck_hit;	/* a mutex release cleared it, kicked */
	u64	drain_second_win;	/* the trylock after setting it won */
	u64	drain_rx_hold;		/* passes held receive at the cap */
	u64	drain_batch_max;	/* most replies sent in one hold */
};
#if IS_ENABLED(CONFIG_KUNIT)
void svc_s0_stats_sum(struct svc_s0_stats *sum);
struct kernel_param;
int svc_s0_stats_set(const char *val, const struct kernel_param *kp);
#endif
#endif

struct svc_rtc_stats {
	u64	diverted;
	u64	runs;
	u64	sends;
	u64	send_batches;
	u64	budget_exhausted;
	u64	read_offered;	/* calls the hook wants (READ) */
	u64	fast_completed;	/* replies sent from a work item */
	u64	async_submitted;
	u64	recv_empty;
	u64	fallback[SVC_RTC_NR_REASONS];
};

int	svc_rtc_register(struct svc_serv *serv, const struct svc_rtc_ops *ops);
void	svc_rtc_unregister(struct svc_serv *serv);
void	svc_rtc_queue_send(struct svc_xprt *xprt, struct svc_rtc_send *send);
void	svc_rtc_stats_sum(struct svc_rtc_stats *sum);
void	svc_rtc_serv_destroy(struct svc_serv *serv);
void	svc_rtc_complete(struct svc_rqst *rqstp);
bool	svc_rtc_has_wspace(struct svc_xprt *xprt);
#if IS_ENABLED(CONFIG_SUNRPC_SVC_RTC_KUNIT_TEST)
extern void (*svc_rtc_kunit_published)(struct svc_xprt *xprt);
extern bool svc_rtc_kunit_no_mem;	/* KUnit: fail the receive pages */
extern bool svc_rtc_kunit_no_slot;	/* KUnit: fail the request slot */
extern bool svc_rtc_kunit_no_grow;	/* KUnit: fail pool growth */
extern unsigned int svc_rtc_kunit_no_grow_hits;	/* growths it failed */
long	svc_rtc_active_read(struct svc_serv *serv);	/* KUnit: in use, exact */
unsigned int svc_rtc_kunit_handed(struct svc_serv *serv);	/* KUnit: handed */
unsigned int svc_rtc_kunit_send_max(unsigned int bytes);
u64 svc_rtc_kunit_send_full(void);	/* KUnit: receives held back */
#endif
void	svc_rtc_pool_resize(struct svc_serv *serv);
struct seq_file;
void	svc_rtc_stats_show(struct seq_file *m);
void	svc_rtc_send_released(struct svc_xprt *xprt);
#if IS_ENABLED(CONFIG_KUNIT)
int	svc_rtc_serv_prepare(struct svc_serv *serv);
int	svc_rtc_xprt_attach(struct svc_xprt *xprt, gfp_t gfp);
void	svc_rtc_xprt_stop(struct svc_xprt *xprt);
void	svc_rtc_xprt_detach(struct svc_xprt *xprt);
bool	svc_rtc_should_divert(struct svc_xprt *xprt);
void	svc_rtc_note_call(struct svc_rqst *rqstp, struct svc_xprt *xprt);
enum svc_rtc_verdict svc_rtc_recv_step(struct svc_xprt *xprt,
				       enum svc_rtc_reason *reason,
				       const struct svc_rtc_ops **opsp);
bool	svc_rtc_thread_serve(struct svc_rqst *rqstp, struct svc_xprt *xprt);
unsigned int svc_rtc_drain_sends(struct svc_rtc_conn *conn, bool dead);
int	svc_rtc_place(struct svc_serv *serv, struct svc_rtc_conn *conn,
		      int rx_cpu, bool softirq);
int	svc_rtc_pool_set(struct svc_serv *serv, unsigned int nr);
struct svc_rtc_rqst *svc_rtc_pool_take(struct svc_serv *serv, bool *stopping);
void	svc_rtc_pool_give(struct svc_rtc_rqst *r);
void	svc_rtc_kunit_pin(struct svc_xprt *xprt);
void	svc_rtc_kunit_unpin(struct svc_xprt *xprt);
bool	svc_rtc_thread_run(struct svc_rqst *thr);
bool	svc_rtc_thread_steal(struct svc_rqst *thr);
#endif

/* Abandon the fast path for @rqstp: a thread reruns the call. */
static inline void svc_rtc_miss(struct svc_rqst *rqstp,
				enum svc_rtc_reason reason)
{
	if (!test_and_set_bit(RQ_RTC_MISS, &rqstp->rq_flags))
		rqstp->rq_rtc_reason = reason;
}

/* flag bits for xpt_flags */
enum {
	XPT_BUSY,		/* enqueued/receiving */
	XPT_CONN,		/* conn pending */
	XPT_CLOSE,		/* dead or dying */
	XPT_DATA,		/* data pending */
	XPT_TEMP,		/* connected transport */
	XPT_DEAD,		/* transport closed */
	XPT_CHNGBUF,		/* need to change snd/rcv buf sizes */
	XPT_DEFERRED,		/* deferred request pending */
	XPT_OLD,		/* used for xprt aging mark+sweep */
	XPT_LISTENER,		/* listening endpoint */
	XPT_CACHE_AUTH,		/* cache auth info */
	XPT_LOCAL,		/* connection from loopback interface */
	XPT_KILL_TEMP,		/* call xpo_kill_temp_xprt before closing */
	XPT_CONG_CTRL,		/* has congestion control */
	XPT_HANDSHAKE,		/* xprt requests a handshake */
	XPT_TLS_SESSION,	/* transport-layer security established */
	XPT_PEER_AUTH,		/* peer has been authenticated */
	XPT_PEER_VALID,		/* peer has presented a filehandle that
				 * it has access to.  It is NOT counted
				 * in ->sv_tmpcnt.
				 */
	XPT_RPCB_UNREG,		/* transport that needs unregistering
				 * with rpcbind (TCP, UDP) on destroy
				 */
};

/*
 * Maximum number of "tmp" connections - those without XPT_PEER_VALID -
 * permitted on any service.
 */
#define XPT_MAX_TMP_CONN	64

static inline void svc_xprt_set_valid(struct svc_xprt *xpt)
{
	if (test_bit(XPT_TEMP, &xpt->xpt_flags) &&
	    !test_and_set_bit(XPT_PEER_VALID, &xpt->xpt_flags)) {
		struct svc_serv *serv = xpt->xpt_server;

		spin_lock(&serv->sv_lock);
		serv->sv_tmpcnt -= 1;
		spin_unlock(&serv->sv_lock);
	}
}

static inline void unregister_xpt_user(struct svc_xprt *xpt, struct svc_xpt_user *u)
{
	spin_lock(&xpt->xpt_lock);
	list_del_init(&u->list);
	spin_unlock(&xpt->xpt_lock);
}

static inline int register_xpt_user(struct svc_xprt *xpt, struct svc_xpt_user *u)
{
	spin_lock(&xpt->xpt_lock);
	if (test_bit(XPT_CLOSE, &xpt->xpt_flags)) {
		/*
		 * The connection is about to be deleted soon (or,
		 * worse, may already be deleted--in which case we've
		 * already notified the xpt_users).
		 */
		spin_unlock(&xpt->xpt_lock);
		return -ENOTCONN;
	}
	list_add(&u->list, &xpt->xpt_users);
	spin_unlock(&xpt->xpt_lock);
	return 0;
}

static inline bool svc_xprt_is_dead(const struct svc_xprt *xprt)
{
	return (test_bit(XPT_DEAD, &xprt->xpt_flags) != 0) ||
		(test_bit(XPT_CLOSE, &xprt->xpt_flags) != 0);
}

int	svc_reg_xprt_class(struct svc_xprt_class *);
void	svc_unreg_xprt_class(struct svc_xprt_class *);
void	svc_xprt_init(struct net *, struct svc_xprt_class *, struct svc_xprt *,
		      struct svc_serv *);
int	svc_xprt_create_from_sa(struct svc_serv *serv, const char *xprt_name,
				struct net *net, struct sockaddr *sap,
				int flags, const struct cred *cred);
int	svc_xprt_create(struct svc_serv *serv, const char *xprt_name,
			struct net *net, const int family,
			const unsigned short port, int flags,
			const struct cred *cred);
void	svc_xprt_destroy_all(struct svc_serv *serv, struct net *net,
			     bool unregister);
void	svc_xprt_received(struct svc_xprt *xprt);
void	svc_xprt_enqueue(struct svc_xprt *xprt);
void	svc_pool_rehome(struct svc_serv *serv, struct svc_pool *pool);
void	svc_xprt_put(struct svc_xprt *xprt);
void	svc_xprt_copy_addrs(struct svc_rqst *rqstp, struct svc_xprt *xprt);
void	svc_xprt_close(struct svc_xprt *xprt);
int	svc_port_is_privileged(struct sockaddr *sin);
int	svc_print_xprts(char *buf, int maxlen);
struct svc_xprt *svc_find_listener(struct svc_serv *serv, const char *xcl_name,
				   struct net *net, const struct sockaddr *sa);
struct	svc_xprt *svc_find_xprt(struct svc_serv *serv, const char *xcl_name,
			struct net *net, const sa_family_t af,
			const unsigned short port);
int	svc_xprt_names(struct svc_serv *serv, char *buf, const int buflen);
void	svc_add_new_perm_xprt(struct svc_serv *serv, struct svc_xprt *xprt);
void	svc_age_temp_xprts_now(struct svc_serv *, struct sockaddr *);
void	svc_xprt_deferred_close(struct svc_xprt *xprt);
bool svc_defer_rx_region_fits(struct svc_rqst *rqstp,
			      unsigned int arg_page_len);
struct svc_deferred_req *svc_defer_rx_region(struct svc_rqst *rqstp,
					     struct list_head *arg_pages,
					     unsigned int arg_page_len);
void	svc_revisit_rx_region(struct svc_deferred_req *dr);
#if IS_ENABLED(CONFIG_KUNIT)
int	svc_deferred_kunit_recv(struct svc_rqst *rqstp);
bool	svc_alloc_arg(struct svc_rqst *rqstp);
#endif

static inline void svc_xprt_get(struct svc_xprt *xprt)
{
	kref_get(&xprt->xpt_ref);
}
static inline void svc_xprt_set_local(struct svc_xprt *xprt,
				      const struct sockaddr *sa,
				      const size_t salen)
{
	memcpy(&xprt->xpt_local, sa, salen);
	xprt->xpt_locallen = salen;
}
static inline void svc_xprt_set_remote(struct svc_xprt *xprt,
				       const struct sockaddr *sa,
				       const size_t salen)
{
	memcpy(&xprt->xpt_remote, sa, salen);
	xprt->xpt_remotelen = salen;
	snprintf(xprt->xpt_remotebuf, sizeof(xprt->xpt_remotebuf) - 1,
		 "%pISpc", sa);
}

static inline unsigned short svc_addr_port(const struct sockaddr *sa)
{
	const struct sockaddr_in *sin = (const struct sockaddr_in *)sa;
	const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)sa;

	switch (sa->sa_family) {
	case AF_INET:
		return ntohs(sin->sin_port);
	case AF_INET6:
		return ntohs(sin6->sin6_port);
	}

	return 0;
}

static inline size_t svc_addr_len(const struct sockaddr *sa)
{
	switch (sa->sa_family) {
	case AF_INET:
		return sizeof(struct sockaddr_in);
	case AF_INET6:
		return sizeof(struct sockaddr_in6);
	}
	BUG();
}

static inline unsigned short svc_xprt_local_port(const struct svc_xprt *xprt)
{
	return svc_addr_port((const struct sockaddr *)&xprt->xpt_local);
}

static inline unsigned short svc_xprt_remote_port(const struct svc_xprt *xprt)
{
	return svc_addr_port((const struct sockaddr *)&xprt->xpt_remote);
}

static inline char *__svc_print_addr(const struct sockaddr *addr,
				     char *buf, const size_t len)
{
	const struct sockaddr_in *sin = (const struct sockaddr_in *)addr;
	const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)addr;

	switch (addr->sa_family) {
	case AF_INET:
		snprintf(buf, len, "%pI4, port=%u", &sin->sin_addr,
			ntohs(sin->sin_port));
		break;

	case AF_INET6:
		snprintf(buf, len, "%pI6, port=%u",
			 &sin6->sin6_addr,
			ntohs(sin6->sin6_port));
		break;

	default:
		snprintf(buf, len, "unknown address type: %d", addr->sa_family);
		break;
	}

	return buf;
}
#endif /* SUNRPC_SVC_XPRT_H */
