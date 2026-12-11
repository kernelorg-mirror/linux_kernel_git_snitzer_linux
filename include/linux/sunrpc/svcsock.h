/* SPDX-License-Identifier: GPL-2.0 */
/*
 * linux/include/linux/sunrpc/svcsock.h
 *
 * RPC server socket I/O.
 *
 * Copyright (C) 1995, 1996 Olaf Kirch <okir@monad.swb.de>
 */

#ifndef SUNRPC_SVCSOCK_H
#define SUNRPC_SVCSOCK_H

#include <linux/sunrpc/svc.h>
#include <linux/sunrpc/svc_xprt.h>
#include <net/rx_loan.h>

struct svc_tcp_rx_budget;
struct svc_serv;
void svc_tcp_rx_serv_threads(struct svc_serv *serv);
void svc_tcp_rx_consumer_start(struct net *net, struct svc_serv *serv);
void svc_tcp_rx_consumer_stop(struct net *net);

enum svc_tcp_rx_mode {
	SVC_TCP_RX_EMPTY,
	SVC_TCP_RX_PREFIX,
	SVC_TCP_RX_MIXED,
	SVC_TCP_RX_COPY,
	SVC_TCP_RX_PUBLISHED,
};

enum svc_tcp_rx_action {
	SVC_TCP_RX_CLASSIFY,
	SVC_TCP_RX_MATERIALIZE,
	SVC_TCP_RX_PUBLISH,
	SVC_TCP_RX_ERROR,
	SVC_TCP_RX_RELEASE,
	SVC_TCP_RX_ABORT,
	SVC_TCP_RX_PAYLOAD_RELEASE,
	SVC_TCP_RX_BOUNCE,
};

enum svc_tcp_rx_reason {
	SVC_TCP_RX_REASON_NONE,
	SVC_TCP_RX_REASON_SHORT_PREFIX,
	SVC_TCP_RX_REASON_TLS,
	SVC_TCP_RX_REASON_DIRECTION,
	SVC_TCP_RX_REASON_RPC_VERSION,
	SVC_TCP_RX_REASON_PROGRAM,
	SVC_TCP_RX_REASON_VERSION,
	SVC_TCP_RX_REASON_PROCEDURE,
	SVC_TCP_RX_REASON_AUTH,
	SVC_TCP_RX_REASON_LOCKED_HEAD,
	SVC_TCP_RX_REASON_MANAGED_FRAGS,
	SVC_TCP_RX_REASON_CAPACITY,
	SVC_TCP_RX_REASON_UNREADABLE,
	SVC_TCP_RX_REASON_NET_IOV,
	SVC_TCP_RX_REASON_NULL_PAGE,
	SVC_TCP_RX_REASON_COPY_FAULT,
	SVC_TCP_RX_REASON_INVARIANT,
	SVC_TCP_RX_REASON_SMALL,
	SVC_TCP_RX_REASON_NO_BUDGET,
	/* the loan's pages would not split direct where a copy's would */
	SVC_TCP_RX_REASON_UNALIGNED,
};

/*
 * Receive descriptors and their page references move together by exchanging
 * this preallocated object between a request and a connected TCP socket.
 */
struct svc_tcp_rx_state {
	/* the record's loaned and copied pages: first, see svc_tcp_rx_reset() */
	struct rx_loan_table	lt;
	struct svc_rqst		*rqstp;
	u32			fixed_bytes;
	u32			materialized_bytes;
	u32			xid;
	u64			record_seq;
	u8			mode;
	u8			reason;
	bool			terminal;
	/* pages in the copy arena (rq_pages); @capacity counts bvecs */
	u32			arena_pages;
	/* region credit held by this record (svc_tcp_rx_credit_*) */
	struct rx_loan_credit	cr;
	/*
	 * region pages and credit lent to a WRITE bounce
	 * (svc_rqst_bounce_payload), and the budget the credit returns to
	 */
	struct svc_tcp_rx_budget *bounce_budget;
	/* the consumer the lent credit stays charged to until done */
	struct rx_loan_consumer	*bounce_consumer;
	u32			bounce_pages;
	u32			bounce_credit;
	u32			bounce_reserve;
	/* lent from a stocked record: done returns it to a CPU's stock */
	bool			bounce_stocked;
	/*
	 * The target (an export's filesystem) the record is counted
	 * against, from its admission to the return of its credit, and
	 * what names it: the call's program, version and procedure.
	 */
	struct svc_tcp_rx_target *target;
	u32			target_prog;
	u32			target_vers;
	u32			target_proc;
	bool			target_counted;
	/*
	 * Where body offset 0 lands in rq_pages (< PAGE_SIZE): a copied
	 * NFSv3 WRITE's payload starts at its file position's offset in a
	 * page (svc_tcp_rx_place()).  0 for every other record.
	 */
	u16			pad;
	/* the header is short of what places the record: ask again, next skb */
	bool			place_pending;
} ____cacheline_aligned;

