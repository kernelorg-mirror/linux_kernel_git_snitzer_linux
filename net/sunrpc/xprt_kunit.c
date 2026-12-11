// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the SUNRPC client transmit path.
 *
 * Suite sunrpc_inline_first_leg: which async tasks run their first FSM leg
 * in the submitter (rpc_inline_ok()), what blocks that leg, and where it
 * ends.  A recording transport (F-rec) stands in for a socket: it records
 * the context of every send and can complete the reply from inside the
 * send.  Every row samples the test thread's nvcsw right after
 * rpc_run_task() returns, before it waits for anything.
 *
 * Suite sunrpc_xprt_tcp_send: a record goes out with MSG_MORE while another
 * request is queued behind it, and xprt_transmit() pushes what MSG_MORE held
 * back before it gives up the send lock.  Each case drives a real TCP
 * rpc_clnt over loopback to a peer socket the test owns (F-tcp).  The
 * transport ops are copied and wrapped only to observe: every wrapper calls
 * the real op.  While a batch is sent the test holds lock_sock() on the
 * peer, so incoming data waits in its backlog and no ACK can release a
 * held tail before the socket is read.
 *
 * Rows that need a kernel option (MEMCG, FAILSLAB) fail rather than skip
 * without it: evidence kernels carry the config.
 */

#include <kunit/test.h>
#include <kunit/visibility.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/in.h>
#include <linux/kprobes.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/net.h>
#include <linux/netdevice.h>
#include <linux/pagemap.h>
#include <linux/rtnetlink.h>
#include <linux/rwsem.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task_stack.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/sunrpc/clnt.h>
#include <linux/sunrpc/metrics.h>
#include <linux/sunrpc/sched.h>
#include <linux/sunrpc/xprt.h>
#include <linux/sunrpc/xprtsock.h>
#include <linux/workqueue.h>
#include <net/hotdata.h>
#include <net/tcp.h>

#include "sunrpc.h"

/* A worker holder's batch cap after its own request, xprt_transmit() */
#define XK_WORKER_BATCH_REQS	64
#define XK_MAX_TASKS	(XK_WORKER_BATCH_REQS + 4)
#define XK_MAX_SENDS	XK_MAX_TASKS
#define XK_RUN		8	/* XS_RECV_RUN_MAX, xprtsock.c */
#define XK_MAX_SESS	8
#define XK_WAIT_MS	5000

enum { XK_PROC_NULL, XK_PROC_PAGES };

struct xk_pages {
	struct page **pages;
	unsigned int len;
};

/* One send_request call */
struct xk_send {
	long qlen;		/* xmit_queuelen when the send started */
	bool more;		/* xs_tcp_xmit_more() when the send started */
	int status;
	u32 xid;
	unsigned int slen;
	unsigned int bytes_sent;	/* rq_bytes_sent after the send */
	u32 unsent;		/* write_seq - snd_nxt after the send */
	bool cork;		/* TCP_NAGLE_CORK left set after the send */
	bool pending;		/* xmit_more_pending after the send */
	bool leg;		/* sent from a NOWAIT leg (the test thread) */
	bool handoff;		/* the send handed the leg to rpciod */
	bool owned;		/* leg_owned after the send: past lock_sock_try() */
	gfp_t allocation;	/* sk_allocation at entry, before any harness swap */
};

/* One hold of the send lock, closed by release_xprt */
struct xk_sess {
	unsigned int sends;
	unsigned int flushes;
	bool last_pending;	/* xmit_more_pending after the last send */
	u32 unsent;		/* at release */
	bool pending;		/* at release */
};

struct xk_ctx {
	struct rpc_xprt_ops ops;
	const struct rpc_xprt_ops *real;
	struct rpc_clnt *clnt;
	struct rpc_xprt *xprt;
	struct sock *sk;
	struct socket *lsock;
	struct socket *peer;
	void (*after_send)(struct xk_ctx *ctx, struct rpc_rqst *req);
	unsigned int ncall;
	bool nowait;			/* xk_start() admits RPC_INLINE_NOWAIT */
	unsigned int inject_at;		/* send_request call that fails */
	bool nomem;			/* every send's socket allocation fails */
	unsigned int nsend;
	struct xk_send send[XK_MAX_SENDS];
	unsigned int sess_sends;
	unsigned int sess_flushes;
	bool last_pending;
	unsigned int nsess;
	struct xk_sess sess[XK_MAX_SESS];
	unsigned int ntask;
	struct rpc_task *task[XK_MAX_TASKS];
	int status[XK_MAX_TASKS];
	struct xk_rec {
		u32 xid;
		u32 len;
	} rec[XK_MAX_SENDS];		/* records the peer read, matched in xk_finish() */
	unsigned int nrec;
	bool skip;
	u32 skip_xid;			/* reply already completed by the test */
	/* The last flush that ended a NOWAIT leg's owned section */
	bool flush_leg;
	int flush_saved;		/* leg_sndbuf */
	int flush_before;		/* sk_sndbuf before the flush */
	int flush_after;		/* sk_sndbuf after the flush */
	bool flush_acked;		/* snd_una moved in the owned section */
	u32 leg_una;			/* snd_una at the leg's first send */
	/* K9: the state a case set, put back after the leg's hand-off */
	u16 k9_srcport;
	unsigned char k9_reuseport;
	struct mem_cgroup *k9_memcg;
	/* K11: the second, non-TCP transport and where it was reached */
	struct rpc_xprt *udp;
	const struct rpc_xprt_ops *udp_real;
	struct rpc_xprt_ops udp_ops;
	struct task_struct *prep_task;
	struct task_struct *slot_task; struct rpc_xprt *slot_xprt;
	bool slot_worker;
	/* the largest record body: one frag page, 64K with 64K pages */
	u8 buf[PAGE_SIZE > SZ_32K ? PAGE_SIZE : SZ_32K];
};

static struct xk_ctx *xk_cur;

#define xk_wait_for(cond)						\
({									\
	unsigned long __end = jiffies + msecs_to_jiffies(XK_WAIT_MS);	\
	bool __ok;							\
									\
	while (!(__ok = (cond)) && time_before(jiffies, __end))		\
		usleep_range(1000, 2000);				\
	__ok;								\
})

static u32 xk_unsent(struct rpc_xprt *xprt)
{
	const struct tcp_sock *tp =
		tcp_sk(container_of(xprt, struct sock_xprt, xprt)->inet);

	return READ_ONCE(tp->write_seq) - READ_ONCE(tp->snd_nxt);
}

static int xk_send_request(struct rpc_rqst *req)
{
	struct xk_ctx *ctx = xk_cur;
	struct rpc_xprt *xprt = req->rq_xprt;
	struct xk_send *s = &ctx->send[min(ctx->nsend, XK_MAX_SENDS - 1)];
	struct sock_xprt *transport = container_of(xprt, struct sock_xprt, xprt);
	struct sock *sk = transport->inet;
	bool nomem __maybe_unused = READ_ONCE(ctx->nomem);
	gfp_t allocation __maybe_unused = 0;
	int sndbuf __maybe_unused = 0;

	s->qlen = atomic_long_read(&xprt->xmit_queuelen);
	s->more = xs_tcp_xmit_more(xprt);
	s->xid = be32_to_cpu(req->rq_xid);
	s->slen = req->rq_slen;
	s->leg = rpc_task_in_nowait_leg(xprt->snd_task);
	s->allocation = READ_ONCE(sk->sk_allocation);
	if (s->leg && !transport->leg_owned)
		ctx->leg_una = READ_ONCE(tcp_sk(sk)->snd_una);
#ifdef CONFIG_FAILSLAB
	/*
	 * Sustained failure: the send's first failslab-eligible allocation
	 * fails on whichever thread sends.  failslab skips reclaim-capable
	 * masks, so a send outside the leg gets a NOWAIT sk_allocation for
	 * the attempt (the leg sets its own and restores it at the flush).
	 */
	if (nomem) {
		if (!s->leg) {
			allocation = sk->sk_allocation;
			sndbuf = sk->sk_sndbuf;
			WRITE_ONCE(sk->sk_allocation, GFP_NOWAIT | __GFP_NOWARN);
		}
		WRITE_ONCE(current->fail_nth, 1);
	}
#endif
	if (++ctx->ncall == ctx->inject_at)
		s->status = -ENOTCONN;
	else
		s->status = ctx->real->send_request(req);
#ifdef CONFIG_FAILSLAB
	if (nomem) {
		WRITE_ONCE(current->fail_nth, 0);
		if (!s->leg) {
			WRITE_ONCE(sk->sk_allocation, allocation);
			/* undo sk_stream_moderate_sndbuf() on the miss */
			WRITE_ONCE(sk->sk_sndbuf, sndbuf);
		}
	}
#endif
	s->handoff = test_bit(RPC_TASK_LEG_HANDOFF, &xprt->snd_task->tk_runstate);
	s->owned = transport->leg_owned;
	s->bytes_sent = req->rq_bytes_sent;
	s->unsent = xk_unsent(xprt);
	s->cork = tcp_sk(container_of(xprt, struct sock_xprt, xprt)->inet)->nonagle &
		  TCP_NAGLE_CORK;
	s->pending = xprt->xmit_more_pending;
	ctx->last_pending = s->pending;
	ctx->sess_sends++;
	if (ctx->nsend < XK_MAX_SENDS)
		ctx->nsend++;
	if (ctx->after_send)
		ctx->after_send(ctx, req);
	return s->status;
}

static void xk_flush_send(struct rpc_xprt *xprt)
{
	struct xk_ctx *ctx = xk_cur;
	struct sock_xprt *transport = container_of(xprt, struct sock_xprt, xprt);
	struct sock *sk = transport->inet;
	bool leg = transport->leg_owned;
	int saved = transport->leg_sndbuf;
	int before = sk ? READ_ONCE(sk->sk_sndbuf) : 0;

	ctx->sess_flushes++;
	ctx->real->flush_send(xprt);
	if (leg) {
		/* an ACK the owned section held back is processed by now */
		ctx->flush_after = READ_ONCE(sk->sk_sndbuf);
		ctx->flush_acked = READ_ONCE(tcp_sk(sk)->snd_una) != ctx->leg_una;
		ctx->flush_saved = saved;
		ctx->flush_before = before;
		ctx->flush_leg = true;
	}
}

static void xk_release_xprt(struct rpc_xprt *xprt, struct rpc_task *task)
{
	struct xk_ctx *ctx = xk_cur;

	if (task && xprt->snd_task == task && ctx->nsess < XK_MAX_SESS) {
		struct xk_sess *s = &ctx->sess[ctx->nsess];

		s->sends = ctx->sess_sends;
		s->flushes = ctx->sess_flushes;
		s->last_pending = ctx->last_pending;
		s->unsent = xk_unsent(xprt);
		s->pending = xprt->xmit_more_pending;
		ctx->sess_sends = 0;
		ctx->sess_flushes = 0;
		ctx->last_pending = false;
		/* Publish the record before the count the test waits on */
		smp_store_release(&ctx->nsess, ctx->nsess + 1);
	}
	ctx->real->release_xprt(xprt, task);
}

static void xk_enc_void(struct rpc_rqst *req, struct xdr_stream *xdr,
			const void *obj)
{
}

static void xk_enc_pages(struct rpc_rqst *req, struct xdr_stream *xdr,
			 const void *obj)
{
	const struct xk_pages *args = obj;

	xdr_write_pages(xdr, args->pages, 0, args->len);
}

static int xk_dec_void(struct rpc_rqst *req, struct xdr_stream *xdr,
		       void *obj)
{
	return 0;
}

static const struct rpc_procinfo xk_procs[] = {
	[XK_PROC_NULL] = {
		.p_proc		= XK_PROC_NULL,
		.p_encode	= xk_enc_void,
		.p_decode	= xk_dec_void,
		.p_statidx	= XK_PROC_NULL,
		.p_name		= "NULL",
	},
	[XK_PROC_PAGES] = {
		.p_proc		= XK_PROC_PAGES,
		.p_encode	= xk_enc_pages,
		.p_decode	= xk_dec_void,
		.p_statidx	= XK_PROC_PAGES,
		.p_name		= "PAGES",
	},
};

static unsigned int xk_counts[ARRAY_SIZE(xk_procs)];

static const struct rpc_version xk_version1 = {
	.number		= 1,
	.nrprocs	= ARRAY_SIZE(xk_procs),
	.procs		= xk_procs,
	.counts		= xk_counts,
};

static const struct rpc_version *xk_versions[] = {
	[1] = &xk_version1,
};

static struct rpc_stat xk_stats;

static const struct rpc_program xk_program = {
	.name		= "xprt_kunit",
	.number		= 0x40000000,
	.nrvers		= ARRAY_SIZE(xk_versions),
	.version	= xk_versions,
	.stats		= &xk_stats,
};

static const struct rpc_timeout xk_timeout = {
	.to_initval	= 10 * HZ,
	.to_maxval	= 10 * HZ,
};

static const struct rpc_call_ops xk_call_ops = {};

static int xk_start(struct xk_ctx *ctx, u32 proc, struct xk_pages *args)
{
	struct rpc_message msg = {
		.rpc_proc	= &xk_procs[proc],
		.rpc_argp	= args,
	};
	struct rpc_task_setup setup = {
		.rpc_client	= ctx->clnt,
		.rpc_message	= &msg,
		.callback_ops	= &xk_call_ops,
		.flags		= RPC_TASK_ASYNC | RPC_TASK_SOFT,
	};
	struct rpc_task *task;

	if (ctx->ntask == XK_MAX_TASKS)
		return -ENOSPC;
	if (ctx->nowait) {
		if (!rpc_inline_ok(&setup, RPC_INLINE_NOWAIT, NULL))
			return -EPERM;
		setup.flags |= RPC_TASK_INLINE_OK;
	}
	task = rpc_run_task(&setup);
	if (IS_ERR(task))
		return PTR_ERR(task);
	ctx->task[ctx->ntask++] = task;
	return 0;
}

/* Wait for every started task, keep its status and drop it */
static bool xk_was_sent(const struct xk_ctx *ctx, u32 xid, u32 len)
{
	unsigned int i;

	for (i = 0; i < ctx->nsend; i++)
		if (!ctx->send[i].status && ctx->send[i].xid == xid &&
		    ctx->send[i].slen == len)
			return true;
	return false;
}

/*
 * Wait for every task, then match each record the peer read to a logged
 * send.  The peer can read a record before the sender logs its send, so
 * the match is made only once every task is done and the log is complete.
 */
static void xk_finish(struct kunit *test, struct xk_ctx *ctx)
{
	unsigned int i;

	for (i = 0; i < ctx->ntask; i++) {
		rpc_wait_for_completion_task(ctx->task[i]);
		ctx->status[i] = ctx->task[i]->tk_status;
		rpc_put_task(ctx->task[i]);
	}
	for (i = 0; i < ctx->nrec; i++)
		KUNIT_EXPECT_TRUE_MSG(test,
				      xk_was_sent(ctx, ctx->rec[i].xid, ctx->rec[i].len),
				      "record %u xid %#x length %u", i,
				      ctx->rec[i].xid, ctx->rec[i].len);
	ctx->nrec = 0;
}

static int xk_recv(struct xk_ctx *ctx, void *buf, size_t len)
{
	struct kvec iov = { .iov_base = buf, .iov_len = len };
	struct msghdr msg = {};

	return kernel_recvmsg(ctx->peer, &msg, &iov, 1, len,
			      MSG_WAITALL) == len ? 0 : -EIO;
}

/*
 * Read @n records from the peer, log each by xid and length for
 * xk_finish() to match to a completed send, and reply to each one the
 * test did not already complete.
 */
static void xk_serve(struct kunit *test, struct xk_ctx *ctx, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++) {
		__be32 *call = (__be32 *)ctx->buf;
		__be32 reply[7];
		struct kvec iov = { .iov_base = reply, .iov_len = sizeof(reply) };
		struct msghdr msg = {};
		__be32 rm;
		u32 len;

		if (xk_recv(ctx, &rm, sizeof(rm))) {
			KUNIT_FAIL(test, "record %u: no record marker", i);
			return;
		}
		KUNIT_EXPECT_TRUE(test, be32_to_cpu(rm) & RPC_LAST_STREAM_FRAGMENT);
		len = be32_to_cpu(rm) & RPC_FRAGMENT_SIZE_MASK;
		if (len < sizeof(*call) || len > sizeof(ctx->buf) ||
		    xk_recv(ctx, ctx->buf, len)) {
			KUNIT_FAIL(test, "record %u: bad body, length %u", i, len);
			return;
		}
		if (ctx->nrec < XK_MAX_SENDS) {
			ctx->rec[ctx->nrec].xid = be32_to_cpu(call[0]);
			ctx->rec[ctx->nrec].len = len;
			ctx->nrec++;
		}
		if (ctx->skip && be32_to_cpu(call[0]) == ctx->skip_xid)
			continue;
		reply[0] = cpu_to_be32(RPC_LAST_STREAM_FRAGMENT | 24);
		reply[1] = call[0];
		reply[2] = cpu_to_be32(RPC_REPLY);
		reply[3] = cpu_to_be32(RPC_MSG_ACCEPTED);
		reply[4] = cpu_to_be32(RPC_AUTH_NULL);
		reply[5] = 0;
		reply[6] = cpu_to_be32(RPC_SUCCESS);
		KUNIT_EXPECT_EQ(test, kernel_sendmsg(ctx->peer, &msg, &iov, 1,
						     sizeof(reply)),
				(int)sizeof(reply));
	}
}

/*
 * Tasks waiting for the send lock: asleep on ->sending, or parked on
 * ->pending by xprt_lock_write() (nothing else sleeps there in these tests)
 */
static unsigned int xk_lock_waiters(struct rpc_xprt *xprt)
{
	return READ_ONCE(xprt->sending.qlen) + READ_ONCE(xprt->pending.qlen);
}

/*
 * Queue @n requests behind a send lock the test holds, one at a time so
 * the first becomes the holder and its request leads the queue, then
 * release the lock and wait until @want_sess lock holds have ended in all.
 * No assertion may fire between taking XPRT_LOCKED and releasing it.  The
 * caller holds the peer socket, so no ACK frees a held tail.
 */
static void xk_queue(struct kunit *test, struct xk_ctx *ctx, unsigned int n,
		     struct xk_pages *args, unsigned int want_sess)
{
	struct rpc_xprt *xprt = ctx->xprt;
	unsigned int i;

	KUNIT_ASSERT_TRUE(test, xk_wait_for(!test_and_set_bit(XPRT_LOCKED,
							      &xprt->state)));
	xprt->snd_task = NULL;
	for (i = 0; i < n; i++) {
		if (xk_start(ctx, args ? XK_PROC_PAGES : XK_PROC_NULL,
			     args ? &args[i] : NULL) ||
		    !xk_wait_for(xk_lock_waiters(xprt) == i + 1)) {
			KUNIT_FAIL(test, "request %u did not queue", i);
			break;
		}
	}
	xprt_release_xprt(xprt, NULL);
	/* Pairs with the release in xk_release_xprt(): the records are complete */
	KUNIT_EXPECT_TRUE(test, xk_wait_for(smp_load_acquire(&ctx->nsess) >=
					    want_sess));
}

/* Clear the logs, then hold the peer socket until the caller releases it */
static void xk_hold_peer(struct xk_ctx *ctx)
{
	ctx->ncall = 0;
	ctx->nsend = 0;
	ctx->nsess = 0;
	ctx->sess_sends = 0;
	ctx->sess_flushes = 0;
	ctx->last_pending = false;
	ctx->ntask = 0;
	ctx->nrec = 0;
	lock_sock(ctx->peer->sk);
}

static void xk_batch(struct kunit *test, struct xk_ctx *ctx, unsigned int n,
		     struct xk_pages *args, unsigned int want_sess)
{
	xk_hold_peer(ctx);
	xk_queue(test, ctx, n, args, want_sess);
	release_sock(ctx->peer->sk);
}

/* Every completed send: no persistent cork; held bytes iff another was queued */
static void xk_expect_sends(struct kunit *test, const struct xk_ctx *ctx)
{
	unsigned int i;

	for (i = 0; i < ctx->nsend; i++) {
		const struct xk_send *s = &ctx->send[i];

		if (s->status)
			continue;
		KUNIT_EXPECT_FALSE_MSG(test, s->cork, "send %u", i);
		KUNIT_EXPECT_EQ_MSG(test, s->more, s->qlen > 1, "send %u", i);
		KUNIT_EXPECT_EQ_MSG(test, s->unsent > 0, s->qlen > 1,
				    "send %u: qlen %ld unsent %u", i, s->qlen,
				    s->unsent);
		KUNIT_EXPECT_EQ_MSG(test, s->pending, s->qlen > 1, "send %u", i);
	}
}

/* Invariant I at every lock release; flush iff the last send left more */
static void xk_expect_sessions(struct kunit *test, const struct xk_ctx *ctx)
{
	unsigned int i;

	for (i = 0; i < ctx->nsess; i++) {
		const struct xk_sess *s = &ctx->sess[i];

		KUNIT_EXPECT_EQ_MSG(test, s->unsent, 0, "session %u", i);
		KUNIT_EXPECT_FALSE_MSG(test, s->pending, "session %u", i);
		KUNIT_EXPECT_EQ_MSG(test, s->flushes, s->last_pending ? 1U : 0U,
				    "session %u", i);
	}
}

static void xk_expect_status(struct kunit *test, const struct xk_ctx *ctx,
			     unsigned int from)
{
	unsigned int i;

	for (i = from; i < ctx->ntask; i++)
		KUNIT_EXPECT_EQ_MSG(test, ctx->status[i], 0, "task %u", i);
}

static void xk_loopback_down(void *dev)
{
	rtnl_lock();
	dev_close(dev);
	rtnl_unlock();
}

/* A built-in KUnit run starts before anything brings up lo. */
static void xk_loopback_up(struct kunit *test)
{
	struct net_device *lo = init_net.loopback_dev;
	int err;

	if (netif_running(lo))
		return;
	rtnl_lock();
	err = dev_open(lo, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_loopback_down,
							lo), 0);
}

static void xk_sock_release(void *sock)
{
	sock_release(sock);
}

static void xk_shutdown_client(void *clnt)
{
	rpc_shutdown_client(clnt);
}

static void xk_restore_ops(void *data)
{
	struct xk_ctx *ctx = data;

	ctx->xprt->ops = ctx->real;
}

static void xk_restore_frags(void *frags)
{
	WRITE_ONCE(net_hotdata.sysctl_max_skb_frags, (int)(long)frags);
}

static void xk_put_page(void *page)
{
	put_page(page);
}

/*
 * Make the next record start at offset 0 of the socket's page frag.
 * skb_page_frag_refill() restarts sk_frag at 0 only once the socket holds
 * its page alone, and an ACK does not show that: the peer's copy of the
 * data shares the page, and skb_attempt_defer_free() can leave it on the
 * allocating CPU's defer list for any time.  With one CPU it is freed at
 * once; with more the next record goes on where the last one ended.  Give
 * the socket a page of @size (what a refill allocates, which the row
 * captures once: a failed order-3 refill leaves PAGE_SIZE behind) that
 * nothing else holds, as the refill does when the old page has no room.
 * Call it before any peer hold: it may abort the test.
 */
static void xk_fresh_frag(struct kunit *test, struct sock *sk, u32 size)
{
	struct page *page;

	page = alloc_pages(GFP_KERNEL | __GFP_COMP, get_order(size));
	KUNIT_ASSERT_NOT_NULL(test, page);
	lock_sock(sk);
	if (sk->sk_frag.page)
		put_page(sk->sk_frag.page);
	sk->sk_frag.page = page;
	sk->sk_frag.offset = 0;
	sk->sk_frag.size = size;
	release_sock(sk);
}

/* A connected TCP client whose transport ops are observed */
static int xk_init(struct kunit *test)
{
	struct sockaddr_in sin = {
		.sin_family	= AF_INET,
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	struct rpc_create_args args = {
		.net		= &init_net,
		.protocol	= XPRT_TRANSPORT_TCP,
		.address	= (struct sockaddr *)&sin,
		.addrsize	= sizeof(sin),
		.servername	= "localhost",
		.timeout	= &xk_timeout,
		.program	= &xk_program,
		.version	= 1,
		.authflavor	= RPC_AUTH_NULL,
		.flags		= RPC_CLNT_CREATE_NOPING,
	};
	struct xk_ctx *ctx;
	struct socket *lsock;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	test->priv = ctx;
	xk_cur = ctx;
	xk_loopback_up(test);

	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
					       IPPROTO_TCP, &lsock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_sock_release,
							lsock), 0);
	lsock->sk->sk_rcvtimeo = 10 * HZ;
	KUNIT_ASSERT_EQ(test, kernel_bind(lsock, (struct sockaddr_unsized *)&sin,
					  sizeof(sin)), 0);
	KUNIT_ASSERT_EQ(test, kernel_listen(lsock, 1), 0);
	KUNIT_ASSERT_GE(test, kernel_getsockname(lsock, (struct sockaddr *)&sin), 0);
	ctx->lsock = lsock;

	ctx->clnt = rpc_create(&args);
	KUNIT_ASSERT_FALSE(test, IS_ERR(ctx->clnt));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_shutdown_client,
							ctx->clnt), 0);
	ctx->xprt = rcu_access_pointer(ctx->clnt->cl_xprt);
	ctx->real = ctx->xprt->ops;
	ctx->ops = *ctx->real;
	ctx->ops.send_request = xk_send_request;
	ctx->ops.flush_send = xk_flush_send;
	ctx->ops.release_xprt = xk_release_xprt;
	ctx->xprt->ops = &ctx->ops;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_restore_ops,
							ctx), 0);

	/* One call connects the transport and completes */
	KUNIT_ASSERT_EQ(test, xk_start(ctx, XK_PROC_NULL, NULL), 0);
	KUNIT_ASSERT_EQ(test, kernel_accept(lsock, &ctx->peer, 0), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_sock_release,
							ctx->peer), 0);
	ctx->peer->sk->sk_rcvtimeo = 10 * HZ;
	ctx->sk = container_of(ctx->xprt, struct sock_xprt, xprt)->inet;
	KUNIT_ASSERT_NOT_NULL(test, ctx->sk);
	xk_serve(test, ctx, 1);
	xk_finish(test, ctx);
	KUNIT_ASSERT_EQ(test, ctx->status[0], 0);
	return 0;
}

static const unsigned int xk_queue_rows[] = { 1, 2, 4, 20, 66 };

static void xk_queue_desc(const unsigned int *n, char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "queue %u", *n);
}

KUNIT_ARRAY_PARAM(xk_queue, xk_queue_rows, xk_queue_desc);

