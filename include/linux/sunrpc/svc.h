/* SPDX-License-Identifier: GPL-2.0 */
/*
 * linux/include/linux/sunrpc/svc.h
 *
 * RPC server declarations.
 *
 * Copyright (C) 1995, 1996 Olaf Kirch <okir@monad.swb.de>
 */


#ifndef SUNRPC_SVC_H
#define SUNRPC_SVC_H

#include <linux/in.h>
#include <linux/in6.h>
#include <linux/percpu-refcount.h>
#include <linux/sunrpc/types.h>
#include <linux/sunrpc/xdr.h>
#include <linux/sunrpc/auth.h>
#include <linux/sunrpc/svcauth.h>
#include <linux/lwq.h>
#include <linux/wait.h>
#include <linux/mm.h>
#include <linux/sizes.h>
#include <linux/math64.h>
#include <linux/folio_batch.h>
#include <linux/kthread.h>
#include <net/rx_loan.h>

/*
 *
 * RPC service thread pool.
 *
 * Pool of threads and temporary sockets.  Generally there is only
 * a single one of these per RPC service, but on NUMA machines those
 * services that can benefit from it (i.e. nfs but not lockd) will
 * have one pool per NUMA node.  This optimisation reduces cross-
 * node traffic on multi-node NUMA NFS servers.
 */
struct svc_rtc_pool;
struct svc_rtc_rqst;

struct svc_pool {
	unsigned int		sp_id;		/* pool id; also node id on NUMA */
	unsigned int		sp_nrthreads;	/* # of threads currently running in pool */
	unsigned int		sp_nrthrmin;	/* Min number of threads to run per pool */
	unsigned int		sp_nrthrmax;	/* Max requested number of threads in pool */
	struct lwq		sp_xprts;	/* pending transports */
	struct lwq		sp_rtc_rqsts;	/* rtc rqsts handed to a thread */
	struct list_head	sp_all_threads;	/* all server threads */
	struct llist_head	sp_idle_threads; /* idle server threads */

	/*
	 * Statistics on pool operation, each counter within one line:
	 * sp_messages_arrived ends the second, sp_flags shares the third.
	 */
	struct percpu_counter	sp_messages_arrived;
	unsigned long		sp_flags ____cacheline_aligned_in_smp;
	struct percpu_counter	sp_sockets_queued;
	struct percpu_counter	sp_threads_woken ____cacheline_aligned_in_smp;
} ____cacheline_aligned_in_smp;

/*
 * Per-pool state kept beside struct svc_pool rather than in it.  This is
 * a choice of the 7.3 overlay only: nfsd.ko and other modules built
 * against this kernel index sv_pools[] by sizeof(struct svc_pool), so the
 * overlay leaves that struct alone.  Upstream, these fields belong in
 * struct svc_pool and sv_pool_ext goes away.
 *
 * svc_pool_ext_layout() rewrites range, serve, prev, next, gap and far
 * whenever a pool's thread count changes, and idle and place, which
 * follow the node runs, when the pools' nodes are set; that happens
 * before the service has threads.  Readers take no lock: each field is
 * written whole, every value written is a valid pool id, and every walk
 * over them is bounded, so a reader that sees a mix of old and new
 * values can only pick a less suitable sibling.
 */
/*
 * One cache line of a node's idle map (see svc_pool_idle_add()).  A
 * service has one per pool, which is enough for any node layout, and
 * each node's map starts on a line of its own.  The lines are allocated
 * as one power-of-two block, which kmalloc aligns to its size.
 */
struct svc_pool_idle_line {
	unsigned long		map[SMP_CACHE_BYTES / sizeof(unsigned long)];
} ____cacheline_aligned_in_smp;

#define SVC_POOL_IDLE_LINE_BITS	(SMP_CACHE_BYTES * BITS_PER_BYTE)

struct svc_pool_ext {
	int			node;		/* NUMA node of the pool's cpus */
	unsigned int		range;		/* first pool << 16 | pools in run */
	unsigned int		serve;		/* this pool, or nearest with threads */
	unsigned int		prev;		/* previous pool with threads */
	unsigned int		next;		/* next pool with threads */
	unsigned int		gap;		/* served: before << 16 | after */
	unsigned int		far;		/* next node's first pool, or this */
	unsigned long		*idle;		/* idle map of the node's run */
	unsigned int		place;		/* this pool's bit in it */
	struct svc_pool_idle_line *lines;	/* the service's idle maps */
	struct percpu_counter	sibling_wakes;	/* siblings woken for work here */
	struct percpu_counter	steals;		/* taken from a sibling's queue */
	struct percpu_counter	spin_hits;	/* idle spins that found work */
} ____cacheline_aligned_in_smp;

/*
 * Pool @i's share of @total threads spread over @n pools: the shares sum
 * to @total, differ by at most one, and the larger ones are spread
 * evenly, so with fewer threads than pools every threaded pool has the
 * same number of threadless pools around it.
 */
static inline unsigned int svc_pool_share(unsigned int total, unsigned int i,
					  unsigned int n)
{
	return div_u64((u64)total * (i + 1), n) - div_u64((u64)total * i, n);
}

/* Cursor for svc_pool_split_init() and svc_pool_split_next() */
struct svc_pool_split {
	unsigned int		total;		/* threads to split */
	unsigned int		npools;
	unsigned int		rem;		/* nodes that get one more */
	unsigned int		node;		/* nodes started so far */
	unsigned int		first;		/* current node's first pool */
	unsigned int		end;		/* and one past its last */
	unsigned int		threads;	/* current node's threads */
};

/*
 * Adaptive idle spin (SVC_IDLE_SPIN_US).  A thread's budget starts at
 * zero, so a thread that has not yet seen work arrive soon after it went
 * idle never spins.  A sleep that ends with work sooner than the maximum
 * spin, or a spin that finds work, grows the budget (zero becomes
 * SVC_IDLE_SPIN_START_NS, then it doubles, up to the maximum); a spin
 * that finds nothing halves it, and below SVC_IDLE_SPIN_FLOOR_NS it is
 * zero again.
 */