/*
 * RPC server socket.
 */
struct svc_sock {
	struct svc_xprt		sk_xprt;
	struct socket *		sk_sock;	/* berkeley socket layer */
	struct sock *		sk_sk;		/* INET layer */

	/* We keep the old state_change and data_ready CB's here */
	void			(*sk_ostate)(struct sock *);
	void			(*sk_odata)(struct sock *);
	void			(*sk_owspace)(struct sock *);

	/* For sends (protected by xpt_mutex) */
	struct bio_vec		*sk_bvec;
	/* TCP records waiting for the xpt_mutex holder to send them: */
	struct llist_head	sk_send_queue;	/* newest first, lock-free */
	struct llist_node	*sk_send_held;	/* older, oldest first */
	/* EMA of one combined batch's send time, ns (0: none yet) */
	u64			sk_drain_avg_ns;

	/* private TCP part */
	/* On-the-wire fragment header: */
	__be32			sk_marker;
	/* As we receive a record, this includes the length received so
	 * far (including the fragment header): */
	u32			sk_tcplen;
	/* Total length of the data (not including fragment headers)
	 * received so far in the fragments making up this rpc: */
	u32			sk_datalen;
	u64			sk_rx_sequence;
	struct svc_tcp_rx_state	*sk_rx;
	/* waiting for region credit on its budget's FIFO */
	struct rx_loan_waiter	sk_rx_wait;
	/* waiting for a place in a target's window, on its FIFO by ticket */
	struct list_head	sk_rx_target_node;
	struct svc_tcp_rx_target *sk_rx_target_wait;
	u64			sk_rx_target_ticket;
	/*
	 * What an incomplete loaned record still lacks after a read that
	 * drained the socket, or 0: svc_data_ready() wakes no thread for
	 * less (svc_tcp_rx_set_want())
	 */
	u32			sk_rx_want;
	/* region pages held by this connection's confined READ replies */
	atomic_t		sk_rx_region_inflight;
	bool			sk_rx_region_stalled;	/* at its share */
	/* READs parked until the connection's share has room */
	spinlock_t		sk_rx_region_lock;
	struct list_head	sk_rx_region_waiters;
	/*
	 * The receive-buffer hold (rx_loan_hold_*()): pending is set by the
	 * actor when region pages are seen.  The sk_rx_* names alias its
	 * fields, member for member, for the KUnit suite that reads them.
	 */
	union {
		struct rx_loan_hold	sk_rx_hold;
		struct {
			bool		sk_rx_hold_pending;
			bool		sk_rx_held;
			unsigned int	sk_rx_hold_factor;
			u32		sk_rx_geo_mem;
			u32		sk_rx_geo_pay;
			unsigned int	sk_rx_geo_factor[2];
		};
	};

	/* For sends (protected by xpt_mutex) */
	struct page_frag_cache  sk_frag_cache;

	struct completion	sk_handshake_done;

	/* received data */
	unsigned int		sk_spare_pages;	/* left by a restore, for a save */
	unsigned long		sk_maxpages;
	struct page *		sk_pages[] __counted_by(sk_maxpages);
};

static inline u32 svc_sock_reclen(struct svc_sock *svsk)
{
	return be32_to_cpu(svsk->sk_marker) & RPC_FRAGMENT_SIZE_MASK;
}

static inline u32 svc_sock_final_rec(struct svc_sock *svsk)
{
	return be32_to_cpu(svsk->sk_marker) & RPC_LAST_STREAM_FRAGMENT;
}

/*
 * Function prototypes.
 */
int		svc_recv(struct svc_rqst *rqstp, long timeo);
void		svc_send(struct svc_rqst *rqstp);
int		svc_tcp_send(struct svc_xprt *xprt, struct xdr_buf *xdr,
			     rpc_fraghdr marker);

/* TCP flat combining: records per xpt_mutex hold, and per reply sender */
#define SVC_TCP_SEND_BATCH	8
#define SVC_TCP_COMBINE_BUDGET	(2 * SVC_TCP_SEND_BATCH)
int		svc_addsock(struct svc_serv *serv, struct net *net,
			    const int fd, char *name_return, const size_t len,
			    const struct cred *cred);