/*
 * n requests queued by async tasks, so the holder is an rpciod worker,
 * not a NOWAIT leg.  It sends its own and at most XK_WORKER_BATCH_REQS
 * more (NULL calls stay far below the 512 KiB byte cap), flushes once,
 * and the next holder sends the rest: 20 is one session (above the
 * 16-request leg cap), 66 is 65 then 1.
 */
static void xk_tcp_queue(struct kunit *test)
{
	const unsigned int n = *(const unsigned int *)test->param_value;
	const unsigned int first = min(n, 1U + XK_WORKER_BATCH_REQS);
	const unsigned int want = n > first ? 2 : 1;
	struct xk_ctx *ctx = test->priv;
	unsigned int i;

	xk_batch(test, ctx, n, NULL, want);
	xk_serve(test, ctx, n);
	xk_finish(test, ctx);
	xk_expect_status(test, ctx, 0);
	KUNIT_EXPECT_EQ(test, ctx->nsend, n);
	xk_expect_sends(test, ctx);
	xk_expect_sessions(test, ctx);
	KUNIT_ASSERT_EQ(test, ctx->nsess, want);
	KUNIT_EXPECT_EQ(test, ctx->sess[0].sends, first);
	KUNIT_EXPECT_EQ(test, ctx->sess[0].flushes, n > first ? 1U : 0U);
	if (want == 2)
		KUNIT_EXPECT_EQ(test, ctx->sess[1].sends, n - first);
	/*
	 * xprt_transmit() dequeues each sent request under the queue_lock
	 * it takes back after the send, before the next send starts.
	 * A regression guard: the base code also met this, one lock
	 * take later.
	 */
	KUNIT_ASSERT_LE(test, n, (unsigned int)XK_MAX_SENDS);
	for (i = 0; i < n; i++)
		KUNIT_EXPECT_EQ_MSG(test, ctx->send[i].qlen, (long)(n - i),
				    "send %u", i);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&ctx->xprt->xmit_queuelen), 0L);
	KUNIT_EXPECT_TRUE(test, list_empty(&ctx->xprt->xmit_queue));
}

/*
 * A record's head goes out with MSG_MORE and its page piece then returns
 * -EAGAIN with nothing queued.  A first transmission copies the head into
 * the socket's page frag and splices the pages (MSG_SPLICE_PAGES), each
 * page a frag of its own.  A pad record P, sent alone and unacknowledged,
 * holds stream memory; the sndbuf is then locked one byte above what is
 * queued and an skb may hold one frag.  B alone: its head takes a new skb
 * and one frag of the page frag (a fresh frag has room for it), its first
 * page needs another skb, which the sndbuf refuses.  Only the partial
 * record can leave the head held, so the exit flush must come from it.
 */
static void xk_tcp_eagain_head(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct sock *sk = ctx->sk;
	const struct tcp_sock *tp = tcp_sk(sk);
	const u32 head = 44;	/* record marker and call header */
	struct page *pages[SZ_16K / PAGE_SIZE ?: 1];
	struct xk_pages pad, rec;
	u32 room;
	int frags;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(pages); i++) {
		pages[i] = alloc_page(GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, pages[i]);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_put_page,
								pages[i]), 0);
	}
	pad = (struct xk_pages){ .pages = pages, .len = SZ_16K };
	rec = (struct xk_pages){ .pages = pages, .len = SZ_4K };

	frags = READ_ONCE(net_hotdata.sysctl_max_skb_frags);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_restore_frags,
							(void *)(long)frags), 0);
	/* An empty write queue: P is all of the socket's traffic */
	KUNIT_ASSERT_TRUE(test, xk_wait_for(READ_ONCE(tp->snd_una) ==
					    READ_ONCE(tp->write_seq)));
	xk_fresh_frag(test, sk, PAGE_SIZE << SKB_FRAG_PAGE_ORDER);
	xk_hold_peer(ctx);
	xk_queue(test, ctx, 1, &pad, 1);
	/* P's pages were spliced, and B's head fits the frag's room */
	room = sk->sk_frag.size - sk->sk_frag.offset;
	KUNIT_EXPECT_TRUE_MSG(test, sk->sk_frag.offset < pad.len && room >= head,
			      "page frag layout: offset %u, room %u",
			      sk->sk_frag.offset, room);
	lock_sock(sk);
	sk->sk_userlocks |= SOCK_SNDBUF_LOCK;
	WRITE_ONCE(sk->sk_sndbuf, READ_ONCE(sk->sk_wmem_queued) + 1);
	release_sock(sk);
	WRITE_ONCE(net_hotdata.sysctl_max_skb_frags, 1);
	xk_queue(test, ctx, 1, &rec, 2);
	xk_restore_frags((void *)(long)frags);
	release_sock(ctx->peer->sk);

	xk_serve(test, ctx, ctx->ntask);
	xk_finish(test, ctx);
	xk_expect_status(test, ctx, 0);
	xk_expect_sessions(test, ctx);
	KUNIT_ASSERT_GE(test, ctx->nsend, 2U);
	KUNIT_ASSERT_GE(test, ctx->nsess, 2U);
	KUNIT_EXPECT_FALSE(test, ctx->send[0].pending);
	KUNIT_EXPECT_EQ(test, ctx->send[1].status, -EAGAIN);
	KUNIT_EXPECT_EQ(test, ctx->send[1].bytes_sent, head);
	KUNIT_EXPECT_FALSE(test, ctx->send[1].more);
	KUNIT_EXPECT_TRUE(test, ctx->send[1].pending);
	KUNIT_EXPECT_EQ(test, ctx->sess[1].sends, 1U);
	KUNIT_EXPECT_EQ(test, ctx->sess[1].flushes, 1U);
}

/* A send fails mid-batch after a record was held by MSG_MORE */
static void xk_tcp_enotconn(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;

	ctx->inject_at = 3;
	xk_batch(test, ctx, 4, NULL, 2);
	ctx->inject_at = 0;
	xk_serve(test, ctx, 4);
	xk_finish(test, ctx);
	xk_expect_status(test, ctx, 0);
	xk_expect_sends(test, ctx);
	xk_expect_sessions(test, ctx);
	KUNIT_EXPECT_EQ(test, ctx->send[2].status, -ENOTCONN);
	KUNIT_EXPECT_TRUE(test, ctx->send[1].pending);
	KUNIT_ASSERT_EQ(test, ctx->nsess, 2U);
	KUNIT_EXPECT_EQ(test, ctx->sess[0].sends, 3U);
	KUNIT_EXPECT_EQ(test, ctx->sess[0].flushes, 1U);
	KUNIT_EXPECT_EQ(test, ctx->sess[1].sends, 2U);
}

static void xk_restore_policy(void *xprt)
{
	((struct rpc_xprt *)xprt)->xprtsec.policy = RPC_XPRTSEC_NONE;
}

/* kTLS records never carry MSG_MORE */
static void xk_tcp_tls(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	unsigned int i;

	ctx->xprt->xprtsec.policy = RPC_XPRTSEC_TLS_ANON;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_restore_policy,
							ctx->xprt), 0);
	xk_batch(test, ctx, 4, NULL, 1);
	ctx->xprt->xprtsec.policy = RPC_XPRTSEC_NONE;
	xk_serve(test, ctx, 4);
	xk_finish(test, ctx);
	xk_expect_status(test, ctx, 0);
	KUNIT_ASSERT_EQ(test, ctx->nsend, 4U);
	for (i = 0; i < ctx->nsend; i++) {
		KUNIT_EXPECT_GT(test, ctx->send[i].qlen, 4L - 1 - i);
		KUNIT_EXPECT_FALSE(test, ctx->send[i].more);
		KUNIT_EXPECT_EQ(test, ctx->send[i].unsent, 0);
		KUNIT_EXPECT_FALSE(test, ctx->send[i].pending);
	}
	xk_expect_sessions(test, ctx);
	KUNIT_EXPECT_EQ(test, ctx->sess[0].flushes, 0U);
}

static void xk_signal_successor(struct xk_ctx *ctx, struct rpc_rqst *req)
{
	if (ctx->ncall == 1)
		rpc_signal_task(ctx->task[1]);
}

/* The only successor is signalled after the holder sent with more */
static void xk_tcp_successor_signalled(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;

	ctx->after_send = xk_signal_successor;
	xk_batch(test, ctx, 2, NULL, 1);
	ctx->after_send = NULL;
	xk_serve(test, ctx, 1);
	xk_finish(test, ctx);
	KUNIT_EXPECT_EQ(test, ctx->status[0], 0);
	KUNIT_EXPECT_LT(test, ctx->status[1], 0);
	KUNIT_EXPECT_EQ(test, ctx->nsend, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->send[0].pending);
	xk_expect_sessions(test, ctx);
	KUNIT_ASSERT_EQ(test, ctx->nsess, 1U);
	KUNIT_EXPECT_EQ(test, ctx->sess[0].flushes, 1U);
}

/* Complete the holder's call as if its reply arrived during the send */
static void xk_reply_early(struct xk_ctx *ctx, struct rpc_rqst *req)
{
	struct rpc_xprt *xprt = req->rq_xprt;
	__be32 *p = req->rq_private_buf.head[0].iov_base;

	if (ctx->ncall != 1)
		return;
	ctx->skip = true;
	ctx->skip_xid = be32_to_cpu(req->rq_xid);
	p[0] = req->rq_xid;
	p[1] = cpu_to_be32(RPC_REPLY);
	p[2] = cpu_to_be32(RPC_MSG_ACCEPTED);
	p[3] = cpu_to_be32(RPC_AUTH_NULL);
	p[4] = 0;
	p[5] = cpu_to_be32(RPC_SUCCESS);
	spin_lock(&xprt->queue_lock);
	xprt_complete_rqst(req->rq_task, 24);
	spin_unlock(&xprt->queue_lock);
}

/* The holder's reply lands before it sends anyone else's request */
static void xk_tcp_reply_early(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;

	ctx->after_send = xk_reply_early;
	xk_batch(test, ctx, 3, NULL, 2);
	ctx->after_send = NULL;
	xk_serve(test, ctx, 3);
	xk_finish(test, ctx);
	xk_expect_status(test, ctx, 0);
	xk_expect_sends(test, ctx);
	xk_expect_sessions(test, ctx);
	KUNIT_ASSERT_EQ(test, ctx->nsess, 2U);
	KUNIT_EXPECT_EQ(test, ctx->sess[0].sends, 1U);
	KUNIT_EXPECT_EQ(test, ctx->sess[0].flushes, 1U);
	KUNIT_EXPECT_EQ(test, ctx->sess[1].sends, 2U);
}

/*
 * Parking (xprt_lock_write() waits on xprt->pending, not ->sending).  It
 * needs xprt_release_xprt, so these cases drop the xk_release_xprt()
 * wrapper (no session records).  The reply timer is 10 s; every case
 * bounds the sends by XK_WAIT_MS, so a lost kick fails instead of riding
 * the timer.
 */
static bool xk_parked(const struct rpc_xprt *xprt, const struct rpc_task *task)
{
	return test_bit(RPC_TASK_XMIT_PARKED, &task->tk_runstate) &&
	       RPC_IS_QUEUED(task) &&
	       READ_ONCE(task->tk_waitqueue) == &xprt->pending;
}

/*
 * Take the send lock and start @n calls behind it, one at a time, each
 * waiting until it is parked.  The caller releases the lock.
 */
static void xk_park(struct kunit *test, struct xk_ctx *ctx, unsigned int n)
{
	struct rpc_xprt *xprt = ctx->xprt;
	unsigned int i;

	ctx->ops.release_xprt = ctx->real->release_xprt;
	xk_hold_peer(ctx);
	release_sock(ctx->peer->sk);
	KUNIT_ASSERT_TRUE(test, xk_wait_for(!test_and_set_bit(XPRT_LOCKED,
							      &xprt->state)));
	xprt->snd_task = NULL;
	for (i = 0; i < n; i++) {
		if (xk_start(ctx, XK_PROC_NULL, NULL) ||
		    !xk_wait_for(READ_ONCE(xprt->pending.qlen) == i + 1 &&
				 xk_parked(xprt, ctx->task[i]))) {
			KUNIT_FAIL(test, "request %u did not park", i);
			break;
		}
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(xprt->sending.qlen), 0U);
}

/* Release the test's send lock, then wait for @n sends and serve them */
static void xk_park_release(struct kunit *test, struct xk_ctx *ctx,
			    unsigned int n)
{
	xprt_release_xprt(ctx->xprt, NULL);
	KUNIT_EXPECT_TRUE_MSG(test, xk_wait_for(READ_ONCE(ctx->nsend) >= n),
			      "%u of %u sent: a kick was lost", ctx->nsend, n);
	xk_serve(test, ctx, n);
	xk_finish(test, ctx);
}

/* (a) Contended waiters park on ->pending; the release sends them all */
static void xk_tcp_park(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;

	xk_park(test, ctx, 3);
	xk_park_release(test, ctx, 3);
	xk_expect_status(test, ctx, 0);
	KUNIT_EXPECT_EQ(test, ctx->nsend, 3U);
}

/* At the first send after the release: who holds the lock, who is parked */
static struct rpc_task *xk_kick_holder;
static unsigned int xk_kick_parked;

static void xk_note_kick(struct xk_ctx *ctx, struct rpc_rqst *req)
{
	unsigned int i;

	if (ctx->ncall != 1)
		return;
	xk_kick_holder = ctx->xprt->snd_task;
	for (i = 0; i < ctx->ntask; i++)
		xk_kick_parked += xk_parked(ctx->xprt, ctx->task[i]);
}

/*
 * (b) The release kicks exactly one parked waiter, the oldest: it takes
 * the lock and sends while the others stay parked, and it sends theirs.
 */
static void xk_tcp_park_kick_one(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;

	xk_kick_holder = NULL;
	xk_kick_parked = 0;
	xk_park(test, ctx, 4);
	ctx->after_send = xk_note_kick;
	xk_park_release(test, ctx, 4);
	ctx->after_send = NULL;
	xk_expect_status(test, ctx, 0);
	KUNIT_EXPECT_EQ(test, ctx->nsend, 4U);
	KUNIT_EXPECT_PTR_EQ(test, xk_kick_holder, ctx->task[0]);
	KUNIT_EXPECT_EQ(test, xk_kick_parked, 3U);
}

/*
 * (c) The kicked task exits without trying the lock: its major timeout
 * has passed, so the rpc_check_timeout() in call_transmit_status() ends
 * it (soft).  Its xprt_release() must pass the kick on, or the others
 * wait for their reply timer with the lock free.
 */
static void xk_tcp_park_kick_exit(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;

	xk_park(test, ctx, 3);
	/* The parked task's timer is armed; only its next check sees this */
	WRITE_ONCE(ctx->task[0]->tk_rqstp->rq_majortimeo, jiffies - 1);
	xk_park_release(test, ctx, 2);
	KUNIT_EXPECT_LT(test, ctx->status[0], 0);
	xk_expect_status(test, ctx, 1);
	KUNIT_EXPECT_EQ(test, ctx->nsend, 2U);
}

/*
 * (d) A parked, unsent waiter's reply timer fires: the same wake as
 * __rpc_queue_timer_fn() (-ETIMEDOUT, then the xprt_timer callback).  It
 * takes the timeout path, tries the lock again (which discharges the kick
 * the unsent wake gave it), parks again and is sent once on the release.
 */
static void xk_tcp_park_timeout(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct rpc_xprt *xprt = ctx->xprt;
	unsigned int i;

	xk_park(test, ctx, 2);
	rpc_wake_up_status(&xprt->pending, -ETIMEDOUT);
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_TRUE_MSG(test,
				      xk_wait_for(xk_parked(xprt, ctx->task[i])),
				      "task %u did not park again", i);
		KUNIT_EXPECT_FALSE(test, test_bit(RPC_TASK_XMIT_KICKED,
						  &ctx->task[i]->tk_runstate));
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->nsend), 0U);
	xk_park_release(test, ctx, 2);
	xk_expect_status(test, ctx, 0);
	KUNIT_EXPECT_EQ(test, ctx->nsend, 2U);
}

/* Where a task's post-reply leg (rpc_call_done) ran */
struct xk_where {
	const struct work_struct *recv_worker;
	bool ran;
	bool in_recv;		/* the transport's receive worker ran it */
	bool in_own;		/* rpc_async_schedule() on rpciod ran it */
};

static void xk_where_done(struct rpc_task *task, void *calldata)
{
	struct xk_where *w = calldata;
	const struct work_struct *cw = current_work();

	w->in_recv = cw == w->recv_worker;
	w->in_own = cw == &task->u.tk_work;
	WRITE_ONCE(w->ran, true);
}

static const struct rpc_call_ops xk_where_ops = {
	.rpc_call_done	= xk_where_done,
};

static int xk_start_where(struct xk_ctx *ctx, bool inline_ok, struct xk_where *w)
{
	struct rpc_message msg = { .rpc_proc = &xk_procs[XK_PROC_NULL] };
	struct rpc_task_setup setup = {
		.rpc_client	= ctx->clnt,
		.rpc_message	= &msg,
		.callback_ops	= &xk_where_ops,
		.callback_data	= w,
		.flags		= RPC_TASK_ASYNC | RPC_TASK_SOFT,
	};
	struct rpc_task *task;

	if (inline_ok) {
		if (!rpc_inline_ok(&setup, RPC_INLINE_DIRECT, NULL))
			return -EPERM;
		setup.flags |= RPC_TASK_INLINE_OK;
	}
	task = rpc_run_task(&setup);
	if (IS_ERR(task))
		return PTR_ERR(task);
	ctx->task[ctx->ntask++] = task;
	return 0;
}

/*
 * The leg after a reply of an INLINE_OK task runs in the transport's
 * receive worker, with no rpc_async_schedule() work queued for it; a task
 * that did not opt in still runs it on rpciod.
 */
static void xk_tcp_reply_leg_worker(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport =
		container_of(ctx->xprt, struct sock_xprt, xprt);
	struct xk_where w[2] = {
		{ .recv_worker = &transport->recv_worker },
		{ .recv_worker = &transport->recv_worker },
	};

	KUNIT_ASSERT_TRUE_MSG(test, IS_ENABLED(CONFIG_PREEMPT_COUNT),
			      "no inline leg without CONFIG_PREEMPT_COUNT");
	xk_hold_peer(ctx);
	release_sock(ctx->peer->sk);
	KUNIT_ASSERT_EQ(test, xk_start_where(ctx, true, &w[0]), 0);
	KUNIT_ASSERT_EQ(test, xk_start_where(ctx, false, &w[1]), 0);
	/* both sent and waiting for a reply before any reply is served */
	KUNIT_ASSERT_TRUE(test, xk_wait_for(READ_ONCE(ctx->xprt->pending.qlen) == 2));
	xk_serve(test, ctx, 2);
	xk_finish(test, ctx);
	xk_expect_status(test, ctx, 0);
	KUNIT_ASSERT_TRUE(test, w[0].ran);
	KUNIT_ASSERT_TRUE(test, w[1].ran);
	KUNIT_EXPECT_TRUE(test, w[0].in_recv);
	KUNIT_EXPECT_FALSE(test, w[0].in_own);
	KUNIT_EXPECT_FALSE(test, w[1].in_recv);
	KUNIT_EXPECT_TRUE(test, w[1].in_own);
}

/*
 * A deferred wake of a sleeping async task leaves it RUNNING and not QUEUED,
 * with no work pending, and returns it; only the holder runs it.  A task on
 * another queue or no queue is not returned.
 */
struct xk_sleeper {
	struct rpc_wait_queue q;
	bool slept;
	bool done;
};

static void xk_sleeper_prepare(struct rpc_task *task, void *calldata)
{
	struct xk_sleeper *sl = calldata;

	if (!sl->slept) {
		sl->slept = true;
		rpc_sleep_on(&sl->q, task, NULL);
		return;
	}
	rpc_exit(task, 0);
}

static void xk_sleeper_done(struct rpc_task *task, void *calldata)
{
	WRITE_ONCE(((struct xk_sleeper *)calldata)->done, true);
}

static const struct rpc_call_ops xk_sleeper_ops = {
	.rpc_call_prepare	= xk_sleeper_prepare,
	.rpc_call_done		= xk_sleeper_done,
};

static void xk_tcp_deferred_wake(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct xk_sleeper sl = {};
	struct rpc_wait_queue other;
	struct rpc_message msg = { .rpc_proc = &xk_procs[XK_PROC_NULL] };
	struct rpc_task_setup setup = {
		.rpc_client	= ctx->clnt,
		.rpc_message	= &msg,
		.callback_ops	= &xk_sleeper_ops,
		.callback_data	= &sl,
		.flags		= RPC_TASK_ASYNC | RPC_TASK_SOFT,
	};
	struct rpc_task *task, *def = NULL;

	rpc_init_wait_queue(&sl.q, "xk_sleeper");
	rpc_init_wait_queue(&other, "xk_other");
	task = rpc_run_task(&setup);
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	/* QUEUED and not RUNNING: the first leg has returned to its worker */
	KUNIT_ASSERT_TRUE(test, xk_wait_for(RPC_IS_QUEUED(task) &&
					    !test_bit(RPC_TASK_RUNNING, &task->tk_runstate)));

	rpc_wake_up_queued_task_deferred(&other, task, &def);
	KUNIT_EXPECT_NULL(test, def);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(task));

	rpc_wake_up_queued_task_deferred(&sl.q, task, &def);
	KUNIT_ASSERT_PTR_EQ(test, def, task);
	KUNIT_EXPECT_TRUE(test, test_bit(RPC_TASK_RUNNING, &task->tk_runstate));
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(task));
	KUNIT_EXPECT_FALSE(test, work_pending(&task->u.tk_work));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(sl.done));

	/* the test holds a reference, so the leg cannot hand back a release */
	KUNIT_EXPECT_FALSE(test, rpc_execute_deferred(def, true));
	rpc_wait_for_completion_task(task);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(sl.done));

	def = NULL;
	rpc_wake_up_queued_task_deferred(&sl.q, task, &def);
	KUNIT_EXPECT_NULL(test, def);
	rpc_put_task(task);
	rpc_destroy_wait_queue(&other);
	rpc_destroy_wait_queue(&sl.q);
}

/*
 * W: rpc_wake_up_finish_deferred_many() end to end.  Real async tasks park on
 * one queue; the test drops its reference, wakes them deferred onto a list
 * under the queue lock and hands the list over.  Each woken leg runs once, a
 * chain's legs in wake order, and each leg frees its own task.
 */
#define XK_CHAIN_MAX	6

struct xk_chain;

struct xk_chain_task {
	struct xk_chain *c;
	int sleeps;		/* times the task still parks before it exits */
	int legs;		/* prepare calls after the first */
	int seq;		/* order of the leg that exited */
};

enum { XK_WAKE_ANY, XK_WAKE_LOCAL, XK_WAKE_LOCAL_ONE };

struct xk_chain {
	struct rpc_wait_queue q;
	atomic_t seq;
	atomic_t freed;
	int mode;		/* XK_WAKE_LOCAL*: woken legs must run on @cpu's per-CPU worker */
	int cpu;		/* the waking CPU */
	atomic_t off_cpu;	/* woken legs that ran elsewhere */
	struct xk_chain_task t[XK_CHAIN_MAX];
};

static void xk_chain_prepare(struct rpc_task *task, void *calldata)
{
	struct xk_chain_task *t = calldata;

	if (t->sleeps < 0) {	/* not the first call: a woken leg */
		t->legs++;
		if (t->c->mode != XK_WAKE_ANY &&
		    (current->nr_cpus_allowed != 1 ||
		     raw_smp_processor_id() != READ_ONCE(t->c->cpu)))
			atomic_inc(&t->c->off_cpu);
	}
	if (t->sleeps != 0 && t->sleeps != -1) {
		t->sleeps = t->sleeps > 0 ? -t->sleeps : t->sleeps + 1;
		rpc_sleep_on(&t->c->q, task, NULL);
		return;
	}
	WRITE_ONCE(t->seq, atomic_inc_return(&t->c->seq));
	rpc_exit(task, 0);
}

static void xk_chain_release(void *calldata)
{
	atomic_inc(&((struct xk_chain_task *)calldata)->c->freed);
}

static const struct rpc_call_ops xk_chain_nosleep_ops = {
	.rpc_call_prepare	= xk_chain_prepare,
	.rpc_release		= xk_chain_release,
	.rpc_leg_nosleep	= true,
};

static const struct rpc_call_ops xk_chain_sleep_ops = {
	.rpc_call_prepare	= xk_chain_prepare,
	.rpc_release		= xk_chain_release,
};

static bool xk_chain_any(struct rpc_task *task, void *data)
{
	return true;
}

/* Start a task that parks @parks times; returns once it is parked, the test's reference dropped. */
static void xk_chain_start(struct kunit *test, struct xk_chain *c, int i, int parks,
			   const struct rpc_call_ops *ops, unsigned short flags)
{
	struct xk_ctx *ctx = test->priv;
	struct rpc_message msg = { .rpc_proc = &xk_procs[XK_PROC_NULL] };
	struct rpc_task_setup setup = {
		.rpc_client	= ctx->clnt,
		.rpc_message	= &msg,
		.callback_ops	= ops,
		.callback_data	= &c->t[i],
		.flags		= RPC_TASK_ASYNC | RPC_TASK_SOFT | flags,
	};
	struct rpc_task *task;

	c->t[i].c = c;
	c->t[i].sleeps = parks;	/* first call: >0; later calls count up from -parks to -1 */
	task = rpc_run_task(&setup);
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_TRUE(test, xk_wait_for(RPC_IS_QUEUED(task) &&
					    !test_bit(RPC_TASK_RUNNING, &task->tk_runstate)));
	rpc_put_task(task);	/* the leg that exits frees it */
}

/* Wake @n parked tasks deferred, in queue order, and hand them over; @order gets their indexes. */
static unsigned int xk_chain_wake(struct kunit *test, struct xk_chain *c, unsigned int n,
				  bool own_runs, int *order)
{
	struct rpc_task *task, *def;
	LIST_HEAD(woken);
	unsigned int i, ret;

	spin_lock(&c->q.lock);
	for (i = 0; i < n; i++) {
		def = NULL;
		task = rpc_wake_up_first_deferred_locked(&c->q, xk_chain_any, NULL, &def);
		if (!task || def != task)
			break;
		order[i] = (struct xk_chain_task *)def->tk_calldata - c->t;
		list_add_tail(&def->u.tk_wait.list, &woken);
	}
	spin_unlock(&c->q.lock);
	KUNIT_ASSERT_EQ(test, i, n);
	migrate_disable();	/* the legs must run on this CPU */
	WRITE_ONCE(c->cpu, raw_smp_processor_id());
	if (c->mode == XK_WAKE_LOCAL_ONE && n == 1) {
		list_del(&def->u.tk_wait.list);
		rpc_wake_up_finish_deferred(def);
		ret = 1;
	} else {
		ret = rpc_wake_up_finish_deferred_many(&woken, own_runs);
	}
	migrate_enable();
	KUNIT_EXPECT_TRUE(test, list_empty(&woken));
	return ret;
}