#define SVC_IDLE_SPIN_START_NS	1000U
#define SVC_IDLE_SPIN_FLOOR_NS	250U
#define SVC_IDLE_SPIN_US_MAX	50U
/*
 * The longest an idle thread polls for work before it sleeps, in us:
 * fixed at 0, so the wait path does not spin.  There is no parameter.
 */
#define SVC_IDLE_SPIN_US	0U

static inline unsigned int svc_idle_spin_grow(unsigned int cur_ns,
					      unsigned int max_ns)
{
	unsigned int next = cur_ns ? cur_ns * 2 : SVC_IDLE_SPIN_START_NS;

	return min(next, max_ns);
}

static inline unsigned int svc_idle_spin_shrink(unsigned int cur_ns)
{
	cur_ns /= 2;
	return cur_ns < SVC_IDLE_SPIN_FLOOR_NS ? 0 : cur_ns;
}

static inline unsigned int svc_idle_spin_budget(unsigned int cur_ns,
						unsigned int max_us)
{
	if (!max_us)
		return 0;
	return min(cur_ns, max_us * (unsigned int)NSEC_PER_USEC);
}

/* bits for sp_flags */
enum {
	SP_TASK_PENDING,	/* still work to do even if no xprt is queued */
	SP_NEED_VICTIM,		/* One thread needs to agree to exit */
	SP_VICTIM_REMAINS,	/* One thread needs to actually exit */
	SP_TASK_STARTING,	/* Task has started but not added to idle yet */
};


/*
 * RPC service.
 *
 * An RPC service is a ``daemon,'' possibly multithreaded, which
 * receives and processes incoming RPC messages.
 * It has one or more transport sockets associated with it, and maintains
 * a list of idle threads waiting for input.
 *
 * We currently do not support more than one RPC program per daemon.
 */
struct svc_rtc_ops;

struct svc_serv {
	struct svc_program *	sv_programs;	/* RPC programs */
	struct svc_stat *	sv_stats;	/* RPC statistics */
	struct net		*sv_net;	/* NULL unless per-net */
	spinlock_t		sv_lock;
	unsigned int		sv_nprogs;	/* Number of sv_programs */
	unsigned int		sv_nrthreads;	/* # of running server threads */
	unsigned int		sv_maxthreads;	/* sum of pools' sp_nrthrmax */
	unsigned int		sv_max_payload;	/* datagram payload size */
	unsigned int		sv_max_mesg;	/* max_payload + 1 page for overheads */
	unsigned int		sv_xdrsize;	/* XDR buffer size */
	atomic_t		sv_rpcb_failures; /* unanswered rpcbind calls */
	struct list_head	sv_permsocks;	/* all permanent sockets */
	struct list_head	sv_tempsocks;	/* all temporary sockets */
	int			sv_tmpcnt;	/* count of temporary "valid" sockets */
	struct timer_list	sv_temptimer;	/* timer for aging temporary sockets */

	char *			sv_name;	/* service name */

	bool			sv_is_pooled;	/* is this a pooled service? */
	/* Run-to-completion offer hook (svc_rtc_register()), RCU. */
	const struct svc_rtc_ops __rcu *sv_rtc;
	/*
	 * rtc runs and pool rqsts in use: per-CPU until svc_rtc_unregister()
	 * kills it, then exact.  Initialised with sv_rtc_wq, exited with it.
	 */
	struct percpu_ref	sv_rtc_ref;
	bool			sv_rtc_ref_released;	/* its release ran */
	int __percpu		*sv_rtc_active;	/* KUnit builds: sv_rtc_ref's count */
	struct workqueue_struct	*sv_rtc_wq;	/* rtc work items; WQ_MEM_RECLAIM */
	struct svc_rtc_pool	*sv_rtc_pool;	/* preallocated rtc rqsts */
	unsigned int		sv_rtc_nr;	/* rqsts in sv_rtc_pool */
	/* Caller registers with rpcbind itself. Set before svc_bind(). */
	bool			sv_no_rpcbind;
	/* Service implements RPC-with-TLS; offer STARTTLS to AUTH_TLS probes. */
	bool			sv_tls;
	struct svc_pool *	sv_pools;	/* array of thread pools */
	int			(*sv_threadfn)(void *data);

#if defined(CONFIG_SUNRPC_BACKCHANNEL)
	struct lwq		sv_cb_list;	/* queue for callback requests
						 * that arrive over the same
						 * connection */
	bool			sv_bc_enabled;	/* service uses backchannel */
#endif /* CONFIG_SUNRPC_BACKCHANNEL */
	struct svc_pool_ext *	sv_pool_ext;	/* per-pool, beside sv_pools */
};

/* This is used by pool_stats to find and lock an svc */
struct svc_info {
	struct svc_serv		*serv;
	struct mutex		*mutex;
};

void svc_destroy(struct svc_serv **svcp);

/**
 * svc_serv_maxthreads - report a service's configured thread ceiling
 * @serv: RPC service to query
 *
 * A pooled service sizes its threads dynamically, so the number of
 * threads running at any moment tracks recent load rather than the
 * service's capacity.  The sum of the per-pool maxima is the stable
 * figure a consumer should size against; svc_pools_publish_threads() and
 * svc_set_pool_threads(), the two writers of a pool's maximum, keep it in
 * @serv->sv_maxthreads, so this is one load on the per-call paths that
 * read it.
 *
 * The caller must keep @serv valid for the duration of the call.
 *
 * Return: the sum of every pool's maximum thread count.
 */
static inline unsigned int svc_serv_maxthreads(const struct svc_serv *serv)
{
	return READ_ONCE(serv->sv_maxthreads);
}

/*
 * Maximum payload size supported by a kernel RPC server.
 * This is use to determine the max number of pages nfsd is
 * willing to return in a single READ operation.
 *
 * These happen to all be powers of 2, which is not strictly
 * necessary but helps enforce the real limitation, which is
 * that they should be multiples of PAGE_SIZE.
 *
 * For UDP transports, a block plus NFS,RPC, and UDP headers
 * has to fit into the IP datagram limit of 64K.  The largest
 * feasible number for all known page sizes is probably 48K,
 * but we choose 32K here.  This is the same as the historical
 * Linux limit; someone who cares more about NFS/UDP performance
 * can test a larger number.
 *
 * For non-UDP transports we have more freedom.  A size of 4MB is
 * chosen to accommodate clients that support larger I/O sizes.
 */