void		svc_init_xprt_sock(void);
void		svc_cleanup_xprt_sock(void);
struct svc_tcp_rx_state *svc_tcp_rx_state_alloc(unsigned long capacity,
						gfp_t gfp, int node);
struct svc_tcp_rx_state *svc_tcp_rx_state_alloc_entries(unsigned long entries,
							unsigned long capacity,
							gfp_t gfp, int node);
void svc_tcp_rx_state_free(struct svc_tcp_rx_state *state);
struct svc_tcp_rx_budget *svc_tcp_rx_budget_read_for(struct svc_sock *svsk);

/*
 * Where a call's payload lies: @payload bytes into the record (from the
 * xid), for the file position whose offset in a page is @align.
 */
struct svc_rx_place {
	u32	payload;
	u32	align;
};

/*
 * A program's hook that names the target of a call whose payload is about
 * to be loaned, from the record's first @len bytes at @head (from the
 * xid): a nonzero key for the filesystem it writes, 0 for none known.
 * With @place, it also fills *@place for a call whose payload it found
 * within @len, and leaves it zero otherwise.
 */
typedef u32 (*svc_rx_target_fn)(u32 vers, u32 proc, const __be32 *head,
				unsigned int len, struct svc_rx_place *place);
int svc_rx_target_register(u32 program, svc_rx_target_fn fn);
void svc_rx_target_unregister(u32 program);

#if IS_ENABLED(CONFIG_KUNIT)
extern unsigned int svc_tcp_rx_copy_below;
extern bool svc_tcp_rx_loan_tiled_only;

enum svc_tcp_rx_kunit_fault {
	SVC_TCP_RX_KUNIT_FAULT_NONE,
	SVC_TCP_RX_KUNIT_FAULT_APPEND,
	SVC_TCP_RX_KUNIT_FAULT_MATERIALIZE,
};

int svc_tcp_rx_append_borrowed(struct svc_tcp_rx_state *state,
			       struct page *page, unsigned int offset,
			       unsigned int len, bool page_pool);
int svc_tcp_rx_append_copied(struct svc_tcp_rx_state *state,
			     struct page *page, unsigned int offset,
			     unsigned int len);
int svc_tcp_rx_materialize(struct svc_tcp_rx_state *state,
			   struct page **pages);
int svc_tcp_rx_release_refs(struct svc_tcp_rx_state *state);
void svc_tcp_rx_reset(struct svc_tcp_rx_state *state);
int svc_tcp_rx_exchange(struct svc_tcp_rx_state **active,
			struct svc_tcp_rx_state **empty);
int svc_tcp_rx_abort(struct svc_sock *svsk, struct svc_rqst *rqstp,
		     struct svc_tcp_rx_state *state,
		     enum svc_tcp_rx_action action,
		     enum svc_tcp_rx_reason reason);
void svc_tcp_release_ctxt(struct svc_xprt *xprt, void *ctxt);
int svc_tcp_rx_publish(struct svc_sock *svsk, struct svc_rqst *rqstp);
int svc_tcp_recv_actor_kunit(struct svc_rqst *rqstp, unsigned int *frags,
			     bool *complete, read_descriptor_t *desc,
			     struct sk_buff *skb, unsigned int offset,
			     size_t len);
int svc_tcp_restore_pages(struct svc_sock *svsk, struct svc_rqst *rqstp);
int __svc_tcp_send(struct svc_sock *svsk, struct svc_rqst *rqstp,
		   struct xdr_buf *xdr, rpc_fraghdr marker);
void svc_tcp_xpo_send_unlock(struct svc_xprt *xprt);
int svc_tcp_save_pages(struct svc_sock *svsk, struct svc_rqst *rqstp);
void svc_tcp_clear_pages(struct svc_sock *svsk);
int svc_tcp_recvfrom(struct svc_rqst *rqstp);
void svc_tcp_recv_record_done(struct svc_sock *svsk);
void svc_tcp_rx_kunit_fault_set(enum svc_tcp_rx_kunit_fault fault,
				unsigned int skip);
void svc_tcp_rx_kunit_fault_observed(u32 *acquired, u32 *released);
struct kernel_param;
void svc_tcp_rx_budget_kunit_configure(unsigned int pages,
				       unsigned int reserve,
				       unsigned int factor);