/* @kinds: 'n' no-sleep leg, 's' leg that may sleep, 'w' no-sleep swapper, 'r' no-sleep that parks twice */
static void xk_chain_case(struct kunit *test, const char *kinds, bool own_runs,
			  unsigned int items, bool ordered, int mode)
{
	struct xk_chain *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	unsigned int n = strlen(kinds), i, nreq = 0, legs;
	int order[XK_CHAIN_MAX], last = 0;

	/* On one CPU every worker, unbound rpciod's too, passes the L1a check. */
	if (mode != XK_WAKE_ANY && num_online_cpus() < 2)
		kunit_skip(test, "L1a needs 2 online CPUs");
	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_LE(test, n, XK_CHAIN_MAX);
	c->mode = mode;
	rpc_init_wait_queue(&c->q, "xk_chain");
	for (i = 0; i < n; i++) {
		nreq += kinds[i] == 'r';
		xk_chain_start(test, c, i, kinds[i] == 'r' ? 2 : 1,
			       kinds[i] == 's' ? &xk_chain_sleep_ops : &xk_chain_nosleep_ops,
			       kinds[i] == 'w' ? RPC_TASK_SWAPPER : 0);
	}
	KUNIT_EXPECT_EQ(test, xk_chain_wake(test, c, n, own_runs, order), items);
	if (nreq) {	/* each requeued task parks again, then is woken alone */
		KUNIT_ASSERT_TRUE(test, xk_wait_for(atomic_read(&c->freed) == n - nreq &&
						    READ_ONCE(c->q.qlen) == nreq));
		KUNIT_EXPECT_EQ(test, xk_chain_wake(test, c, nreq, false, order), nreq);
	}
	KUNIT_ASSERT_TRUE(test, xk_wait_for(atomic_read(&c->freed) == n));
	for (i = 0; i < n; i++) {
		legs = kinds[i] == 'r' ? 2 : 1;
		KUNIT_EXPECT_EQ_MSG(test, c->t[i].legs, legs, "task %u", i);
	}
	if (ordered) {	/* one chain: its legs ran in wake order */
		for (i = 0; i < n; i++) {
			KUNIT_EXPECT_GT_MSG(test, c->t[order[i]].seq, last, "wake %u", i);
			last = c->t[order[i]].seq;
		}
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&c->off_cpu), 0);
	rpc_destroy_wait_queue(&c->q);
}

/* Four chainable, the pass runs one leg: one item carries all four, in wake order */
static void xk_chain_one(struct kunit *test)
{
	xk_chain_case(test, "nnnn", true, 1, true, XK_WAKE_ANY);
}

/* Five chainable, nobody runs a leg: two items (3 + 2); all legs run once, all free */
static void xk_chain_split(struct kunit *test)
{
	xk_chain_case(test, "nnnnn", false, 2, false, XK_WAKE_ANY);
}

/* A swapper goes alone: 2 chainable + swapper -> 2 items, not 1 */
static void xk_chain_swapper(struct kunit *test)
{
	xk_chain_case(test, "nwn", true, 2, false, XK_WAKE_ANY);
}

/* A leg that may sleep goes alone: 2 chainable + sleeper -> 2 items, not 1 */
static void xk_chain_sleeper(struct kunit *test)
{
	xk_chain_case(test, "nsn", true, 2, false, XK_WAKE_ANY);
}

/* Mixed: chain of 2 + swapper + sleeper -> 3 items */
static void xk_chain_mixed(struct kunit *test)
{
	xk_chain_case(test, "nwsn", true, 3, false, XK_WAKE_ANY);
}

/* A chained member parks again from its leg; woken again, it runs and frees once */
static void xk_chain_requeue(struct kunit *test)
{
	xk_chain_case(test, "nrn", true, 1, false, XK_WAKE_ANY);
}

/*
 * L1a: every woken leg of a slot hand-off runs once, on a per-CPU worker of
 * the CPU that woke it (rpc_wake_up_finish_deferred and every item of
 * rpc_wake_up_finish_deferred_many), not on unbound rpciod.
 */
static void xk_wake_local_one(struct kunit *test)
{
	xk_chain_case(test, "n", false, 1, false, XK_WAKE_LOCAL_ONE);
}

/* rpc_wake_up_finish_deferred_many: a chain of one */
static void xk_wake_local_many_one(struct kunit *test)
{
	xk_chain_case(test, "n", false, 1, false, XK_WAKE_LOCAL);
}

/* two chains (3 + 2), each carrier's legs on the waking CPU */
static void xk_wake_local_chains(struct kunit *test)
{
	xk_chain_case(test, "nnnnn", false, 2, false, XK_WAKE_LOCAL);
}

/* a chain of 2, a swapper and a may-sleep single; a requeued leg woken again */
static void xk_wake_local_mixed(struct kunit *test)
{
	xk_chain_case(test, "nwsn", true, 3, false, XK_WAKE_LOCAL);
	xk_chain_case(test, "nrn", true, 1, false, XK_WAKE_LOCAL);
}

/*
 * Where a task's reply leg and its final release ran, in a sequence shared
 * by the tasks of one case.  @releases is published last (release).
 */
struct xk_rel {
	const struct work_struct *recv_worker;
	struct rpc_task *task;
	work_func_t done_fn;	/* the work running rpc_call_done */
	work_func_t rel_fn;	/* the work running rpc_release */
	int done_seq;
	int rel_seq;
	u32 xid;		/* the reply's xid, read in rpc_call_done */
	bool done_in_recv;	/* the receive pass ran rpc_call_done */
	bool rel_in_recv;	/* the receive pass freed it */
	bool rel_in_own;	/* the task's own work item freed it */
	struct rpc_clnt *clnt;	/* the task's clnt, if not the case's */
	bool shutdown;		/* rpc_release shuts @clnt down */
	int releases;
};

static atomic_t xk_seq;

static void xk_rel_done(struct rpc_task *task, void *calldata)
{
	struct xk_rel *r = calldata;
	const struct work_struct *cw = current_work();

	r->done_fn = cw ? cw->func : NULL;
	r->done_in_recv = cw == r->recv_worker;
	r->xid = be32_to_cpu(task->tk_rqstp->rq_xid);
	r->done_seq = atomic_inc_return(&xk_seq);
}

static void xk_rel_release(void *calldata)
{
	struct xk_rel *r = calldata;
	const struct work_struct *cw = current_work();

	r->rel_in_recv = cw == r->recv_worker;
	r->rel_in_own = cw == &r->task->u.tk_work;
	r->rel_fn = cw ? cw->func : NULL;
	if (r->shutdown)
		rpc_shutdown_client(r->clnt);
	r->rel_seq = atomic_inc_return(&xk_seq);
	smp_store_release(&r->releases, r->releases + 1);
}

static const struct rpc_call_ops xk_rel_ops = {
	.rpc_call_done	= xk_rel_done,
	.rpc_release	= xk_rel_release,
};

/* As an NFS write site: a tk_workqueue for the final put */
static struct rpc_task *xk_start_rel(struct kunit *test, struct xk_ctx *ctx,
				     bool inline_ok, struct xk_rel *r)
{
	struct rpc_message msg = { .rpc_proc = &xk_procs[XK_PROC_NULL] };
	struct rpc_task_setup setup = {
		.rpc_client	= r->clnt ?: ctx->clnt,
		.rpc_message	= &msg,
		.callback_ops	= &xk_rel_ops,
		.callback_data	= r,
		.workqueue	= rpciod_workqueue,
		.flags		= RPC_TASK_ASYNC | RPC_TASK_SOFT,
	};
	struct rpc_task *task;

	r->recv_worker =
		&container_of(ctx->xprt, struct sock_xprt, xprt)->recv_worker;
	if (inline_ok) {
		KUNIT_ASSERT_TRUE(test, rpc_inline_ok(&setup, RPC_INLINE_DIRECT,
						      NULL));
		setup.flags |= RPC_TASK_INLINE_OK;
	}
	task = rpc_run_task(&setup);
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	r->task = task;
	return task;
}

/*
 * The receive pass frees an INLINE_OK task whose reply leg dropped its last
 * reference, after every leg it collected, with the calldata released once;
 * a task that did not opt in keeps the rpc_async_release hop.
 */
static void xk_tcp_inline_release(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport =
		container_of(ctx->xprt, struct sock_xprt, xprt);
	const struct tcp_sock *tp = tcp_sk(ctx->sk);
	struct xk_rel r[3] = {};
	struct rpc_task *task[3];
	unsigned int i;
	bool queued;

	KUNIT_ASSERT_TRUE_MSG(test, IS_ENABLED(CONFIG_PREEMPT_COUNT),
			      "no inline leg without CONFIG_PREEMPT_COUNT");
	xk_hold_peer(ctx);
	release_sock(ctx->peer->sk);
	for (i = 0; i < 3; i++)
		task[i] = xk_start_rel(test, ctx, i < 2, &r[i]);
	KUNIT_ASSERT_TRUE(test, xk_wait_for(READ_ONCE(ctx->xprt->pending.qlen) == 3));
	for (i = 0; i < 3; i++)
		rpc_put_task(task[i]);
	/* All three replies wait in the socket, so one pass collects both legs */
	mutex_lock(&transport->recv_mutex);
	xk_serve(test, ctx, 3);
	queued = xk_wait_for(READ_ONCE(tp->rcv_nxt) - READ_ONCE(tp->copied_seq) >=
			     3 * 7 * sizeof(__be32));
	mutex_unlock(&transport->recv_mutex);
	KUNIT_ASSERT_TRUE(test, queued);
	for (i = 0; i < 3; i++)
		KUNIT_ASSERT_TRUE(test, xk_wait_for(smp_load_acquire(&r[i].releases)));
	for (i = 0; i < 3; i++)
		KUNIT_EXPECT_EQ(test, r[i].releases, 1);
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_TRUE(test, r[i].rel_in_recv);
		KUNIT_EXPECT_GT(test, r[i].rel_seq, r[0].done_seq);
		KUNIT_EXPECT_GT(test, r[i].rel_seq, r[1].done_seq);
	}
	KUNIT_EXPECT_FALSE(test, r[2].rel_in_recv);
	KUNIT_EXPECT_TRUE(test, r[2].rel_in_own);
	KUNIT_EXPECT_TRUE(test, r[2].rel_fn != r[2].done_fn);
}

/*
 * A release in the receive pass may wait for the clnt's tasks to end: task
 * 0's rpc_release shuts down the clnt both tasks run on (as the last
 * nfs_open_context put of a lazy umount does), while the pass has collected
 * task 1 too.  The pass frees only after every leg, so no task is listed
 * when the shutdown looks, and it returns; task 1 is released once.
 */
static void xk_tcp_release_shutdown(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport =
		container_of(ctx->xprt, struct sock_xprt, xprt);
	const struct tcp_sock *tp = tcp_sk(ctx->sk);
	struct rpc_clnt *clone;
	struct xk_rel r[2] = {};
	struct rpc_task *task[2];
	unsigned int i;
	bool queued;

	KUNIT_ASSERT_TRUE_MSG(test, IS_ENABLED(CONFIG_PREEMPT_COUNT),
			      "no inline leg without CONFIG_PREEMPT_COUNT");
	clone = rpc_clone_client(ctx->clnt);
	KUNIT_ASSERT_FALSE(test, IS_ERR(clone));
	r[0].clnt = r[1].clnt = clone;
	r[0].shutdown = true;
	xk_hold_peer(ctx);
	release_sock(ctx->peer->sk);
	for (i = 0; i < 2; i++)
		task[i] = xk_start_rel(test, ctx, true, &r[i]);
	KUNIT_ASSERT_TRUE(test, xk_wait_for(READ_ONCE(ctx->xprt->pending.qlen) == 2));
	for (i = 0; i < 2; i++)
		rpc_put_task(task[i]);
	mutex_lock(&transport->recv_mutex);
	xk_serve(test, ctx, 2);
	queued = xk_wait_for(READ_ONCE(tp->rcv_nxt) - READ_ONCE(tp->copied_seq) >=
			     2 * 7 * sizeof(__be32));
	mutex_unlock(&transport->recv_mutex);
	KUNIT_ASSERT_TRUE(test, queued);
	for (i = 0; i < 2; i++)
		KUNIT_ASSERT_TRUE(test, xk_wait_for(smp_load_acquire(&r[i].releases)));
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, r[i].releases, 1);
		KUNIT_EXPECT_TRUE(test, r[i].rel_in_recv);
	}
}

/*
 * Lever A: more replies of INLINE_OK tasks wait in the socket than one run
 * holds.  The pass runs eight legs per round and then reads again, so the
 * leg and the release of every opted-in reply run in the receive work, and
 * none takes rpc_async_schedule() or rpc_async_release().  A reply of a task
 * that did not opt in (bit i of @optout, i < 64) keeps its own work item.
 * Returns the replies' records, in start order, for the caller's checks.
 */
static bool xk_optout(u64 optout, unsigned int i)
{
	return i < 64 && (optout & BIT_ULL(i));
}

static struct xk_rel *xk_reply_run(struct kunit *test, unsigned int n,
				   u64 optout)
{
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport =
		container_of(ctx->xprt, struct sock_xprt, xprt);
	const struct tcp_sock *tp = tcp_sk(ctx->sk);
	struct xk_rel *r = kunit_kcalloc(test, n, sizeof(*r), GFP_KERNEL);
	struct rpc_task **task = kunit_kcalloc(test, n, sizeof(*task), GFP_KERNEL);
	unsigned int i;
	bool queued;

	KUNIT_ASSERT_TRUE_MSG(test, IS_ENABLED(CONFIG_PREEMPT_COUNT),
			      "no inline leg without CONFIG_PREEMPT_COUNT");
	KUNIT_ASSERT_NOT_NULL(test, r);
	KUNIT_ASSERT_NOT_NULL(test, task);
	xk_hold_peer(ctx);
	release_sock(ctx->peer->sk);
	for (i = 0; i < n; i++)
		task[i] = xk_start_rel(test, ctx, !xk_optout(optout, i), &r[i]);
	KUNIT_ASSERT_TRUE(test, xk_wait_for(READ_ONCE(ctx->xprt->pending.qlen) == n));
	for (i = 0; i < n; i++)
		rpc_put_task(task[i]);
	/* Every reply waits in the socket before the pass reads the first */
	mutex_lock(&transport->recv_mutex);
	xk_serve(test, ctx, n);
	queued = xk_wait_for(READ_ONCE(tp->rcv_nxt) - READ_ONCE(tp->copied_seq) >=
			     n * 7 * sizeof(__be32));
	mutex_unlock(&transport->recv_mutex);
	KUNIT_ASSERT_TRUE(test, queued);
	for (i = 0; i < n; i++)
		KUNIT_ASSERT_TRUE(test, xk_wait_for(smp_load_acquire(&r[i].releases)));
	for (i = 0; i < n; i++) {
		bool in = !xk_optout(optout, i);

		KUNIT_EXPECT_EQ(test, r[i].releases, 1);
		KUNIT_EXPECT_EQ_MSG(test, r[i].done_in_recv, in, "reply %u leg", i);
		KUNIT_EXPECT_EQ_MSG(test, r[i].rel_in_recv, in, "reply %u release", i);
		KUNIT_EXPECT_EQ_MSG(test, r[i].rel_in_own, !in, "reply %u release", i);
	}
	return r;
}

/*
 * 20 opted-in replies in one burst: rounds of 8, 8 and 4.  Legs run in
 * reply order, and a round's releases end before the next round's first
 * leg (the pass owns no task while a leg runs).
 */
static void xk_tcp_reply_run_overflow(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	const unsigned int n = 20;
	struct xk_rel *r = xk_reply_run(test, n, 0), *ord[20] = {};
	unsigned int i, j;

	KUNIT_ASSERT_EQ(test, ctx->nrec, n);
	for (i = 0; i < n; i++)
		for (j = 0; j < n; j++)
			if (r[j].xid == ctx->rec[i].xid)
				ord[i] = &r[j];
	for (i = 0; i < n; i++)
		KUNIT_ASSERT_NOT_NULL_MSG(test, ord[i], "reply %u xid", i);
	for (i = 1; i < n; i++)
		KUNIT_EXPECT_GT_MSG(test, ord[i]->done_seq, ord[i - 1]->done_seq,
				    "reply %u leg out of order", i);
	for (i = XK_RUN; i < n; i++)
		for (j = 0; j < i - i % XK_RUN; j++)
			KUNIT_EXPECT_LT_MSG(test, ord[j]->rel_seq, ord[i]->done_seq,
					    "release %u after leg %u", j, i);
}

/* Replies 3, 9, 10 and 17 did not opt in: they keep rpciod, the rest do not */
static void xk_tcp_reply_run_mixed(struct kunit *test)
{
	xk_reply_run(test, 24, BIT_ULL(3) | BIT_ULL(9) | BIT_ULL(10) | BIT_ULL(17));
}

/*
 * A pass makes at most eight full rounds, then queues the work again: 64
 * replies take exactly two passes (the second finds the socket empty) and
 * 56 exactly one, which pins the bound at eight; every reply still runs in
 * the receive work.
 */
#if IS_ENABLED(CONFIG_KPROBES) && IS_ENABLED(CONFIG_HAVE_FUNCTION_ARG_ACCESS_API)
static const struct work_struct *xk_recv_work;
static atomic_t xk_recv_passes;

static int xk_recv_pass_pre(struct kprobe *p, struct pt_regs *regs)
{
	if ((void *)regs_get_kernel_argument(regs, 0) == READ_ONCE(xk_recv_work))
		atomic_inc(&xk_recv_passes);
	return 0;
}

static struct kprobe xk_recv_pass_probe = {
	.symbol_name	= "xs_stream_data_receive_workfn",
	.pre_handler	= xk_recv_pass_pre,
};

static void xk_unregister_recv_pass_probe(void *unused)
{
	unregister_kprobe(&xk_recv_pass_probe);
}

static int xk_reply_run_passes(struct kunit *test, unsigned int n)
{
	struct xk_ctx *ctx = test->priv;
	struct work_struct *work =
		&container_of(ctx->xprt, struct sock_xprt, xprt)->recv_worker;

	WRITE_ONCE(xk_recv_work, work);
	/* Both cases register it: a registration leaves .addr and .flags set */
	xk_recv_pass_probe.addr = NULL;
	xk_recv_pass_probe.flags = 0;
	KUNIT_ASSERT_EQ_MSG(test, register_kprobe(&xk_recv_pass_probe), 0,
			    "kprobe xs_stream_data_receive_workfn");
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				xk_unregister_recv_pass_probe, NULL), 0);
	/* No pass left over from setup is counted */
	flush_work(work);
	atomic_set(&xk_recv_passes, 0);
	xk_reply_run(test, n, 0);
	flush_work(work);
	return atomic_read(&xk_recv_passes);
}

static void xk_tcp_reply_run_bound(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, xk_reply_run_passes(test, 64), 2);
}

static void xk_tcp_reply_run_bound_one(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, xk_reply_run_passes(test, 56), 1);
}
#else
static void xk_tcp_reply_run_bound(struct kunit *test)
{
	kunit_skip(test, "needs CONFIG_KPROBES and regs_get_kernel_argument()");
}

static void xk_tcp_reply_run_bound_one(struct kunit *test)
{
	kunit_skip(test, "needs CONFIG_KPROBES and regs_get_kernel_argument()");
}
#endif

/*
 * Guard, not evidence for the change (it passes without it too): a
 * reference the submitter still holds keeps the final put on tk_workqueue.
 */
static void xk_tcp_held_release(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct xk_rel r = {};
	struct rpc_task *task;

	KUNIT_ASSERT_TRUE_MSG(test, IS_ENABLED(CONFIG_PREEMPT_COUNT),
			      "no inline leg without CONFIG_PREEMPT_COUNT");
	ctx->nrec = 0;
	task = xk_start_rel(test, ctx, true, &r);
	xk_serve(test, ctx, 1);
	rpc_wait_for_completion_task(task);
	KUNIT_EXPECT_EQ(test, task->tk_status, 0);
	KUNIT_EXPECT_EQ(test, smp_load_acquire(&r.releases), 0);
	rpc_put_task_async(task);
	KUNIT_ASSERT_TRUE(test, xk_wait_for(smp_load_acquire(&r.releases)));
	KUNIT_EXPECT_EQ(test, r.releases, 1);
	KUNIT_EXPECT_FALSE(test, r.rel_in_recv);
	KUNIT_EXPECT_TRUE(test, r.rel_in_own);
	ctx->nrec = 0;
}

/*
 * B-1 on the real receive pass: the pass sets b->own_max around its
 * pass-end flush only and clears it itself, whether or not the flush
 * callback runs; the woken legs it takes run in the pass after the owner
 * clear and before the frees.  A test flush callback stands in for
 * nfs41_release_batch(): one parked waiter woken per item, the first
 * own_max of them kept in b->own, the rest handed over as work items.
 */
struct xk_b1_w {
	struct rpc_wait_queue *q;
	struct rpc_xprt *xprt;
	const struct work_struct *recv_worker;
	bool parked;
	bool in_recv;		/* its woken leg ran in the receive work */
	bool owner_clear;	/* ... with the batch owner already cleared */
	bool rel_in_recv;
	int seq, rel_seq;	/* xk_seq */
	int releases;
};

static struct {
	struct rpc_wait_queue *q;
	unsigned int flushes, own_max, nown, k;
	struct rpc_task *own[RPC_LEG_BATCH_MAX];
} xk_b1;

static void xk_b1_wprepare(struct rpc_task *task, void *calldata)
{
	struct xk_b1_w *w = calldata;

	if (!w->parked) {
		w->parked = true;
		rpc_sleep_on(w->q, task, NULL);
		return;
	}
	w->in_recv = current_work() == w->recv_worker;
	w->owner_clear = !READ_ONCE(w->xprt->leg_batch.owner);
	w->seq = atomic_inc_return(&xk_seq);
	rpc_exit(task, 0);
}

static void xk_b1_wrelease(void *calldata)
{
	struct xk_b1_w *w = calldata;

	w->rel_in_recv = current_work() == w->recv_worker;
	w->rel_seq = atomic_inc_return(&xk_seq);
	smp_store_release(&w->releases, w->releases + 1);
}

static const struct rpc_call_ops xk_b1_wait_ops = {
	.rpc_call_prepare	= xk_b1_wprepare,
	.rpc_release		= xk_b1_wrelease,
	.rpc_leg_nosleep	= true,
};

static void xk_b1_flush(struct rpc_leg_batch *b)
{
	struct rpc_task *task, *def;
	unsigned int n = b->n, i;
	LIST_HEAD(woken);

	b->n = 0;
	b->nown = 0;
	xk_b1.flushes++;
	xk_b1.own_max = b->own_max;
	spin_lock(&xk_b1.q->lock);
	for (i = 0; i < n; i++) {
		def = NULL;
		if (!rpc_wake_up_first_deferred_locked(xk_b1.q, xk_chain_any, NULL, &def))
			break;
		if (def)
			list_add_tail(&def->u.tk_wait.list, &woken);
	}
	spin_unlock(&xk_b1.q->lock);
	list_for_each_entry_safe(task, def, &woken, u.tk_wait.list)
		if (b->nown < b->own_max) {
			list_del(&task->u.tk_wait.list);
			b->own[b->nown++] = task;
		}
	xk_b1.nown = b->nown;
	memcpy(xk_b1.own, b->own, b->nown * sizeof(*b->own));
	xk_b1.k = list_empty(&woken) ? 0 :
		  rpc_wake_up_finish_deferred_many(&woken, b->nown);
}

/* A reply whose no-sleep leg puts @add items into the pass's batch */
struct xk_b1_rep {
	struct xk_rel r;	/* first: xk_rel_done()/xk_rel_release() calldata */
	unsigned int add;
	bool batched;		/* rpc_leg_batch_get() gave the leg the batch */
};

static void xk_b1_done(struct rpc_task *task, void *calldata)
{
	struct xk_b1_rep *p = calldata;
	struct rpc_leg_batch *b = rpc_leg_batch_get(task);
	unsigned int i;

	xk_rel_done(task, calldata);
	p->batched = b;
	for (i = 0; b && i < p->add && b->n < RPC_LEG_BATCH_MAX; i++) {
		b->flush = xk_b1_flush;
		rpc_leg_batch_add(b, task, p);
	}
}

static const struct rpc_call_ops xk_b1_rep_ops = {
	.rpc_call_done		= xk_b1_done,
	.rpc_release		= xk_rel_release,
	.rpc_leg_nosleep	= true,
};

static void xk_b1_park(struct kunit *test, struct rpc_wait_queue *q,
		       struct xk_b1_w *w, unsigned int n)
{
	struct xk_ctx *ctx = test->priv;
	struct rpc_message msg = { .rpc_proc = &xk_procs[XK_PROC_NULL] };
	struct rpc_task_setup setup = {
		.rpc_client	= ctx->clnt,
		.rpc_message	= &msg,
		.callback_ops	= &xk_b1_wait_ops,
		.flags		= RPC_TASK_ASYNC | RPC_TASK_SOFT,
	};
	struct rpc_task *task;
	unsigned int i;

	memset(&xk_b1, 0, sizeof(xk_b1));
	xk_b1.q = q;
	rpc_init_wait_queue(q, "xk_b1");
	for (i = 0; i < n; i++) {
		w[i].q = q;
		w[i].xprt = ctx->xprt;
		w[i].recv_worker =
			&container_of(ctx->xprt, struct sock_xprt, xprt)->recv_worker;
		setup.callback_data = &w[i];
		task = rpc_run_task(&setup);
		KUNIT_ASSERT_FALSE(test, IS_ERR(task));
		KUNIT_ASSERT_TRUE(test, xk_wait_for(RPC_IS_QUEUED(task) &&
				!test_bit(RPC_TASK_RUNNING, &task->tk_runstate)));
		rpc_put_task(task);	/* its woken leg frees it */
	}
	KUNIT_ASSERT_EQ(test, READ_ONCE(q->qlen), n);
}

/* Start an INLINE_OK reply task: a B-1 adder (@p) or, with @p NULL, a leg that may sleep (@r) */
static struct rpc_task *xk_b1_start(struct kunit *test, struct xk_b1_rep *p,
				    struct xk_rel *r)
{
	struct xk_ctx *ctx = test->priv;
	unsigned int sent = READ_ONCE(ctx->xprt->pending.qlen);
	struct rpc_message msg = { .rpc_proc = &xk_procs[XK_PROC_NULL] };
	struct rpc_task_setup setup = {
		.rpc_client	= ctx->clnt,
		.rpc_message	= &msg,
		.callback_ops	= p ? &xk_b1_rep_ops : &xk_rel_ops,
		.callback_data	= p ? &p->r : r,
		.workqueue	= rpciod_workqueue,
		.flags		= RPC_TASK_ASYNC | RPC_TASK_SOFT,
	};
	struct rpc_task *task;