enum {
	RPCSVC_MAXPAYLOAD	= 4 * 1024 * 1024,
	RPCSVC_MAXPAYLOAD_TCP	= RPCSVC_MAXPAYLOAD,
	RPCSVC_MAXPAYLOAD_UDP	= 32 * 1024,
};

/* rq_bvec entries a transport can fill ahead of the Reply message */
#define RPCSVC_BVEC_HEADROOM	1

extern u32 svc_max_payload(const struct svc_rqst *rqstp);

/*
 * RPC Call and Reply messages each have their own page array.
 * rq_pages holds the incoming Call message; rq_respages holds
 * the outgoing Reply message. Both arrays are sized to
 * svc_serv_maxpages() entries and are allocated dynamically.
 *
 * Pages are sent using ->sendmsg with MSG_SPLICE_PAGES so each
 * server thread needs to allocate more to replace those used in
 * sending.
 *
 * rq_pages request page contract:
 *
 * Transport receive paths that move request data pages out of
 * rq_pages -- TCP multi-fragment reassembly (svc_tcp_save_pages)
 * and RDMA Read I/O (svc_rdma_clear_rqst_pages) -- NULL those
 * entries to prevent svc_rqst_release_pages() from freeing pages
 * still in transport use, and set rq_pages_nfree to the count.
 * svc_alloc_arg() refills only that many rq_pages entries.
 *
 * For rq_respages, svc_rqst_release_pages() NULLs entries in
 * [rq_respages, rq_next_page) after each RPC. svc_alloc_arg()
 * refills only that range.
 *
 * xdr_buf holds responses; the structure fits NFS read responses
 * (header, data pages, optional tail) and enables sharing of
 * client-side routines.
 *
 * The xdr_buf.head kvec always points to the first page in the
 * rq_*pages list. The xdr_buf.pages pointer points to the second
 * page on that list. xdr_buf.tail points to the end of the first
 * page. This assumes that the non-page part of an rpc reply will
 * fit in a page - NFSd ensures this. lockd also has no trouble.
 */

/**
 * svc_serv_maxpages - maximum count of pages needed for one RPC message
 * @serv: RPC service context
 *
 * Returns a count of pages or vectors that can hold the maximum
 * size RPC message for @serv.
 *
 * Each page array can hold at most one payload plus two
 * overhead pages (one for the RPC header, one for tail data).
 * nfsd_splice_actor() might need an extra page when a READ
 * payload is not page-aligned.
 */
static inline unsigned long svc_serv_maxpages(const struct svc_serv *serv)
{
	return DIV_ROUND_UP(serv->sv_max_mesg, PAGE_SIZE) + 2 + 1;
}

/**
 * svc_pages_to_bvecs - bvecs needed to describe a received message
 * @pages: count of pages that can hold the message
 *
 * A received message need not be held in whole pages: a TCP receive
 * whose payload is lent from the network stack takes one bvec per
 * received fragment, and fragments do not grow with PAGE_SIZE. Size
 * such arrays for 4 KiB fragments, so their capacity does not shrink
 * on kernels with larger pages. On 4 KiB pages this is @pages.
 */
static inline unsigned long svc_pages_to_bvecs(unsigned long pages)
{
	return pages * (PAGE_SIZE / SZ_4K);
}

/*
 * TCP payload of a 9000-byte IPv4 MTU frame (with timestamps): what loan
 * tables are sized for.
 */
#define SVC_LOAN_FRAME		8948

/**
 * svc_serv_maxbvecs - maximum count of bvecs needed for one RPC message
 * @serv: RPC service context
 *
 * A TCP receive loan takes one entry per received fragment. Size for a
 * maximum message in 9000-byte MTU frames: one more frame than the message
 * fills (a record can start inside one), each split at every page it can
 * span, plus head and tail, and never fewer than the message's page count.
 * This assumes a frame's payload arrives in page fragments with only
 * headers in the skb head; smaller NIC buffers split frames further and
 * those records fall back to a copy. For a 1 MiB block size (a message of
 * 1 MiB plus a page) that is 479 entries on 4 KiB pages, 245 on 16 KiB
 * pages and 255 on 64 KiB pages, so each table is one 8 KiB, 4 KiB or
 * 4 KiB slab object where svc_pages_to_bvecs() takes 260, 272 and 320
 * entries and the next larger object on 16 KiB and 64 KiB pages.
 * rq_bvec, which a loaned payload passes through, and the loan tables use
 * this size.
 */
static inline unsigned long svc_serv_maxbvecs(const struct svc_serv *serv)
{
	unsigned long frames = DIV_ROUND_UP(serv->sv_max_mesg, SVC_LOAN_FRAME) + 1;
	unsigned long entries =
		frames * (DIV_ROUND_UP(SVC_LOAN_FRAME, PAGE_SIZE) + 1) + 3;

	return max(entries, svc_serv_maxpages(serv));
}

struct svc_tcp_rx_state;
struct svc_tcp_rx_budget;
struct svc_rx_region_tx;
struct svc_sock;

/*
 * A READ parked by svc_defer_rx_region() (svcsock.c): for region credit,
 * oldest ticket first, for room in its connection's share, or, holding
 * credit, for READ-partition pages.  The one owner of its credit, share
 * and pages until its send takes them or svc_rx_region_park_drop()
 * returns them.
 */
struct svc_rx_region_park {
	struct list_head	node;	/* on its connection's share waiters */
	/* on the budget's FIFO: its ticket, and once granted, its credit */
	struct rx_loan_waiter	w;
	/* on the page FIFO (@paged), served into @pages at a give */
	struct rx_loan_tx_waiter pw;
	struct page		**pages;
	struct svc_sock		*svsk;
	__be32			xid;
	unsigned int		count;	/* region pages */
	unsigned int		share;	/* the connection's, at admission */
	unsigned int		got;	/* pages held in @pages */
	/* share bias held while a copied WRITE payload is parked (§4) */
	unsigned int		extra;
	bool			parked;
	bool			shared;	/* @count reserved in the share */
	bool			granted;
	bool			paged;	/* @pw is or was on the page FIFO */
};

/*
 * The context of a single thread, including the request currently being
 * processed.
 *
 * RPC programs are free to use rq_private to stash thread-local information.
 * The sunrpc layer will not access it.
 */