void svc_tcp_rx_budget_kunit_rcvbuf(unsigned int bytes);
void svc_tcp_rx_budget_kunit_default(unsigned int pages, unsigned int reserve);
int svc_tcp_rx_budget_kunit_set(unsigned int pages);
int svc_tcp_rx_budget_kunit_param(const char *name, const char *val, char *buf);
unsigned long svc_tcp_rx_budget_kunit_in_force(void);
int svc_tcp_rx_budget_kunit_boot(const char *val);
unsigned long svc_tcp_rx_budget_kunit_configured(unsigned int *read_pool);
struct rx_loan_consumer;
struct rx_loan_waiter;
unsigned long svc_tcp_rx_consumer_floor(unsigned int nrthreads,
					unsigned int max_payload);
struct rx_loan_consumer *svc_tcp_rx_kunit_consumer(unsigned int nrthreads,
						   unsigned int max_payload);
int svc_tcp_rx_budget_kunit_grant(struct svc_tcp_rx_budget *c,
				  struct rx_loan_consumer *rc,
				  struct rx_loan_waiter *w, long pages);
void svc_tcp_rx_budget_kunit_grant_return(struct svc_tcp_rx_budget *c,
					  struct rx_loan_waiter *w);
void svc_tcp_rx_kunit_threads(unsigned int nrthreads, unsigned int max_payload);
void svc_tcp_rx_kunit_consumer_stop(void);
struct rx_loan_budget;
unsigned long svc_tcp_rx_kunit_computed_default(bool on,
						struct rx_loan_budget **lb);
void svc_tcp_rx_kunit_netns_alias(bool on);
long svc_tcp_rx_kunit_netns_free(bool read, bool *aliased);
unsigned int svc_tcp_rx_kunit_rcvbuf_ungiven(void);
void svc_tcp_rx_kunit_save(void);
void svc_tcp_rx_kunit_restore(void);
unsigned long svc_tcp_spare_kunit_set_max(unsigned long bytes);
long svc_tcp_spare_kunit_pages(void);
void svc_tcp_rx_budget_kunit_region(unsigned long pages,
				    unsigned long read_pages);
struct svc_tcp_rx_budget *svc_tcp_rx_budget_kunit_read(void);
void svc_tcp_rx_budget_kunit_init(void);
bool svc_tcp_rx_budget_on(struct svc_tcp_rx_budget *c);
int svc_tcp_rx_budget_kunit_stats(struct svc_tcp_rx_budget *c, char *buf,
				  size_t size);
enum svc_tcp_rx_kunit_stock_op {
	SVC_TCP_RX_KUNIT_STOCK_FILL, SVC_TCP_RX_KUNIT_STOCK_TAKE,
	SVC_TCP_RX_KUNIT_STOCK_PUT, SVC_TCP_RX_KUNIT_STOCK_DRAIN,
	SVC_TCP_RX_KUNIT_STOCK_STOCKED, SVC_TCP_RX_KUNIT_STOCK_CONTENDED,
	SVC_TCP_RX_KUNIT_STOCK_APPLY,
};
long svc_tcp_rx_budget_kunit_stock(struct svc_tcp_rx_budget *c,
				   enum svc_tcp_rx_kunit_stock_op op, long n);
struct svc_tcp_rx_budget *svc_tcp_rx_budget_kunit_alloc(void);
void svc_tcp_rx_budget_kunit_free(struct svc_tcp_rx_budget *c);
long svc_tcp_rx_budget_default_avail(void);
long svc_tcp_rx_budget_kunit_default_avail(void);
bool svc_tcp_rx_credit_admit(struct svc_sock *svsk,
			     struct svc_tcp_rx_state *state, u32 reclen);
bool svc_tcp_rx_credit_charge(struct svc_sock *svsk,
			      struct svc_tcp_rx_state *state, u32 need);
void svc_tcp_rx_credit_release(struct svc_tcp_rx_state *state);
void svc_tcp_rx_credit_forget(struct svc_sock *svsk);
void svc_tcp_rx_wait_init(struct svc_sock *svsk);

bool svc_tcp_rx_budget_copy(struct svc_sock *svsk);
long svc_tcp_rx_budget_avail(void);
unsigned int svc_tcp_rx_budget_cost_factor(void);
long svc_tcp_rx_budget_kunit_avail(void);
void svc_tcp_rx_target_kunit_park(struct svc_sock *svsk);
bool svc_tcp_rx_target_kunit_waiting(struct svc_sock *svsk);
long svc_tcp_rx_budget_reserve_avail(void);
void svc_tcp_rx_release_payload(struct svc_sock *svsk, struct svc_rqst *rqstp);
int svc_tcp_rx_bounce(struct svc_sock *svsk, struct svc_rqst *rqstp,
		      const struct xdr_buf *payload, unsigned int align,
		      unsigned int mem_align, struct bio_vec *out,
		      unsigned int out_size);