	if (p)
		r = &p->r;
	r->recv_worker =
		&container_of(ctx->xprt, struct sock_xprt, xprt)->recv_worker;
	KUNIT_ASSERT_TRUE(test, rpc_inline_ok(&setup, RPC_INLINE_DIRECT, NULL));
	setup.flags |= RPC_TASK_INLINE_OK;
	task = rpc_run_task(&setup);
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	r->task = task;
	/* sent in start order: replies are read in this order */
	KUNIT_ASSERT_TRUE(test, xk_wait_for(READ_ONCE(ctx->xprt->pending.qlen) == sent + 1));
	return task;
}

/* Serve @n replies so one pass reads them all in one run */
static void xk_b1_serve(struct kunit *test, struct rpc_task **task, unsigned int n)
{
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport =
		container_of(ctx->xprt, struct sock_xprt, xprt);
	const struct tcp_sock *tp = tcp_sk(ctx->sk);
	unsigned int i;
	bool queued;

	for (i = 0; i < n; i++)
		rpc_put_task(task[i]);
	mutex_lock(&transport->recv_mutex);
	xk_serve(test, ctx, n);
	queued = xk_wait_for(READ_ONCE(tp->rcv_nxt) - READ_ONCE(tp->copied_seq) >=
			     n * 7 * sizeof(__be32));
	mutex_unlock(&transport->recv_mutex);
	KUNIT_ASSERT_TRUE(test, queued);
}

/*
 * N1: a pass whose pass-end flush has nothing (b->n == 0, the callback does
 * not run) still clears own_max, so a later mid-run flush (before a leg
 * that may sleep) takes no own leg: both waiters go out as two work items.
 */
static void xk_tcp_b1_empty_then_mid(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport =
		container_of(ctx->xprt, struct sock_xprt, xprt);
	struct rpc_wait_queue *q = kunit_kzalloc(test, sizeof(*q), GFP_KERNEL);
	struct xk_b1_w *w = kunit_kcalloc(test, 2, sizeof(*w), GFP_KERNEL);
	struct xk_b1_rep *p = kunit_kcalloc(test, 2, sizeof(*p), GFP_KERNEL);
	struct xk_rel *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct rpc_task *task[2];
	unsigned int i;

	KUNIT_ASSERT_TRUE_MSG(test, IS_ENABLED(CONFIG_PREEMPT_COUNT),
			      "no inline leg without CONFIG_PREEMPT_COUNT");
	KUNIT_ASSERT_NOT_NULL(test, q);
	KUNIT_ASSERT_NOT_NULL(test, w);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_NOT_NULL(test, s);
	xk_b1_park(test, q, w, 2);
	xk_hold_peer(ctx);
	release_sock(ctx->peer->sk);

	/* pass 1: one no-sleep leg that batches nothing */
	task[0] = xk_b1_start(test, &p[0], NULL);
	xk_b1_serve(test, task, 1);
	KUNIT_ASSERT_TRUE(test, xk_wait_for(smp_load_acquire(&p[0].r.releases)));
	flush_work(&transport->recv_worker);
	KUNIT_EXPECT_TRUE(test, p[0].r.done_in_recv);	/* in the run: a pass-end flush */
	KUNIT_EXPECT_TRUE(test, p[0].batched);
	KUNIT_EXPECT_EQ(test, xk_b1.flushes, 0);
	KUNIT_EXPECT_EQ(test, ctx->xprt->leg_batch.own_max, 0);

	/* pass 2: a leg batching two items, then a leg that may sleep */
	p[1].add = 2;
	task[0] = xk_b1_start(test, &p[1], NULL);
	task[1] = xk_b1_start(test, NULL, s);
	xk_b1_serve(test, task, 2);
	KUNIT_ASSERT_TRUE(test, xk_wait_for(smp_load_acquire(&p[1].r.releases) &&
					    smp_load_acquire(&s->releases)));
	flush_work(&transport->recv_worker);
	KUNIT_EXPECT_TRUE(test, p[1].batched);
	KUNIT_EXPECT_TRUE(test, s->done_in_recv);
	KUNIT_EXPECT_EQ(test, xk_b1.flushes, 1);
	KUNIT_EXPECT_EQ(test, xk_b1.own_max, 0);
	KUNIT_EXPECT_EQ(test, xk_b1.nown, 0);
	KUNIT_EXPECT_EQ(test, xk_b1.k, 2);
	KUNIT_EXPECT_EQ(test, ctx->xprt->leg_batch.own_max, 0);
	/* a mid-run own leg is one nobody runs: run it so the case ends */
	for (i = 0; i < xk_b1.nown; i++)
		if (rpc_execute_deferred(xk_b1.own[i], true))
			rpc_free_task(xk_b1.own[i]);
	for (i = 0; i < 2; i++) {
		KUNIT_ASSERT_TRUE(test, xk_wait_for(smp_load_acquire(&w[i].releases)));
		KUNIT_EXPECT_FALSE_MSG(test, w[i].in_recv, "waiter %u", i);
	}
	rpc_destroy_wait_queue(q);
}

/*
 * The pass-end flush hands the pass own_max woken legs; the pass runs each
 * after it clears the batch owner and before it frees its run, frees the
 * one whose leg released it, and leaves own_max clear.
 */
static void xk_tcp_b1_own_leg(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport =
		container_of(ctx->xprt, struct sock_xprt, xprt);
	struct rpc_wait_queue *q = kunit_kzalloc(test, sizeof(*q), GFP_KERNEL);
	struct xk_b1_w *w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	struct xk_b1_rep *p = kunit_kzalloc(test, sizeof(*p), GFP_KERNEL);
	struct rpc_task *task;

	KUNIT_ASSERT_TRUE_MSG(test, IS_ENABLED(CONFIG_PREEMPT_COUNT),
			      "no inline leg without CONFIG_PREEMPT_COUNT");
	KUNIT_ASSERT_NOT_NULL(test, q);
	KUNIT_ASSERT_NOT_NULL(test, w);
	KUNIT_ASSERT_NOT_NULL(test, p);
	xk_b1_park(test, q, w, 1);
	xk_hold_peer(ctx);
	release_sock(ctx->peer->sk);
	p->add = 1;
	task = xk_b1_start(test, p, NULL);
	xk_b1_serve(test, &task, 1);
	KUNIT_ASSERT_TRUE(test, xk_wait_for(smp_load_acquire(&p->r.releases) &&
					    smp_load_acquire(&w->releases)));
	flush_work(&transport->recv_worker);
	KUNIT_EXPECT_TRUE(test, p->batched);
	KUNIT_EXPECT_EQ(test, xk_b1.flushes, 1);
	KUNIT_EXPECT_NE(test, xk_b1.own_max, 0);
	KUNIT_EXPECT_EQ(test, xk_b1.nown, 1);
	KUNIT_EXPECT_EQ(test, xk_b1.k, 0);
	KUNIT_EXPECT_TRUE(test, w->in_recv);
	KUNIT_EXPECT_TRUE(test, w->owner_clear);
	KUNIT_EXPECT_LT(test, w->seq, p->r.rel_seq);	/* before the run's frees */
	KUNIT_EXPECT_EQ(test, w->releases, 1);
	KUNIT_EXPECT_TRUE(test, w->rel_in_recv);	/* the pass freed it */
	KUNIT_EXPECT_TRUE(test, p->r.rel_in_recv);
	KUNIT_EXPECT_EQ(test, ctx->xprt->leg_batch.own_max, 0);
	KUNIT_EXPECT_NULL(test, READ_ONCE(ctx->xprt->leg_batch.owner));
	rpc_destroy_wait_queue(q);
}

/*
 * The fold runs a step's next step only where __rpc_execute() would run it
 * at once: not with tk_rpc_status set, nor in an inline
 * first leg (the test thread is a submitter, not a workqueue worker).
 */
static void xk_fold_gate(struct kunit *test)
{
	struct rpc_task *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, t);
	KUNIT_EXPECT_TRUE(test, rpc_task_may_fold(t));
	t->tk_rpc_status = -EIO;
	KUNIT_EXPECT_FALSE(test, rpc_task_may_fold(t));
	t->tk_rpc_status = 0;
	t->tk_flags = RPC_TASK_ASYNC | RPC_TASK_INLINE_OK;
	KUNIT_EXPECT_FALSE(test, rpc_task_may_fold(t));
	t->tk_flags = RPC_TASK_ASYNC;
	KUNIT_EXPECT_TRUE(test, rpc_task_may_fold(t));
}

/*
 * A reply's decode and exit run inside its call_status() step, in the
 * receive pass and on rpciod.  A kretprobe marks the thread inside the
 * client's call_status() (a sibcall to rpc_exit_task() still returns
 * through it); a kprobe counts the client's rpc_exit_task() entries and
 * those inside.  One task at a time: the mark is one thread.
 */
#if IS_ENABLED(CONFIG_KPROBES) && IS_ENABLED(CONFIG_HAVE_FUNCTION_ARG_ACCESS_API)
static struct task_struct *xk_in_status;
static atomic_t xk_exits, xk_folded;

static int xk_status_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct rpc_task *task =
		(struct rpc_task *)regs_get_kernel_argument(regs, 0);

	if (task->tk_client != READ_ONCE(xk_cur)->clnt)
		return 1;	/* no return probe */
	WRITE_ONCE(xk_in_status, current);
	return 0;
}

static int xk_status_return(struct kretprobe_instance *ri,
			    struct pt_regs *regs)
{
	WRITE_ONCE(xk_in_status, NULL);
	return 0;
}

static int xk_exit_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct rpc_task *task =
		(struct rpc_task *)regs_get_kernel_argument(regs, 0);

	if (task->tk_client != READ_ONCE(xk_cur)->clnt)
		return 0;
	atomic_inc(&xk_exits);
	if (READ_ONCE(xk_in_status) == current)
		atomic_inc(&xk_folded);
	return 0;
}

static struct kretprobe xk_status_probe = {
	.kp.symbol_name	= "call_status",
	.entry_handler	= xk_status_entry,
	.handler	= xk_status_return,
	.maxactive	= 8,
};

static struct kprobe xk_exit_probe = {
	.symbol_name	= "rpc_exit_task",
	.pre_handler	= xk_exit_pre,
};

static void xk_unregister_fold_probes(void *unused)
{
	unregister_kretprobe(&xk_status_probe);
	unregister_kprobe(&xk_exit_probe);
}

static void xk_tcp_reply_fold(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport =
		container_of(ctx->xprt, struct sock_xprt, xprt);
	unsigned int i;
	int ret;

	KUNIT_ASSERT_TRUE_MSG(test, IS_ENABLED(CONFIG_PREEMPT_COUNT),
			      "no inline leg without CONFIG_PREEMPT_COUNT");
	if (!IS_ENABLED(CONFIG_KRETPROBES))
		kunit_skip(test, "needs CONFIG_KRETPROBES");
	ret = register_kprobe(&xk_exit_probe);
	KUNIT_ASSERT_EQ_MSG(test, ret, 0, "kprobe rpc_exit_task");
	ret = register_kretprobe(&xk_status_probe);
	if (ret)
		unregister_kprobe(&xk_exit_probe);
	KUNIT_ASSERT_EQ_MSG(test, ret, 0, "kretprobe call_status");
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				xk_unregister_fold_probes, NULL), 0);

	for (i = 0; i < 2; i++) {
		struct xk_where w = { .recv_worker = &transport->recv_worker };

		atomic_set(&xk_exits, 0);
		atomic_set(&xk_folded, 0);
		ctx->ntask = 0;
		ctx->nsend = 0;
		ctx->nrec = 0;
		KUNIT_ASSERT_EQ(test, xk_start_where(ctx, i == 0, &w), 0);
		xk_serve(test, ctx, 1);
		xk_finish(test, ctx);
		xk_expect_status(test, ctx, 0);
		KUNIT_EXPECT_EQ(test, w.in_recv, i == 0);
		KUNIT_EXPECT_EQ(test, atomic_read(&xk_exits), 1);
		KUNIT_EXPECT_EQ_MSG(test, atomic_read(&xk_folded), 1,
				    "exit outside call_status(), inline_ok %u", i == 0);
	}
}
#else
static void xk_tcp_reply_fold(struct kunit *test)
{
	kunit_skip(test, "needs CONFIG_KPROBES and regs_get_kernel_argument()");
}
#endif

/*
 * NOWAIT legs (design C (ii), rows K1-K3).  The test thread is the
 * submitter: a send it makes is in the leg, one rpciod makes is not.
 */
static struct sock_xprt *xk_nowait_ready(struct kunit *test, struct xk_ctx *ctx)
{
	struct sock_xprt *transport =
		container_of(ctx->xprt, struct sock_xprt, xprt);

	KUNIT_ASSERT_TRUE_MSG(test, IS_ENABLED(CONFIG_PREEMPT_COUNT),
			      "no inline leg without CONFIG_PREEMPT_COUNT");
	KUNIT_ASSERT_TRUE(test, xprt_connected(ctx->xprt));
	/* Either would hand off before the socket, not at the cases' sites */
	KUNIT_ASSERT_FALSE(test, test_bit(XPRT_SOCK_UPD_TIMEOUT,
					   &transport->sock_state));
	KUNIT_ASSERT_FALSE(test, !transport->srcport && ctx->xprt->reuseport);
	ctx->nowait = true;
	ctx->ntask = 0;
	ctx->nsend = 0;
	return transport;
}

/* Successful sends of @xid: a record reaches the wire once */
static unsigned int xk_sends_ok(const struct xk_ctx *ctx, u32 xid)
{
	unsigned int i, n = 0;

	for (i = 0; i < ctx->nsend; i++)
		n += !ctx->send[i].status && ctx->send[i].xid == xid;
	return n;
}

static unsigned int xk_handoffs(const struct xk_ctx *ctx)
{
	unsigned int i, n = 0;

	for (i = 0; i < ctx->nsend; i++)
		n += ctx->send[i].leg && ctx->send[i].handoff;
	return n;
}

/*
 * Hand-offs at the socket allocation (tcp_stream_alloc_skb()): -EAGAIN
 * from a send that had taken the socket by lock_sock_try().  A slot or
 * bvec miss hands off before the send; lock_sock_try() leaves !owned.
 */
static unsigned int __maybe_unused xk_sock_handoffs(const struct xk_ctx *ctx)
{
	unsigned int i, n = 0;

	for (i = 0; i < ctx->nsend; i++)
		n += ctx->send[i].leg && ctx->send[i].handoff &&
		     ctx->send[i].owned && ctx->send[i].status == -EAGAIN;
	return n;
}

/* Serve the one started task, then check it was sent once and completed */
static void xk_nowait_complete(struct kunit *test, struct xk_ctx *ctx)
{
	u32 xid;

	xk_serve(test, ctx, 1);
	xk_finish(test, ctx);
	KUNIT_EXPECT_EQ(test, ctx->status[0], 0);
	KUNIT_ASSERT_GE(test, ctx->nsend, 1U);
	xid = ctx->send[ctx->nsend - 1].xid;
	KUNIT_EXPECT_EQ(test, xk_sends_ok(ctx, xid), 1U);
	KUNIT_EXPECT_TRUE(test,
			  skb_queue_empty_lockless(&ctx->peer->sk->sk_receive_queue));
}

/* K1: a free socket: the leg sends from the test thread, no hand-off */
static void xk_tcp_nowait_free(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport = xk_nowait_ready(test, ctx);
	unsigned long nvcsw = current->nvcsw;

	KUNIT_ASSERT_EQ_MSG(test, xk_start(ctx, XK_PROC_NULL, NULL), 0,
			    "NOWAIT leg not admitted");
	KUNIT_EXPECT_EQ(test, current->nvcsw, nvcsw);
	KUNIT_EXPECT_FALSE(test, transport->leg_owned);
	KUNIT_ASSERT_EQ(test, ctx->nsend, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->send[0].leg);
	KUNIT_EXPECT_FALSE(test, ctx->send[0].handoff);
	KUNIT_EXPECT_EQ(test, ctx->send[0].status, 0);
	xk_nowait_complete(test, ctx);
	KUNIT_EXPECT_EQ(test, ctx->nsend, 1U);
}

struct xk_owner {
	struct sock *sk;
	struct completion held;
	struct completion release;
	struct completion done;
};

static int xk_owner_fn(void *data)
{
	struct xk_owner *o = data;

	lock_sock(o->sk);
	complete(&o->held);
	wait_for_completion(&o->release);
	release_sock(o->sk);
	complete(&o->done);
	return 0;
}

/* K2: another thread owns the socket: miss, hand-off, sent once by rpciod */
static void xk_tcp_nowait_owned(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport = xk_nowait_ready(test, ctx);
	struct xk_owner o = { .sk = ctx->sk };
	struct task_struct *owner;
	unsigned long nvcsw;
	int err;

	init_completion(&o.held);
	init_completion(&o.release);
	init_completion(&o.done);
	owner = kthread_run(xk_owner_fn, &o, "xk_sock_owner");
	KUNIT_ASSERT_FALSE(test, IS_ERR(owner));
	wait_for_completion(&o.held);

	nvcsw = current->nvcsw;
	err = xk_start(ctx, XK_PROC_NULL, NULL);
	nvcsw = current->nvcsw - nvcsw;
	complete(&o.release);
	wait_for_completion(&o.done);
	KUNIT_ASSERT_EQ_MSG(test, err, 0, "NOWAIT leg not admitted");
	KUNIT_EXPECT_EQ(test, nvcsw, 0UL);
	KUNIT_EXPECT_FALSE(test, transport->leg_owned);

	xk_nowait_complete(test, ctx);
	KUNIT_ASSERT_EQ(test, ctx->nsend, 2U);
	KUNIT_EXPECT_TRUE(test, ctx->send[0].leg);
	KUNIT_EXPECT_TRUE(test, ctx->send[0].handoff);
	KUNIT_EXPECT_EQ(test, ctx->send[0].status, -EAGAIN);
	KUNIT_EXPECT_EQ(test, ctx->send[0].bytes_sent, 0U);
	KUNIT_EXPECT_FALSE(test, ctx->send[1].leg);
	KUNIT_EXPECT_EQ(test, ctx->send[1].status, 0);
}

/*
 * K3: the leg thread fails its i-th failslab-eligible allocation (failslab
 * skips reclaim-capable masks, so only NOWAIT ones count) for i = 1.. until
 * one is left unconsumed.  Each I/O completes, sent once, with at most one
 * hand-off; the skb allocation in the send hands off at least once
 * (m5: attributed to that site, not any hand-off).
 */
static void xk_tcp_nowait_nomem(struct kunit *test)
{
#ifdef CONFIG_FAILSLAB
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport = xk_nowait_ready(test, ctx);
	struct page *page = alloc_page(GFP_KERNEL);
	struct xk_pages arg = { .pages = &page, .len = PAGE_SIZE };
	unsigned int i, left, sock_handoffs = 0;
	unsigned long nvcsw;
	int err;

	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_put_page,
							page), 0);
	for (i = 1; ; i++) {
		KUNIT_ASSERT_LT_MSG(test, i, 256U, "fail_nth never left over");
		ctx->ntask = 0;
		ctx->nsend = 0;
		nvcsw = current->nvcsw;
		WRITE_ONCE(current->fail_nth, i);
		err = xk_start(ctx, XK_PROC_PAGES, &arg);
		left = READ_ONCE(current->fail_nth);
		WRITE_ONCE(current->fail_nth, 0);
		nvcsw = current->nvcsw - nvcsw;
		KUNIT_ASSERT_EQ_MSG(test, err, 0, "i=%u: start %d", i, err);
		KUNIT_EXPECT_EQ_MSG(test, nvcsw, 0UL, "i=%u", i);
		KUNIT_EXPECT_FALSE(test, transport->leg_owned);
		xk_nowait_complete(test, ctx);
		KUNIT_EXPECT_LE_MSG(test, xk_handoffs(ctx), 1U, "i=%u", i);
		sock_handoffs += xk_sock_handoffs(ctx);
		if (left)
			break;
	}
	KUNIT_EXPECT_GE_MSG(test, sock_handoffs, 1U,
			    "no hand-off at the socket allocation site");
#else
	kunit_skip(test, "needs CONFIG_FAILSLAB (current->fail_nth)");
#endif
}

/*
 * K3b (MO 172422): every allocation for the socket fails for XK_NOMEM_MS.
 * Each record makes one inline attempt and one hand-off; rpciod's retries
 * take the blocking leg, whose -ENOBUFS backs off by rpc_delay(), so the
 * attempts while the failure lasts are bounded (no hot loop).  After
 * recovery the record is sent once.
 */
#define XK_NOMEM_MS	1000
#define XK_NOMEM_ROUNDS	2

static void xk_tcp_nowait_nomem_repeat(struct kunit *test)
{
#ifdef CONFIG_FAILSLAB
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport = xk_nowait_ready(test, ctx);
	struct page *page = alloc_page(GFP_KERNEL);
	struct xk_pages arg = { .pages = &page, .len = PAGE_SIZE };
	/* rpc_delay(HZ >> 2) per blocking miss, plus the edges of the window */
	unsigned int bound = 2 + msecs_to_jiffies(XK_NOMEM_MS) / (HZ >> 2);
	gfp_t allocation = ctx->sk->sk_allocation;
	unsigned int r, i, n, ncall, legs, retries;
	unsigned long nvcsw;
	int err;

	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_put_page,
							page), 0);
	KUNIT_ASSERT_TRUE(test, gfpflags_allow_blocking(allocation));
	for (r = 0; r < XK_NOMEM_ROUNDS; r++) {
		ctx->ntask = 0;
		ctx->nsend = 0;
		ncall = ctx->ncall;
		WRITE_ONCE(ctx->nomem, true);
		nvcsw = current->nvcsw;
		err = xk_start(ctx, XK_PROC_PAGES, &arg);
		nvcsw = current->nvcsw - nvcsw;
		KUNIT_ASSERT_EQ_MSG(test, err, 0, "r=%u: start %d", r, err);
		KUNIT_EXPECT_EQ_MSG(test, nvcsw, 0UL, "r=%u", r);
		KUNIT_EXPECT_FALSE(test, transport->leg_owned);
		msleep(XK_NOMEM_MS);
		/* every send below n started, and ended, under the failure */
		n = READ_ONCE(ctx->nsend);
		retries = READ_ONCE(ctx->ncall) - ncall - 1;
		WRITE_ONCE(ctx->nomem, false);

		/* the leg: one attempt, an allocation miss, one hand-off */
		KUNIT_ASSERT_GE_MSG(test, n, 2U, "r=%u: no retry", r);
		KUNIT_EXPECT_TRUE(test, ctx->send[0].leg);
		KUNIT_EXPECT_TRUE(test, ctx->send[0].handoff);
		KUNIT_EXPECT_EQ(test, ctx->send[0].status, -EAGAIN);
		KUNIT_EXPECT_EQ(test, ctx->send[0].bytes_sent, 0U);
		/* rpciod: the blocking leg, still failing, backed off */
		for (legs = 0, i = 0; i < n; i++) {
			legs += ctx->send[i].leg;
			KUNIT_EXPECT_NE_MSG(test, ctx->send[i].status, 0,
					    "r=%u: sent during the failure", r);
			/* m6: rpciod's sends start with the reclaim-capable mask */
			if (!ctx->send[i].leg)
				KUNIT_EXPECT_EQ_MSG(test, ctx->send[i].allocation,
						    allocation,
						    "r=%u send %u: rpciod sk_allocation",
						    r, i);
		}
		KUNIT_EXPECT_EQ_MSG(test, legs, 1U, "r=%u", r);
		KUNIT_EXPECT_EQ_MSG(test, ctx->send[1].status, -ENOBUFS,
				    "r=%u", r);
		KUNIT_EXPECT_LE_MSG(test, retries, bound,
				    "r=%u: hot retry loop", r);
		kunit_info(test, "r=%u: %u blocking retries in %u ms, bound %u\n",
			   r, retries, XK_NOMEM_MS, bound);

		/* recovery: the record goes once, with no further hand-off */
		xk_nowait_complete(test, ctx);
		KUNIT_EXPECT_EQ_MSG(test, xk_handoffs(ctx), 1U, "r=%u", r);
		KUNIT_EXPECT_FALSE(test, ctx->send[ctx->nsend - 1].leg);
	}
	KUNIT_EXPECT_EQ(test, ctx->sk->sk_allocation, allocation);
#else
	kunit_skip(test, "needs CONFIG_FAILSLAB (current->fail_nth)");
#endif
}

/* The leg's one send: a would-block hand-off before the socket was taken */
static void xk_expect_early_handoff(struct kunit *test, const struct xk_ctx *ctx)
{
	KUNIT_ASSERT_GE(test, ctx->nsend, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->send[0].leg);
	KUNIT_EXPECT_TRUE(test, ctx->send[0].handoff);
	KUNIT_EXPECT_FALSE(test, ctx->send[0].owned);
	KUNIT_EXPECT_EQ(test, ctx->send[0].status, -EAGAIN);
	KUNIT_EXPECT_EQ(test, ctx->send[0].bytes_sent, 0U);
}

/*
 * K7: a foreign record leads the queue and its send misses (another thread
 * owns the socket).  HANDOFF goes on snd_task, the leg's own task, never on
 * the foreign record's; both records then go once from rpciod.
 */