struct svc_rqst {
	struct list_head	rq_all;		/* all threads list */
	struct llist_node	rq_idle;	/* On the idle list */
	struct rcu_head		rq_rcu_head;	/* for RCU deferred kfree */
	struct svc_xprt *	rq_xprt;	/* transport ptr */

	struct sockaddr_storage	rq_addr;	/* peer address */
	size_t			rq_addrlen;
	struct sockaddr_storage	rq_daddr;	/* dest addr of request
						 *  - reply from here */
	size_t			rq_daddrlen;

	struct svc_serv *	rq_server;	/* RPC service definition */
	struct svc_pool *	rq_pool;	/* thread pool */
	const struct svc_procedure *rq_procinfo;/* procedure info */
	struct auth_ops *	rq_authop;	/* authentication flavour */
	struct svc_cred		rq_cred;	/* auth info */
	void *			rq_xprt_ctxt;	/* transport specific context ptr */
	struct svc_deferred_req*rq_deferred;	/* deferred request we are replaying */

	struct xdr_buf		rq_arg;
	struct xdr_stream	rq_arg_stream;
	struct xdr_stream	rq_res_stream;
	struct folio		*rq_scratch_folio;
	struct xdr_buf		rq_res;
	unsigned long		rq_maxpages;	/* entries per page array */
	unsigned long		rq_pages_nfree;	/* rq_pages entries NULLed by transport */
	struct page *		*rq_pages;	/* Call buffer pages */
	struct page *		*rq_respages;	/* Reply buffer pages */
	struct page *		*rq_next_page; /* next reply page to use */
	struct page *		*rq_page_end;  /* one past the last reply page */

	struct folio_batch	rq_fbatch;

	/* Scratch array: ->xpo_recvfrom and ->xpo_sendto overwrite it */
	struct bio_vec		*rq_bvec;
	unsigned long		rq_maxbvecs;	/* entries in rq_bvec */
	struct svc_tcp_rx_state	*rq_tcp_rx;
	/* READ payload confined to region pages (svc_rqst_rx_region_read) */
	struct svc_rx_region_tx	*rq_rx_region_tx;
	struct page		**rq_rx_region_pages; /* region pages held, in order */
	unsigned int		rq_rx_region_count;
	unsigned int		rq_rx_region_used;    /* installed so far */
	unsigned int		rq_rx_region_reads;   /* non-empty READs still to run */
	unsigned long		*rq_rx_region_map;    /* rq_respages slots holding them */
	struct page		**rq_rx_region_saved; /* displaced, by slot */

	__be32			rq_xid;		/* transmission id */
	u32			rq_prog;	/* program number */
	u32			rq_vers;	/* program version */
	u32			rq_proc;	/* procedure number */
	u32			rq_prot;	/* IP protocol */
	unsigned long		rq_flags;	/* flags field */
	ktime_t			rq_qtime;	/* enqueue time */

	void *			rq_argp;	/* decoded arguments */
	void *			rq_resp;	/* xdr'd results */
	__be32			*rq_accept_statp;
	void *			rq_auth_data;	/* flavor-specific data */
	__be32			rq_auth_stat;	/* authentication status */
	int			rq_auth_slack;	/* extra space xdr code
						 * should leave in head
						 * for krb5i, krb5p.
						 */
	int			rq_reserved;	/* space on socket outq
						 * reserved for this request
						 */
	ktime_t			rq_stime;	/* start time */

	struct cache_req	rq_chandle;	/* handle passed to caches for 
						 * request delaying 
						 */
	/* Catering to nfsd */
	struct auth_domain *	rq_client;	/* RPC peer info */
	struct auth_domain *	rq_gssclient;	/* "gss/"-style peer info */
	/* svcauth_unix's ip_maps and gids cached for this rqst's calls */
	struct svcauth_unix_borrow *rq_auth_borrow;
	bool			rq_client_lent;	/* rq_client's ref is the cache's */
	bool			rq_gi_lent;	/* so is rq_cred.cr_group_info's */
	struct task_struct	*rq_task;	/* service thread */
	struct net		*rq_bc_net;	/* pointer to backchannel's
						 * net namespace
						 */

	int			rq_err;		/* Thread sets this to inidicate
						 * initialisation success.
						 */

	unsigned long		bc_to_initval;
	unsigned int		bc_to_retries;
	unsigned int		rq_status_counter; /* RPC processing counter */
	u8			rq_rtc_reason;	/* rtc: why the work item gave up */
	unsigned int		rq_rtc_aoffset;	/* rtc: reply offset across async */
	struct svc_rtc_rqst	*rq_rtc;	/* rtc: pool entry */
	void			*rq_rtc_priv;	/* rtc: upper layer per-rqst state */
	void			*rq_private;	/* For use by the service thread */
	unsigned int		rq_spin_ns;	/* adaptive idle spin budget */
	struct svc_xprt		*rq_handoff;	/* transport an enqueue gave this idle thread */
};

/* bits for rq_flags */
enum {
	RQ_SECURE,		/* secure port */
	RQ_LOCAL,		/* local request */
	RQ_USEDEFERRAL,		/* use deferral */
	RQ_DROPME,		/* drop current reply */
	RQ_VICTIM,		/* Have agreed to shut down */
	RQ_DATA,		/* request has data */
	RQ_RTC,			/* run-to-completion rqst: no thread behind it */
	RQ_RTC_TRY,		/* served on an rtc work item: lookup-only */
	RQ_RTC_MISS,		/* rtc attempt abandoned: hand to a thread */
	RQ_RTC_ASYNC,		/* rtc reply completes in svc_rtc_complete() */
	RQ_RTC_COUNT,		/* rtc attempt owes its vs_count bump */
	RQ_PAYLOAD_SHARED,	/* a later operation still reads the payload */
	RQ_WAKING,		/* a wake of this idle thread is in flight */
	RQ_WAKING_SIB,		/* ... for another pool's work */
	RQ_HANDOFF,		/* the wake brings a transport in rq_handoff */
	RQ_SEND_MORE,		/* the rtc FIFO sends another reply after it */
};