void svc_tcp_rx_bounce_done(struct svc_rqst *rqstp, struct bio_vec *bvec,
			    unsigned int nvecs);
void svc_data_ready(struct sock *sk);
u32 svc_tcp_rx_skb_region_pages(const struct sk_buff *skb, u32 base,
				u32 first, u32 last);
int svc_tcp_rx_window_clamp(int rcvbuf, unsigned int factor);
void svc_tcp_rx_geometry_account(struct svc_sock *svsk, unsigned int truesize,
				 unsigned int skb_len, unsigned int used);
unsigned int svc_tcp_rx_hold_factor(struct svc_sock *svsk);
struct svc_rx_region_park;
struct ubuf_info;
int svc_tcp_rx_region_read(struct svc_rqst *rqstp, unsigned int pages);
void svc_tcp_rx_region_unconfine(struct svc_rqst *rqstp);
void svc_tcp_rx_region_park_free(struct svc_rx_region_park *park);
void svc_tcp_rx_region_unconfine_op(struct svc_rqst *rqstp, bool served);
void svc_rx_region_share_stall(struct svc_sock *svsk, unsigned int share,
			       unsigned int held, __be32 xid);
unsigned int svc_rx_region_share(const struct svc_sock *svsk,
				 unsigned long span);
void svc_tcp_init(struct svc_sock *svsk, struct svc_serv *serv);
void svc_tcp_rx_region_kunit_read_region(struct page **pages, unsigned int n);
unsigned int svc_tcp_rx_region_kunit_read_free(void);
struct ubuf_info *svc_tcp_rx_region_kunit_send(struct svc_rqst *rqstp,
					       unsigned int skbs);
void svc_tcp_rx_region_kunit_flush(void);
void svc_tcp_rx_region_kunit_reads(bool on);
bool svc_tcp_rx_region_kunit_reads_on(void);
int svc_tcp_rx_region_kunit_has_wspace(struct svc_sock *svsk);
void svc_tcp_rx_region_kunit_escape(unsigned int n);
void svc_tcp_rx_region_kunit_conn_drain(struct svc_sock *svsk);
void svc_tcp_rx_region_kunit_age(struct ubuf_info *ubuf);
void svc_tcp_rx_region_kunit_drain_waiters(void);
enum svc_tcp_rx_kunit_stats {
	SVC_TCP_RX_STATS_READ,		/* the budget READs on a transport draw on */
	SVC_TCP_RX_STATS_INIT,		/* the initial namespace's */
	SVC_TCP_RX_STATS_DEFAULT,
	SVC_TCP_RX_STATS_POOL,		/* the global read pool */
};
struct svc_tcp_rx_budget *
svc_tcp_rx_region_kunit_budget(struct svc_sock *svsk,
			       enum svc_tcp_rx_kunit_stats which);
bool svc_rx_region_send_bvec(const struct svc_rqst *rqstp, unsigned int nvecs,
			     unsigned int k);
u8 svc_tcp_rx_scaling_ratio(unsigned int factor);
void svc_tcp_rx_hold_buffer(struct svc_sock *svsk);
unsigned int svc_tcp_rx_kunit_want_eighths(unsigned int eighths);
void svc_tcp_rx_set_want(struct svc_sock *svsk,
			 const struct svc_tcp_rx_state *state, bool drained);
#endif
#if IS_ENABLED(CONFIG_SUNRPC_SVC_RTC_KUNIT_TEST)
/*
 * KUnit hooks in the TCP send path, called under rcu_read_lock() (they
 * must not sleep).  Each acts only on the test's own svc_sock:
 * @sendmsg replaces the socket send of one record and returns true
 * (bytes in *@sent), or returns false to send for real; @wait is a
 * queued sender's wait in jiffies, called just before it sleeps, or 0
 * for the computed wait.
 */
struct svc_tcp_kunit_hooks {
	bool		(*sendmsg)(struct svc_sock *svsk,
				   struct svc_rqst *rqstp,
				   struct xdr_buf *xdr, rpc_fraghdr marker,
				   int *sent);
	unsigned long	(*wait)(const struct svc_sock *svsk);
};
extern const struct svc_tcp_kunit_hooks __rcu *svc_tcp_kunit_hooks;
#endif

/*
 * svc_makesock socket characteristics
 */
#define SVC_SOCK_DEFAULTS	(0U)
#define SVC_SOCK_ANONYMOUS	(1U << 0)	/* don't register with pmap */
#define SVC_SOCK_TEMPORARY	(1U << 1)	/* flag socket as temporary */

#endif /* SUNRPC_SVCSOCK_H */