static void xk_tcp_nowait_foreign(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport = xk_nowait_ready(test, ctx);
	struct rpc_xprt *xprt = ctx->xprt;
	struct xk_owner o = { .sk = ctx->sk };
	struct task_struct *owner;
	unsigned long nvcsw;
	unsigned int i;
	int ferr, err;
	bool queued;
	u32 own;

	init_completion(&o.held);
	init_completion(&o.release);
	init_completion(&o.done);
	owner = kthread_run(xk_owner_fn, &o, "xk_sock_owner");
	KUNIT_ASSERT_FALSE(test, IS_ERR(owner));
	wait_for_completion(&o.held);

	/* The foreign task queues its record and sleeps on the send lock */
	ctx->nowait = false;
	KUNIT_ASSERT_TRUE(test, xk_wait_for(!test_and_set_bit(XPRT_LOCKED,
							      &xprt->state)));
	xprt->snd_task = NULL;
	ferr = xk_start(ctx, XK_PROC_NULL, NULL);
	queued = !ferr && xk_wait_for(xk_lock_waiters(xprt) == 1);
	/* Free the lock without waking it, so the leg takes the lock */
	smp_mb__before_atomic();
	clear_bit(XPRT_LOCKED, &xprt->state);
	smp_mb__after_atomic();
	ctx->nowait = true;
	nvcsw = current->nvcsw;
	err = queued ? xk_start(ctx, XK_PROC_NULL, NULL) : -EINVAL;
	nvcsw = current->nvcsw - nvcsw;
	own = err ? 0 : be32_to_cpu(READ_ONCE(ctx->task[1]->tk_rqstp)->rq_xid);
	complete(&o.release);
	wait_for_completion(&o.done);
	KUNIT_ASSERT_EQ(test, ferr, 0);
	KUNIT_ASSERT_TRUE(test, queued);
	KUNIT_ASSERT_EQ_MSG(test, err, 0, "NOWAIT leg not admitted");
	KUNIT_EXPECT_EQ(test, nvcsw, 0UL);
	KUNIT_EXPECT_FALSE(test, transport->leg_owned);
	xk_expect_early_handoff(test, ctx);
	KUNIT_EXPECT_NE_MSG(test, ctx->send[0].xid, own,
			    "the leg's first send was not the foreign record");
	KUNIT_EXPECT_FALSE_MSG(test, test_bit(RPC_TASK_LEG_HANDOFF,
					      &ctx->task[0]->tk_runstate),
			       "stale HANDOFF on the foreign task");

	xk_serve(test, ctx, 2);
	xk_finish(test, ctx);
	KUNIT_EXPECT_EQ(test, ctx->status[0], 0);
	KUNIT_EXPECT_EQ(test, ctx->status[1], 0);
	KUNIT_EXPECT_EQ(test, xk_sends_ok(ctx, ctx->send[0].xid), 1U);
	KUNIT_EXPECT_EQ(test, xk_sends_ok(ctx, own), 1U);
	KUNIT_EXPECT_EQ(test, xk_handoffs(ctx), 1U);
	for (i = 1; i < ctx->nsend; i++)
		KUNIT_EXPECT_FALSE_MSG(test, ctx->send[i].leg, "send %u", i);
}

/* K9: the hand-offs before the socket, one case per branch */
enum xk_k9 {
	XK_K9_ABORTED, XK_K9_UPD_TIMEOUT, XK_K9_SRCPORT, XK_K9_MEMCG,
};
static const enum xk_k9 xk_k9_rows[] = {
	XK_K9_ABORTED, XK_K9_UPD_TIMEOUT, XK_K9_SRCPORT, XK_K9_MEMCG,
};

static void xk_k9_desc(const enum xk_k9 *k, char *desc)
{
	static const char * const names[] = {
		"aborted stream", "UPD_TIMEOUT", "srcport 0 with reuseport",
		"socket with a memcg",
	};

	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "%s", names[*k]);
}

KUNIT_ARRAY_PARAM(xk_k9, xk_k9_rows, xk_k9_desc);

/* After the leg's hand-off, under its send lock: undo the case's state */
static void xk_k9_restore_memcg(void *data)
{
#ifdef CONFIG_MEMCG
	struct xk_ctx *ctx = data;

	WRITE_ONCE(ctx->sk->sk_memcg, ctx->k9_memcg);
#endif
}

static void xk_k9_undo(struct xk_ctx *ctx, struct rpc_rqst *req)
{
	struct sock_xprt *transport =
		container_of(ctx->xprt, struct sock_xprt, xprt);

	if (!ctx->send[ctx->nsend - 1].handoff)
		return;
	transport->xmit.offset = 0;
#ifdef CONFIG_MEMCG
	WRITE_ONCE(ctx->sk->sk_memcg, ctx->k9_memcg);
#endif
	ctx->after_send = NULL;
}

static void xk_tcp_nowait_k9(struct kunit *test)
{
	const enum xk_k9 *k = test->param_value;
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport = xk_nowait_ready(test, ctx);
	unsigned long nvcsw;
	int err;

	ctx->k9_srcport = transport->srcport;
	ctx->k9_reuseport = ctx->xprt->reuseport;
	switch (*k) {
	case XK_K9_ABORTED:
		/* a record was cut short: xmit.offset with no byte of this one */
		transport->xmit.offset = 4;
		break;
	case XK_K9_UPD_TIMEOUT:
		set_bit(XPRT_SOCK_UPD_TIMEOUT, &transport->sock_state);
		break;
	case XK_K9_SRCPORT:
		transport->srcport = 0;
		ctx->xprt->reuseport = 1;
		break;
	case XK_K9_MEMCG:
		/*
		 * Nobody owns the socket, so only the memcg test can refuse
		 * the leg: lock_sock_try() would succeed.
		 */
#ifdef CONFIG_MEMCG
		KUNIT_ASSERT_NOT_NULL(test, root_mem_cgroup);
		KUNIT_ASSERT_NULL(test, ctx->sk->sk_memcg);
		KUNIT_ASSERT_FALSE(test, sock_owned_by_user_nocheck(ctx->sk));
		ctx->k9_memcg = ctx->sk->sk_memcg;
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				xk_k9_restore_memcg, ctx), 0);
		WRITE_ONCE(ctx->sk->sk_memcg, root_mem_cgroup);
#else
		KUNIT_FAIL_AND_ABORT(test, "needs CONFIG_MEMCG");
#endif
		break;
	}
	ctx->after_send = xk_k9_undo;
	nvcsw = current->nvcsw;
	err = xk_start(ctx, XK_PROC_NULL, NULL);
	nvcsw = current->nvcsw - nvcsw;
	KUNIT_ASSERT_EQ_MSG(test, err, 0, "NOWAIT leg not admitted");
	KUNIT_EXPECT_EQ(test, nvcsw, 0UL);
	KUNIT_EXPECT_FALSE(test, transport->leg_owned);
	xk_expect_early_handoff(test, ctx);
	KUNIT_EXPECT_PTR_EQ(test, ctx->after_send, NULL);

	xk_nowait_complete(test, ctx);
	KUNIT_EXPECT_EQ(test, ctx->nsend, 2U);
	KUNIT_EXPECT_FALSE(test, ctx->send[1].leg);
	KUNIT_EXPECT_EQ(test, xk_handoffs(ctx), 1U);
	/* rpciod made the call the leg avoided */
	KUNIT_EXPECT_FALSE(test, test_bit(XPRT_SOCK_UPD_TIMEOUT,
					   &transport->sock_state));
	if (*k == XK_K9_SRCPORT)
		KUNIT_EXPECT_NE(test, transport->srcport, 0);
	transport->srcport = ctx->k9_srcport;
	ctx->xprt->reuseport = ctx->k9_reuseport;
#ifdef CONFIG_MEMCG
	if (*k == XK_K9_MEMCG) {
		KUNIT_EXPECT_PTR_EQ(test, ctx->sk->sk_memcg, ctx->k9_memcg);
		WRITE_ONCE(ctx->sk->sk_memcg, ctx->k9_memcg);
	}
#endif
	ctx->after_send = NULL;
}

/*
 * K10: an owned miss at tcp_stream_alloc_skb() moderates sk_sndbuf; the
 * hand-off is one leg send and one rpciod send, and the flush gives
 * sk_sndbuf back: at least the leg's saved value, exactly it when no ACK
 * came in (the peer is held, so none can grow it).  A miss after a
 * partial send is K10c: the client copies into the page frag, so the
 * record needs a second skb only when the frag rolls over, and the retry
 * then misses for the stream memory the first miss moderated away.
 *
 * K10b raises sk_sndbuf in the owned section, as an ACK's tcp_sndbuf_expand()
 * can, and expects the flush to keep the raised value.
 */
#define XK_RAISE	SZ_4K

static void __maybe_unused xk_raise_sndbuf(struct xk_ctx *ctx, struct rpc_rqst *req)
{
	struct sock_xprt *transport =
		container_of(ctx->xprt, struct sock_xprt, xprt);
	const struct xk_send *s = &ctx->send[ctx->nsend - 1];

	if (s->leg && s->owned)
		WRITE_ONCE(ctx->sk->sk_sndbuf, transport->leg_sndbuf + XK_RAISE);
}

static void xk_restore_sweep(struct kunit *test, bool raise)
{
#ifdef CONFIG_FAILSLAB
	struct xk_ctx *ctx = test->priv;
	struct sock_xprt *transport = xk_nowait_ready(test, ctx);
	unsigned int i, left, misses = 0, shrunk = 0, exact = 0;
	int err;

	for (i = 1; ; i++) {
		KUNIT_ASSERT_LT_MSG(test, i, 256U, "fail_nth never left over");
		ctx->ntask = 0;
		ctx->nsend = 0;
		ctx->flush_leg = false;
		ctx->after_send = raise ? xk_raise_sndbuf : NULL;
		lock_sock(ctx->peer->sk);
		WRITE_ONCE(current->fail_nth, i);
		err = xk_start(ctx, XK_PROC_NULL, NULL);
		left = READ_ONCE(current->fail_nth);
		WRITE_ONCE(current->fail_nth, 0);
		release_sock(ctx->peer->sk);
		KUNIT_ASSERT_EQ_MSG(test, err, 0, "i=%u: start %d", i, err);
		KUNIT_EXPECT_FALSE(test, transport->leg_owned);
		xk_nowait_complete(test, ctx);
		ctx->after_send = NULL;
		if (ctx->send[0].leg && ctx->send[0].handoff &&
		    ctx->send[0].owned && ctx->send[0].status == -EAGAIN) {
			misses++;
			/* no loop: one leg send, one rpciod send */
			KUNIT_EXPECT_EQ_MSG(test, ctx->nsend, 2U, "i=%u", i);
			KUNIT_EXPECT_FALSE_MSG(test, ctx->send[1].leg, "i=%u", i);
			KUNIT_EXPECT_EQ_MSG(test, xk_handoffs(ctx), 1U, "i=%u", i);
			KUNIT_ASSERT_TRUE_MSG(test, ctx->flush_leg, "i=%u", i);
			KUNIT_EXPECT_GE_MSG(test, ctx->flush_after,
					    ctx->flush_saved,
					    "i=%u: sk_sndbuf not restored", i);
			if (!ctx->flush_acked) {
				exact++;
				KUNIT_EXPECT_EQ_MSG(test, ctx->flush_after,
						    ctx->flush_saved +
						    (raise ? XK_RAISE : 0),
						    "i=%u: sk_sndbuf not exact", i);
			}
			shrunk += ctx->flush_before < ctx->flush_saved;
		}
		if (left)
			break;
	}
	KUNIT_EXPECT_GE_MSG(test, misses, 1U, "no owned miss");
	KUNIT_EXPECT_GE(test, exact, 1U);
	/* the restore was exercised: the miss moderated sk_sndbuf */
	if (!raise)
		KUNIT_EXPECT_GE(test, shrunk, 1U);
#else
	kunit_skip(test, "needs CONFIG_FAILSLAB (current->fail_nth)");
#endif
}

static void xk_tcp_nowait_restore(struct kunit *test)
{
	xk_restore_sweep(test, false);
}

/* K10b: growth inside the owned section survives the restore */
static void xk_tcp_nowait_grow(struct kunit *test)
{
	xk_restore_sweep(test, true);
}

/*
 * K10c: a miss after a partial send.  A first transmission copies the
 * record's head into the socket's page frag and splices its pages
 * (MSG_SPLICE_PAGES), so with an skb limited to one frag the head takes
 * one skb (a fresh frag has room for it) and the spliced pages at least
 * one more.  An rpciod pad, unacknowledged (the peer is held), holds stream
 * memory.  The leg's record spans XK_PAGES pages; fail_nth fails one of
 * its skbs after the head's: sendmsg returns the partial count (the head
 * and the whole pages before the failed skb) and moderates sk_sndbuf below
 * what is queued, so the retry misses for stream memory with data queued.
 * The leg must wait for write space (xs_nospace, not a hand-off), the
 * flush must give sk_sndbuf back, and once the peer reads, rpciod finishes
 * the record where it stopped.
 */
#define XK_PAGES	3

static void xk_tcp_nowait_partial(struct kunit *test)
{
#ifdef CONFIG_FAILSLAB
	struct xk_ctx *ctx = test->priv;
	struct sock *sk = ctx->sk;
	const struct tcp_sock *tp = tcp_sk(sk);
	struct sock_xprt *transport = xk_nowait_ready(test, ctx);
	const u32 head = 44;	/* record marker and call header */
	const u32 fsz = PAGE_SIZE << SKB_FRAG_PAGE_ORDER;
	struct page *pages[XK_PAGES];
	struct xk_pages pad, rec;
	const struct xk_send *s;
	u32 pad_slen, room, xid, queued;
	unsigned int i, n, b, left, legs, partial = 0;
	bool layout, nospace;
	int frags, err, wmem;

	ctx->nowait = false;
	for (i = 0; i < ARRAY_SIZE(pages); i++) {
		pages[i] = alloc_page(GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, pages[i]);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_put_page,
								pages[i]), 0);
	}
	/* The record is a byte pattern; the pad's contents do not matter */
	rec = (struct xk_pages){
		.pages = pages,
		.len = min_t(size_t, (XK_PAGES - 1) * PAGE_SIZE + SZ_4K,
			     sizeof(ctx->buf) - head),
	};
	for (i = 0; i < rec.len; i++)
		((u8 *)page_address(rec.pages[i / PAGE_SIZE]))[i % PAGE_SIZE] =
			i * 7 + 1;
	/* Queued stream memory that moderation goes below */
	pad = (struct xk_pages){ .pages = pages, .len = rec.len };

	frags = READ_ONCE(net_hotdata.sysctl_max_skb_frags);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_restore_frags,
							(void *)(long)frags), 0);
	for (i = 1; ; i++) {
		KUNIT_ASSERT_LT_MSG(test, i, 256U, "fail_nth never left over");
		/* The last round's records (or xk_init()'s call) are acked */
		KUNIT_ASSERT_TRUE(test, xk_wait_for(READ_ONCE(tp->snd_una) ==
						    READ_ONCE(tp->write_seq)));
		ctx->nowait = false;
		xk_fresh_frag(test, sk, fsz);
		xk_hold_peer(ctx);
		xk_queue(test, ctx, 1, &pad, 1);
		KUNIT_ASSERT_GE(test, ctx->nsend, 1U);
		pad_slen = ctx->send[0].slen;	/* the pad's rq_slen, no record marker */
		/* The pad's pages were spliced, and the leg's head fits the frag */
		room = sk->sk_frag.size - sk->sk_frag.offset;
		layout = sk->sk_frag.offset < pad.len && room >= head;
		/* Stream memory for the whole record, moderation left free */
		lock_sock(sk);
		WRITE_ONCE(sk->sk_sndbuf, max(sk->sk_sndbuf,
					      READ_ONCE(sk->sk_wmem_queued) + SZ_64K));
		release_sock(sk);
		ctx->nowait = true;
		ctx->flush_leg = false;
		b = ctx->nsend;
		WRITE_ONCE(net_hotdata.sysctl_max_skb_frags, 1);
		WRITE_ONCE(current->fail_nth, i);
		err = xk_start(ctx, XK_PROC_PAGES, &rec);
		left = READ_ONCE(current->fail_nth);
		WRITE_ONCE(current->fail_nth, 0);
		xk_restore_frags((void *)(long)frags);
		/* Still held: no ACK can free stream memory or move snd_una */
		nospace = test_bit(XPRT_SOCK_NOSPACE, &transport->sock_state);
		wmem = READ_ONCE(sk->sk_wmem_queued);
		queued = READ_ONCE(tp->write_seq) - READ_ONCE(tp->snd_una);
		release_sock(ctx->peer->sk);
		KUNIT_ASSERT_TRUE_MSG(test, layout, "i=%u: page frag layout: room %u",
				      i, room);
		KUNIT_ASSERT_EQ_MSG(test, err, 0, "i=%u: start %d", i, err);
		KUNIT_EXPECT_FALSE(test, transport->leg_owned);
		KUNIT_ASSERT_GT(test, ctx->nsend, b);
		s = &ctx->send[b];
		/* Both records reach the peer whole and in order */
		xk_serve(test, ctx, 2);
		xk_finish(test, ctx);
		xk_expect_status(test, ctx, 0);
		KUNIT_EXPECT_EQ(test, ctx->ntask, 2U);
		xid = s->xid;
		KUNIT_EXPECT_EQ_MSG(test, xk_sends_ok(ctx, xid), 1U, "i=%u", i);
		KUNIT_EXPECT_EQ_MSG(test, be32_to_cpu(((__be32 *)ctx->buf)[0]), xid,
				    "i=%u: last record not the leg's", i);
		for (n = 0; n < rec.len; n++)
			if (ctx->buf[head - 4 + n] != (u8)(n * 7 + 1))
				break;
		KUNIT_EXPECT_EQ_MSG(test, n, rec.len, "i=%u: payload byte %u", i, n);
		if (s->leg && s->owned && s->status == -EAGAIN &&
		    s->bytes_sent > 0) {
			partial++;
			/* the skbs before the failed one: the head, whole pages */
			KUNIT_EXPECT_TRUE_MSG(test, s->bytes_sent >= head &&
					      s->bytes_sent < head + rec.len &&
					      !((s->bytes_sent - head) % PAGE_SIZE),
					      "i=%u: sent %u", i, s->bytes_sent);
			KUNIT_EXPECT_FALSE_MSG(test, s->handoff, "i=%u", i);
			KUNIT_EXPECT_EQ_MSG(test, xk_handoffs(ctx), 0U, "i=%u", i);
			KUNIT_EXPECT_TRUE_MSG(test, s->pending, "i=%u", i);
			KUNIT_EXPECT_TRUE_MSG(test, nospace, "i=%u: no xs_nospace", i);
			KUNIT_ASSERT_TRUE_MSG(test, ctx->flush_leg, "i=%u", i);
			/* the retry missed for stream memory, data queued */
			KUNIT_EXPECT_GE_MSG(test, wmem, ctx->flush_before,
					    "i=%u: stream memory free", i);
			KUNIT_EXPECT_EQ_MSG(test, queued,
					    pad_slen + sizeof(rpc_fraghdr) +
					    s->bytes_sent,
					    "i=%u: bytes queued", i);
			KUNIT_EXPECT_LT_MSG(test, ctx->flush_before,
					    ctx->flush_saved,
					    "i=%u: sk_sndbuf not moderated", i);
			KUNIT_EXPECT_FALSE_MSG(test, ctx->flush_acked, "i=%u", i);
			KUNIT_EXPECT_EQ_MSG(test, ctx->flush_after,
					    ctx->flush_saved,
					    "i=%u: sk_sndbuf not restored", i);
			for (legs = 0, n = b; n < ctx->nsend; n++)
				legs += ctx->send[n].leg;
			KUNIT_EXPECT_EQ_MSG(test, legs, 1U, "i=%u: second leg", i);
			/* rpciod resumed the record where the leg stopped */
			s = &ctx->send[ctx->nsend - 1];
			KUNIT_EXPECT_EQ_MSG(test, s->xid, xid, "i=%u", i);
			KUNIT_EXPECT_FALSE_MSG(test, s->leg, "i=%u", i);
			KUNIT_EXPECT_EQ_MSG(test, s->status, 0, "i=%u", i);
		}
		if (left)
			break;
	}
	KUNIT_EXPECT_GE_MSG(test, partial, 1U, "no miss after a partial send");
#else
	kunit_skip(test, "needs CONFIG_FAILSLAB (current->fail_nth)");
#endif
}

/*
 * K4: the minimum SO_SNDBUF.  An rpciod record waits unacked (the peer is
 * held) and fills it, so the leg's first sendmsg finds no stream memory:
 * -EAGAIN there is a queued wait for write space inside the owned
 * section, not a hand-off, and both records complete once.
 */
static void xk_tcp_nowait_sndbuf(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct sock *sk = ctx->sk;
	struct page *pages[4];
	struct xk_pages arg = {
		.pages = pages, .len = ARRAY_SIZE(pages) * PAGE_SIZE,
	};
	unsigned long nvcsw;
	unsigned int i;
	bool sent;
	int err;

	xk_nowait_ready(test, ctx);
	for (i = 0; i < ARRAY_SIZE(pages); i++) {
		pages[i] = alloc_page(GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, pages[i]);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_put_page,
								pages[i]), 0);
	}
	lock_sock(ctx->peer->sk);
	ctx->nowait = false;
	err = xk_start(ctx, XK_PROC_PAGES, &arg);
	sent = !err && xk_wait_for(READ_ONCE(ctx->nsend) == 1 &&
				   !READ_ONCE(ctx->xprt->snd_task));
	lock_sock(sk);
	sk->sk_userlocks |= SOCK_SNDBUF_LOCK;
	WRITE_ONCE(sk->sk_sndbuf, SOCK_MIN_SNDBUF);
	release_sock(sk);
	ctx->nowait = true;
	nvcsw = current->nvcsw;
	if (sent)
		err = xk_start(ctx, XK_PROC_NULL, NULL);
	nvcsw = current->nvcsw - nvcsw;
	release_sock(ctx->peer->sk);
	KUNIT_ASSERT_TRUE(test, sent);
	KUNIT_ASSERT_EQ_MSG(test, err, 0, "NOWAIT leg not admitted");
	KUNIT_EXPECT_EQ(test, nvcsw, 0UL);
	KUNIT_ASSERT_GE(test, ctx->nsend, 2U);
	KUNIT_EXPECT_EQ(test, ctx->send[0].status, 0);
	KUNIT_EXPECT_TRUE(test, ctx->send[1].leg);
	KUNIT_EXPECT_TRUE(test, ctx->send[1].owned);
	KUNIT_EXPECT_EQ(test, ctx->send[1].status, -EAGAIN);
	KUNIT_EXPECT_FALSE_MSG(test, ctx->send[1].handoff,
			       "a full sndbuf handed off instead of waiting");
	xk_serve(test, ctx, 2);
	xk_finish(test, ctx);
	KUNIT_EXPECT_EQ(test, ctx->status[0], 0);
	KUNIT_EXPECT_EQ(test, ctx->status[1], 0);
	KUNIT_EXPECT_EQ(test, xk_sends_ok(ctx, ctx->send[1].xid), 1U);
	KUNIT_EXPECT_EQ(test, xk_handoffs(ctx), 0U);
}

/*
 * K11 (call_start backstop): a MOVEABLE NOWAIT task admitted on the TCP
 * transport finds it offline at call_start and moves to a UDP transport
 * added to the client.  The leg hands off there, so call_reserve, and the
 * UDP transport's alloc_slot, run on rpciod.  The hook fails the slot
 * (-EIO): the UDP transport is never connected or sent on.
 */
static void xk_udp_alloc_slot(struct rpc_xprt *xprt, struct rpc_task *task)
{
	struct xk_ctx *ctx = xk_cur;

	ctx->slot_task = current;
	ctx->slot_xprt = xprt;
	ctx->slot_worker = current->flags & PF_WQ_WORKER;
	task->tk_status = -EIO;
}

static int xk_add_udp(struct rpc_clnt *clnt, struct rpc_xprt_switch *xps,
		      struct rpc_xprt *xprt, void *data)
{
	struct xk_ctx *ctx = data;

	ctx->udp = xprt_get(xprt);
	ctx->udp_real = xprt->ops;
	ctx->udp_ops = *xprt->ops;
	ctx->udp_ops.alloc_slot = xk_udp_alloc_slot;
	xprt->ops = &ctx->udp_ops;
	return 0;
}

static void xk_restore_udp(void *data)
{
	struct xk_ctx *ctx = data;

	clear_bit(XPRT_OFFLINE, &ctx->xprt->state);
	ctx->udp->ops = ctx->udp_real;
	xprt_put(ctx->udp);
}

static void xk_moveable_prepare(struct rpc_task *task, void *data)
{
	struct xk_ctx *ctx = data;

	ctx->prep_task = current;
	/* xprt_is_active() is false: the round-robin choice skips it */
	set_bit(XPRT_OFFLINE, &ctx->xprt->state);
	rpc_call_start(task);
}

static const struct rpc_call_ops xk_moveable_ops = {
	.rpc_call_prepare = xk_moveable_prepare,
};

static void xk_tcp_nowait_moved(struct kunit *test)
{
	struct xk_ctx *ctx = test->priv;
	struct sockaddr_in sin = {
		.sin_family	= AF_INET,
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
		.sin_port	= htons(9),
	};
	struct xprt_create args = {
		.ident		= XPRT_TRANSPORT_UDP,
		.net		= &init_net,
		.dstaddr	= (struct sockaddr *)&sin,
		.addrlen	= sizeof(sin),
		.servername	= "localhost",
	};
	struct rpc_message msg = { .rpc_proc = &xk_procs[XK_PROC_NULL] };
	struct rpc_task_setup setup = {
		.rpc_client	= ctx->clnt,
		.rpc_xprt	= ctx->xprt,
		.rpc_message	= &msg,
		.callback_ops	= &xk_moveable_ops,
		.callback_data	= ctx,
		.flags		= RPC_TASK_ASYNC | RPC_TASK_SOFT |
				  RPC_TASK_MOVEABLE,
	};
	struct rpc_task *task;

	xk_nowait_ready(test, ctx);
	KUNIT_ASSERT_EQ(test, rpc_clnt_add_xprt(ctx->clnt, &args, xk_add_udp,
						ctx), 0);
	KUNIT_ASSERT_NOT_NULL(test, ctx->udp);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_restore_udp,
							ctx), 0);
	KUNIT_ASSERT_TRUE(test, rpc_inline_ok(&setup, RPC_INLINE_NOWAIT, NULL));
	setup.flags |= RPC_TASK_INLINE_OK;
	task = rpc_run_task(&setup);
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	rpc_wait_for_completion_task(task);
	KUNIT_EXPECT_EQ(test, task->tk_status, -EIO);
	rpc_put_task(task);
	/* the leg ran call_start; what follows on UDP ran on rpciod */
	KUNIT_EXPECT_PTR_EQ(test, ctx->prep_task, current);
	KUNIT_ASSERT_NOT_NULL(test, ctx->slot_task);
	KUNIT_EXPECT_PTR_NE_MSG(test, ctx->slot_task, current,
				"call_reserve on UDP ran in the leg");
	KUNIT_EXPECT_PTR_EQ_MSG(test, ctx->slot_xprt, ctx->udp, "not moved");
	KUNIT_EXPECT_TRUE(test, ctx->slot_worker);
}

/*
 * xprt_leg_defer(): a NOWAIT leg that missed the socket goes to a running
 * receive pass while it holds recv_mutex (one slot), else back to the caller;
 * the round's take closes the slot and returns a deferred leg.
 */