#define SVC_NET(rqst) (rqst->rq_xprt ? rqst->rq_xprt->xpt_net : rqst->rq_bc_net)

/*
 * Rigorous type checking on sockaddr type conversions
 */
static inline struct sockaddr_in *svc_addr_in(const struct svc_rqst *rqst)
{
	return (struct sockaddr_in *) &rqst->rq_addr;
}

static inline struct sockaddr_in6 *svc_addr_in6(const struct svc_rqst *rqst)
{
	return (struct sockaddr_in6 *) &rqst->rq_addr;
}

static inline struct sockaddr *svc_addr(const struct svc_rqst *rqst)
{
	return (struct sockaddr *) &rqst->rq_addr;
}

static inline struct sockaddr_in *svc_daddr_in(const struct svc_rqst *rqst)
{
	return (struct sockaddr_in *) &rqst->rq_daddr;
}

static inline struct sockaddr_in6 *svc_daddr_in6(const struct svc_rqst *rqst)
{
	return (struct sockaddr_in6 *) &rqst->rq_daddr;
}

static inline struct sockaddr *svc_daddr(const struct svc_rqst *rqst)
{
	return (struct sockaddr *) &rqst->rq_daddr;
}

/**
 * svc_thread_should_stop - check if this thread should stop
 * @rqstp: the thread that might need to stop
 *
 * To stop an svc thread, the pool flags SP_NEED_VICTIM and SP_VICTIM_REMAINS
 * are set.  The first thread which sees SP_NEED_VICTIM clears it, becoming
 * the victim using this function.  It should then promptly call
 * svc_exit_thread() to complete the process, clearing SP_VICTIM_REMAINS
 * so the task waiting for a thread to exit can wake and continue.
 *
 * Return values:
 *   %true: caller should invoke svc_exit_thread()
 *   %false: caller should do nothing
 */
static inline bool svc_thread_should_stop(struct svc_rqst *rqstp)
{
	struct svc_pool *pool = rqstp->rq_pool;

	/* read first: a test_and_clear_bit() writes the line even when clear */
	if (test_bit(SP_NEED_VICTIM, &pool->sp_flags) &&
	    test_and_clear_bit(SP_NEED_VICTIM, &pool->sp_flags))
		set_bit(RQ_VICTIM, &rqstp->rq_flags);

	return test_bit(RQ_VICTIM, &rqstp->rq_flags);
}

/**
 * svc_thread_init_status - report whether thread has initialised successfully
 * @rqstp: the thread in question
 * @err: errno code
 *
 * After performing any initialisation that could fail, and before starting
 * normal work, each sunrpc svc_thread must call svc_thread_init_status()
 * with an appropriate error, or zero.
 *
 * If zero is passed, the thread is ready and must continue until
 * svc_thread_should_stop() returns true.  If a non-zero error is passed
 * the call will not return - the thread will exit.
 */
static inline void svc_thread_init_status(struct svc_rqst *rqstp, int err)
{
	store_release_wake_up(&rqstp->rq_err, err);
	if (err)
		kthread_exit(1);
}

struct svc_deferred_req {
	u32			prot;	/* protocol (UDP or TCP) */
	bool			secure;	/* RQ_SECURE of the original request */
	struct svc_xprt		*xprt;
	struct sockaddr_storage	addr;	/* where reply must go */
	size_t			addrlen;
	struct sockaddr_storage	daddr;	/* where reply must come from */
	size_t			daddrlen;
	void			*xprt_ctxt;
	struct cache_deferred_req handle;
	struct svc_rx_region_park rx_region;	/* parked for region pages */
	/* a region park's copied WRITE payload, on page->lru (§4) */
	struct list_head	arg_pages;
	unsigned int		arg_page_len;
	unsigned int		arg_head_len;	/* of @args; the tail follows */
	int			argslen;
	__be32			args[];
};

struct svc_process_info {
	union {
		int  (*dispatch)(struct svc_rqst *rqstp);
		struct {
			unsigned int lovers;
			unsigned int hivers;
		} mismatch;
	};
};

/*
 * RPC program - an array of these can use the same transport endpoint
 */
struct svc_program {
	u32			pg_prog;	/* program number */
	unsigned int		pg_lovers;	/* lowest version */
	unsigned int		pg_hivers;	/* highest version */
	unsigned int		pg_nvers;	/* number of versions */
	const struct svc_version **pg_vers;	/* version array */
	char *			pg_name;	/* service name */
	char *			pg_class;	/* class name: services sharing authentication */
	enum svc_auth_status	(*pg_authenticate)(struct svc_rqst *rqstp);
	__be32			(*pg_init_request)(struct svc_rqst *,
						   const struct svc_program *,
						   struct svc_process_info *);
	int			(*pg_rpcbind_set)(struct net *net,
						  const struct svc_program *,
						  u32 version, int family,
						  unsigned short proto,
						  unsigned short port);
};

/*
 * RPC program version
 */
struct svc_version {
	u32			vs_vers;	/* version number */
	u32			vs_nproc;	/* number of procedures */
	const struct svc_procedure *vs_proc;	/* per-procedure info */
	u32			vs_xdrsize;	/* xdrsize needed for this version */

	/* Don't register with rpcbind */
	bool			vs_hidden;

	/* Don't care if the rpcbind registration fails */
	bool			vs_rpcb_optnl;

	/* Need xprt with congestion control */
	bool			vs_need_cong_ctrl;

	/* Dispatch function */
	int			(*vs_dispatch)(struct svc_rqst *rqstp);
};

/*
 * RPC procedure info
 */
struct svc_procedure {
	/* process the request: */
	__be32			(*pc_func)(struct svc_rqst *);
	/* XDR decode args: */
	bool			(*pc_decode)(struct svc_rqst *rqstp,
					     struct xdr_stream *xdr);
	/* XDR encode result: */
	bool			(*pc_encode)(struct svc_rqst *rqstp,
					     struct xdr_stream *xdr);
	/* XDR free result: */
	void			(*pc_release)(struct svc_rqst *);
	unsigned int		pc_argsize;	/* argument struct size */
	unsigned int		pc_argzero;	/* how much of argument to clear */
	unsigned int		pc_ressize;	/* result struct size */
	unsigned int		pc_cachetype;	/* cache info (NFS) */
	unsigned int		pc_xdrressize;	/* maximum size of XDR reply */
	bool			pc_xdr_bvec;	/* decodes a call described by bvecs */
	const char *		pc_name;	/* for display */
	/* READ payload pages the decoded call will return, for confinement */
	unsigned int		(*pc_read_pages)(struct svc_rqst *rqstp);
};