static void xk_leg_defer(struct kunit *test)
{
	struct rpc_xprt *xprt = kunit_kzalloc(test, sizeof(*xprt), GFP_KERNEL);
	struct rpc_task *t1 = kunit_kzalloc(test, sizeof(*t1), GFP_KERNEL);
	struct rpc_task *t2 = kunit_kzalloc(test, sizeof(*t2), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, xprt);
	KUNIT_ASSERT_NOT_NULL(test, t1);
	KUNIT_ASSERT_NOT_NULL(test, t2);

	/* no pass running: the caller keeps it, the slot stays empty */
	KUNIT_EXPECT_FALSE(test, xprt_leg_defer(xprt, t1));
	KUNIT_EXPECT_NULL(test, READ_ONCE(xprt->leg_owed));

	/* round open, nothing deferred: the take closes the slot */
	xprt_recv_round_open(xprt);
	KUNIT_EXPECT_NULL(test, xprt_leg_owed_take(xprt));
	KUNIT_EXPECT_NULL(test, READ_ONCE(xprt->leg_owed));

	/* round open: one slot, the take returns the leg and closes */
	xprt_recv_round_open(xprt);
	KUNIT_EXPECT_TRUE(test, xprt_leg_defer(xprt, t1));
	KUNIT_EXPECT_FALSE(test, xprt_leg_defer(xprt, t2));
	KUNIT_EXPECT_PTR_EQ(test, xprt_leg_owed_take(xprt), t1);
	KUNIT_EXPECT_NULL(test, READ_ONCE(xprt->leg_owed));

	/* after the take (legs phase): back to the caller */
	KUNIT_EXPECT_FALSE(test, xprt_leg_defer(xprt, t2));
	KUNIT_EXPECT_NULL(test, xprt_leg_owed_take(xprt));
}

/*
 * The race: a deferrer's cmpxchg() against the pass's closing take xchg(),
 * on two CPUs, in whichever order they land.  Each iteration the task is
 * run exactly once: by the pass iff the defer returned true.  Both orders
 * must occur.
 */
#define XK_LEG_RACE_ITERS	10000

struct xk_leg_race {
	struct rpc_xprt *xprt;
	struct rpc_task *task;
	atomic_t go, done;
	unsigned long end;
	bool owned;
	unsigned int bad, won, lost, timeout;
	struct completion pass_done;
};

static bool xk_leg_race_wait(struct xk_leg_race *r, atomic_t *v, int i)
{
	while (atomic_read_acquire(v) != i) {
		if (time_after(jiffies, r->end))
			return false;
		cpu_relax();
	}
	return true;
}

static int xk_leg_race_deferrer(void *data)
{
	struct xk_leg_race *r = data;
	int i;

	for (i = 1; i <= XK_LEG_RACE_ITERS; i++) {
		if (!xk_leg_race_wait(r, &r->go, i))
			break;
		if (i & 4)
			udelay(4);	/* land after the take on some rounds */
		WRITE_ONCE(r->owned, xprt_leg_defer(r->xprt, r->task));
		atomic_set_release(&r->done, i);
	}
	while (!kthread_should_stop())
		schedule_timeout_interruptible(1);
	return 0;
}

static int xk_leg_race_pass(void *data)
{
	struct xk_leg_race *r = data;
	struct rpc_task *got;
	unsigned int runs;
	int i, j;

	for (i = 1; i <= XK_LEG_RACE_ITERS; i++) {
		xprt_recv_round_open(r->xprt);
		atomic_set_release(&r->go, i);
		udelay(i & 3);		/* vary where the take lands */
		for (j = 0; j < (i & 0x1c); j++)
			cpu_relax();
		got = xprt_leg_owed_take(r->xprt);
		runs = got == r->task;
		if (!xk_leg_race_wait(r, &r->done, i)) {
			r->timeout = i;
			break;
		}
		if (runs != READ_ONCE(r->owned) || READ_ONCE(r->xprt->leg_owed))
			r->bad++;
		if (READ_ONCE(r->owned))
			r->won++;
		else
			r->lost++;
	}
	complete(&r->pass_done);
	while (!kthread_should_stop())
		schedule_timeout_interruptible(1);
	return 0;
}

static void xk_leg_defer_race(struct kunit *test)
{
	struct xk_leg_race *r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	struct task_struct *deferrer, *pass;

	KUNIT_ASSERT_NOT_NULL(test, r);
	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two CPUs");
	r->xprt = kunit_kzalloc(test, sizeof(*r->xprt), GFP_KERNEL);
	r->task = kunit_kzalloc(test, sizeof(*r->task), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r->xprt);
	KUNIT_ASSERT_NOT_NULL(test, r->task);
	atomic_set(&r->go, 0);
	atomic_set(&r->done, 0);
	init_completion(&r->pass_done);
	r->end = jiffies + 30 * HZ;

	deferrer = kthread_create(xk_leg_race_deferrer, r, "xk_leg_defer");
	KUNIT_ASSERT_FALSE(test, IS_ERR(deferrer));
	pass = kthread_create(xk_leg_race_pass, r, "xk_leg_pass");
	if (IS_ERR(pass)) {
		kthread_stop(deferrer);
		KUNIT_FAIL(test, "kthread_create pass");
		return;
	}
	kthread_bind(deferrer, cpumask_first(cpu_online_mask));
	kthread_bind(pass, cpumask_next(cpumask_first(cpu_online_mask),
					cpu_online_mask));
	wake_up_process(deferrer);
	wake_up_process(pass);
	wait_for_completion(&r->pass_done);
	kthread_stop(pass);
	kthread_stop(deferrer);

	KUNIT_EXPECT_EQ_MSG(test, r->timeout, 0, "handshake timed out");
	KUNIT_EXPECT_EQ(test, r->bad, 0);
	KUNIT_EXPECT_EQ(test, r->won + r->lost, XK_LEG_RACE_ITERS);
	KUNIT_EXPECT_GT(test, r->won, 0U);
	KUNIT_EXPECT_GT(test, r->lost, 0U);
	kunit_info(test, "defer to the pass %u, to the caller %u",
		   r->won, r->lost);
}

struct xk_nf {
	atomic_t	releases;
	atomic_t	in_worker;
	atomic_t	in_caller;
	atomic_t	off_cpu;	/* releases off @cpu, if @cpu >= 0 */
	atomic_t	frees;		/* xk_nfe memory frees */
	atomic_t	frees_in_worker;
	struct task_struct *caller;
	int		cpu;
	bool		remote;		/* xk_nfe: its memory is another node's */
};

static void xk_nf_release(void *calldata)
{
	struct xk_nf *nf = calldata;

	if (current_work())
		atomic_inc(&nf->in_worker);
	if (current == nf->caller)
		atomic_inc(&nf->in_caller);
	if (nf->cpu >= 0 && raw_smp_processor_id() != nf->cpu)
		atomic_inc(&nf->off_cpu);
	atomic_inc(&nf->releases);
}

static const struct rpc_call_ops xk_nf_ops = {
	.rpc_release	= xk_nf_release,
};

static struct rpc_task *xk_nf_task(struct kunit *test, struct xk_nf *nf)
{
	struct rpc_task_setup setup = {
		.callback_ops	= &xk_nf_ops,
		.callback_data	= nf,
		.flags		= RPC_TASK_ASYNC,
	};
	struct rpc_task *task = rpc_new_task(&setup);

	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_TRUE(test, task->tk_flags & RPC_TASK_DYNAMIC);
	return task;
}

/* A task embedded in its calldata, as the NFS pgio header's hdr->task */
struct xk_nfe {
	struct rpc_task	task;
	struct xk_nf	*nf;
};

static void xk_nfe_free_mem(void *p)
{
	struct xk_nfe *e = p;
	struct xk_nf *nf = e->nf;

	kfree(e);
	if (current_work())
		atomic_inc(&nf->frees_in_worker);
	atomic_inc(&nf->frees);
}

/*
 * The owner's release, as nfs_pgio_header_free(): rpc_task_free_owner(),
 * whose remote leg __rpc_task_free_owner(.., true) runs for a fake remote
 * node, with this node as the fake "other" node, which any machine has.
 */
static void xk_nfe_release(void *calldata)
{
	struct xk_nfe *e = calldata;

	xk_nf_release(e->nf);
	__rpc_task_free_owner(&e->task, e, xk_nfe_free_mem, e->nf->remote);
}

static const struct rpc_call_ops xk_nfe_ops = {
	.rpc_release	= xk_nfe_release,
};

static struct rpc_task *xk_nfe_task(struct kunit *test, struct xk_nf *nf)
{
	struct xk_nfe *e = kzalloc(sizeof(*e), GFP_KERNEL);
	struct rpc_task_setup setup = {
		.task		= &e->task,
		.callback_ops	= &xk_nfe_ops,
		.flags		= RPC_TASK_ASYNC,
	};
	struct rpc_task *task;

	KUNIT_ASSERT_NOT_NULL(test, e);
	e->nf = nf;
	setup.callback_data = e;
	task = rpc_new_task(&setup);
	KUNIT_ASSERT_FALSE(test, task->tk_flags & RPC_TASK_DYNAMIC);
	return task;
}

/*
 * A held task is released in the caller; only its memory, the mempool's
 * or its owner's, goes to a worker of its node when that node is another,
 * on one per-(CPU, node) list.  A task from this node is freed in the
 * caller.  rpc_free_task_held(.., true) fakes the other node.
 */
static void xk_free_task_node(struct kunit *test)
{
	struct xk_nf nf = { .caller = current, .cpu = -1, .remote = true };
	struct rpc_task *t[4];
	int i;

	/* two mempool tasks, two embedded in their calldata */
	for (i = 0; i < ARRAY_SIZE(t); i++)
		t[i] = i & 1 ? xk_nfe_task(test, &nf) : xk_nf_task(test, &nf);
	for (i = 0; i < ARRAY_SIZE(t); i++)
		rpc_free_task_held(t[i], NULL, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.releases), (int)ARRAY_SIZE(t));
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.in_caller), (int)ARRAY_SIZE(t));
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.in_worker), 0);
	flush_workqueue(xprtiod_workqueue);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees), 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees_in_worker), 2);

	/* same node: released and freed synchronously by the caller */
	nf.remote = false;
	t[0] = xk_nfe_task(test, &nf);
	if (page_to_nid(virt_to_page(t[0])) != numa_mem_id()) {
		rpc_free_task(t[0]);
		rpc_free_nodes_sync();	/* its drain uses @nf */
		kunit_skip(test, "test thread changed node");
	}
	rpc_free_task(t[0]);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.releases), (int)ARRAY_SIZE(t) + 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.in_caller), (int)ARRAY_SIZE(t) + 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees), 3);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees_in_worker), 2);
}

/*
 * A remote free goes to the list of (this CPU, the memory's node), and only
 * KUnit fakes a remote free of this node's memory.  So once
 * rpc_free_nodes_sync() has drained what earlier cases left, a case that
 * frees with migration disabled is its list's only producer: its first free
 * makes the list non-empty and owes its queue to the case's batch (b.n 1).
 */
static void xk_free_batch_drain(struct rpc_free_batch *b)
{
	rpc_free_batch_flush(b);
	flush_workqueue(xprtiod_workqueue);
}

/*
 * A receive pass's remote frees owe one queue per list to its batch: every
 * release runs at once, on the caller's CPU, and no memory free runs
 * before rpc_free_batch_flush(), which queues the list once for all.
 */
static void xk_free_task_batch(struct kunit *test)
{
	struct xk_nf nf = { .caller = current, .remote = true };
	struct rpc_free_batch b = { };
	struct rpc_task *t[4];
	unsigned int n;
	int i;

	for (i = 0; i < ARRAY_SIZE(t); i++)
		t[i] = i & 1 ? xk_nfe_task(test, &nf) : xk_nf_task(test, &nf);
	rpc_free_nodes_sync();
	migrate_disable();	/* one CPU: one list */
	nf.cpu = smp_processor_id();
	for (i = 0; i < ARRAY_SIZE(t); i++)
		rpc_free_task_held(t[i], &b, true);
	migrate_enable();
	n = b.n;
	KUNIT_EXPECT_EQ(test, n, 1U);	/* owed to @b, not queued at once */
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.releases), (int)ARRAY_SIZE(t));
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.in_caller), (int)ARRAY_SIZE(t));
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.off_cpu), 0);
	flush_workqueue(xprtiod_workqueue);	/* no free before the flush */
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees), 0);

	xk_free_batch_drain(&b);
	KUNIT_EXPECT_EQ(test, b.n, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees), 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees_in_worker), 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.in_worker), 0);
}

/*
 * (a) An embedded owner freed through rpc_free_task_batch() is released on
 * the calling CPU with RPC_TASK_HELD_FREE and the batch on the task; its
 * rpc_task_free_owner() remote leg (__rpc_task_free_owner(.., true): node
 * test, WARN guards, batch load, free store) puts it on the list, owed to
 * the batch, and the drain frees its memory.
 */
static void xk_free_owner_held(struct kunit *test)
{
	struct xk_nf nf = { .caller = current, .remote = true };
	struct rpc_free_batch b = { };
	struct rpc_task *t = xk_nfe_task(test, &nf);

	rpc_free_nodes_sync();
	migrate_disable();
	nf.cpu = smp_processor_id();
	rpc_free_task_held(t, &b, false);	/* = rpc_free_task_batch(), exported for KUnit */
	migrate_enable();
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.releases), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.in_caller), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.off_cpu), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.in_worker), 0);
	KUNIT_EXPECT_EQ(test, b.n, 1U);
	flush_workqueue(xprtiod_workqueue);	/* no free before the flush */
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees), 0);

	xk_free_batch_drain(&b);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees_in_worker), 1);
}

/* (b) Outside a held release, rpc_task_free_owner() frees inline */
static void xk_free_owner_inline(struct kunit *test)
{
	struct xk_nf nf = { .caller = current, .cpu = -1, .remote = true };
	struct rpc_task *t = xk_nfe_task(test, &nf);

	KUNIT_EXPECT_FALSE(test, test_bit(RPC_TASK_HELD_FREE, &t->tk_runstate));
	rpc_task_free_owner(t, container_of(t, struct xk_nfe, task),
			    xk_nfe_free_mem);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees_in_worker), 0);
}

/*
 * (c) A remote mempool task is released on the calling CPU; only its
 * mempool_free() waits for the drain, owed to the batch: it is on the
 * list, not freed inline, when rpc_free_task_held() returns.
 */
static void xk_free_task_remote_dynamic(struct kunit *test)
{
	struct xk_nf nf = { .caller = current };
	struct rpc_free_batch b = { };
	struct rpc_task *t = xk_nf_task(test, &nf);
	bool held = false;
	void (*ofree)(void *) = NULL;
	struct rpc_free_batch *ob = NULL;
	unsigned int n;

	rpc_free_nodes_sync();
	migrate_disable();
	nf.cpu = smp_processor_id();
	rpc_free_task_held(t, &b, true);
	/*
	 * On the list, unfreed, until the batch's queue runs (b.n 1).  b.n 0
	 * (a failure) means it went back to the mempool: do not read it.
	 */
	n = b.n;
	if (n) {
		held = test_bit(RPC_TASK_HELD_FREE, &t->tk_runstate);
		ofree = t->u.tk_ofree.free;
		ob = t->u.tk_ofree.batch;
	}
	migrate_enable();
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.releases), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.off_cpu), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.in_worker), 0);
	KUNIT_EXPECT_EQ(test, n, 1U);
	if (n) {
		KUNIT_EXPECT_TRUE(test, held);
		KUNIT_EXPECT_NULL(test, ofree);
		KUNIT_EXPECT_PTR_EQ(test, ob, &b);
	}

	xk_free_batch_drain(&b);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.releases), 1);
}

/*
 * (d) A list whose queue a running receive pass still owes (its batch not
 * yet flushed) has no work queued: rpc_free_nodes_sync() queues it itself
 * and waits for its drain.  The pass's later flush drains an empty list.
 */
static void xk_free_sync_owed(struct kunit *test)
{
	struct xk_nf nf = { .caller = current, .remote = true };
	struct rpc_free_batch b = { };
	struct rpc_task *t = xk_nfe_task(test, &nf);

	rpc_free_nodes_sync();
	migrate_disable();
	rpc_free_task_held(t, &b, false);
	migrate_enable();
	KUNIT_EXPECT_EQ(test, b.n, 1U);
	flush_workqueue(xprtiod_workqueue);	/* nothing queued yet */
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees), 0);

	rpc_free_nodes_sync();
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees_in_worker), 1);

	xk_free_batch_drain(&b);	/* the pass's end */
	KUNIT_EXPECT_EQ(test, atomic_read(&nf.frees), 1);
}

static struct kunit_case xk_cases[] = {
	KUNIT_CASE(xk_free_task_node),
	KUNIT_CASE(xk_free_task_batch),
	KUNIT_CASE(xk_free_owner_held),
	KUNIT_CASE(xk_free_owner_inline),
	KUNIT_CASE(xk_free_task_remote_dynamic),
	KUNIT_CASE(xk_free_sync_owed),
	KUNIT_CASE(xk_leg_defer),
	KUNIT_CASE(xk_leg_defer_race),
	KUNIT_CASE_PARAM(xk_tcp_queue, xk_queue_gen_params),
	KUNIT_CASE(xk_tcp_eagain_head),
	KUNIT_CASE(xk_tcp_enotconn),
	KUNIT_CASE(xk_tcp_tls),
	KUNIT_CASE(xk_tcp_successor_signalled),
	KUNIT_CASE(xk_tcp_reply_early),
	KUNIT_CASE(xk_tcp_park),
	KUNIT_CASE(xk_tcp_park_kick_one),
	KUNIT_CASE(xk_tcp_park_kick_exit),
	KUNIT_CASE(xk_tcp_park_timeout),
	KUNIT_CASE(xk_tcp_reply_leg_worker),
	KUNIT_CASE(xk_tcp_deferred_wake),
	KUNIT_CASE(xk_chain_one),
	KUNIT_CASE(xk_chain_split),
	KUNIT_CASE(xk_chain_swapper),
	KUNIT_CASE(xk_chain_sleeper),
	KUNIT_CASE(xk_chain_mixed),
	KUNIT_CASE(xk_chain_requeue),
	KUNIT_CASE(xk_wake_local_one),
	KUNIT_CASE(xk_wake_local_many_one),
	KUNIT_CASE(xk_wake_local_chains),
	KUNIT_CASE(xk_wake_local_mixed),
	KUNIT_CASE(xk_tcp_inline_release),
	KUNIT_CASE(xk_tcp_release_shutdown),
	KUNIT_CASE(xk_tcp_held_release),
	KUNIT_CASE(xk_tcp_b1_empty_then_mid),
	KUNIT_CASE(xk_tcp_b1_own_leg),
	KUNIT_CASE(xk_tcp_reply_run_overflow),
	KUNIT_CASE(xk_tcp_reply_run_mixed),
	KUNIT_CASE(xk_tcp_reply_run_bound),
	KUNIT_CASE(xk_tcp_reply_run_bound_one),
	KUNIT_CASE(xk_fold_gate),
	KUNIT_CASE(xk_tcp_reply_fold),
	KUNIT_CASE(xk_tcp_nowait_free),
	KUNIT_CASE(xk_tcp_nowait_owned),
	KUNIT_CASE(xk_tcp_nowait_nomem),
	KUNIT_CASE(xk_tcp_nowait_nomem_repeat),
	KUNIT_CASE(xk_tcp_nowait_foreign),
	KUNIT_CASE_PARAM(xk_tcp_nowait_k9, xk_k9_gen_params),
	KUNIT_CASE(xk_tcp_nowait_restore),
	KUNIT_CASE(xk_tcp_nowait_grow),
	KUNIT_CASE(xk_tcp_nowait_partial),
	KUNIT_CASE(xk_tcp_nowait_sndbuf),
	KUNIT_CASE(xk_tcp_nowait_moved),
	{}
};

static struct kunit_suite xk_suite = {
	.name		= "sunrpc_xprt_tcp_send",
	.init		= xk_init,
	.test_cases	= xk_cases,
};

kunit_test_suite(xk_suite);

#define INL_XPRT_IDENT	0x4b55		/* private to this test module */
#define INL_WAIT	(10 * HZ)

/* What the recording transport does in the call it is handed. */
enum inl_send { INL_SEND_KEEP, INL_SEND_REPLY };
enum inl_prepare { INL_PREPARE_START, INL_PREPARE_EXIT, INL_PREPARE_SIGNAL };

/* Where one callback ran. */
struct inl_where {
	struct task_struct	*task;
	bool			worker;
	bool			memalloc;
};

struct inl_call {
	enum inl_prepare	prepare_action;
	enum inl_send		send_action;
	struct inl_where	prepare, send, done, release;
	__be32			xid;
	struct completion	sent;
	struct completion	released;
};

struct inl_fixture {
	struct rpc_clnt		*clnt;
	struct rpc_xprt		*xprt;
	bool			connect_called;
};

static struct inl_fixture *inl_fx;	/* the running case's fixture */
/* Outlives the fixture: the xprt is destroyed from a work item. */
static DECLARE_COMPLETION(inl_destroyed);

static void inl_record(struct inl_where *w)
{
	w->task = current;
	w->worker = current->flags & PF_WQ_WORKER;
	w->memalloc = current->flags & PF_MEMALLOC;
}

/* Complete @req with an accepted, successful, AUTH_NULL reply. */
static void inl_reply(struct rpc_xprt *xprt, struct rpc_rqst *req)
{
	__be32 *p = req->rq_rcv_buf.head[0].iov_base;

	p[0] = req->rq_xid;
	p[1] = cpu_to_be32(RPC_REPLY);
	p[2] = cpu_to_be32(RPC_MSG_ACCEPTED);
	p[3] = cpu_to_be32(RPC_AUTH_NULL);
	p[4] = 0;
	p[5] = cpu_to_be32(RPC_SUCCESS);
	spin_lock(&xprt->queue_lock);
	xprt_complete_rqst(req->rq_task, 6 * sizeof(*p));
	spin_unlock(&xprt->queue_lock);
}

/*
 * As a receive path would: complete the reply for @call from this thread.
 * The caller has already consumed @call->sent, which completes once.
 */
static void inl_reply_sent_xid(struct kunit *test, struct inl_call *call)
{
	struct rpc_xprt *xprt = inl_fx->xprt;
	struct rpc_rqst *req;

	spin_lock(&xprt->queue_lock);
	req = xprt_lookup_rqst(xprt, call->xid);
	if (req)
		xprt_pin_rqst(req);
	spin_unlock(&xprt->queue_lock);
	KUNIT_ASSERT_NOT_NULL(test, req);
	inl_reply(xprt, req);
	spin_lock(&xprt->queue_lock);
	xprt_unpin_rqst(req);
	spin_unlock(&xprt->queue_lock);
}

/* Wait for @call's send, then reply to it */
static void inl_reply_xid(struct kunit *test, struct inl_call *call)
{
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&call->sent, INL_WAIT), 0);
	inl_reply_sent_xid(test, call);
}

static int inl_send_request(struct rpc_rqst *req)
{
	struct inl_call *call = req->rq_task->tk_calldata;

	inl_record(&call->send);
	call->xid = req->rq_xid;
	req->rq_xmit_bytes_sent += req->rq_snd_buf.len;
	if (call->send_action == INL_SEND_REPLY)
		inl_reply(req->rq_xprt, req);
	complete(&call->sent);
	return 0;
}

static int inl_buf_alloc(struct rpc_task *task)
{
	struct rpc_rqst *rqst = task->tk_rqstp;
	char *buf = kmalloc(rqst->rq_callsize + rqst->rq_rcvsize,
			    rpc_task_gfp_mask());

	if (!buf)
		return -ENOMEM;
	rqst->rq_buffer = buf;
	rqst->rq_rbuffer = buf + rqst->rq_callsize;
	return 0;
}

static void inl_buf_free(struct rpc_task *task)
{
	kfree(task->tk_rqstp->rq_buffer);
}

/* Connecting completes when the test says so (inl_connect_now()). */
static void inl_connect(struct rpc_xprt *xprt, struct rpc_task *task)
{
	inl_fx->connect_called = true;
}

static void inl_connect_now(struct rpc_xprt *xprt)
{
	xprt_set_connected(xprt);
	xprt_clear_connecting(xprt);
	xprt_wake_pending_tasks(xprt, 0);
}

static void inl_close(struct rpc_xprt *xprt)
{
	xprt_disconnect_done(xprt);
}

static void inl_destroy(struct rpc_xprt *xprt)
{
	xprt_free(xprt);
	complete(&inl_destroyed);
}

static const struct rpc_xprt_ops inl_xprt_ops = {
	.reserve_xprt		= xprt_reserve_xprt,
	.release_xprt		= xprt_release_xprt,
	.alloc_slot		= xprt_alloc_slot,
	.free_slot		= xprt_free_slot,
	.connect		= inl_connect,
	.buf_alloc		= inl_buf_alloc,
	.buf_free		= inl_buf_free,
	.send_request		= inl_send_request,
	.wait_for_reply_request	= xprt_wait_for_reply_request_def,
	.close			= inl_close,
	.destroy		= inl_destroy,
};

static const struct rpc_timeout inl_timeout = {
	.to_initval	= 60 * HZ,
	.to_maxval	= 60 * HZ,
	.to_retries	= 2,
};

static struct xprt_class inl_xprt_class;

/* One slot: a second task waits for the first one's (slot-table row). */
static struct rpc_xprt *inl_xprt_setup(struct xprt_create *args)
{
	struct rpc_xprt *xprt = xprt_alloc(args->net, sizeof(*xprt), 1, 1);
	int i;

	if (!xprt)
		return ERR_PTR(-ENOMEM);
	xprt->xprt_class = &inl_xprt_class;
	xprt->ops = &inl_xprt_ops;
	xprt->timeout = &inl_timeout;
	xprt->max_payload = PAGE_SIZE;
	memcpy(&xprt->addr, args->dstaddr, args->addrlen);
	xprt->addrlen = args->addrlen;
	for (i = 0; i < RPC_DISPLAY_MAX; i++)
		xprt->address_strings[i] = "kunit";
	xprt_set_bound(xprt);
	xprt_set_connected(xprt);
	inl_fx->xprt = xprt;
	return xprt;
}

static struct xprt_class inl_xprt_class = {
	.list	= LIST_HEAD_INIT(inl_xprt_class.list),
	.ident	= INL_XPRT_IDENT,
	.setup	= inl_xprt_setup,
	.owner	= THIS_MODULE,
	.name	= "kunit-inline",
	.netid	= { "" },
};

static void inl_encode(struct rpc_rqst *req, struct xdr_stream *xdr,
		       const void *obj)
{
}

static int inl_decode(struct rpc_rqst *req, struct xdr_stream *xdr, void *obj)
{
	return 0;
}

static const struct rpc_procinfo inl_procs[] = {
	{ .p_proc = 1, .p_encode = inl_encode, .p_decode = inl_decode,
	  .p_replen = 1, .p_name = "KUNIT" },
};
static unsigned int inl_counts[ARRAY_SIZE(inl_procs)];
static const struct rpc_version inl_version = {
	.number = 1, .nrprocs = ARRAY_SIZE(inl_procs),
	.procs = inl_procs, .counts = inl_counts,
};
static const struct rpc_version *inl_versions[] = { [1] = &inl_version };
static const struct rpc_program inl_program;
static struct rpc_stat inl_stats = { .program = &inl_program };
static const struct rpc_program inl_program = {
	.name = "kunit-inline", .number = 0x20000997,
	.nrvers = ARRAY_SIZE(inl_versions), .version = inl_versions,
	.stats = &inl_stats,
};

static void inl_prepare(struct rpc_task *task, void *data)
{
	struct inl_call *call = data;

	inl_record(&call->prepare);
	switch (call->prepare_action) {
	case INL_PREPARE_EXIT:
		rpc_exit(task, -EIO);
		return;
	case INL_PREPARE_SIGNAL:
		rpc_signal_task(task);
		break;
	case INL_PREPARE_START:
		break;
	}
	rpc_call_start(task);
}

static void inl_done(struct rpc_task *task, void *data)
{
	inl_record(&((struct inl_call *)data)->done);
}

static void inl_release(void *data)
{
	struct inl_call *call = data;

	inl_record(&call->release);
	complete(&call->released);
}

static const struct rpc_call_ops inl_call_ops = {
	.rpc_call_prepare	= inl_prepare,
	.rpc_call_done		= inl_done,
	.rpc_release		= inl_release,
};

static struct rpc_clnt *inl_create(u32 nconnect)
{
	struct sockaddr_in sin = {
		.sin_family = AF_INET,
		.sin_port = htons(9),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	struct rpc_create_args args = {
		.net = &init_net,
		.protocol = INL_XPRT_IDENT,
		.address = (struct sockaddr *)&sin,
		.addrsize = sizeof(sin),
		.servername = "kunit-inline",
		.program = &inl_program,
		.version = 1,
		.authflavor = RPC_AUTH_NULL,
		.cred = current_cred(),
		.flags = RPC_CLNT_CREATE_NOPING | RPC_CLNT_CREATE_NONPRIVPORT |
			 RPC_CLNT_CREATE_NO_IDLE_TIMEOUT,
		.nconnect = nconnect,
	};

	return rpc_create(&args);
}

static int inl_init(struct kunit *test)
{
	struct rpc_clnt *clnt;

	inl_fx = kunit_kzalloc(test, sizeof(*inl_fx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, inl_fx);
	reinit_completion(&inl_destroyed);
	clnt = inl_create(0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(clnt));
	inl_fx->clnt = clnt;
	return 0;
}

static void inl_exit(struct kunit *test)
{
	if (!inl_fx || !inl_fx->clnt)
		return;
	rpc_shutdown_client(inl_fx->clnt);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&inl_destroyed,
							  INL_WAIT), 0);
	inl_fx = NULL;
}

static struct inl_call *inl_new_call(struct kunit *test)
{
	struct inl_call *call = kunit_kzalloc(test, sizeof(*call), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, call);
	init_completion(&call->sent);
	init_completion(&call->released);
	return call;
}

static void inl_setup(struct rpc_task_setup *setup, struct rpc_message *msg,
		      struct inl_call *call)
{
	*msg = (struct rpc_message){ .rpc_proc = &inl_procs[0] };
	*setup = (struct rpc_task_setup){
		.rpc_client = inl_fx->clnt,
		.rpc_message = msg,
		.callback_ops = &inl_call_ops,
		.callback_data = call,
		.workqueue = rpciod_workqueue,
		.flags = RPC_TASK_ASYNC,
	};
}

/*
 * Submit as an NFS site does: decide with the predicate, then run.  Returns
 * true if the test thread made no voluntary context switch in rpc_run_task().
 */
static bool inl_submit(struct kunit *test, struct inl_call *call,
		       enum rpc_inline_class class,
		       struct rw_semaphore *inval, struct rw_semaphore *mmap)
{
	struct rpc_task_setup setup;
	struct rpc_message msg;
	struct rpc_task *task;
	unsigned long nvcsw;

	inl_setup(&setup, &msg, call);
	if (__rpc_inline_ok(&setup, class, inval, mmap))
		setup.flags |= RPC_TASK_INLINE_OK;
	nvcsw = current->nvcsw;
	task = rpc_run_task(&setup);
	nvcsw = current->nvcsw - nvcsw;
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	rpc_put_task_async(task);
	return nvcsw == 0;
}

static void inl_wait_released(struct kunit *test, struct inl_call *call)
{
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&call->released,
							  INL_WAIT), 0);
}

static void inl_expect_here(struct kunit *test, const struct inl_where *w)
{
	KUNIT_EXPECT_PTR_EQ(test, w->task, current);
	KUNIT_EXPECT_FALSE(test, w->worker);
}

/* rpc_call_done (if it ran) and rpc_release ran on a workqueue worker. */
static void inl_expect_ended_on_worker(struct kunit *test,
				       const struct inl_call *call, bool done)
{
	if (done)
		KUNIT_EXPECT_TRUE(test, call->done.worker);
	KUNIT_EXPECT_TRUE(test, call->release.worker);
}

static void inl_skip_unless_preemptible(struct kunit *test)
{
	if (!IS_ENABLED(CONFIG_PREEMPT_COUNT))
		kunit_skip(test, "no task runs inline without CONFIG_PREEMPT_COUNT");
}

/* K1: page-cache writeback/commit context (B4/W1/C1) runs the leg inline. */
static void inl_k1_pagecache(struct kunit *test)
{
	struct rw_semaphore i_rwsem, inval, mmap;
	struct inl_call *call = inl_new_call(test);
	struct folio *folio;

	inl_skip_unless_preemptible(test);
	init_rwsem(&i_rwsem);
	init_rwsem(&inval);
	init_rwsem(&mmap);
	folio = folio_alloc(GFP_KERNEL, 0);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	down_write(&i_rwsem);
	folio_lock(folio);
	KUNIT_EXPECT_TRUE(test, inl_submit(test, call, RPC_INLINE_PAGECACHE,
					   &inval, &mmap));
	folio_unlock(folio);
	up_write(&i_rwsem);
	folio_put(folio);
	inl_expect_here(test, &call->prepare);
	inl_expect_here(test, &call->send);
	inl_reply_xid(test, call);
	inl_wait_released(test, call);
	inl_expect_ended_on_worker(test, call, true);
}

/* K1: O_DIRECT (overlay 72's row) runs inline whatever the page-cache locks. */
static void inl_k1_direct(struct kunit *test)
{
	struct rw_semaphore inval, mmap;
	struct inl_call *call = inl_new_call(test);

	inl_skip_unless_preemptible(test);
	init_rwsem(&inval);
	init_rwsem(&mmap);
	down_read(&inval);
	down_read(&mmap);
	KUNIT_EXPECT_TRUE(test, inl_submit(test, call, RPC_INLINE_DIRECT,
					   &inval, &mmap));
	up_read(&mmap);
	up_read(&inval);
	inl_expect_here(test, &call->prepare);
	inl_expect_here(test, &call->send);
	inl_reply_xid(test, call);
	inl_wait_released(test, call);
	inl_expect_ended_on_worker(test, call, true);
}

/*
 * K2.  Each row takes the decision inside its context, exactly as an NFS
 * site does; a refused task carries no RPC_TASK_INLINE_OK, and the N1 row
 * shows where such a task runs.
 */
struct inl_ctx {
	struct rpc_task_setup	setup;
	struct rpc_message	msg;
	struct rpc_clnt		clnt;
	struct rpc_auth		auth;
	struct rw_semaphore	inval, mmap;
	enum rpc_inline_class	class;
};

static struct inl_ctx *inl_new_ctx(struct kunit *test)
{
	struct inl_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->auth.au_flavor = RPC_AUTH_NULL;
	ctx->clnt.cl_auth = &ctx->auth;
	ctx->clnt.cl_xprtsec.policy = RPC_XPRTSEC_NONE;
	ctx->setup.rpc_client = &ctx->clnt;
	ctx->setup.flags = RPC_TASK_ASYNC;
	init_rwsem(&ctx->inval);
	init_rwsem(&ctx->mmap);
	ctx->class = RPC_INLINE_PAGECACHE;
	return ctx;
}

static bool inl_ctx_ok(struct inl_ctx *ctx)
{
	return __rpc_inline_ok(&ctx->setup, ctx->class, &ctx->inval, &ctx->mmap);
}

/* The stand-in context itself is admitted: every refusal below is its row's. */
static void inl_k2_control(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);

	inl_skip_unless_preemptible(test);
	KUNIT_EXPECT_TRUE(test, inl_ctx_ok(ctx));
	ctx->auth.au_flavor = RPC_AUTH_UNIX;
	KUNIT_EXPECT_TRUE(test, inl_ctx_ok(ctx));
}

/* B1-B3: the submitter holds the invalidate lock (fault, page-cache read). */
static void inl_k2_inval_own(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);

	down_read(&ctx->inval);
	KUNIT_EXPECT_FALSE(test, inl_ctx_ok(ctx));
	up_read(&ctx->inval);
}

struct inl_holder {
	struct rw_semaphore	*sem;
	struct completion	held, release, done;
};

static int inl_holder_fn(void *data)
{
	struct inl_holder *h = data;

	down_read(h->sem);
	complete(&h->held);
	wait_for_completion(&h->release);
	up_read(h->sem);
	complete(&h->done);
	return 0;
}

/* Another task holds it: a false positive, never a missed holder. */
static void inl_k2_inval_other(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);
	struct inl_holder h = { .sem = &ctx->inval };
	struct task_struct *t;

	init_completion(&h.held);
	init_completion(&h.release);
	init_completion(&h.done);
	t = kthread_run(inl_holder_fn, &h, "inl-holder");
	KUNIT_ASSERT_FALSE(test, IS_ERR(t));
	wait_for_completion(&h.held);
	KUNIT_EXPECT_FALSE(test, inl_ctx_ok(ctx));
	complete(&h.release);
	wait_for_completion(&h.done);
}

/* W6: mmap_lock held (mmap/munmap, VMA work). */
static void inl_k2_mmap(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);

	down_write(&ctx->mmap);
	KUNIT_EXPECT_FALSE(test, inl_ctx_ok(ctx));
	up_write(&ctx->mmap);
}

/* Readahead, W2, W5, release_folio, VMA-lock faults: an NFS NOFS scope. */
static void inl_k2_nofs(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);
	unsigned int flags = memalloc_nofs_save();

	KUNIT_EXPECT_FALSE(test, inl_ctx_ok(ctx));
	memalloc_nofs_restore(flags);
}

/* W4: reclaim. */
static void inl_k2_memalloc(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);
	unsigned int flags = memalloc_noreclaim_save();

	KUNIT_EXPECT_FALSE(test, inl_ctx_ok(ctx));
	memalloc_noreclaim_restore(flags);
}

static void inl_k2_rcu(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);
	bool ok;

	rcu_read_lock();
	ok = inl_ctx_ok(ctx);
	rcu_read_unlock();
	KUNIT_EXPECT_FALSE(test, ok);
}

static void inl_k2_preempt(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);
	bool ok;

	preempt_disable();
	ok = inl_ctx_ok(ctx);
	preempt_enable();
	KUNIT_EXPECT_FALSE(test, ok);
}

struct inl_work {
	struct work_struct	work;
	struct inl_ctx		*ctx;
	bool			ok;
};

static void inl_work_fn(struct work_struct *work)
{
	struct inl_work *w = container_of(work, struct inl_work, work);

	w->ok = inl_ctx_ok(w->ctx);
}

/* W3/N2: a work item (nfsiod, writeback worker, rpciod itself). */
static void inl_k2_work(struct kunit *test)
{
	struct inl_work w = { .ctx = inl_new_ctx(test), .ok = true };

	INIT_WORK_ONSTACK(&w.work, inl_work_fn);
	queue_work(system_wq, &w.work);
	flush_work(&w.work);
	destroy_work_on_stack(&w.work);
	KUNIT_EXPECT_FALSE(test, w.ok);
}

static void inl_k2_tls(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);

	ctx->clnt.cl_xprtsec.policy = RPC_XPRTSEC_TLS_ANON;
	KUNIT_EXPECT_FALSE(test, inl_ctx_ok(ctx));
}

static void inl_k2_gss(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);

	ctx->auth.au_flavor = RPC_AUTH_GSS;
	KUNIT_EXPECT_FALSE(test, inl_ctx_ok(ctx));
}

static void inl_k2_swapper(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);

	ctx->setup.flags |= RPC_TASK_SWAPPER;
	KUNIT_EXPECT_FALSE(test, inl_ctx_ok(ctx));
}

/*
 * N1 (design C (ii-a)): a NOWAIT submitter is admitted by the context
 * checks alone, with no transport (the stand-in client has none): the
 * TCP check is on the task's own tk_xprt, in rpc_init_task().  It skips
 * the lock checks, and the context checks still refuse it.
 */
static void inl_k2_nowait(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);

	inl_skip_unless_preemptible(test);
	ctx->class = RPC_INLINE_NOWAIT;
	down_read(&ctx->inval);
	KUNIT_EXPECT_TRUE(test, inl_ctx_ok(ctx));
	up_read(&ctx->inval);
	ctx->auth.au_flavor = RPC_AUTH_GSS;
	KUNIT_EXPECT_FALSE(test, inl_ctx_ok(ctx));
}

/* Recurse until less than RPC_INLINE_STACK_MIN is left, then decide. */
static noinline bool inl_ok_low_stack(struct inl_ctx *ctx)
{
	volatile char pad[256];
	unsigned long left = (unsigned long)__builtin_frame_address(0) -
			     (unsigned long)task_stack_page(current);
	bool ok;

	pad[0] = 1;
	if (left >= RPC_INLINE_STACK_MIN)
		ok = inl_ok_low_stack(ctx);
	else
		ok = inl_ctx_ok(ctx);
	pad[1] = ok;
	return pad[0] && pad[1];
}

static void inl_k2_low_stack(struct kunit *test)
{
	struct inl_ctx *ctx = inl_new_ctx(test);

	ctx->class = RPC_INLINE_DIRECT;
	KUNIT_EXPECT_FALSE(test, inl_ok_low_stack(ctx));
}

/* N1 and every refused row: no INLINE_OK -> the whole task runs on rpciod. */
static void inl_k2_unflagged_on_rpciod(struct kunit *test)
{
	struct rw_semaphore inval, mmap;
	struct inl_call *call = inl_new_call(test);

	init_rwsem(&inval);
	init_rwsem(&mmap);
	down_read(&inval);
	KUNIT_EXPECT_TRUE(test, inl_submit(test, call, RPC_INLINE_PAGECACHE,
					   &inval, &mmap));
	up_read(&inval);
	inl_reply_xid(test, call);
	inl_wait_released(test, call);
	KUNIT_EXPECT_TRUE(test, call->prepare.worker);
	KUNIT_EXPECT_TRUE(test, call->send.worker);
	inl_expect_ended_on_worker(test, call, true);
}

/* K3: an admitted leg that would block parks the task and returns. */
static void inl_expect_parked(struct kunit *test, struct inl_call *call,
			      bool quiet)
{
	KUNIT_EXPECT_TRUE(test, quiet);
	inl_expect_here(test, &call->prepare);
	KUNIT_EXPECT_FALSE(test, completion_done(&call->sent));
}

static void inl_expect_sent_later(struct kunit *test, struct inl_call *call)
{
	inl_reply_xid(test, call);
	inl_wait_released(test, call);
	KUNIT_EXPECT_TRUE(test, call->send.worker);
	inl_expect_ended_on_worker(test, call, true);
}

static void inl_k3_xprt_locked(struct kunit *test)
{
	struct rw_semaphore inval, mmap;
	struct rpc_xprt *xprt = inl_fx->xprt;
	struct inl_call *call = inl_new_call(test);
	bool quiet;

	inl_skip_unless_preemptible(test);
	init_rwsem(&inval);
	init_rwsem(&mmap);
	KUNIT_ASSERT_FALSE(test, test_and_set_bit(XPRT_LOCKED, &xprt->state));
	quiet = inl_submit(test, call, RPC_INLINE_PAGECACHE, &inval, &mmap);
	inl_expect_parked(test, call, quiet);
	spin_lock(&xprt->transport_lock);
	xprt_release_xprt(xprt, NULL);
	spin_unlock(&xprt->transport_lock);
	inl_expect_sent_later(test, call);
}

static void inl_k3_slots_full(struct kunit *test)
{
	struct rw_semaphore inval, mmap;
	struct inl_call *holder = inl_new_call(test);
	struct inl_call *call = inl_new_call(test);
	bool quiet;

	inl_skip_unless_preemptible(test);
	init_rwsem(&inval);
	init_rwsem(&mmap);
	/* The holder takes the only slot and waits for its reply. */
	inl_submit(test, holder, RPC_INLINE_PAGECACHE, &inval, &mmap);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&holder->sent,
							  INL_WAIT), 0);
	quiet = inl_submit(test, call, RPC_INLINE_PAGECACHE, &inval, &mmap);
	inl_expect_parked(test, call, quiet);
	/* The wait above consumed holder->sent; do not wait on it again */
	inl_reply_sent_xid(test, holder);
	inl_wait_released(test, holder);
	inl_expect_sent_later(test, call);
}

static void inl_k3_not_connected(struct kunit *test)
{
	struct rw_semaphore inval, mmap;
	struct rpc_xprt *xprt = inl_fx->xprt;
	struct inl_call *call = inl_new_call(test);
	bool quiet;

	inl_skip_unless_preemptible(test);
	init_rwsem(&inval);
	init_rwsem(&mmap);
	xprt_clear_connected(xprt);
	quiet = inl_submit(test, call, RPC_INLINE_PAGECACHE, &inval, &mmap);
	inl_expect_parked(test, call, quiet);
	KUNIT_EXPECT_TRUE(test, inl_fx->connect_called);
	inl_connect_now(xprt);
	inl_expect_sent_later(test, call);
}

/* K4: the leg ends before the task exits or decodes a reply. */
static void inl_k4_row(struct kunit *test, enum inl_prepare prepare,
		       enum inl_send send, bool swapper)
{
	struct rw_semaphore inval, mmap;
	struct rpc_xprt *xprt = inl_fx->xprt;
	struct inl_call *call = inl_new_call(test);

	inl_skip_unless_preemptible(test);
	init_rwsem(&inval);
	init_rwsem(&mmap);
	call->prepare_action = prepare;
	call->send_action = send;
	if (swapper)
		atomic_inc(&xprt->swapper);
	KUNIT_EXPECT_TRUE(test, inl_submit(test, call, RPC_INLINE_PAGECACHE,
					   &inval, &mmap));
	KUNIT_EXPECT_FALSE(test, current->flags & PF_MEMALLOC);
	if (swapper)
		atomic_dec(&xprt->swapper);
	inl_wait_released(test, call);
	inl_expect_here(test, &call->prepare);
	if (send == INL_SEND_REPLY) {
		inl_expect_here(test, &call->send);
		KUNIT_EXPECT_EQ(test, call->send.memalloc, swapper);
	} else {
		KUNIT_EXPECT_FALSE(test, completion_done(&call->sent));
	}
	inl_expect_ended_on_worker(test, call, true);
}

static void inl_k4_reply_in_send(struct kunit *test)
{
	inl_k4_row(test, INL_PREPARE_START, INL_SEND_REPLY, false);
}

static void inl_k4_prepare_exit(struct kunit *test)
{
	inl_k4_row(test, INL_PREPARE_EXIT, INL_SEND_KEEP, false);
}

static void inl_k4_prepare_signal(struct kunit *test)
{
	inl_k4_row(test, INL_PREPARE_SIGNAL, INL_SEND_KEEP, false);
}

/* xprt_prepare_transmit() sets PF_MEMALLOC; the hand-off must clear it. */
static void inl_k4_memalloc_cleared(struct kunit *test)
{
	inl_k4_row(test, INL_PREPARE_START, INL_SEND_REPLY, true);
}

/*
 * K11 (rpc_run_task): the stand-in transport is not TCP, so a task the
 * predicate admitted as NOWAIT loses RPC_TASK_INLINE_OK once its tk_xprt
 * is chosen and runs every step on rpciod.
 */
static void inl_k11_nontcp(struct kunit *test)
{
	struct inl_call *call = inl_new_call(test);
	struct rpc_task_setup setup;
	struct rpc_message msg;
	struct rpc_task *task;

	inl_skip_unless_preemptible(test);
	inl_setup(&setup, &msg, call);
	KUNIT_ASSERT_TRUE(test, rpc_inline_ok(&setup, RPC_INLINE_NOWAIT, NULL));
	setup.flags |= RPC_TASK_INLINE_OK;
	task = rpc_run_task(&setup);
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_EXPECT_FALSE(test, task->tk_flags & RPC_TASK_INLINE_OK);
	rpc_put_task_async(task);
	inl_reply_xid(test, call);
	inl_wait_released(test, call);
	KUNIT_EXPECT_TRUE_MSG(test, call->prepare.worker,
			      "a non-TCP NOWAIT task ran its leg inline");
	KUNIT_EXPECT_TRUE(test, call->send.worker);
	inl_expect_ended_on_worker(test, call, true);
}

/*
 * L3: a task is listed on its clnt shard from its bind (rpc_task_set_client())
 * to its release, with or without a request slot; one shard per CPU id up to
 * 256; iostats one shard per task shard on an nconnect > 1 clnt and its
 * clones, else at most RPC_CLNT_IOSTATS_SHARDS.
 */

/* Times @task is listed on its own shard of @clnt. */
static unsigned int inl_on_shard(struct rpc_clnt *clnt,
				 const struct rpc_task *task)
{
	struct rpc_task_shard *shard = &clnt->cl_task_shards[task->tk_shard];
	struct rpc_task *t;
	unsigned int n = 0;

	spin_lock(&shard->lock);
	list_for_each_entry(t, &shard->tasks, tk_task)
		n += t == task;
	spin_unlock(&shard->lock);
	return n;
}

/* Tasks listed on all shards of @clnt. */
static unsigned int inl_nr_listed(struct rpc_clnt *clnt)
{
	unsigned int i, n = 0;
	struct rpc_task *t;

	for (i = 0; i < clnt->cl_task_nshards; i++) {
		struct rpc_task_shard *shard = &clnt->cl_task_shards[i];

		spin_lock(&shard->lock);
		list_for_each_entry(t, &shard->tasks, tk_task)
			n++;
		spin_unlock(&shard->lock);
	}
	return n;
}

/* Run @call on the fixture clnt (@ops if set); the caller owns the task ref. */
static struct rpc_task *inl_run(struct kunit *test, struct inl_call *call,
				const struct rpc_call_ops *ops)
{
	struct rpc_task_setup setup;
	struct rpc_message msg;
	struct rpc_task *task;

	inl_setup(&setup, &msg, call);
	if (ops)
		setup.callback_ops = ops;
	task = rpc_run_task(&setup);
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	return task;
}

static void inl_wait_queued(struct kunit *test, struct rpc_task *task,
			    struct rpc_wait_queue *q)
{
	unsigned long end = jiffies + INL_WAIT;

	while (!RPC_IS_QUEUED(task) || READ_ONCE(task->tk_waitqueue) != q) {
		KUNIT_ASSERT_TRUE_MSG(test, time_before(jiffies, end),
				      "task not queued on %p", q);
		usleep_range(1000, 2000);
	}
}

/*
 * A holder takes the only slot and waits for its reply; a second task waits
 * on the backlog with no slot.  Returns the second task (caller's ref).
 */
static struct rpc_task *inl_backlogged(struct kunit *test,
				       struct inl_call *holder,
				       struct inl_call *call)
{
	struct rpc_xprt *xprt = inl_fx->xprt;
	struct rpc_task *task;

	rpc_put_task_async(inl_run(test, holder, NULL));
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&holder->sent,
							  INL_WAIT), 0);
	task = inl_run(test, call, NULL);
	inl_wait_queued(test, task, &xprt->backlog);
	KUNIT_EXPECT_TRUE(test, test_bit(XPRT_CONGESTED, &xprt->state));
	KUNIT_EXPECT_NULL(test, task->tk_rqstp);
	return task;
}

/* L3-1/2: a backlogged task is listed, printable, and killall releases it. */
static void inl_l3_backlog_killall(struct kunit *test)
{
	struct rpc_clnt *clnt = inl_fx->clnt;
	struct inl_call *holder = inl_new_call(test);
	struct inl_call *call = inl_new_call(test);
	struct rpc_task *task = inl_backlogged(test, holder, call);

	KUNIT_EXPECT_LT(test, task->tk_shard, clnt->cl_task_nshards);
	KUNIT_EXPECT_EQ(test, task->tk_pid & 0xff, task->tk_shard);
	KUNIT_EXPECT_EQ(test, inl_on_shard(clnt, task), 1);
	KUNIT_EXPECT_EQ(test, inl_nr_listed(clnt), 2);
#if IS_ENABLED(CONFIG_SUNRPC_DEBUG)
	rpc_show_tasks(&init_net);	/* walks a listed task with no rqst */
#endif
	rpc_killall_tasks(clnt);
	rpc_wait_for_completion_task(task);
	KUNIT_EXPECT_EQ(test, task->tk_status, -ERESTARTSYS);
	inl_wait_released(test, holder);
	KUNIT_EXPECT_EQ(test, inl_nr_listed(clnt), 0);
	rpc_put_task(task);
	inl_wait_released(test, call);
}

static bool inl_is_task(const struct rpc_task *task, const void *data)
{
	return task == data;
}

/* L3-5: rpc_cancel_tasks() (the sysfs shutdown shape) reaches the backlog. */
static void inl_l3_backlog_cancel(struct kunit *test)
{
	struct rpc_clnt *clnt = inl_fx->clnt;
	struct inl_call *holder = inl_new_call(test);
	struct inl_call *call = inl_new_call(test);
	struct rpc_task *task = inl_backlogged(test, holder, call);

	KUNIT_EXPECT_EQ(test, rpc_cancel_tasks(clnt, -ECONNABORTED,
					       inl_is_task, task), 1);
	rpc_wait_for_completion_task(task);
	KUNIT_EXPECT_EQ(test, task->tk_status, -ECONNABORTED);
	KUNIT_EXPECT_EQ(test, inl_nr_listed(clnt), 1);	/* the holder */
	rpc_put_task(task);
	inl_wait_released(test, call);
	inl_reply_sent_xid(test, holder);
	inl_wait_released(test, holder);
	KUNIT_EXPECT_EQ(test, inl_nr_listed(clnt), 0);
}

/* Samples, from rpc_call_done, how often the task is listed; restarts once. */
struct inl_sample {
	struct inl_call		call;	/* first: inl_release() takes it */
	unsigned int		restarts, dones;
	unsigned int		listed[2];
	int			status[2];
};

static void inl_sample_done(struct rpc_task *task, void *data)
{
	struct inl_sample *s = data;

	if (s->dones < ARRAY_SIZE(s->listed)) {
		s->listed[s->dones] = inl_on_shard(task->tk_client, task);
		s->status[s->dones] = task->tk_status;
	}
	if (s->dones++ < s->restarts)
		rpc_restart_call(task);
}