static inline bool
svc_proc_accepts_xdr_bvec(const struct svc_procedure *procp, u32 auth_flavor)
{
	return procp && procp->pc_xdr_bvec &&
		(auth_flavor == RPC_AUTH_NULL || auth_flavor == RPC_AUTH_UNIX);
}

/*
 * Function prototypes.
 */
int sunrpc_set_pool_mode(const char *val);
int sunrpc_get_pool_mode(char *val, size_t size);
void svc_rpcb_cleanup(struct svc_serv *serv, struct net *net);
int svc_bind(struct svc_serv *serv, struct net *net);
unsigned int svc_rpcb_failure_count(struct svc_serv *serv);
struct svc_serv *svc_create(struct svc_program *, unsigned int,
			    int (*threadfn)(void *data));
bool		   svc_rqst_replace_page(struct svc_rqst *rqstp,
					 struct page *page);
void		   svc_rqst_release_pages(struct svc_rqst *rqstp);
int		   svc_rqst_res_to_bvec(struct svc_rqst *rqstp,
					unsigned int skip);
int		   svc_rqst_arg_iter_init(struct svc_rqst *rqstp,
					  struct iov_iter *iter,
					  size_t offset, size_t len);
void		   svc_rqst_arg_flush(struct svc_rqst *rqstp, size_t len);
bool		   svc_rqst_set_arg_len(struct svc_rqst *rqstp,
					unsigned int len);
void		   svc_rqst_release_payload(struct svc_rqst *rqstp);
int		   svc_rqst_bounce_payload(struct svc_rqst *rqstp,
					   const struct xdr_buf *payload,
					   unsigned int align,
					   unsigned int mem_align,
					   struct bio_vec *bvec,
					   unsigned int bvec_size);
void		   svc_rqst_bounce_done(struct svc_rqst *rqstp,
					struct bio_vec *bvec,
					unsigned int nvecs);
int		   svc_rqst_rx_region_read(struct svc_rqst *rqstp,
					   unsigned int pages);
void		   svc_rqst_rx_region_unconfine(struct svc_rqst *rqstp,
						bool served);
bool		   svc_rqst_rx_region_fill(struct svc_rqst *rqstp,
					   unsigned int n);
void		   svc_rqst_rx_region_uninstall(struct svc_rqst *rqstp,
						bool restore);
void		   svc_rqst_rx_region_restore(struct svc_rqst *rqstp);
void		   svc_rtc_count_proc(struct svc_rqst *rqstp);
int		   svc_pool_node(struct svc_serv *serv, struct svc_pool *pool);

/* Does @rqstp hold region pages for its READ payload? */
static inline bool svc_rqst_rx_region_held(const struct svc_rqst *rqstp)
{
	return rqstp->rq_rx_region_tx;
}

/* Has any READ of @rqstp been read into its region pages yet? */
static inline bool svc_rqst_rx_region_used(const struct svc_rqst *rqstp)
{
	return rqstp->rq_rx_region_used;
}
int		   svc_new_thread(struct svc_serv *serv, struct svc_pool *pool);
void		   svc_exit_thread(struct svc_rqst *);
struct svc_serv *  svc_create_pooled(struct svc_program *prog,
				     unsigned int nprog,
				     struct svc_stat *stats,
				     struct net *net,
				     unsigned int bufsize,
				     int (*threadfn)(void *data));
int		   svc_set_pool_threads(struct svc_serv *serv, struct svc_pool *pool,
					unsigned int min_threads, unsigned int max_threads);
void		   svc_pools_publish_threads(struct svc_serv *serv, unsigned int min_threads,
					     const int *nthreads, unsigned int n,
					     bool running);
int		   svc_set_num_threads(struct svc_serv *serv, unsigned int min_threads,
				       unsigned int nrservs);
int		   svc_pool_stats_open(struct svc_info *si, struct file *file);
void		   svc_process(struct svc_rqst *rqstp);
void		   svc_rtc_process_resume(struct svc_rqst *rqstp, int rc);
void		   svc_rtc_process_abandon(struct svc_rqst *rqstp);
void		   svc_process_bc(struct rpc_rqst *req, struct svc_rqst *rqstp);
int		   svc_register(struct svc_serv *serv, struct net *net,
				const int family, const unsigned short proto,
				const unsigned short port);

void		   svc_wake_up(struct svc_serv *);
void		   svc_reserve(struct svc_rqst *rqstp, int space);
bool		   svc_pool_wake_idle_thread(struct svc_pool *pool);
bool		   svc_pool_claim_idle_thread(struct svc_pool *pool,
					      bool sibling);
bool		   svc_pool_hand_idle_thread(struct svc_pool *pool,
					     struct svc_xprt *xprt);
#if IS_ENABLED(CONFIG_KUNIT)
unsigned int svc_pool_map_fill_percpu(unsigned int *to_pool,
				      unsigned int *pool_to,
				      const struct cpumask *cpus,
				      const struct cpumask *possible,
				      int (*node_of)(unsigned int cpu,
						     const void *arg),
				      const void *arg, unsigned int nr_nodes);
void svc_pool_ext_layout(const struct svc_pool *pools,
			 struct svc_pool_ext *ext, unsigned int npools);
void svc_pool_split_init(struct svc_pool_split *s,
			 const struct svc_pool_ext *ext, unsigned int npools,
			 unsigned int total);
unsigned int svc_pool_split_next(struct svc_pool_split *s,
				 const struct svc_pool_ext *ext,
				 unsigned int i);
void svc_pool_far_window(unsigned int j, unsigned int n, unsigned int m,
			 unsigned int *lo, unsigned int *hi);
void svc_pool_idle_add(struct svc_pool_ext *ext, struct svc_pool *pool,
		       struct svc_rqst *rqstp);
bool svc_pool_idle_del(struct svc_pool_ext *ext, struct svc_pool *pool,
		       struct svc_rqst *rqstp);