static const struct rpc_call_ops inl_sample_ops = {
	.rpc_call_prepare	= inl_prepare,
	.rpc_call_done		= inl_sample_done,
	.rpc_release		= inl_release,
};

static struct inl_sample *inl_new_sample(struct kunit *test,
					 unsigned int restarts)
{
	struct inl_sample *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, s);
	init_completion(&s->call.sent);
	init_completion(&s->call.released);
	s->call.send_action = INL_SEND_REPLY;
	s->restarts = restarts;
	return s;
}

/* L3-3: a task started after cl_shutdown fails -EIO in call_start. */
static void inl_l3_after_shutdown(struct kunit *test)
{
	struct rpc_clnt *clnt = inl_fx->clnt;
	struct inl_sample *s = inl_new_sample(test, 0);

	clnt->cl_shutdown = 1;
	rpc_put_task_async(inl_run(test, &s->call, &inl_sample_ops));
	inl_wait_released(test, &s->call);
	KUNIT_EXPECT_FALSE(test, completion_done(&s->call.sent));
	KUNIT_EXPECT_EQ(test, s->dones, 1);
	KUNIT_EXPECT_EQ(test, s->status[0], -EIO);
	KUNIT_EXPECT_EQ(test, s->listed[0], 1);
	KUNIT_EXPECT_EQ(test, inl_nr_listed(clnt), 0);
}

/* L3-6: a restarted task passes call_reserveresult() twice, listed once. */
static void inl_l3_restart(struct kunit *test)
{
	struct inl_sample *s = inl_new_sample(test, 1);

	rpc_put_task_async(inl_run(test, &s->call, &inl_sample_ops));
	inl_wait_released(test, &s->call);
	KUNIT_EXPECT_EQ(test, s->dones, 2);
	KUNIT_EXPECT_EQ(test, s->status[0], 0);
	KUNIT_EXPECT_EQ(test, s->status[1], 0);
	KUNIT_EXPECT_EQ(test, s->listed[0], 1);
	KUNIT_EXPECT_EQ(test, s->listed[1], 1);
	KUNIT_EXPECT_EQ(test, inl_nr_listed(inl_fx->clnt), 0);
}

static struct rpc_wait_queue inl_park_q;

static void inl_park_prepare(struct rpc_task *task, void *data)
{
	rpc_sleep_on(&inl_park_q, task, NULL);
}

static const struct rpc_call_ops inl_park_ops = {
	.rpc_call_prepare	= inl_park_prepare,
	.rpc_release		= inl_release,
};

/*
 * L3-4: rpc_shutdown_client() signals a task parked in its prepare step (no
 * slot, before call_start) and returns well inside its 1 s best-effort wait.
 */
static void inl_l3_shutdown_parked(struct kunit *test)
{
	struct rpc_clnt *clnt = inl_fx->clnt;
	struct inl_call *call = inl_new_call(test);
	struct rpc_task *task;
	unsigned long start;

	rpc_init_wait_queue(&inl_park_q, "kunit-park");
	task = inl_run(test, call, &inl_park_ops);
	inl_wait_queued(test, task, &inl_park_q);
	KUNIT_EXPECT_EQ(test, inl_on_shard(clnt, task), 1);
	start = jiffies;
	rpc_shutdown_client(clnt);
	KUNIT_EXPECT_LT(test, jiffies - start, (unsigned long)HZ);
	inl_fx->clnt = NULL;	/* shut down: inl_exit() has nothing to do */
	rpc_wait_for_completion_task(task);
	KUNIT_EXPECT_EQ(test, task->tk_status, -ERESTARTSYS);
	KUNIT_EXPECT_NULL(test, task->tk_client);
	rpc_put_task(task);
	inl_wait_released(test, call);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&inl_destroyed,
							  INL_WAIT), 0);
	rpc_destroy_wait_queue(&inl_park_q);
}

/* L3-7: the shard index stays in the low 8 bits of tk_pid across the wrap. */
static void inl_l3_pid(struct kunit *test)
{
	unsigned int seq, bad = 0;

	for (seq = 1; seq <= 600; seq++) {
		bad += (rpc_task_shard_pid(seq, 255) & 0xff) != 255;
		bad += (rpc_task_shard_pid(seq, 0) & 0xff) != 0;
	}
	KUNIT_EXPECT_EQ(test, bad, 0);
	KUNIT_EXPECT_EQ(test, rpc_task_shard_pid(1, 255), 0x1ff);
	KUNIT_EXPECT_EQ(test, rpc_task_shard_pid(255, 255), 0xffff);
	KUNIT_EXPECT_EQ(test, rpc_task_shard_pid(256, 255), 0xff);
	KUNIT_EXPECT_EQ(test, rpc_task_shard_pid(257, 3), 0x103);
}

static long inl_l3_one_op(void *data)
{
	struct inl_call *call = data;
	struct rpc_task_setup setup;
	struct rpc_message msg;
	struct rpc_task *task;

	inl_setup(&setup, &msg, call);
	task = rpc_run_task(&setup);
	if (IS_ERR(task))
		return PTR_ERR(task);
	rpc_put_task_async(task);
	return wait_for_completion_timeout(&call->released, INL_WAIT) ?
	       0 : -ETIMEDOUT;
}

/*
 * L3-8b: an nconnect > 1 clnt and its clone get one iostats shard per task
 * shard (logs the bytes per clnt), and its last entry is writable; a clone
 * of the fixture (nconnect 0) keeps the fixture's min(n, 16).
 */
static void inl_l3_iostats_nconnect(struct kunit *test)
{
	struct rpc_xprt *fx_xprt = inl_fx->xprt;
	struct rpc_iostats *last;
	struct rpc_clnt *mc, *clone;
	unsigned int i;

	mc = inl_create(2);		/* sets inl_fx->xprt to an mc xprt */
	inl_fx->xprt = fx_xprt;
	KUNIT_ASSERT_FALSE(test, IS_ERR(mc));
	KUNIT_EXPECT_EQ(test, mc->cl_iostats_nshards, mc->cl_task_nshards);
	kunit_info(test, "nconnect clnt iostats: %u shards, %zu B", mc->cl_iostats_nshards,
		   mc->cl_iostats_nshards * mc->cl_maxproc * sizeof(*mc->cl_metrics));
	/* KASAN: the array spans every shard */
	last = &mc->cl_metrics[mc->cl_iostats_nshards * mc->cl_maxproc - 1];
	spin_lock(&last->om_lock);
	last->om_ops++;
	spin_unlock(&last->om_lock);
	clone = rpc_clone_client(mc);
	if (!IS_ERR(clone)) {
		KUNIT_EXPECT_EQ(test, clone->cl_iostats_nshards, mc->cl_iostats_nshards);
		rpc_shutdown_client(clone);
	}
	KUNIT_EXPECT_FALSE(test, IS_ERR(clone));
	rpc_shutdown_client(mc);
	/* Both of mc's xprts, so none completes a later case's wait */
	for (i = 0; i < 2; i++)
		KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&inl_destroyed,
								  INL_WAIT), 0);

	clone = rpc_clone_client(inl_fx->clnt);
	KUNIT_ASSERT_FALSE(test, IS_ERR(clone));
	KUNIT_EXPECT_EQ(test, clone->cl_iostats_nshards,
			inl_fx->clnt->cl_iostats_nshards);
	rpc_shutdown_client(clone);
}

/*
 * L3-8: one task shard per CPU id up to 256, iostats at most 16 shards on an
 * nconnect <= 1 clnt; with more than 16 task shards, ops completed on every
 * CPU sum to the ops issued.
 */
static void inl_l3_nshards(struct kunit *test)
{
	struct rpc_clnt *clnt = inl_fx->clnt;
	unsigned int n = min_t(unsigned int, roundup_pow_of_two(nr_cpu_ids),
			       RPC_CLNT_MAX_TASK_SHARDS);
	unsigned int i, cpu, ops = 0;
	u64 sum = 0;

	KUNIT_EXPECT_EQ(test, RPC_CLNT_MAX_TASK_SHARDS, 256);
	KUNIT_EXPECT_EQ(test, clnt->cl_task_nshards, n);
	KUNIT_EXPECT_EQ(test, clnt->cl_iostats_nshards, min(n, 16U));
	/* Not kunit_skip(): it would overwrite a failed expectation above. */
	if (n <= RPC_CLNT_IOSTATS_SHARDS || !clnt->cl_metrics) {
		kunit_info(test, "%u task shards: iostats sum not exercised", n);
		return;
	}
	for_each_online_cpu(cpu) {
		struct inl_call *call = inl_new_call(test);

		call->send_action = INL_SEND_REPLY;
		KUNIT_ASSERT_EQ(test, work_on_cpu(cpu, inl_l3_one_op, call), 0);
		ops++;
	}
	for (i = 0; i < clnt->cl_iostats_nshards; i++)
		sum += clnt->cl_metrics[i * clnt->cl_maxproc].om_ops;
	KUNIT_EXPECT_EQ(test, sum, ops);
}

static long inl_l3_shard_of(void *data)
{
	return rpc_clnt_shard_id(data);
}

/*
 * L3-10: with cl_task_nshards >= nr_cpu_ids, each CPU binds the shard of its
 * own id, so no two CPUs share a shard.  Runs on every online CPU; above 256
 * CPU ids the count is capped and the map is not one-to-one.
 */
static void inl_l3_cpu_map(struct kunit *test)
{
	struct rpc_clnt *clnt = inl_fx->clnt;
	unsigned int cpu;

	if (clnt->cl_task_nshards < nr_cpu_ids) {
		kunit_info(test, "%u task shards < %u CPU ids: map not checked",
			   clnt->cl_task_nshards, nr_cpu_ids);
		return;
	}
	for_each_online_cpu(cpu)
		KUNIT_EXPECT_EQ(test, work_on_cpu(cpu, inl_l3_shard_of, clnt),
				(long)cpu);
	kunit_info(test, "%u CPU ids, %u online, %u task shards", nr_cpu_ids,
		   num_online_cpus(), clnt->cl_task_nshards);
}

/* L3-9: one RPC takes its shard lock twice, at bind and at unlink. */
#if IS_ENABLED(CONFIG_KPROBES) && IS_ENABLED(CONFIG_HAVE_FUNCTION_ARG_ACCESS_API)
static atomic_t inl_shard_locks;

static int inl_shard_lock_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct inl_fixture *fx = READ_ONCE(inl_fx);
	unsigned long lock = regs_get_kernel_argument(regs, 0);
	unsigned long base;

	if (!fx || !fx->clnt)
		return 0;
	base = (unsigned long)fx->clnt->cl_task_shards;
	if (lock >= base && lock < base + fx->clnt->cl_task_nshards *
				   sizeof(struct rpc_task_shard))
		atomic_inc(&inl_shard_locks);
	return 0;
}

static struct kprobe inl_shard_lock_probe = {
	.symbol_name	= "_raw_spin_lock",
	.pre_handler	= inl_shard_lock_pre,
};

static void inl_unregister_shard_probe(void *unused)
{
	unregister_kprobe(&inl_shard_lock_probe);
}

static void inl_l3_two_shard_locks(struct kunit *test)
{
	struct inl_call *call = inl_new_call(test);

	atomic_set(&inl_shard_locks, 0);
	KUNIT_ASSERT_EQ_MSG(test, register_kprobe(&inl_shard_lock_probe), 0,
			    "kprobe _raw_spin_lock");
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
				inl_unregister_shard_probe, NULL), 0);
	call->send_action = INL_SEND_REPLY;
	rpc_put_task_async(inl_run(test, call, NULL));
	inl_wait_released(test, call);
	kunit_release_action(test, inl_unregister_shard_probe, NULL);
	KUNIT_EXPECT_EQ_MSG(test, atomic_read(&inl_shard_locks), 2,
			    "shard lock takes in one RPC (0: spin_lock() inlined?)");
}
#else
static void inl_l3_two_shard_locks(struct kunit *test)
{
	kunit_skip(test, "needs CONFIG_KPROBES and regs_get_kernel_argument()");
}
#endif

static int inl_suite_init(struct kunit_suite *suite)
{
	return xprt_register_transport(&inl_xprt_class);
}

static void inl_suite_exit(struct kunit_suite *suite)
{
	xprt_unregister_transport(&inl_xprt_class);
}

static struct kunit_case inl_cases[] = {
	KUNIT_CASE(inl_k1_pagecache),
	KUNIT_CASE(inl_k1_direct),
	KUNIT_CASE(inl_k2_control),
	KUNIT_CASE(inl_k2_inval_own),
	KUNIT_CASE(inl_k2_inval_other),
	KUNIT_CASE(inl_k2_mmap),
	KUNIT_CASE(inl_k2_nofs),
	KUNIT_CASE(inl_k2_memalloc),
	KUNIT_CASE(inl_k2_rcu),
	KUNIT_CASE(inl_k2_preempt),
	KUNIT_CASE(inl_k2_work),
	KUNIT_CASE(inl_k2_tls),
	KUNIT_CASE(inl_k2_gss),
	KUNIT_CASE(inl_k2_swapper),
	KUNIT_CASE(inl_k2_nowait),
	KUNIT_CASE(inl_k2_low_stack),
	KUNIT_CASE(inl_k2_unflagged_on_rpciod),
	KUNIT_CASE(inl_k3_xprt_locked),
	KUNIT_CASE(inl_k3_slots_full),
	KUNIT_CASE(inl_k3_not_connected),
	KUNIT_CASE(inl_k4_reply_in_send),
	KUNIT_CASE(inl_k4_prepare_exit),
	KUNIT_CASE(inl_k4_prepare_signal),
	KUNIT_CASE(inl_k4_memalloc_cleared),
	KUNIT_CASE(inl_k11_nontcp),
	KUNIT_CASE(inl_l3_backlog_killall),
	KUNIT_CASE(inl_l3_backlog_cancel),
	KUNIT_CASE(inl_l3_after_shutdown),
	KUNIT_CASE(inl_l3_restart),
	KUNIT_CASE(inl_l3_shutdown_parked),
	KUNIT_CASE(inl_l3_pid),
	KUNIT_CASE(inl_l3_nshards),
	KUNIT_CASE(inl_l3_iostats_nconnect),
	KUNIT_CASE(inl_l3_two_shard_locks),
	KUNIT_CASE(inl_l3_cpu_map),
	{}
};

static struct kunit_suite inl_suite = {
	.name = "sunrpc_inline_first_leg",
	.suite_init = inl_suite_init,
	.suite_exit = inl_suite_exit,
	.init = inl_init,
	.exit = inl_exit,
	.test_cases = inl_cases,
};

kunit_test_suite(inl_suite);

/*
 * xs_read_xdr_buf(): a READ-shaped reply lands in the head and the pages
 * with one recvmsg when the caller allows it, and every resume point
 * still lands each byte where the split reads put it.  The socket is
 * real, its recvmsg is a stub that serves a byte stream up to a limit
 * the case moves, so the cases see each recvmsg call.
 */
struct xr_ctx {
	struct socket *sock;
	const struct proto_ops *real;
	struct proto_ops ops;
	u8 *stream;
	size_t avail;
	size_t pos;
	size_t eor;		/* record end: MSG_EOR there, nothing past */
	unsigned int calls;
};

static struct xr_ctx *xr_cur;

static int xr_recvmsg(struct socket *sock, struct msghdr *msg, size_t size,
		      int flags)
{
	struct xr_ctx *c = xr_cur;
	size_t n = min3(size, c->avail - c->pos, c->eor - c->pos);

	c->calls++;
	if (!n)
		return -EAGAIN;
	if (copy_to_iter(c->stream + c->pos, n, &msg->msg_iter) != n)
		return -EFAULT;
	c->pos += n;
	if (c->pos == c->eor)
		msg->msg_flags |= MSG_EOR;
	return n;
}

static void xr_restore(void *data)
{
	struct xr_ctx *c = data;

	c->sock->ops = c->real;
}

static struct xr_ctx *xr_new(struct kunit *test, size_t len)
{
	struct xr_ctx *c;
	size_t i;

	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	c->stream = kunit_kmalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c->stream);
	for (i = 0; i < len; i++)
		c->stream[i] = (u8)(i * 7 + (i >> 8) + 1);
	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
					       IPPROTO_TCP, &c->sock), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xk_sock_release,
							c->sock), 0);
	c->real = c->sock->ops;
	c->ops = *c->real;
	c->ops.recvmsg = xr_recvmsg;
	c->sock->ops = &c->ops;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xr_restore, c), 0);
	xr_cur = c;
	return c;
}

struct xr_shape {
	size_t hlen;		/* head kvec length */
	size_t hoff;		/* head start in its allocation */
	size_t page_base;
	size_t page_len;
	size_t tlen;		/* tail kvec length */
	bool sparse;		/* XDRBUF_SPARSE_PAGES, pages left NULL */
};

static void xr_free_bvec(void *buf)
{
	xdr_free_bvec_head(buf);
}

/* Sparse pages are filled in by the read: look them up at free time */
static void xr_put_pages(void *data)
{
	struct xdr_buf *buf = data;
	size_t i, n = xdr_buf_pagecount(buf);

	for (i = 0; i < n; i++)
		if (buf->pages[i])
			__free_page(buf->pages[i]);
}

static struct xdr_buf *xr_buf(struct kunit *test, const struct xr_shape *s)
{
	size_t n = (s->page_base + s->page_len + PAGE_SIZE - 1) >> PAGE_SHIFT;
	struct xdr_buf *buf;
	u8 *head, *tail;
	size_t i;

	buf = kunit_kzalloc(test, sizeof(*buf), GFP_KERNEL);
	head = kunit_kzalloc(test, s->hoff + s->hlen, GFP_KERNEL);
	tail = kunit_kzalloc(test, s->tlen + 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_NOT_NULL(test, head);
	KUNIT_ASSERT_NOT_NULL(test, tail);
	xdr_buf_init(buf, head + s->hoff, s->hlen);
	buf->tail[0].iov_base = tail;
	buf->tail[0].iov_len = s->tlen;
	buf->page_base = s->page_base;
	buf->page_len = s->page_len;
	buf->buflen = s->hlen + s->page_len + s->tlen;
	buf->pages = kunit_kcalloc(test, n + 1, sizeof(*buf->pages),
				   GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf->pages);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xr_put_pages,
							buf), 0);
	if (s->sparse)
		buf->flags |= XDRBUF_SPARSE_PAGES;
	for (i = 0; i < n && !s->sparse; i++) {
		buf->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		KUNIT_ASSERT_NOT_NULL(test, buf->pages[i]);
	}
	KUNIT_ASSERT_EQ(test, xdr_alloc_bvec_head(buf, GFP_KERNEL), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, xr_free_bvec,
							buf), 0);
	return buf;
}

/* Each byte of the stream where the split reads put it */
static void xr_expect(struct kunit *test, struct xr_ctx *c,
		      const struct xdr_buf *buf, size_t count)
{
	size_t h = min(count, buf->head[0].iov_len);
	size_t p = min(count - h, (size_t)buf->page_len);
	size_t t = min(count - h - p, buf->tail[0].iov_len);
	size_t i, off;

	KUNIT_EXPECT_MEMEQ(test, buf->head[0].iov_base, c->stream, h);
	for (i = 0; i < p; i++) {
		off = buf->page_base + i;
		if (!buf->pages[off >> PAGE_SHIFT]) {
			KUNIT_FAIL(test, "page %zu missing", off >> PAGE_SHIFT);
			return;
		}
		if (((u8 *)page_address(buf->pages[off >> PAGE_SHIFT]))
			    [off & ~PAGE_MASK] != c->stream[h + i]) {
			KUNIT_FAIL(test, "page byte %zu differs", i);
			return;
		}
	}
	KUNIT_EXPECT_MEMEQ(test, buf->tail[0].iov_base, c->stream + h + p, t);
}

/*
 * Serve @count bytes, @ncut of them first stopping at @cuts[], and read
 * the way xs_read_stream_request() does: resume at *@copied, the bytes
 * copied so far, until the stream runs dry.  Returns the last return
 * value.
 */
static ssize_t xr_run(struct kunit *test, struct xr_ctx *c,
		      struct xdr_buf *buf, size_t count, const size_t *cuts,
		      unsigned int ncut, bool combine, size_t *copied)
{
	ssize_t ret = 0;
	unsigned int i;
	size_t read;

	for (i = 0; i <= ncut; i++) {
		c->avail = i < ncut ? cuts[i] : count;
		while (*copied < count) {
			struct msghdr msg = {};

			ret = xs_read_xdr_buf(c->sock, &msg, MSG_DONTWAIT, buf,
					      count, *copied, &read, combine);
			*copied += read;
			if (ret <= 0 || msg.msg_flags & (MSG_EOR | MSG_TRUNC))
				break;
		}
		if (ret < 0 && ret != -EAGAIN)
			break;
	}
	return ret;
}

struct xr_row {
	const char *name;
	struct xr_shape shape;
	long extra;		/* count - (hlen + page_len + tlen) */
	unsigned int ncut;
	size_t cuts[2];		/* relative to hlen when cut_rel */
	bool cut_rel;
	unsigned int calls_split;	/* recvmsg calls, split reads */
	unsigned int calls_combined;	/* recvmsg calls, combined read */
	int ret;		/* 0: any positive return */
	size_t frag;		/* a first record fragment of this length */
	size_t eor;		/* record end when before the count */
};

#define XR_H	124	/* a READ reply's RPC and NFS header words */
#define XR_P	(2 * PAGE_SIZE)

static const struct xr_row xr_rows[] = {
	{ "whole", { XR_H, 0, 0, XR_P, 0 }, 0, 0, {}, false, 2, 1, 0 },
	{ "cut in head", { XR_H, 0, 0, XR_P, 0 }, 0, 1, { 40 }, false,
	  4, 3, 0 },
	{ "cut at head end", { XR_H, 0, 0, XR_P, 0 }, 0, 1, { 0 }, true,
	  3, 3, 0 },
	{ "cut mid page", { XR_H, 0, 0, XR_P, 0 }, 0, 1, { 100 }, true,
	  4, 3, 0 },
	{ "cut at page end", { XR_H, 0, 0, XR_P, 0 }, 0, 1, { PAGE_SIZE },
	  true, 4, 3, 0 },
	{ "cut one short", { XR_H, 0, 0, XR_P, 0 }, 0, 1, { XR_P - 1 },
	  true, 4, 3, 0 },
	{ "two cuts", { XR_H, 0, 0, XR_P, 0 }, 0, 2, { 10, PAGE_SIZE + 3 },
	  true, 6, 5, 0 },
	/* An error reply: the record ends inside the head */
	{ "shorter than head", { XR_H, 0, 0, XR_P, 0 },
	  -(long)(XR_P + 8), 0, {}, false, 1, 1, 0 },
	/* EOF: the record ends inside the pages */
	{ "ends in pages", { XR_H, 0, 0, XR_P, 0 }, -(long)(PAGE_SIZE + 9),
	  0, {}, false, 2, 1, 0 },
	/* A 3-byte XDR pad after unaligned page data goes to the tail */
	{ "into tail", { XR_H, 0, 0, PAGE_SIZE + 1001, 3 }, 0, 0, {}, false,
	  3, 2, 0 },
	/* More than the buffer holds: -EMSGSIZE with every slot full */
	{ "larger than buf", { XR_H, 0, 0, XR_P, 4 }, 50, 0, {}, false,
	  3, 2, -EMSGSIZE },
	/* page_base != 0 (O_DIRECT unaligned) keeps the split reads */
	{ "page_base", { XR_H, 0, 100, XR_P, 0 }, 0, 0, {}, false, 2, 2, 0 },
	{ "sparse pages", { XR_H, 0, 0, XR_P, 0, true }, 0, 1, { 7 }, true,
	  4, 3, 0 },
	/* A resume cut in the tail: split reads serve it */
	{ "cut in tail", { XR_H, 0, 0, PAGE_SIZE + 1001, 3 }, 0, 1,
	  { PAGE_SIZE + 1002 }, true, 5, 4, 0 },
	/* The first fragment ends inside the head, the second has the rest */
	{ "two fragments", { XR_H, 0, 0, XR_P, 0 }, 0, 0, {}, false, 3, 2, 0,
	  40 },
	/* MSG_EOR as head and pages fill: no tail read */
	{ "eor before tail", { XR_H, 0, 0, PAGE_SIZE + 1001, 3 }, 0, 0, {},
	  false, 2, 1, 0, 0, XR_H + PAGE_SIZE + 1001 },
	/* A head that spans two pages of its kmalloc allocation */
	{ "head spans pages", { PAGE_SIZE + 512, 100, 0, XR_P, 0 }, 0, 0, {},
	  false, 2, 1, 0 },
};

static void xr_desc(const struct xr_row *r, char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "%s", r->name);
}

KUNIT_ARRAY_PARAM(xr, xr_rows, xr_desc);

static void xr_case(struct kunit *test, const struct xr_row *r, bool combine)
{
	const struct xr_shape *s = &r->shape;
	size_t count = s->hlen + s->page_len + s->tlen + r->extra;
	size_t cuts[ARRAY_SIZE(r->cuts)], copied;
	struct xdr_buf *buf;
	struct xr_ctx *c;
	unsigned int i;
	ssize_t ret;

	for (i = 0; i < r->ncut; i++)
		cuts[i] = r->cuts[i] + (r->cut_rel ? s->hlen : 0);
	c = xr_new(test, count);
	c->eor = r->eor ?: count;
	buf = xr_buf(test, s);
	copied = 0;
	if (r->frag)
		xr_run(test, c, buf, r->frag, NULL, 0, combine, &copied);
	ret = xr_run(test, c, buf, count, cuts, r->ncut, combine, &copied);
	if (r->ret)
		KUNIT_EXPECT_EQ(test, ret, (ssize_t)r->ret);
	else
		KUNIT_EXPECT_GT(test, ret, (ssize_t)0);
	KUNIT_EXPECT_EQ(test, copied,
			min(c->eor, s->hlen + s->page_len + s->tlen));
	KUNIT_EXPECT_EQ(test, c->calls,
			combine ? r->calls_combined : r->calls_split);
	xr_expect(test, c, buf, c->eor);
}

static void xr_combined(struct kunit *test)
{
	xr_case(test, test->param_value, true);
}

/* What a TLS transport and the backchannel get: the split reads */
static void xr_split(struct kunit *test)
{
	xr_case(test, test->param_value, false);
}

static struct kunit_case xr_cases[] = {
	KUNIT_CASE_PARAM(xr_combined, xr_gen_params),
	KUNIT_CASE_PARAM(xr_split, xr_gen_params),
	{}
};

static struct kunit_suite xr_suite = {
	.name		= "sunrpc_xprt_tcp_recv",
	.test_cases	= xr_cases,
};

kunit_test_suite(xr_suite);

MODULE_DESCRIPTION("KUnit tests for the SUNRPC client transmit path");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