unsigned int svc_pool_wake_sibling(struct svc_pool *pools,
				   struct svc_pool_ext *ext,
				   unsigned int self);
struct svc_pool *svc_pool_steal_source(struct svc_pool *pools,
				       const struct svc_pool_ext *ext,
				       unsigned int self);
struct svc_xprt *svc_xprt_steal(struct svc_pool *pools,
				const struct svc_pool_ext *ext,
				unsigned int self, unsigned int *from);
bool svc_thread_idle_spin(struct svc_rqst *rqstp, unsigned int max_us);
void svc_thread_pass_claim(struct svc_rqst *rqstp, bool sib);
struct svc_steal_cycle;
bool svc_thread_sibling_work(struct svc_rqst *rqstp,
			     struct svc_steal_cycle *cyc);
void svc_pool_enqueue_xprt(struct svc_serv *serv, struct svc_pool *pool,
			   struct svc_xprt *xprt);
#endif
struct svc_pool   *svc_pool_for_cpu(struct svc_serv *serv);
struct svc_pool   *svc_pool_for_cpu_on(struct svc_serv *serv, unsigned int cpu);
struct svc_rqst *svc_rqst_alloc(struct svc_serv *serv,
				struct svc_pool *pool, int node);
void		   svc_rqst_free(struct svc_rqst *rqstp);
unsigned int	   svc_serv_nrpools(const struct svc_serv *serv);
char *		   svc_print_addr(struct svc_rqst *, char *, size_t);
const char *	   svc_proc_name(const struct svc_rqst *rqstp);
int		   svc_encode_result_payload(struct svc_rqst *rqstp,
					     unsigned int offset,
					     unsigned int length);
__be32		   svc_generic_init_request(struct svc_rqst *rqstp,
					    const struct svc_program *progp,
					    struct svc_process_info *procinfo);
__be32		   svc_proc_lookup(const struct svc_program *progp, u32 version,
				   u32 procedure,
				   const struct svc_version **verspp,
				   const struct svc_procedure **procpp);
int		   svc_generic_rpcbind_set(struct net *net,
					   const struct svc_program *progp,
					   u32 version, int family,
					   unsigned short proto,
					   unsigned short port);

#define	RPC_MAX_ADDRBUFLEN	(63U)

/**
 * svc_rqst_page_release - release a page associated with an RPC transaction
 * @rqstp: RPC transaction context
 * @page: page to release
 *
 * Released pages are batched and freed together, reducing
 * allocator pressure under heavy RPC workloads.
 */
static inline void svc_rqst_page_release(struct svc_rqst *rqstp,
					 struct page *page)
{
	if (!folio_batch_add(&rqstp->rq_fbatch, page_folio(page)))
		__folio_batch_release(&rqstp->rq_fbatch);
}

/*
 * When we want to reduce the size of the reserved space in the response
 * buffer, we need to take into account the size of any checksum data that
 * may be at the end of the packet. This is difficult to determine exactly
 * for all cases without actually generating the checksum, so we just use a
 * static value.
 */
static inline void svc_reserve_auth(struct svc_rqst *rqstp, int space)
{
	svc_reserve(rqstp, space + rqstp->rq_auth_slack);
}

/**
 * svcxdr_init_decode - Prepare an xdr_stream for Call decoding
 * @rqstp: controlling server RPC transaction context
 *
 * The stream records @rqstp, so a codec running on it reaches the
 * transaction with svcxdr_rqst().
 */
static inline void svcxdr_init_decode(struct svc_rqst *rqstp)
{
	struct xdr_stream *xdr = &rqstp->rq_arg_stream;
	struct xdr_buf *buf = &rqstp->rq_arg;
	struct kvec *argv = buf->head;

	WARN_ON(buf->len != buf->head->iov_len + buf->page_len + buf->tail->iov_len);
	buf->len = buf->head->iov_len + buf->page_len + buf->tail->iov_len;

	xdr_init_decode(xdr, buf, argv->iov_base, NULL);
	xdr_set_scratch_folio(xdr, rqstp->rq_scratch_folio);
	xdr->xdrgen_ctx = rqstp;
}

/**
 * svcxdr_init_encode - Prepare an xdr_stream for svc Reply encoding
 * @rqstp: controlling server RPC transaction context
 *
 * The stream records @rqstp, so a codec running on it reaches the
 * transaction with svcxdr_rqst().
 *
 * When @rqstp->rq_res has no page array, the caller sets rq_res.buflen
 * to the size of the head kvec, and the stream ends there.
 */
static inline void svcxdr_init_encode(struct svc_rqst *rqstp)
{
	struct xdr_stream *xdr = &rqstp->rq_res_stream;
	struct xdr_buf *buf = &rqstp->rq_res;
	struct kvec *resv = buf->head;

	xdr_reset_scratch_buffer(xdr);

	xdr->buf = buf;
	xdr->iov = resv;
	xdr->p   = resv->iov_base + resv->iov_len;
	buf->len = resv->iov_len;
	xdr->page_ptr = buf->pages - 1;
	if (buf->pages) {
		xdr->end = resv->iov_base + PAGE_SIZE;
		buf->buflen = PAGE_SIZE * (rqstp->rq_page_end - buf->pages);
	} else {
		/* svc_process_bc() passes the transport's send buffer */
		xdr->end = resv->iov_base + buf->buflen;
	}
	xdr->rqst = NULL;
	xdr->xdrgen_ctx = rqstp;
}

/**
 * svcxdr_rqst - Retrieve the transaction bound to an xdr_stream
 * @xdr: stream to query
 *
 * Return: the controlling svc_rqst when @xdr was initialized by
 * svcxdr_init_decode() or svcxdr_init_encode(), otherwise NULL.
 */
static inline struct svc_rqst *svcxdr_rqst(struct xdr_stream *xdr)
{
	return xdr->xdrgen_ctx;
}

/**
 * svcxdr_encode_opaque_pages - Insert pages into an xdr_stream
 * @xdr: xdr_stream to be updated
 * @pages: array of pages to insert
 * @base: starting offset of first data byte in @pages
 * @len: number of data bytes in @pages to insert
 *
 * After the @pages are added, the tail iovec is instantiated pointing
 * to end of the head buffer, and the stream is set up to encode
 * subsequent items into the tail.
 */
static inline void svcxdr_encode_opaque_pages(struct svc_rqst *rqstp,
					      struct xdr_stream *xdr,
					      struct page **pages,
					      unsigned int base,
					      unsigned int len)
{
	xdr_write_pages(xdr, pages, base, len);
	xdr->page_ptr = rqstp->rq_next_page - 1;
}

/**
 * svcxdr_encode_opaque_payload - Encode a page-resident opaque data item
 * @xdr: xdr_stream to be updated
 * @len: number of octets of content in the data item
 *
 * Context: Process context. @xdr must have been initialized by
 *	    svcxdr_init_encode() and still be positioned in the reply
 *	    head.
 *
 * Return:
 *   %true: Success
 *   %false: The reply head cannot hold the length prefix and XDR
 *   padding, or the transport could not accommodate the result
 *   payload. The page_len of @xdr->buf is reset to zero.
 */
static inline bool svcxdr_encode_opaque_payload(struct xdr_stream *xdr, u32 len)
{
	struct svc_rqst *rqstp = svcxdr_rqst(xdr);
	struct xdr_buf *buf = xdr->buf;

	/*
	 * The length prefix and any pad word must land in the reply
	 * head. A prefix that spills into the first Reply page lands
	 * on the payload itself, and xdr_write_pages() BUGs when the
	 * pad word does not fit.
	 */
	if ((xdr->end - xdr->p) * XDR_UNIT < XDR_UNIT + xdr_pad_size(len))
		goto out_err;
	if (xdr_stream_encode_u32(xdr, len) < 0)
		goto out_err;
	if (svc_encode_result_payload(rqstp, buf->head->iov_len, len) < 0)
		goto out_err;
	svcxdr_encode_opaque_pages(rqstp, xdr, buf->pages, buf->page_base, len);
	return true;

out_err:
	/*
	 * A splice read sets page_len but not buf->len. Clear page_len, or
	 * xdr_truncate_encode() takes the page branch.
	 */
	buf->page_len = 0;
	return false;
}

/**
 * svcxdr_decode_opaque_payload - Decode a page-resident opaque data item
 * @xdr: xdr_stream to be decoded
 * @payload: on success, describes the octets of the data item's content
 * @maxlen: largest data item length the caller will accept, or zero for
 *	    no limit
 *
 * A bulk payload such as the content of an NFS WRITE request resides in
 * the pages of the Receive buffer. Rather than copy it, set @payload to
 * describe the item's content in place.
 *
 * Context: Process context. @xdr must have been initialized by
 *	    svcxdr_init_decode().
 *
 * Return:
 *   %true: @payload describes the item in place and @xdr has advanced
 *	    past it
 *   %false: a bounds error occurred, or the length prefix exceeds
 *	     @maxlen; @payload is undefined
 */
static inline bool svcxdr_decode_opaque_payload(struct xdr_stream *xdr,
						struct xdr_buf *payload,
						u32 maxlen)
{
	u32 len;

	if (xdr_stream_decode_u32(xdr, &len) < 0)
		return false;
	if (maxlen && len > maxlen)
		return false;
	return xdr_stream_subsegment(xdr, payload, len);
}

/**
 * svcxdr_set_auth_slack - Set aside space for the security flavor's trailer
 * @rqstp: RPC transaction
 * @slack: buffer space to reserve for the transaction's security flavor
 *
 * Record the slack in @rqstp and take it off rq_res.buflen and the end
 * of the head, so the Reply leaves room for the flavor's trailer. A
 * flavor that encodes its trailer through rq_res_stream calls
 * svcxdr_restore_auth_slack() first to get the space back.
 */
static inline void svcxdr_set_auth_slack(struct svc_rqst *rqstp, int slack)
{
	struct xdr_stream *xdr = &rqstp->rq_res_stream;
	struct xdr_buf *buf = &rqstp->rq_res;
	struct kvec *resv = buf->head;

	rqstp->rq_auth_slack = slack;

	xdr->end -= XDR_QUADLEN(slack);
	buf->buflen -= rqstp->rq_auth_slack;

	WARN_ON(xdr->iov != resv);
	WARN_ON(xdr->p > xdr->end);
}

/**
 * svcxdr_restore_auth_slack - Return the auth slack to the Reply buffer
 * @rqstp: RPC transaction
 *
 * Give back the space svcxdr_set_auth_slack() set aside, so the
 * security flavor can encode its trailer after the Reply.
 *
 * Context: Process context. Call at most once per Reply, after the
 * Reply has been encoded.
 */
static inline void svcxdr_restore_auth_slack(struct svc_rqst *rqstp)
{
	struct xdr_stream *xdr = &rqstp->rq_res_stream;
	struct xdr_buf *buf = &rqstp->rq_res;
	void *page_end, *end;
	int left;

	buf->buflen += rqstp->rq_auth_slack;

	/*
	 * A zero-byte xdr_reserve_space_vec() leaves iov NULL with end == p
	 * in the head. Extending end here would put the trailer in the head
	 * but charge it to page_len.
	 */
	if (!xdr->iov && !buf->page_len)
		return;

	/* The head and the tail both sit in the head page */
	if (xdr->iov) {
		xdr->end += XDR_QUADLEN(rqstp->rq_auth_slack);
		return;
	}

	/* p on a page boundary still belongs to *page_ptr */
	page_end = page_address(*xdr->page_ptr) + PAGE_SIZE;
	left = buf->buflen - buf->len;
	end = (void *)xdr->p + max(left, 0);
	xdr->end = end < page_end ? end : page_end;
}

/**
 * svcxdr_set_accept_stat - Reserve space for the accept_stat field
 * @rqstp: RPC transaction context
 *
 * Return values:
 *   %true: Success
 *   %false: No response buffer space was available
 */
static inline bool svcxdr_set_accept_stat(struct svc_rqst *rqstp)
{
	struct xdr_stream *xdr = &rqstp->rq_res_stream;

	rqstp->rq_accept_statp = xdr_reserve_space(xdr, XDR_UNIT);
	if (unlikely(!rqstp->rq_accept_statp))
		return false;
	*rqstp->rq_accept_statp = rpc_success;
	return true;
}

#endif /* SUNRPC_SVC_H */
