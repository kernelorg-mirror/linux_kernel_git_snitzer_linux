// SPDX-License-Identifier: GPL-2.0-only
/*
 * linux/net/sunrpc/svc_xprt.c
 *
 * Author: Tom Tucker <tom@opengridcomputing.com>
 */

#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/clock.h>
#include <kunit/static_stub.h>
#include <kunit/visibility.h>
#include <linux/errno.h>
#include <linux/freezer.h>
#include <linux/jump_label.h>
#include <linux/hash.h>
#include <linux/slab.h>
#include <linux/prefetch.h>
#include <linux/sizes.h>
#include <net/sock.h>
#include <net/tcp.h>
#include <linux/sunrpc/addr.h>
#include <linux/sunrpc/stats.h>
#include <linux/sunrpc/svc_xprt.h>
#include <linux/sunrpc/svcsock.h>
#include <linux/sunrpc/xprt.h>
#include <linux/sunrpc/bc_xprt.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/highmem.h>
#include <trace/events/sunrpc.h>
#include <kunit/visibility.h>
#include <linux/seq_file.h>
#include <linux/memcontrol.h>
#include <linux/shrinker.h>
#include <linux/irq.h>
#include <linux/rtnetlink.h>
#include <linux/topology.h>
#include <net/net_namespace.h>
#include <net/netdev_lock.h>
#include <net/netdev_rx_queue.h>

#include "sunrpc.h"
#include "svc_reply_recycle.h"

#define RPCDBG_FACILITY	RPCDBG_SVCXPRT

static unsigned int svc_rpc_per_connection_limit __read_mostly;
module_param(svc_rpc_per_connection_limit, uint, 0644);


static struct svc_deferred_req *svc_deferred_dequeue(struct svc_xprt *xprt);
static int svc_deferred_recv(struct svc_rqst *rqstp);
static struct cache_deferred_req *svc_defer(struct cache_req *req);
static void svc_age_temp_xprts(struct timer_list *t);
static void svc_delete_xprt(struct svc_xprt *xprt);
static void svc_xprt_enqueue_thread(struct svc_xprt *xprt);
static bool svc_rtc_divert(struct svc_xprt *xprt);
static void svc_reply_tx_attach(struct svc_rtc_conn *conn, gfp_t gfp);
static void svc_reply_tx_detach(struct svc_rtc_conn *conn);
#if !IS_ENABLED(CONFIG_KUNIT)
static int svc_rtc_xprt_attach(struct svc_xprt *xprt, gfp_t gfp);
static void svc_rtc_xprt_stop(struct svc_xprt *xprt);
static void svc_rtc_xprt_detach(struct svc_xprt *xprt);
static int svc_rtc_serv_prepare(struct svc_serv *serv);
#endif

/* apparently the "standard" is that clients close
 * idle connections after 5 minutes, servers after
 * 6 minutes
 *   http://nfsv4bat.org/Documents/ConnectAThon/1996/nfstcp.pdf
 */
static int svc_conn_age_period = 6*60;

/* List of registered transport classes */
static DEFINE_SPINLOCK(svc_xprt_class_lock);
static LIST_HEAD(svc_xprt_class_list);

/* SMP locking strategy:
 *
 *	svc_serv->sv_lock protects sv_tempsocks, sv_permsocks, sv_tmpcnt.
 *	when both need to be taken (rare), svc_serv->sv_lock is first.
 *	The "service mutex" protects svc_serv->sv_nrthread.
 *	svc_sock->sk_lock protects the svc_sock->sk_deferred list
 *             and the ->sk_info_authunix cache.
 *
 *	The XPT_BUSY bit in xprt->xpt_flags prevents a transport being
 *	enqueued multiply. During normal transport processing this bit
 *	is set by svc_xprt_enqueue and cleared by svc_xprt_received.
 *	Providers should not manipulate this bit directly.
 *
 *	Some flags can be set to certain values at any time
 *	providing that certain rules are followed:
 *
 *	XPT_CONN, XPT_DATA:
 *		- Can be set or cleared at any time.
 *		- After a set, svc_xprt_enqueue must be called to enqueue
 *		  the transport for processing.
 *		- After clearing XPT_CONN, the transport must be
 *		  accepted. If this succeeds, the bit must be set again.
 *		- xpo_recvfrom decides when XPT_DATA is cleared; see
 *		  svc_xprt_received.
 *	XPT_CLOSE:
 *		- Can set at any time. It is never cleared.
 *      XPT_DEAD:
 *		- Can only be set while XPT_BUSY is held which ensures
 *		  that no other thread will be using the transport or will
 *		  try to set XPT_DEAD.
 */

/**
 * svc_reg_xprt_class - Register a server-side RPC transport class
 * @xcl: New transport class to be registered
 *
 * Returns zero on success; otherwise a negative errno is returned.
 */
int svc_reg_xprt_class(struct svc_xprt_class *xcl)
{
	struct svc_xprt_class *cl;
	int res = -EEXIST;

	INIT_LIST_HEAD(&xcl->xcl_list);
	spin_lock(&svc_xprt_class_lock);
	/* Make sure there isn't already a class with the same name */
	list_for_each_entry(cl, &svc_xprt_class_list, xcl_list) {
		if (strcmp(xcl->xcl_name, cl->xcl_name) == 0)
			goto out;
	}
	list_add_tail(&xcl->xcl_list, &svc_xprt_class_list);
	res = 0;
out:
	spin_unlock(&svc_xprt_class_lock);
	return res;
}
EXPORT_SYMBOL_GPL(svc_reg_xprt_class);

/**
 * svc_unreg_xprt_class - Unregister a server-side RPC transport class
 * @xcl: Transport class to be unregistered
 *
 */
void svc_unreg_xprt_class(struct svc_xprt_class *xcl)
{
	spin_lock(&svc_xprt_class_lock);
	list_del_init(&xcl->xcl_list);
	spin_unlock(&svc_xprt_class_lock);
}
EXPORT_SYMBOL_GPL(svc_unreg_xprt_class);

/**
 * svc_print_xprts - Format the transport list for printing
 * @buf: target buffer for formatted address
 * @maxlen: length of target buffer
 *
 * Fills in @buf with a string containing a list of transport names, each name
 * terminated with '\n'. If the buffer is too small, some entries may be
 * missing, but it is guaranteed that all lines in the output buffer are
 * complete.
 *
 * Returns positive length of the filled-in string.
 */
int svc_print_xprts(char *buf, int maxlen)
{
	struct svc_xprt_class *xcl;
	char tmpstr[80];
	int len = 0;
	buf[0] = '\0';

	spin_lock(&svc_xprt_class_lock);
	list_for_each_entry(xcl, &svc_xprt_class_list, xcl_list) {
		int slen;

		slen = snprintf(tmpstr, sizeof(tmpstr), "%s %d\n",
				xcl->xcl_name, xcl->xcl_max_payload);
		if (slen >= sizeof(tmpstr) || len + slen >= maxlen)
			break;
		len += slen;
		strcat(buf, tmpstr);
	}
	spin_unlock(&svc_xprt_class_lock);

	return len;
}

/**
 * svc_xprt_deferred_close - Close a transport
 * @xprt: transport instance
 *
 * Used in contexts that need to defer the work of shutting down
 * the transport to an nfsd thread.
 */
void svc_xprt_deferred_close(struct svc_xprt *xprt)
{
	trace_svc_xprt_close(xprt);
	if (!test_and_set_bit(XPT_CLOSE, &xprt->xpt_flags))
		svc_xprt_enqueue(xprt);
}
EXPORT_SYMBOL_GPL(svc_xprt_deferred_close);

static void svc_xprt_free(struct kref *kref)
{
	struct svc_xprt *xprt =
		container_of(kref, struct svc_xprt, xpt_ref);
	struct module *owner = xprt->xpt_class->xcl_owner;

	trace_svc_xprt_free(xprt);
	if (test_bit(XPT_CACHE_AUTH, &xprt->xpt_flags))
		svcauth_unix_info_release(xprt);
	put_cred(xprt->xpt_cred);
	put_net_track(xprt->xpt_net, &xprt->ns_tracker);
	/* See comment on corresponding get in xs_setup_bc_tcp(): */
	if (xprt->xpt_bc_xprt)
		xprt_put(xprt->xpt_bc_xprt);
	if (xprt->xpt_bc_xps)
		xprt_switch_put(xprt->xpt_bc_xps);
	svc_rtc_xprt_detach(xprt);
	xprt->xpt_ops->xpo_free(xprt);
	module_put(owner);
}

void svc_xprt_put(struct svc_xprt *xprt)
{
	kref_put(&xprt->xpt_ref, svc_xprt_free);
}
EXPORT_SYMBOL_GPL(svc_xprt_put);

/*
 * Called by transport drivers to initialize the transport independent
 * portion of the transport instance.
 */
void svc_xprt_init(struct net *net, struct svc_xprt_class *xcl,
		   struct svc_xprt *xprt, struct svc_serv *serv)
{
	memset(xprt, 0, sizeof(*xprt));
	xprt->xpt_home_cpu = -1;
	xprt->xpt_class = xcl;
	xprt->xpt_ops = xcl->xcl_ops;
	kref_init(&xprt->xpt_ref);
	xprt->xpt_server = serv;
	INIT_LIST_HEAD(&xprt->xpt_list);
	INIT_LIST_HEAD(&xprt->xpt_deferred);
	INIT_LIST_HEAD(&xprt->xpt_users);
	mutex_init(&xprt->xpt_mutex);
	spin_lock_init(&xprt->xpt_lock);
	set_bit(XPT_BUSY, &xprt->xpt_flags);
	xprt->xpt_net = get_net_track(net, &xprt->ns_tracker, GFP_ATOMIC);
	strcpy(xprt->xpt_remotebuf, "uninitialized");
}
EXPORT_SYMBOL_GPL(svc_xprt_init);

/**
 * svc_xprt_received - start next receiver thread
 * @xprt: controlling transport
 *
 * The caller must hold the XPT_BUSY bit and must
 * not thereafter touch transport data.
 *
 * Note: xpo_recvfrom decides when to clear XPT_DATA. A transport may
 * leave the bit set until a read attempt finds no (or insufficient)
 * data, or clear it as soon as it consumes the last queued receive.
 */
void svc_xprt_received(struct svc_xprt *xprt)
{
	if (!test_bit(XPT_BUSY, &xprt->xpt_flags)) {
		WARN_ONCE(1, "xprt=0x%p already busy!", xprt);
		return;
	}

	/* As soon as we clear busy, the xprt could be closed and
	 * 'put', so we need a reference to call svc_xprt_enqueue with:
	 */
	svc_xprt_get(xprt);
	smp_mb__before_atomic();
	clear_bit(XPT_BUSY, &xprt->xpt_flags);
	/*
	 * Order the clear before the readiness checks below.  A waker that
	 * changes a condition xpo_has_wspace() reads, then (after a full
	 * barrier, e.g. the xchg() in svc_rx_region_share_unstall()) finds
	 * XPT_BUSY set and does not enqueue, relies on this enqueue.
	 */
	smp_mb__after_atomic();

	/*
	 * Skip the enqueue when no actionable flags are set.
	 * Each producer both sets its flag (XPT_DATA, XPT_CLOSE,
	 * etc.) and calls svc_xprt_enqueue(); if a set_bit races
	 * with this check, the producer's own enqueue observes
	 * !XPT_BUSY and dispatches the transport.
	 */
	if (READ_ONCE(xprt->xpt_flags) &
	    (BIT(XPT_CONN) | BIT(XPT_CLOSE) | BIT(XPT_HANDSHAKE) |
	     BIT(XPT_DATA) | BIT(XPT_DEFERRED)))
		svc_xprt_enqueue(xprt);

	svc_xprt_put(xprt);
}
EXPORT_SYMBOL_GPL(svc_xprt_received);

void svc_add_new_perm_xprt(struct svc_serv *serv, struct svc_xprt *new)
{
	clear_bit(XPT_TEMP, &new->xpt_flags);
	spin_lock_bh(&serv->sv_lock);
	list_add(&new->xpt_list, &serv->sv_permsocks);
	spin_unlock_bh(&serv->sv_lock);
	svc_xprt_received(new);
}

static int _svc_xprt_create(struct svc_serv *serv, const char *xprt_name,
			    struct net *net, struct sockaddr *sap,
			    size_t len, int flags, const struct cred *cred)
{
	struct svc_xprt_class *xcl;

	spin_lock(&svc_xprt_class_lock);
	list_for_each_entry(xcl, &svc_xprt_class_list, xcl_list) {
		struct svc_xprt *newxprt;
		unsigned short newport;

		if (strcmp(xprt_name, xcl->xcl_name))
			continue;

		if (!try_module_get(xcl->xcl_owner))
			goto err;

		spin_unlock(&svc_xprt_class_lock);
		newxprt = xcl->xcl_ops->xpo_create(serv, net, sap, len, flags);
		if (IS_ERR(newxprt)) {
			trace_svc_xprt_create_err(serv->sv_programs->pg_name,
						  xcl->xcl_name, sap, len,
						  newxprt);
			module_put(xcl->xcl_owner);
			return PTR_ERR(newxprt);
		}
		newxprt->xpt_cred = get_cred(cred);
		svc_add_new_perm_xprt(serv, newxprt);
		newport = svc_xprt_local_port(newxprt);
		return newport;
	}
 err:
	spin_unlock(&svc_xprt_class_lock);
	/* This errno is exposed to user space.  Provide a reasonable
	 * perror msg for a bad transport. */
	return -EPROTONOSUPPORT;
}

/**
 * svc_xprt_create_from_sa - Add a new listener to @serv from socket address
 * @serv: target RPC service
 * @xprt_name: transport class name
 * @net: network namespace
 * @sap: socket address pointer
 * @flags: SVC_SOCK flags
 * @cred: credential to bind to this transport
 *
 * Return local xprt port on success or %-EPROTONOSUPPORT on failure
 */
int svc_xprt_create_from_sa(struct svc_serv *serv, const char *xprt_name,
			    struct net *net, struct sockaddr *sap,
			    int flags, const struct cred *cred)
{
	size_t len;
	int err;

	switch (sap->sa_family) {
	case AF_INET:
		len = sizeof(struct sockaddr_in);
		break;
#if IS_ENABLED(CONFIG_IPV6)
	case AF_INET6:
		len = sizeof(struct sockaddr_in6);
		break;
#endif
	default:
		return -EAFNOSUPPORT;
	}

	err = _svc_xprt_create(serv, xprt_name, net, sap, len, flags, cred);
	if (err == -EPROTONOSUPPORT) {
		request_module("svc%s", xprt_name);
		err = _svc_xprt_create(serv, xprt_name, net, sap, len, flags,
				       cred);
	}

	return err;
}
EXPORT_SYMBOL_GPL(svc_xprt_create_from_sa);

/**
 * svc_xprt_create - Add a new listener to @serv
 * @serv: target RPC service
 * @xprt_name: transport class name
 * @net: network namespace
 * @family: network address family
 * @port: listener port
 * @flags: SVC_SOCK flags
 * @cred: credential to bind to this transport
 *
 * Return local xprt port on success or %-EPROTONOSUPPORT on failure
 */
int svc_xprt_create(struct svc_serv *serv, const char *xprt_name,
		    struct net *net, const int family,
		    const unsigned short port, int flags,
		    const struct cred *cred)
{
	struct sockaddr_in sin = {
		.sin_family		= AF_INET,
		.sin_addr.s_addr	= htonl(INADDR_ANY),
		.sin_port		= htons(port),
	};
#if IS_ENABLED(CONFIG_IPV6)
	struct sockaddr_in6 sin6 = {
		.sin6_family		= AF_INET6,
		.sin6_addr		= IN6ADDR_ANY_INIT,
		.sin6_port		= htons(port),
	};
#endif
	struct sockaddr *sap;

	switch (family) {
	case PF_INET:
		sap = (struct sockaddr *)&sin;
		break;
#if IS_ENABLED(CONFIG_IPV6)
	case PF_INET6:
		sap = (struct sockaddr *)&sin6;
		break;
#endif
	default:
		return -EAFNOSUPPORT;
	}

	return svc_xprt_create_from_sa(serv, xprt_name, net, sap, flags, cred);
}
EXPORT_SYMBOL_GPL(svc_xprt_create);

/*
 * Copy the local and remote xprt addresses to the rqstp structure
 */
void svc_xprt_copy_addrs(struct svc_rqst *rqstp, struct svc_xprt *xprt)
{
	memcpy(&rqstp->rq_addr, &xprt->xpt_remote, xprt->xpt_remotelen);
	rqstp->rq_addrlen = xprt->xpt_remotelen;

	/*
	 * Destination address in request is needed for binding the
	 * source address in RPC replies/callbacks later.
	 */
	memcpy(&rqstp->rq_daddr, &xprt->xpt_local, xprt->xpt_locallen);
	rqstp->rq_daddrlen = xprt->xpt_locallen;
}
EXPORT_SYMBOL_GPL(svc_xprt_copy_addrs);

/**
 * svc_print_addr - Format rq_addr field for printing
 * @rqstp: svc_rqst struct containing address to print
 * @buf: target buffer for formatted address
 * @len: length of target buffer
 *
 */
char *svc_print_addr(struct svc_rqst *rqstp, char *buf, size_t len)
{
	return __svc_print_addr(svc_addr(rqstp), buf, len);
}
EXPORT_SYMBOL_GPL(svc_print_addr);

static bool svc_xprt_slots_in_range(struct svc_xprt *xprt)
{
	unsigned int limit = svc_rpc_per_connection_limit;
	int nrqsts = atomic_read(&xprt->xpt_nr_rqsts);

	return limit == 0 || (nrqsts >= 0 && nrqsts < limit);
}

static bool svc_xprt_reserve_slot(struct svc_rqst *rqstp, struct svc_xprt *xprt)
{
	if (!test_bit(RQ_DATA, &rqstp->rq_flags)) {
		if (!svc_xprt_slots_in_range(xprt))
			return false;
		atomic_inc(&xprt->xpt_nr_rqsts);
		set_bit(RQ_DATA, &rqstp->rq_flags);
	}
	return true;
}

/*
 * After a caller releases write-space or a request slot,
 * re-enqueue the transport only when there is pending
 * work that a thread could act on.  The smp_mb() pairs
 * with the smp_rmb() in svc_xprt_ready() and orders the
 * preceding counter update before the flags read so a
 * concurrent set_bit(XPT_DATA) is visible here.
 *
 * When the transport is BUSY, the thread holding it will
 * call svc_xprt_received() upon completion, which checks
 * for pending work and re-enqueues as needed.
 */
static void svc_xprt_resource_released(struct svc_xprt *xprt)
{
	unsigned long xpt_flags;

	smp_mb();
	xpt_flags = READ_ONCE(xprt->xpt_flags);
	if (xpt_flags & (BIT(XPT_DATA) | BIT(XPT_DEFERRED)) &&
	    !(xpt_flags & BIT(XPT_BUSY)))
		svc_xprt_enqueue(xprt);
}

static void svc_xprt_release_slot(struct svc_rqst *rqstp)
{
	struct svc_xprt	*xprt = rqstp->rq_xprt;
	if (test_and_clear_bit(RQ_DATA, &rqstp->rq_flags)) {
		atomic_dec(&xprt->xpt_nr_rqsts);
		svc_xprt_resource_released(xprt);
	}
}

static bool svc_xprt_ready(struct svc_xprt *xprt)
{
	unsigned long xpt_flags;

	/*
	 * If another cpu has recently updated xpt_flags,
	 * sk_sock->flags, xpt_reserved (UDP only), or xpt_nr_rqsts,
	 * we need to know about it; otherwise it's possible that both
	 * that cpu and this one could call svc_xprt_enqueue() without
	 * either svc_xprt_enqueue() recognizing that the conditions
	 * below are satisfied, and we could stall indefinitely:
	 */
	smp_rmb();
	xpt_flags = READ_ONCE(xprt->xpt_flags);

	trace_svc_xprt_enqueue(xprt, xpt_flags);
	if (xpt_flags & BIT(XPT_BUSY))
		return false;
	if (xpt_flags & (BIT(XPT_CONN) | BIT(XPT_CLOSE) | BIT(XPT_HANDSHAKE)))
		return true;
	if (xpt_flags & (BIT(XPT_DATA) | BIT(XPT_DEFERRED))) {
		if (xprt->xpt_ops->xpo_has_wspace(xprt) &&
		    svc_xprt_slots_in_range(xprt))
			return true;
		trace_svc_xprt_no_write_space(xprt);
		return false;
	}
	return false;
}

/*
 * Sibling pools.  With one pool per cpu, receive steering can put the work
 * of a few connections on a few pools while the threads of the other pools
 * sleep.  svc_pool_ext_layout() chains the pools of a node that have
 * threads into a ring; each pool without threads hangs off the nearest
 * ring member, which serves it.  Two bounded mechanisms use it, both
 * starting with the SVC_POOL_STEAL_SPAN ring members on either side of a
 * pool:
 *
 *  - an enqueue that cannot claim an idle thread of its own pool (none is
 *    idle, or the first idle one is already claimed for earlier work)
 *    claims one of the nearest forward ring members that has one;
 *  - a thread whose own pool is empty takes a transport from the pools it
 *    serves, then from the nearest non-empty backward ring member.
 *
 * When the pool can reach other nodes (far), the wake goes on to its
 * node's idle map (svc_pool_idle_add()), which names the pools whose
 * idle list is not empty, and tries those nearest first; the steal walk
 * goes on over the rest of its node's ring, at most once per idle period
 * (svc_recv()).  Only when the node has no idle thread to claim, or no
 * work, do they go to the other nodes, one node at a time along far.
 * There they look at the pools serving the places near the relative
 * places of their own block (svc_pool_far_ranges()); that relation is
 * symmetric, so the walks still mirror on nodes of any size and with
 * sparse threads, and a steal leaves a remote queue whose own pool has an idle
 * thread.  So all pools with threads can serve arrivals that land on one
 * node, while a transport crosses nodes only when its own node has no
 * idle thread.
 *
 * The two walks mirror, so the thread a sibling wake claims looks at the
 * queue that needed it; a claimed thread that finds nothing just goes
 * idle again, and the transport stays queued for its own pool.  A
 * transport is on one queue at a time (XPT_BUSY) and lwq_dequeue() hands
 * it to one thread, so a steal can never process a transport twice.
 * pernode pools of different nodes are never in one ring and have no far
 * pool, so pernode behaves as before.
 */
#define SVC_POOL_STEAL_SPAN	8U

/*
 * The idle maps.  Each node's run of pools has a bitmap, from a cache
 * line of its own, with one bit per pool (ext->place), set while that
 * pool's idle list is not empty.  Only the list's transitions write it:
 * svc_pool_idle_add() when it makes the list non-empty, and
 * svc_pool_idle_del() when it leaves it empty.  An enqueue or a claim
 * never writes it, so a saturated node, whose idle lists are empty, has
 * a clean, empty map that its wakes read in place of every idle list.
 *
 * The map is a hint, and a stale bit costs work, never a transport.  A
 * set bit whose pool has no idle thread to claim (the first one is
 * claimed, or the list just emptied) costs the waker one failed
 * svc_pool_wake_idle_thread(), which only reads that list, and perhaps a
 * cross-node wake its node did not need.  A clear bit whose pool has an
 * idle thread lets the waker pass that pool by as if its threads were
 * busy.  Neither loses or doubles a transport: the transport stays on
 * the queue it was put on, which that pool's own threads and the pools
 * serving it look at before they sleep, and XPT_BUSY and lwq_dequeue()
 * still give it to one thread.
 *
 * Nor does the map open a lost wakeup between a thread going idle and a
 * racing enqueue.  The thread adds itself to the idle list (llist_add(),
 * a full barrier), sets its bit if the list was empty, and orders that
 * store before the queue loads of svc_thread_sibling_work() with
 * smp_mb__after_atomic().  The enqueue stores its transport with
 * lwq_enqueue() (a cmpxchg) before it loads the idle lists and the map.
 * So either the waker sees the thread, on its list or in the map, or the
 * transport waits on its pool: the waker reads the map only when that
 * pool's own list is empty, so its threads are running and look at it
 * before they sleep, and a pool without threads is in the block of a
 * pool whose threads look at it.  The thread's look before it sleeps
 * covers only those blocks and the SVC_POOL_STEAL_SPAN nearest pools,
 * so in this race the transport waits for its own pool rather than for
 * an idle sibling: never longer than that pool's current request, or
 * the next enqueue on the node that finds no idle thread in its own
 * pool (that claim walks the node).  Sleepers do not time out while the
 * pool cannot shrink, so no timeout bounds it.  A thread that joins a
 * non-empty list relies on the bit its predecessor set.  The clearing
 * side is the delicate one: svc_pool_idle_del() clears the bit only when
 * its removal left the list empty, then, after smp_mb__after_atomic(),
 * looks at the list again.  A thread added meanwhile is either seen
 * there or saw the clear bit and set it itself.  When it is seen and the
 * bit is still clear, a waker may have read the map between the clear
 * and now, so svc_pool_idle_del() sets the bit and claims the first idle
 * thread; that thread walks its node again (svc_recv()) and takes what
 * the waker could not give it.
 */

/**
 * svc_pool_idle_add - put an idle thread on its pool's idle list
 * @ext: the pool's svc_pool_ext
 * @pool: the thread's pool
 * @rqstp: the thread
 *
 * The caller then loads the queues it may take work from.
 */
VISIBLE_IF_KUNIT void
svc_pool_idle_add(struct svc_pool_ext *ext, struct svc_pool *pool,
		  struct svc_rqst *rqstp)
{
	unsigned long *map;

	if (!llist_add(&rqstp->rq_idle, &pool->sp_idle_threads))
		return;
	map = READ_ONCE(ext->idle);
	if (map) {
		set_bit(READ_ONCE(ext->place), map);
		/* the bit before the caller's queue loads */
		smp_mb__after_atomic();
	}
}
EXPORT_SYMBOL_IF_KUNIT(svc_pool_idle_add);

/**
 * svc_pool_idle_del - take an idle thread off its pool's idle list
 * @ext: the pool's svc_pool_ext
 * @pool: the thread's pool
 * @rqstp: the thread
 *
 * Only the first thread on the list can leave it.
 *
 * Return: true if @rqstp was first and is now off the list.
 */
VISIBLE_IF_KUNIT bool
svc_pool_idle_del(struct svc_pool_ext *ext, struct svc_pool *pool,
		  struct svc_rqst *rqstp)
{
	unsigned long *map;
	unsigned int place;

	if (!llist_del_first_this(&pool->sp_idle_threads, &rqstp->rq_idle))
		return false;
	map = READ_ONCE(ext->idle);
	if (!map || READ_ONCE(pool->sp_idle_threads.first))
		return true;
	place = READ_ONCE(ext->place);
	clear_bit(place, map);
	/* the clear before the second look at the list */
	smp_mb__after_atomic();
	if (READ_ONCE(pool->sp_idle_threads.first) &&
	    !test_and_set_bit(place, map))
		svc_pool_wake_idle_thread(pool);
	return true;
}
EXPORT_SYMBOL_IF_KUNIT(svc_pool_idle_del);

/*
 * LAB ONLY switch, set on the boot line.  Y: a pool that cannot claim one
 * of its own idle threads wakes a sibling pool's thread, and idle threads
 * take work from sibling pools.  N: a pool with threads keeps its work on
 * them, so the work a CPU's completions queue is served on that CPU, and
 * a thread takes work only from the pools without threads that it serves.
 */
static bool svc_pool_siblings __read_mostly = true;
module_param(svc_pool_siblings, bool, 0444);
MODULE_PARM_DESC(svc_pool_siblings,
		 "LAB ONLY: N keeps a pool's work on its own threads (no sibling wake or steal)");

/*
 * Does @pool share its run with other pools, or reach other nodes?  An
 * unpooled service has one pool; otherwise this reads only @pool's own
 * ext, not the global map.
 */
static bool svc_pool_has_siblings(const struct svc_serv *serv,
				  const struct svc_pool *pool)
{
	const struct svc_pool_ext *ext = &serv->sv_pool_ext[pool->sp_id];

	/*
	 * svc_pool_siblings=N: a pool given threads keeps its work on them.
	 * sp_nrthrmax, not sp_nrthreads, so this agrees with the layout
	 * while a pool's threads are being stopped.
	 */
	if (!READ_ONCE(svc_pool_siblings) && READ_ONCE(pool->sp_nrthrmax))
		return false;
	return serv->sv_is_pooled &&
	       ((READ_ONCE(ext->range) & 0xffff) > 1 ||
		READ_ONCE(ext->far) != pool->sp_id);
}

/*
 * May a thread of @pool take work from other pools?  With
 * svc_pool_siblings=N, only from the pools without threads that it
 * serves, and svc_pool_steal_scan() then walks only those.
 */
static bool svc_pool_may_steal(const struct svc_serv *serv,
			       const struct svc_pool *pool)
{
	if (READ_ONCE(svc_pool_siblings))
		return svc_pool_has_siblings(serv, pool);
	return serv->sv_is_pooled &&
	       READ_ONCE(serv->sv_pool_ext[pool->sp_id].gap);
}

/*
 * The far pool of the node after @peer's, or UINT_MAX when that is back
 * on @self's node (the run of @self).
 */
static unsigned int svc_pool_next_far(const struct svc_pool_ext *ext,
				      unsigned int self, unsigned int peer)
{
	unsigned int far = READ_ONCE(ext[peer].far);

	if (READ_ONCE(ext[far].range) == READ_ONCE(ext[self].range))
		return UINT_MAX;
	return far;
}

/**
 * svc_pool_far_window - the places of another node a pool looks at
 * @j: the pool's place in its own node's run
 * @n: the number of pools in that run
 * @m: the number of pools in the other node's run
 * @lo: set to the first place in the other run
 * @hi: set to the last place, below @lo when there is none
 *
 * Place i of the other run is in the window when the centres of places j
 * and i, as fractions of their runs, are less than t / (2 * n * m) apart,
 * with t = max(SVC_POOL_STEAL_SPAN * min(n, m), max(n, m) + 1).  That
 * relation is the same with the two runs swapped, so a cross-node wake
 * claims a thread only where that thread's steal walk looks back at the
 * waking pool.  A window is never empty, and has at most
 * SVC_POOL_STEAL_SPAN places while the runs differ in size by less than
 * that factor (else about the ratio of their sizes).  The walks look at
 * the pool serving each place, so a window of threadless places still
 * reaches the threads that serve them.
 */
VISIBLE_IF_KUNIT void svc_pool_far_window(unsigned int j, unsigned int n, unsigned int m,
					 unsigned int *lo, unsigned int *hi)
{
	unsigned long c, t, q;

	/* (2 * j + 1) * m + t must not overflow */
	BUILD_BUG_ON(BITS_PER_LONG < 64 && NR_CPUS > 0x7fff);

	*lo = 1;
	*hi = 0;
	if (!n || !m || j >= n)
		return;
	c = (2UL * j + 1) * m;
	t = max(SVC_POOL_STEAL_SPAN * min(n, m), max(n, m) + 1);
	/* the first i with (2i + 1) n > c - t, the last with < c + t */
	q = c + 1 > t + n ? (c - t + n) / n : 1;
	*lo = q / 2;
	q = (c + t - 1) / n;
	*hi = min_t(unsigned long, (q - 1) / 2, m - 1);
}
EXPORT_SYMBOL_IF_KUNIT(svc_pool_far_window);

/*
 * The places of another node's run of @fcount pools that the cross-node
 * walks of @self look at: the svc_pool_far_window() places of every
 * place of @self's block (itself and the threadless pools it serves),
 * as at most two ranges [lo, hi], two when the block wraps within its
 * run.  The windows grow with the place, so a segment of the block gives
 * one range.  A remote pool so takes part when one of its own block's
 * places is in one of those windows; the place relation is symmetric,
 * so this relation of pools is too, which the walks look at through
 * serve: a pool whose wake can claim a remote thread is a pool that
 * thread's steal walk looks at, also when threads are sparse.
 */
static unsigned int svc_pool_far_ranges(const struct svc_pool_ext *ext,
					unsigned int self, unsigned int range,
					unsigned int fcount, unsigned int *lo,
					unsigned int *hi)
{
	unsigned int gap = READ_ONCE(ext[self].gap);
	unsigned int count = range & 0xffff, s = self - (range >> 16);
	unsigned int back = min(gap >> 16, count - 1);
	unsigned int end = s + min(gap & 0xffff, count - 1);
	unsigned int seg[2][2], nr, k, x;

	if (back > s) {
		seg[0][0] = s + count - back;
		seg[0][1] = count - 1;
		seg[1][0] = 0;
		seg[1][1] = min(end, count - 1);
		nr = 2;
	} else if (end >= count) {
		seg[0][0] = s - back;
		seg[0][1] = count - 1;
		seg[1][0] = 0;
		seg[1][1] = end - count;
		nr = 2;
	} else {
		seg[0][0] = s - back;
		seg[0][1] = end;
		nr = 1;
	}
	for (k = 0; k < nr; k++) {
		svc_pool_far_window(seg[k][0], count, fcount, &lo[k], &x);
		svc_pool_far_window(seg[k][1], count, fcount, &x, &hi[k]);
	}
	return nr;
}
/*
 * How many ring members of its own node the steal walk of @self looks
 * at: SVC_POOL_STEAL_SPAN, or with @full the whole run when @self
 * reaches other nodes, so that nothing crosses nodes while its own node
 * has work.
 */
static unsigned int svc_pool_local_span(const struct svc_pool_ext *ext,
					unsigned int self, unsigned int range,
					bool full)
{
	if (!full || READ_ONCE(ext[self].far) == self)
		return SVC_POOL_STEAL_SPAN;
	return range & 0xffff;
}

/* The next and previous pool of @i's run, wrapping within the run */
static unsigned int svc_pool_run_next(const struct svc_pool_ext *ext,
				      unsigned int i)
{
	unsigned int range = READ_ONCE(ext[i].range);
	unsigned int first = range >> 16, count = range & 0xffff;

	if (!count)
		return i;
	return i + 1 < first + count ? i + 1 : first;
}

static unsigned int svc_pool_run_prev(const struct svc_pool_ext *ext,
				      unsigned int i)
{
	unsigned int range = READ_ONCE(ext[i].range);
	unsigned int first = range >> 16, count = range & 0xffff;

	if (!count)
		return i;
	return i > first ? i - 1 : first + count - 1;
}

/*
 * Claim an idle thread of a pool that the idle map of @self's node names,
 * nearest first going forward from @after and wrapping, each pool once.
 * @first and @count are the node's run.  Reads the map, and only the
 * idle lists of the pools it names.  Returns the pool claimed, or
 * UINT_MAX.
 */
static unsigned int svc_pool_idle_claim(struct svc_pool *pools,
					const struct svc_pool_ext *ext,
					unsigned int self, unsigned int first,
					unsigned int count, unsigned int after)
{
	const unsigned long *map = READ_ONCE(ext[self].idle);
	unsigned int bit, start;

	if (!map || !count)
		return UINT_MAX;
	start = (after - first + 1) % count;
	for_each_set_bit_wrap(bit, map, count, start) {
		if (first + bit == self)
			continue;
		if (svc_pool_claim_idle_thread(&pools[first + bit], true))
			return first + bit;
	}
	return UINT_MAX;
}

/**
 * svc_pool_wake_sibling - claim an idle thread of a sibling pool
 * @pools: the service's pools
 * @ext: their per-pool state
 * @self: the pool whose work needs a thread
 *
 * Called when svc_pool_wake_idle_thread(@self) claimed nothing.  Walks
 * forward over up to SVC_POOL_STEAL_SPAN pools with threads in @self's
 * run, nearest first.  When @self reaches other nodes, it then tries the
 * pools its node's idle map names, nearest first from where the walk
 * stopped (svc_pool_idle_claim()), and only when none of those gave a
 * thread, each other node in turn: the pools serving the places that
 * svc_pool_far_ranges() names, if that node's map names them.  A
 * saturated node so reads eight idle lists and its map, as many lines as
 * without the map.  The claimed thread finds the work through
 * svc_xprt_steal().
 *
 * Returns the pool whose thread was claimed, or @self when none was.
 */
VISIBLE_IF_KUNIT unsigned int
svc_pool_wake_sibling(struct svc_pool *pools, struct svc_pool_ext *ext,
		      unsigned int self)
{
	unsigned int range = READ_ONCE(ext[self].range);
	unsigned int first = range >> 16, count = range & 0xffff;
	unsigned int peer = self, far = self;
	unsigned int d, n, i, r, nr, lo[2], hi[2], frange, fbase, last;
	const unsigned long *fmap;

	for (d = 0; d < SVC_POOL_STEAL_SPAN; d++) {
		peer = READ_ONCE(ext[peer].next);
		if (peer == self)
			break;
		if (svc_pool_claim_idle_thread(&pools[peer], true))
			goto claimed;
	}
	if (READ_ONCE(ext[self].far) == self)
		return self;
	/* the rest of the node, by its idle map, unless the walk saw it all */
	if (peer != self) {
		peer = svc_pool_idle_claim(pools, ext, self, first, count, peer);
		if (peer != UINT_MAX)
			goto claimed;
	}
	/* no idle thread on this node: the other nodes, one at a time */
	for (n = 0; n < MAX_NUMNODES; n++) {
		far = svc_pool_next_far(ext, self, far);
		if (far == UINT_MAX)
			break;
		frange = READ_ONCE(ext[far].range);
		fbase = frange >> 16;
		fmap = READ_ONCE(ext[far].idle);
		nr = svc_pool_far_ranges(ext, self, range, frange & 0xffff,
					 lo, hi);
		for (r = 0; r < nr; r++) {
			for (i = lo[r], last = UINT_MAX; i <= hi[r]; i++) {
				peer = READ_ONCE(ext[fbase + i].serve);
				if (peer == last)
					continue;
				last = peer;
				if (fmap && !test_bit(peer - fbase, fmap))
					continue;
				if (svc_pool_claim_idle_thread(&pools[peer], true))
					goto claimed;
			}
		}
	}
	return self;
claimed:
	percpu_counter_inc(&ext[self].sibling_wakes);
	return peer;
}
EXPORT_SYMBOL_IF_KUNIT(svc_pool_wake_sibling);

/* What a steal walk looks for */
enum { SVC_STEAL_XPRT, SVC_STEAL_RTC, SVC_STEAL_ANY };

/*
 * With @xprtp, dequeue a transport of @pool into it; else report work.
 * @what is SVC_STEAL_XPRT for transports, SVC_STEAL_RTC for rtc calls
 * handed to a thread, or SVC_STEAL_ANY to report either in one pass.
 */
static bool svc_pool_steal_one(struct svc_pool *pool, struct svc_xprt **xprtp,
			       unsigned int what)
{
	if (what != SVC_STEAL_XPRT && !lwq_empty(&pool->sp_rtc_rqsts))
		return true;
	if (what == SVC_STEAL_RTC || lwq_empty(&pool->sp_xprts))
		return false;
	if (!xprtp)
		return true;
	*xprtp = lwq_dequeue(&pool->sp_xprts, struct svc_xprt, xpt_ready);
	if (!*xprtp)
		return false;
	svc_xprt_get(*xprtp);
	return true;
}

/*
 * Walk the pools a thread of @self may take work from: first the pools
 * without threads that @self serves (its block, before and after it),
 * then the pools with threads backward along the ring, nearest first: up
 * to SVC_POOL_STEAL_SPAN of them.  With @full, the whole of its node's
 * ring when @self reaches other nodes, and only then the pools serving
 * the places of each other node in turn that svc_pool_far_ranges()
 * names, leaving a pool whose idle map bit says its own idle thread
 * serves it.  With @xprtp, dequeue the first transport found into it;
 * without, only report a pool with work.  @what selects
 * transports, rtc calls or either (svc_pool_steal_one()).
 */
static struct svc_pool *
svc_pool_steal_scan(struct svc_pool *pools, const struct svc_pool_ext *ext,
		    unsigned int self, struct svc_xprt **xprtp, unsigned int what,
		    bool full)
{
	unsigned int gap = READ_ONCE(ext[self].gap);
	unsigned int back = gap >> 16, block = back + (gap & 0xffff);
	unsigned int range = READ_ONCE(ext[self].range);
	bool siblings = READ_ONCE(svc_pool_siblings);
	/* svc_pool_siblings=N: only the pools without threads @self serves */
	unsigned int span = siblings ?
		svc_pool_local_span(ext, self, range, full) : 0;
	unsigned int peer = self, far = self;
	unsigned int k, n, i, r, nr, lo[2], hi[2], frange, fbase, last;
	const unsigned long *fmap;

	for (k = 0; k < block + span; k++) {
		if (k < back)
			peer = svc_pool_run_prev(ext, peer);
		else if (k < block)
			peer = svc_pool_run_next(ext, k == back ? self : peer);
		else
			peer = READ_ONCE(ext[k == block ? self : peer].prev);
		if (peer == self)
			break;
		if (svc_pool_steal_one(&pools[peer], xprtp, what))
			return &pools[peer];
	}
	for (n = 0; full && siblings && n < MAX_NUMNODES; n++) {
		far = svc_pool_next_far(ext, self, far);
		if (far == UINT_MAX)
			break;
		frange = READ_ONCE(ext[far].range);
		fbase = frange >> 16;
		fmap = READ_ONCE(ext[far].idle);
		nr = svc_pool_far_ranges(ext, self, range, frange & 0xffff,
					 lo, hi);
		for (r = 0; r < nr; r++) {
			for (i = lo[r], last = UINT_MAX; i <= hi[r]; i++) {
				peer = READ_ONCE(ext[fbase + i].serve);
				if (peer == last)
					continue;
				last = peer;
				if (fmap && test_bit(peer - fbase, fmap))
					continue;
				if (svc_pool_steal_one(&pools[peer], xprtp, what))
					return &pools[peer];
			}
		}
	}
	return NULL;
}

/**
 * svc_pool_steal_source - find a pool with work a thread of @self may take
 * @pools: the service's pools
 * @ext: their per-pool state
 * @self: the pool of the looking thread
 *
 * Looks only at the pools @self serves and the SVC_POOL_STEAL_SPAN
 * nearest ring members of its own node: an enqueue after the thread went
 * idle finds it through the idle maps, and work queued before that stays
 * on a pool whose own threads look at it before they sleep.  A claim
 * (RQ_WAKING) still sends the thread over the whole node and the others
 * (svc_xprt_steal()).
 *
 * Returns the nearest such pool with queued transports or rtc calls
 * handed to a thread, or NULL.
 */
VISIBLE_IF_KUNIT struct svc_pool *
svc_pool_steal_source(struct svc_pool *pools, const struct svc_pool_ext *ext,
		      unsigned int self)
{
	return svc_pool_steal_scan(pools, ext, self, NULL, SVC_STEAL_ANY, false);
}
EXPORT_SYMBOL_IF_KUNIT(svc_pool_steal_source);

/**
 * svc_xprt_steal - take a transport from a sibling pool
 * @pools: the service's pools
 * @ext: their per-pool state
 * @self: the pool of the taking thread
 * @from: set to the pool the transport came from
 *
 * Returns a referenced transport, or NULL.
 */
VISIBLE_IF_KUNIT struct svc_xprt *
svc_xprt_steal(struct svc_pool *pools, const struct svc_pool_ext *ext,
	       unsigned int self, unsigned int *from)
{
	struct svc_xprt *xprt = NULL;
	struct svc_pool *pool;

	pool = svc_pool_steal_scan(pools, ext, self, &xprt, SVC_STEAL_XPRT, true);
	if (pool)
		*from = pool->sp_id;
	return xprt;
}
EXPORT_SYMBOL_IF_KUNIT(svc_xprt_steal);

/*
 * Claim a thread for work just queued on @pool: one of @pool's own, else,
 * unless @pool's first idle thread is already claimed (RQ_WAKING), a
 * sibling pool's.  An enqueuer's queueing is ordered before this call
 * by the full barrier of lwq_enqueue()'s llist_add().  From
 * svc_thread_wake_next(), which queues nothing, the call is an extra look
 * for work whose enqueuer already made this call for it.
 *
 * A claimed first idle thread runs, or is running, and before it can
 * sleep again it clears RQ_WAKING, re-adds itself to the idle list (a
 * full barrier) and rechecks @pool's queues (svc_thread_should_sleep()).
 * This side queued, then saw RQ_WAKING still set, so that recheck sees
 * the work; a thread that idles in front of it in the meantime makes the
 * same recheck after its own llist_add().  Once that thread dequeues,
 * svc_thread_wake_next() claims the next thread for what is left.  So
 * the sibling walk is skipped without leaving work queued with every
 * thread asleep, and a burst on one pool costs one O(1) look per item
 * instead of a walk of the window and the idle maps.
 *
 * A claim made for another pool's work (RQ_WAKING_SIB) does not count:
 * the thread takes this pool's work first, and the sibling's would wait.
 */
static void svc_pool_wake_for_work(struct svc_serv *serv,
				   struct svc_pool *pool)
{
	struct llist_node *ln;
	struct svc_rqst *first;
	bool claimed;

	if (svc_pool_wake_idle_thread(pool) ||
	    !svc_pool_has_siblings(serv, pool))
		return;
	rcu_read_lock();
	ln = READ_ONCE(pool->sp_idle_threads.first);
	/* a sibling's claim, once it takes work, takes this pool's first */
	first = ln ? llist_entry(ln, struct svc_rqst, rq_idle) : NULL;
	claimed = first &&
		  (READ_ONCE(first->rq_flags) &
		   (BIT(RQ_WAKING) | BIT(RQ_WAKING_SIB))) == BIT(RQ_WAKING);
	rcu_read_unlock();
	if (!claimed)
		svc_pool_wake_sibling(serv->sv_pools, serv->sv_pool_ext,
				      pool->sp_id);
}

/*
 * svc_pool_siblings=N: the pool that takes work queued for @pool.  A pool
 * given no threads hands its work to the pool serving it, since no other
 * pool's thread would take it from there.
 */
static struct svc_pool *svc_pool_strict_target(struct svc_serv *serv,
					       struct svc_pool *pool)
{
	struct svc_pool *to;

	if (!serv->sv_is_pooled || READ_ONCE(pool->sp_nrthrmax))
		return pool;
	to = &serv->sv_pools[READ_ONCE(serv->sv_pool_ext[pool->sp_id].serve)];
	return READ_ONCE(to->sp_nrthrmax) ? to : pool;
}

/*
 * Queue @xprt on @pool, then claim an idle thread of @pool for it, or,
 * when that fails, an idle thread of a sibling pool, which steals it.
 */
VISIBLE_IF_KUNIT void svc_pool_enqueue_xprt(struct svc_serv *serv,
					    struct svc_pool *pool,
					    struct svc_xprt *xprt)
{
	if (!READ_ONCE(svc_pool_siblings))
		pool = svc_pool_strict_target(serv, pool);
	percpu_counter_inc(&pool->sp_sockets_queued);
	/* Only trace_svc_xprt_dequeue() reads the enqueue time. */
	if (trace_svc_xprt_dequeue_enabled())
		xprt->xpt_qtime = ktime_get();
	if (svc_pool_hand_idle_thread(pool, xprt))
		return;
	lwq_enqueue(&xprt->xpt_ready, &pool->sp_xprts);
	svc_pool_wake_for_work(serv, pool);
}
EXPORT_SYMBOL_IF_KUNIT(svc_pool_enqueue_xprt);

/**
 * svc_pool_rehome - Move a drained pool's queued work to its serving pool
 * @serv: RPC service
 * @pool: a pool whose threads svc_set_pool_threads() has just stopped
 *
 * With svc_pool_siblings=N, no thread of a pool that has threads takes
 * work from another such pool, so work still queued on @pool when its
 * last thread exits would wait until the serving pool went idle.  Queue
 * it on the serving pool instead.  With the switch at Y, sibling wakes
 * and steals already move it.
 */
void svc_pool_rehome(struct svc_serv *serv, struct svc_pool *pool)
{
	struct llist_node *q, **t1, *t2;
	struct svc_rtc_rqst *r;
	struct svc_xprt *xprt;
	struct svc_pool *to;

	if (READ_ONCE(svc_pool_siblings) || READ_ONCE(pool->sp_nrthreads))
		return;
	to = svc_pool_strict_target(serv, pool);
	if (to == pool)
		return;
	q = lwq_dequeue_all(&pool->sp_xprts);
	lwq_for_each_safe(xprt, t1, t2, &q, xpt_ready) {
		svc_pool_enqueue_xprt(serv, to, xprt);
		xprt = NULL;
	}
	while ((r = lwq_dequeue(&pool->sp_rtc_rqsts,
				struct svc_rtc_rqst, qnode))) {
		lwq_enqueue(&r->qnode, &to->sp_rtc_rqsts);
		svc_pool_wake_idle_thread(to);
	}
}

/**
 * svc_xprt_enqueue - Queue a transport on an idle nfsd thread
 * @xprt: transport with data pending
 *
 */
void svc_xprt_enqueue(struct svc_xprt *xprt)
{
	if (!svc_xprt_ready(xprt))
		return;

	/* Mark transport as busy. It will remain in this state until
	 * the provider calls svc_xprt_received. We update XPT_BUSY
	 * atomically because it also guards against trying to enqueue
	 * the transport twice.
	 */
	if (test_and_set_bit(XPT_BUSY, &xprt->xpt_flags))
		return;

	if (svc_rtc_divert(xprt))
		return;
	svc_xprt_enqueue_thread(xprt);
}
EXPORT_SYMBOL_GPL(svc_xprt_enqueue);

/* Queue a transport whose XPT_BUSY the caller holds on an idle thread. */
static void svc_xprt_enqueue_thread(struct svc_xprt *xprt)
{
	struct svc_serv *serv = xprt->xpt_server;
	int cpu = READ_ONCE(xprt->xpt_home_cpu);

	/*
	 * The pool of the CPU the transport's completions interrupt on, when
	 * it has one (svcrdma's svc_cq_per_core), else this CPU's pool.  With
	 * svc_pool_siblings=Y it wakes a sibling pool's thread when that pool
	 * has no idle one.
	 */
	svc_pool_enqueue_xprt(serv, cpu >= 0 && cpu_online(cpu) ?
			      svc_pool_for_cpu_on(serv, cpu) :
			      svc_pool_for_cpu(serv), xprt);
}

/*
 * Run-to-completion work item (see struct svc_rtc_ops).
 *
 * The work item owns XPT_BUSY between svc_xprt_enqueue() and the hook's
 * verdict.  A transport the hook declines, or whose next call it does not
 * serve (peeked, not received), goes on to a thread exactly as
 * svc_xprt_enqueue() would have sent it.  A call it serves is received
 * into a preallocated pool rqst and run lookup-only to an IOCB_NOWAIT
 * submit; the work item never sleeps on anything but the non-blocking
 * receive.  With no hook registered no transport has a work item at all.
 */
static DEFINE_MUTEX(svc_rtc_mutex);
static DEFINE_PER_CPU(struct svc_rtc_stats, svc_rtc_stats);
/*
 * Enqueues sent straight to a thread because the connection's last call
 * peeked was one the hook does not serve (SVC_RTC_THREAD_CALLS).  Kept
 * out of struct svc_rtc_stats, which nfsd's debugfs sums.
 */
static DEFINE_PER_CPU(u64, svc_rtc_undiverted);
/* Receives a work item left for later: its connection's send queue was full. */
static DEFINE_PER_CPU(u64, svc_rtc_send_full_n);
/* Enqueues refused write space by the send bound (svc_rtc_has_wspace()). */
static DEFINE_PER_CPU(u64, svc_rtc_send_nospace_n);
/* replies the FIFO sent with RQ_SEND_MORE */
static DEFINE_PER_CPU(u64, svc_rtc_send_more_n);
/*
 * Drain passes by replies sent: none (the queue was empty), 1, 2-3, 4-6,
 * and 7 or more.
 */
#define SVC_RTC_DRAIN_BUCKETS	5
static DEFINE_PER_CPU(u64 [SVC_RTC_DRAIN_BUCKETS], svc_rtc_drain_n);

/*
 * A work item with its own drain counts, on a list rtc_stats prints:
 * written only by drain passes, which run one at a time.
 */
struct svc_rtc_conn_counted {
	struct svc_rtc_conn	conn;
	struct list_head	node;
	u64			drain[SVC_RTC_DRAIN_BUCKETS];
};
static LIST_HEAD(svc_rtc_conns);
static DEFINE_SPINLOCK(svc_rtc_conns_lock);

static void svc_rtc_drain_count(struct svc_rtc_conn *conn, unsigned int n)
{
	struct svc_rtc_conn_counted *cc =
		container_of(conn, struct svc_rtc_conn_counted, conn);
	unsigned int b = n == 0 ? 0 : n == 1 ? 1 : n <= 3 ? 2 : n <= 6 ? 3 : 4;

	this_cpu_inc(svc_rtc_drain_n[b]);
	WRITE_ONCE(cc->drain[b], cc->drain[b] + 1);
}
/*
 * Connections whose work item is placed on each CPU, over every service:
 * raised and lowered as svc_rtc_set_cpu() moves a connection, lowered
 * when its transport is freed.
 */
static DEFINE_PER_CPU(atomic_t, svc_rtc_placed);

/*
 * The CPUs the receive queues' interrupts are delivered to, and their SMT
 * siblings: they run the NAPI polls, so no connection's work is placed
 * there.  Read from each running device's queue-to-NAPI map, once at pool
 * set-up and once a second from the rebalance pass, so it follows an
 * interrupt that is moved.  A device that does not publish the map adds
 * nothing.  Readers take no lock: a torn read is one less ideal pick,
 * which the next pass corrects.
 */
static struct cpumask svc_rtc_napi_mask;

static void svc_rtc_napi_scan(void)
{
	static struct cpumask scan;	/* under rtnl */
	static unsigned long next;
	static bool scanned;
	struct net_device *dev;
	struct net *net;
	unsigned int i;
	int cpu;

	if (scanned && time_before(jiffies, READ_ONCE(next)))
		return;
	if (!rtnl_trylock())
		return;
	down_read(&net_rwsem);
	cpumask_clear(&scan);
	for_each_net(net) {
		for_each_netdev(net, dev) {
			if (!netif_running(dev))
				continue;
			netdev_lock_ops(dev);
			for (i = 0; i < dev->real_num_rx_queues; i++) {
				struct napi_struct *napi =
					__netif_get_rx_queue(dev, i)->napi;
				const struct cpumask *eff;
				struct irq_data *d;

				if (!napi || napi->irq <= 0)
					continue;
				/* the descriptor and its masks are freed by RCU */
				rcu_read_lock();
				d = irq_get_irq_data(napi->irq);
				if (!d) {
					rcu_read_unlock();
					continue;
				}
				eff = irq_data_get_effective_affinity_mask(d);
				if (cpumask_weight(eff) != 1) {
					rcu_read_unlock();
					continue;
				}
				cpu = cpumask_first(eff);
				if (cpu >= nr_cpu_ids) {
					rcu_read_unlock();
					continue;
				}
				cpumask_or(&scan, &scan,
					   topology_sibling_cpumask(cpu));
				rcu_read_unlock();
			}
			netdev_unlock_ops(dev);
		}
	}
	up_read(&net_rwsem);
	cpumask_copy(&svc_rtc_napi_mask, &scan);
	WRITE_ONCE(next, jiffies + HZ);
	scanned = true;
	rtnl_unlock();
}

/* connections svc_rtc_rebalance() moved */
static atomic_long_t svc_rtc_rebalanced;
/*
 * The rtc pools' rqsts, over every service: allocated now and at most,
 * and how many each resize added and freed.  Changed only as a pool is
 * sized (under svc_rtc_mutex) or freed.
 */
static atomic_t svc_rtc_pool_rqsts;
static unsigned int svc_rtc_pool_peak;
static atomic_long_t svc_rtc_pool_grown;
static atomic_long_t svc_rtc_pool_shrunk;

#define svc_rtc_stat_inc(field)	this_cpu_inc(svc_rtc_stats.field)

#if IS_ENABLED(CONFIG_SUNRPC_DEBUG)
/*
 * S-0 drain counters.  Counted only while sunrpc.svc_s0_stats=1 turns
 * svc_s0_stats_key on; with it off each site is one patched-out jump.
 * At quiesce (sendq and pending empty, SVC_RTC_SEND_WANT clear, no pass
 * queued) every miss's WANT was cleared once, by a win or by a release:
 * drain_miss == drain_self_clear + drain_recheck_hit.
 */
static DEFINE_PER_CPU(struct svc_s0_stats, svc_s0_stats_pc);
static DEFINE_STATIC_KEY_FALSE(svc_s0_stats_key);

#define svc_s0_stat_inc(field)						\
	do {								\
		if (static_branch_unlikely(&svc_s0_stats_key))		\
			this_cpu_inc(svc_s0_stats_pc.field);		\
	} while (0)

static void svc_s0_stat_batch(unsigned int n)
{
	struct svc_s0_stats *st;

	if (!static_branch_unlikely(&svc_s0_stats_key))
		return;
	st = get_cpu_ptr(&svc_s0_stats_pc);
	if (n > st->drain_batch_max)
		WRITE_ONCE(st->drain_batch_max, n);
	put_cpu_ptr(&svc_s0_stats_pc);
}

VISIBLE_IF_KUNIT int svc_s0_stats_set(const char *val,
				      const struct kernel_param *kp)
{
	bool on;
	int ret = kstrtobool(val, &on);

	if (ret)
		return ret;
	if (on)
		static_branch_enable(&svc_s0_stats_key);
	else
		static_branch_disable(&svc_s0_stats_key);
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(svc_s0_stats_set);

static int svc_s0_stats_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d\n", static_key_enabled(&svc_s0_stats_key));
}

static const struct kernel_param_ops svc_s0_stats_ops = {
	.set	= svc_s0_stats_set,
	.get	= svc_s0_stats_get,
};
module_param_cb(svc_s0_stats, &svc_s0_stats_ops, NULL, 0644);
MODULE_PARM_DESC(svc_s0_stats,
		 "1 = count S-0 reply drain counters (nfsd debugfs rtc_stats)");

/* Sums, but drain_batch_max is the largest of the CPUs' */
VISIBLE_IF_KUNIT void svc_s0_stats_sum(struct svc_s0_stats *sum)
{
	int cpu;

	memset(sum, 0, sizeof(*sum));
	for_each_possible_cpu(cpu) {
		const struct svc_s0_stats *st = per_cpu_ptr(&svc_s0_stats_pc,
							    cpu);

		sum->drain_miss += READ_ONCE(st->drain_miss);
		sum->drain_self_clear += READ_ONCE(st->drain_self_clear);
		sum->drain_recheck_hit += READ_ONCE(st->drain_recheck_hit);
		sum->drain_second_win += READ_ONCE(st->drain_second_win);
		sum->drain_rx_hold += READ_ONCE(st->drain_rx_hold);
		sum->drain_batch_max = max(sum->drain_batch_max,
					   READ_ONCE(st->drain_batch_max));
	}
}
EXPORT_SYMBOL_IF_KUNIT(svc_s0_stats_sum);

static void svc_s0_stats_show(struct seq_file *m)
{
	struct svc_s0_stats s;

	svc_s0_stats_sum(&s);
	seq_printf(m, "drain_miss %llu\ndrain_self_clear %llu\n"
		   "drain_recheck_hit %llu\ndrain_second_win %llu\n"
		   "drain_rx_hold %llu\ndrain_batch_max %llu\n",
		   s.drain_miss, s.drain_self_clear, s.drain_recheck_hit,
		   s.drain_second_win, s.drain_rx_hold, s.drain_batch_max);
}
#else
#define svc_s0_stat_inc(field)	do { } while (0)
static inline void svc_s0_stat_batch(unsigned int n) { }
static inline void svc_s0_stats_show(struct seq_file *m) { }
#endif
#define svc_rtc_stat_add(field, n) this_cpu_add(svc_rtc_stats.field, (n))

/**
 * svc_rtc_stats_sum - Sum the per-CPU run-to-completion counters
 * @sum: OUT: totals over all possible CPUs
 */
void svc_rtc_stats_sum(struct svc_rtc_stats *sum)
{
	u64 *dst = (u64 *)sum;
	unsigned int i;
	int cpu;

	BUILD_BUG_ON(sizeof(*sum) % sizeof(u64));
	memset(sum, 0, sizeof(*sum));
	for_each_possible_cpu(cpu) {
		const u64 *src = (const u64 *)per_cpu_ptr(&svc_rtc_stats, cpu);

		for (i = 0; i < sizeof(*sum) / sizeof(u64); i++)
			dst[i] += READ_ONCE(src[i]);
	}
}
EXPORT_SYMBOL_GPL(svc_rtc_stats_sum);

/**
 * svc_rtc_stats_show - Print the run-to-completion counters
 * @m: seq_file to print to
 */
void svc_rtc_stats_show(struct seq_file *m)
{
	static const char * const reasons[SVC_RTC_NR_REASONS] = {
		[SVC_RTC_FB_NO_HOOK]	= "no_hook",
		[SVC_RTC_FB_XPRT_STATE]	= "xprt_state",
		[SVC_RTC_FB_STOPPING]	= "stopping",
		[SVC_RTC_FB_DECLINED]	= "declined",
		[SVC_RTC_FB_NO_PEEK]	= "no_peek",
		[SVC_RTC_FB_NOT_FAST]	= "not_fast",
		[SVC_RTC_FB_POOL_EMPTY]	= "pool_empty",
		[SVC_RTC_FB_NO_SLOT]	= "no_slot",
		[SVC_RTC_FB_NO_MEM]	= "no_mem",
		[SVC_RTC_FB_AUTH]	= "auth",
		[SVC_RTC_FB_MISS]	= "miss",
		[SVC_RTC_FB_FILE_MISS]	= "file_miss",
		[SVC_RTC_FB_UNALIGNED]	= "unaligned",
		[SVC_RTC_FB_EAGAIN_SUBMIT] = "eagain_submit",
		[SVC_RTC_FB_EAGAIN_COMPLETE] = "eagain_complete",
		[SVC_RTC_FB_REGION_PARK] = "region_park",
		[SVC_RTC_FB_WRITE_MODE] = "write_mode",
		[SVC_RTC_FB_NOWAIT_ERR] = "nowait_err",
		[SVC_RTC_FB_READ_MODE] = "read_mode",
		[SVC_RTC_FB_SB_FROZEN] = "sb_frozen",
		[SVC_RTC_FB_NO_DIO_WQ] = "no_dio_wq",
		[SVC_RTC_FB_STABLE]	= "stable",
		[SVC_RTC_FB_CONN_FULL]	= "conn_full",
		[SVC_RTC_FB_SERV_FULL]	= "serv_full",
		[SVC_RTC_FB_DIR_OFF]	= "dir_off",
		[SVC_RTC_FB_PARTIAL]	= "partial",
		[SVC_RTC_FB_V4_SHAPE]	= "v4_shape",
		[SVC_RTC_FB_V4_STATEID]	= "v4_stateid",
		[SVC_RTC_FB_V4_SEQ]	= "v4_seq",
		[SVC_RTC_FB_EMPTY]	= "empty",
		[SVC_RTC_FB_ALLOCATING]	= "allocating",
	};
	struct svc_rtc_stats s;
	int i;

	svc_rtc_stats_sum(&s);
	seq_printf(m, "diverted %llu\nruns %llu\nsends %llu\n"
		   "send_batches %llu\nbudget_exhausted %llu\n"
		   "read_offered %llu\nfast_completed %llu\n"
		   "async_submitted %llu\nrecv_empty %llu\n",
		   s.diverted, s.runs, s.sends, s.send_batches,
		   s.budget_exhausted, s.read_offered, s.fast_completed,
		   s.async_submitted, s.recv_empty);
	for (i = 0; i < SVC_RTC_NR_REASONS; i++)
		seq_printf(m, "fallback_%s %llu\n", reasons[i], s.fallback[i]);
	{
		u64 undiverted = 0;
		int cpu;

		for_each_possible_cpu(cpu)
			undiverted += READ_ONCE(per_cpu(svc_rtc_undiverted, cpu));
		seq_printf(m, "undiverted %llu\n", undiverted);
		undiverted = 0;
		for_each_possible_cpu(cpu)
			undiverted += READ_ONCE(per_cpu(svc_rtc_send_full_n, cpu));
		seq_printf(m, "send_full %llu\n", undiverted);
		undiverted = 0;
		for_each_possible_cpu(cpu)
			undiverted += READ_ONCE(per_cpu(svc_rtc_send_nospace_n, cpu));
		seq_printf(m, "send_nospace %llu\n", undiverted);
		undiverted = 0;
		for_each_possible_cpu(cpu)
			undiverted += READ_ONCE(per_cpu(svc_rtc_send_more_n, cpu));
		seq_printf(m, "send_more %llu\n", undiverted);
		{
			static const char * const names[SVC_RTC_DRAIN_BUCKETS] = {
				"0", "1", "2_3", "4_6", "7_up",
			};
			int b;

			for (b = 0; b < SVC_RTC_DRAIN_BUCKETS; b++) {
				undiverted = 0;
				for_each_possible_cpu(cpu)
					undiverted += READ_ONCE(per_cpu(svc_rtc_drain_n,
									cpu)[b]);
				seq_printf(m, "drain_%s %llu\n", names[b],
					   undiverted);
			}
		}
		svc_s0_stats_show(m);
		seq_printf(m, "rebalanced %ld\n",
			   atomic_long_read(&svc_rtc_rebalanced));
		seq_printf(m, "pool_rqsts %d\npool_peak %u\n"
			   "pool_grown %ld\npool_shrunk %ld\n",
			   atomic_read(&svc_rtc_pool_rqsts),
			   READ_ONCE(svc_rtc_pool_peak),
			   atomic_long_read(&svc_rtc_pool_grown),
			   atomic_long_read(&svc_rtc_pool_shrunk));
		seq_puts(m, "placed");
		for_each_possible_cpu(cpu) {
			int n = atomic_read(per_cpu_ptr(&svc_rtc_placed, cpu));

			if (n)
				seq_printf(m, " %d:%d", cpu, n);
		}
		seq_putc(m, '\n');
		seq_printf(m, "napi_cpus %*pbl\n",
			   cpumask_pr_args(&svc_rtc_napi_mask));
	}
	{
		struct svc_rtc_conn_counted *cc;

		spin_lock_bh(&svc_rtc_conns_lock);
		list_for_each_entry(cc, &svc_rtc_conns, node)
			seq_printf(m, "conn %pISpc cpu %d drain %llu %llu %llu %llu %llu\n",
				   (struct sockaddr *)&cc->conn.xprt->xpt_remote,
				   READ_ONCE(cc->conn.cpu),
				   READ_ONCE(cc->drain[0]), READ_ONCE(cc->drain[1]),
				   READ_ONCE(cc->drain[2]), READ_ONCE(cc->drain[3]),
				   READ_ONCE(cc->drain[4]));
		spin_unlock_bh(&svc_rtc_conns_lock);
	}
}
EXPORT_SYMBOL_GPL(svc_rtc_stats_show);

/*
 * Runs and pool rqsts in use, per service, in the percpu_ref
 * serv->sv_rtc_ref: a get or put writes only this CPU's counter, and no
 * op writes a serv-wide line until svc_rtc_unregister() kills the ref.
 * A get and its put may run on different CPUs.  The kill folds every
 * CPU's count into one atomic after an RCU grace period, so the wait it
 * starts is exact and covers this service's work only.  Builds with
 * CONFIG_SUNRPC_SVC_RTC_KUNIT_TEST also count in serv->sv_rtc_active, so
 * the tests can read a per-service count (svc_rtc_active_read()).  It is
 * per-CPU as the ref is: one shared counter, written by every CPU on
 * every get and put, shared a cache line with sv_rtc, sv_rtc_ref and
 * sv_rtc_wq, which every call reads, and took two thirds of the 4 KiB
 * READ IOPS.  Other builds neither allocate nor write it.
 */
#if IS_ENABLED(CONFIG_SUNRPC_SVC_RTC_KUNIT_TEST)
#define SVC_RTC_KUNIT_MIRROR	true
#else
#define SVC_RTC_KUNIT_MIRROR	false
#endif

/*
 * Last put after svc_rtc_unregister()'s percpu_ref_kill().  The put called
 * us after its only load of ref->data, so once the flag is set this putter
 * no longer touches the ref's data; wake_up_var() uses only the address.
 */
static void svc_rtc_ref_release(struct percpu_ref *ref)
{
	struct svc_serv *serv = container_of(ref, struct svc_serv, sv_rtc_ref);

	smp_store_mb(serv->sv_rtc_ref_released, true);
	wake_up_var(ref);
}

/*
 * Valid on a killed ref too, until svc_rtc_serv_destroy() exits it: work
 * items of live connections still run after svc_rtc_unregister().
 */
static inline void svc_rtc_active_get(struct svc_serv *serv)
{
	percpu_ref_get(&serv->sv_rtc_ref);
	if (SVC_RTC_KUNIT_MIRROR)
		this_cpu_inc(*serv->sv_rtc_active);
}

static inline void svc_rtc_active_put(struct svc_serv *serv)
{
	if (SVC_RTC_KUNIT_MIRROR)
		this_cpu_dec(*serv->sv_rtc_active);
	percpu_ref_put(&serv->sv_rtc_ref);
}

static void svc_rtc_run_done(struct svc_xprt *xprt)
{
	svc_rtc_active_put(xprt->xpt_server);
	svc_xprt_put(xprt);
}

/* Queue @conn's work item on its CPU.  Each queued run holds an xprt ref. */
/*
 * Pin @conn for one work pass: an xprt reference and the in-use count,
 * which svc_rtc_unregister() waits on.  Callers that
 * publish to conn->done or conn->sendq pin first, so a pass that consumes
 * the entry and frees the rqst cannot let teardown free the conn under a
 * completer that has not yet queued the work.
 */
#if IS_ENABLED(CONFIG_SUNRPC_SVC_RTC_KUNIT_TEST)
/* KUnit: observe the refs held the instant an entry becomes consumable. */
void (*svc_rtc_kunit_published)(struct svc_xprt *xprt);
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_kunit_published);
static void svc_rtc_published(struct svc_xprt *xprt)
{
	void (*fn)(struct svc_xprt *xprt) = READ_ONCE(svc_rtc_kunit_published);

	if (fn)
		fn(xprt);
}
#else
static inline void svc_rtc_published(struct svc_xprt *xprt) { }
#endif

static struct svc_xprt *svc_rtc_pin(struct svc_rtc_conn *conn)
{
	struct svc_xprt *xprt = conn->xprt;

	svc_xprt_get(xprt);
	svc_rtc_active_get(xprt->xpt_server);
	return xprt;
}

/* Queue the pass that svc_rtc_pin() paid for; an already queued one wins. */
static void svc_rtc_queue_pinned(struct svc_rtc_conn *conn,
				 struct svc_xprt *xprt)
{
	int cpu = READ_ONCE(conn->cpu);

	/*
	 * RX softirq receive kicks place the connection (svc_rtc_place());
	 * other kicks and completions follow it.  Before the first such
	 * receive, or while the chosen CPU is offline, run here; the next
	 * such receive picks an online CPU.
	 */
	if (cpu < 0 || !cpu_online(cpu))
		cpu = raw_smp_processor_id();
	if (!queue_work_on(cpu, xprt->xpt_server->sv_rtc_wq,
			   READ_ONCE(conn->active)))
		svc_rtc_run_done(xprt);
}

static void svc_rtc_kick(struct svc_rtc_conn *conn)
{
	svc_rtc_queue_pinned(conn, svc_rtc_pin(conn));
}

/**
 * svc_rtc_should_divert - Should svc_xprt_enqueue() queue the work item
 * @xprt: transport whose XPT_BUSY the caller just set
 *
 * Only a transport with a work item, data to read and a registered hook
 * that wants it is diverted; connect, close, handshake and
 * deferred-request work go to a thread directly, and so does every
 * receive while the hook declines (nfsd with buffered reads), with no
 * work-item hop.  svc_rtc_recv_step() asks want() again: the answer can
 * change before the work item runs.
 */
VISIBLE_IF_KUNIT bool svc_rtc_should_divert(struct svc_xprt *xprt)
{
	struct svc_rtc_conn *conn = smp_load_acquire(&xprt->xpt_rtc);
	const struct svc_rtc_ops *ops;
	bool want;

	if (likely(!conn))
		return false;
	if (READ_ONCE(xprt->xpt_flags) &
	    (BIT(XPT_CONN) | BIT(XPT_CLOSE) | BIT(XPT_HANDSHAKE) |
	     BIT(XPT_DEFERRED) | BIT(XPT_DEAD) | BIT(XPT_LISTENER)))
		return false;
	if (test_bit(SVC_RTC_STOPPING, &conn->flags))
		return false;

	rcu_read_lock();
	ops = rcu_dereference(xprt->xpt_server->sv_rtc);
	want = ops && ops->want(xprt);
	rcu_read_unlock();
	/*
	 * The hook wants some calls, but this connection's last one peeked
	 * was not among them (an NFSv3 WRITE with only READs served): its
	 * calls go to a thread with no work-item hop until a thread receives
	 * one the hook would serve (svc_rtc_note_call()).
	 */
	if (want && test_bit(SVC_RTC_THREAD_CALLS, &conn->flags)) {
		this_cpu_inc(svc_rtc_undiverted);
		return false;
	}
	return want;
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_should_divert);

/* @cpu is online, not in @ex, and in @allowed when that is not NULL. */
static bool svc_rtc_cpu_eligible(int cpu, const struct cpumask *ex,
				 const struct cpumask *online,
				 const struct cpumask *allowed)
{
	return cpumask_test_cpu(cpu, online) && !cpumask_test_cpu(cpu, ex) &&
	       (!allowed || cpumask_test_cpu(cpu, allowed));
}

/*
 * svc_rtc_cpus: the CPUs a connection's work item may be placed on, for
 * example the CPUs the service's threads are pinned to, so that the work
 * items stay off CPUs that run the network's interrupts and softirqs,
 * receive and transmit alike (the NIC interrupt CPUs are left out in any
 * case).
 * Empty, the default, places over every CPU of the receive's node.  A
 * placement that finds none of these CPUs eligible places as if it were
 * empty.  A connection already placed outside the set is placed again at
 * its next receive.  The mask is written without excluding a placement
 * that reads it: a torn read gives one less ideal pick, which the next
 * receive corrects.
 */
static struct cpumask svc_rtc_cpus_mask;
static bool svc_rtc_cpus_set __read_mostly;

static int svc_rtc_cpus_param_set(const char *val,
				  const struct kernel_param *kp)
{
	cpumask_var_t mask;
	int ret;

	if (!zalloc_cpumask_var(&mask, GFP_KERNEL))
		return -ENOMEM;
	ret = cpulist_parse(strim((char *)val), mask);
	if (!ret) {
		cpumask_copy(&svc_rtc_cpus_mask, mask);
		WRITE_ONCE(svc_rtc_cpus_set, !cpumask_empty(mask));
	}
	free_cpumask_var(mask);
	return ret;
}

static int svc_rtc_cpus_param_get(char *buffer, const struct kernel_param *kp)
{
	if (!READ_ONCE(svc_rtc_cpus_set))
		return sysfs_emit(buffer, "\n");
	return sysfs_emit(buffer, "%*pbl\n", cpumask_pr_args(&svc_rtc_cpus_mask));
}

static const struct kernel_param_ops svc_rtc_cpus_ops = {
	.set = svc_rtc_cpus_param_set,
	.get = svc_rtc_cpus_param_get,
};
module_param_cb(svc_rtc_cpus, &svc_rtc_cpus_ops, NULL, 0644);
MODULE_PARM_DESC(svc_rtc_cpus,
		 "CPUs (a list) the run-to-completion work items may be placed on (empty: every CPU of the receive's node but the NIC interrupt CPUs)");

static const struct cpumask *svc_rtc_allowed(void)
{
	return READ_ONCE(svc_rtc_cpus_set) ? &svc_rtc_cpus_mask : NULL;
}

/*
 * svc_rtc_send_more: send a FIFO reply that has another after it with
 * MSG_MORE, so that small replies share segments and skbs instead of
 * each going to the device on its own.  Another follows when the FIFO
 * holds more or the connection has calls parked on async I/O, each of
 * whose completions runs the work item again; the transport adds
 * MSG_MORE only while the socket has data in flight, so that the ACK of
 * it pushes a tail left waiting.  A reply with none after it is sent
 * without, which pushes the tail.
 */
static bool svc_rtc_send_more __read_mostly;
module_param(svc_rtc_send_more, bool, 0644);
MODULE_PARM_DESC(svc_rtc_send_more,
		 "Send run-to-completion replies that have more after them with MSG_MORE (default N)");

/*
 * svc_rtc_send_max: the bytes a connection's TCP send queue (unsent and
 * unacknowledged) may hold before its work item takes another call.  A
 * READ's pages are held from the drive's write of them until the client
 * acknowledges them; a call left unread in the socket holds none.  Past
 * the bound the work item leaves the next call where it is and marks the
 * socket SOCK_NOSPACE, so TCP calls svc_write_space() as ACKs shrink the
 * queue, whose enqueue diverts here and receives again.  0, the default,
 * takes the next call whatever the queue holds.
 */
static unsigned int svc_rtc_send_max __read_mostly;
module_param(svc_rtc_send_max, uint, 0644);
MODULE_PARM_DESC(svc_rtc_send_max,
		 "Bytes a connection's TCP send queue may hold before its run-to-completion work item takes another call (0: no bound)");

/*
 * The bytes @conn holds against svc_rtc_send_max: its socket's send
 * queue, and the replies its parked calls have promised.  A READ's pages
 * are written by the drive while it is parked and wait for the NIC from
 * its completion until they are sent, so a reply counts from its call's
 * park: a connection then admits no READ whose data would only wait in
 * TCP, and the backlog stays as calls unread in the socket, which hold no
 * pages.  A reply counted twice between its send and its rqst's release
 * holds the next call back a little early, never late.
 */
static unsigned long svc_rtc_held(struct svc_rtc_conn *conn, struct sock *sk)
{
	return READ_ONCE(sk->sk_wmem_queued) +
	       atomic_long_read(&conn->parked_bytes);
}

/*
 * Whether @conn holds @max bytes or more.  If it does, the socket is
 * marked SOCK_NOSPACE, so that TCP calls svc_write_space() as ACKs shrink
 * the queue, and svc_rtc_unpark() enqueues as promises are given back.
 */
static bool svc_rtc_sk_full(struct svc_rtc_conn *conn, unsigned int max)
{
	struct svc_sock *svsk = container_of(conn->xprt, struct svc_sock,
					     sk_xprt);
	struct sock *sk = svsk->sk_sk;

	if (svc_rtc_held(conn, sk) < max)
		return false;
	set_bit(SOCK_NOSPACE, &sk->sk_socket->flags);
	/* An ACK or unpark before the mark was seen kicks no one. */
	smp_mb__after_atomic();
	return svc_rtc_held(conn, sk) >= max;
}

static bool svc_rtc_send_full(struct svc_rtc_conn *conn)
{
	unsigned int max = READ_ONCE(svc_rtc_send_max);

	if (!max || !svc_rtc_sk_full(conn, max))
		return false;
	this_cpu_inc(svc_rtc_send_full_n);
	return true;
}

/**
 * svc_rtc_has_wspace - Whether the send bound leaves a connection room
 * @xprt: connected TCP transport
 *
 * svc_tcp_has_wspace() asks this before it reads SOCK_NOSPACE.  The
 * mark a held-back receive set is cleared by sk_stream_write_space()
 * on the first ACK that leaves the queue writable by TCP's own measure
 * (free space at least half of what is queued), far over the bound, and
 * svc_write_space() then enqueues.  Were that enqueue to find write
 * space, every such ACK would divert and run the work item only for it
 * to hold the receive back again.  Report no write space while the
 * queue is at or over the bound, and mark the socket again so that the
 * next ACK calls back.
 *
 * Return: %false while a connection with a work item holds
 * svc_rtc_send_max or more (svc_rtc_held()), else %true.
 */
bool svc_rtc_has_wspace(struct svc_xprt *xprt)
{
	unsigned int max = READ_ONCE(svc_rtc_send_max);
	struct svc_rtc_conn *conn;

	if (likely(!max))
		return true;
	conn = READ_ONCE(xprt->xpt_rtc);
	if (!conn || !svc_rtc_sk_full(conn, max))
		return true;
	this_cpu_inc(svc_rtc_send_nospace_n);
	return false;
}

#if IS_ENABLED(CONFIG_SUNRPC_SVC_RTC_KUNIT_TEST)
/* KUnit: set svc_rtc_send_max, returning what it was. */
unsigned int svc_rtc_kunit_send_max(unsigned int bytes)
{
	return xchg(&svc_rtc_send_max, bytes);
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_kunit_send_max);

/* KUnit: the receives held back for a full send queue, over every CPU. */
u64 svc_rtc_kunit_send_full(void)
{
	u64 sum = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		sum += READ_ONCE(per_cpu(svc_rtc_send_full_n, cpu));
	return sum;
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_kunit_send_full);
#endif

/*
 * Leave the next call in the socket while the send queue is full.  The
 * work item owns the transport (XPT_BUSY, taken by svc_xprt_enqueue()
 * before it diverted here) until a receive releases it; a receive held
 * back must release it too, or no enqueue (new data, write space, close)
 * reaches the transport again.  The pass releases it last, after its
 * sends.  The enqueue after the release finds no write space
 * (svc_rtc_send_full() set SOCK_NOSPACE) and does nothing, unless an ACK
 * cleared the mark in the meantime, whose write-space enqueue found the
 * transport still busy: then it takes the transport back here.
 */
static void svc_rtc_hold_recv(struct svc_xprt *xprt)
{
	smp_mb__before_atomic();
	clear_bit(XPT_BUSY, &xprt->xpt_flags);
	svc_xprt_enqueue(xprt);
}

/* Move @conn's work item to @cpu, keeping the per-CPU counts. */
static void svc_rtc_set_cpu(struct svc_rtc_conn *conn, int cpu)
{
	int old = xchg(&conn->cpu, cpu);

	if (old == cpu)
		return;
	if (cpu >= 0)
		atomic_inc(per_cpu_ptr(&svc_rtc_placed, cpu));
	if (old >= 0)
		atomic_dec(per_cpu_ptr(&svc_rtc_placed, old));
}

/*
 * The eligible CPU of @node holding the fewest work items, the scan
 * starting at a hash of @key so that ties spread.  -1 when none is
 * eligible.  Placements that race may pick the same CPU; the count is
 * raised only by svc_rtc_set_cpu(), so the next one sees it.
 */
static int svc_rtc_pick_least(const void *key, const struct cpumask *node,
			      const struct cpumask *ex,
			      const struct cpumask *online,
			      const struct cpumask *allowed)
{
	unsigned int n = cpumask_weight(node), start, i;
	int cpu, best = -1, least = INT_MAX;

	if (!n)
		return -1;
	start = hash_ptr(key, 32) % n;
	i = 0;
	for_each_cpu(cpu, node) {
		if (i++ == start)
			break;
	}
	/* Two laps from @cpu: [start, end) then [first, start). */
	for (i = 0; i < n; i++) {
		int placed;

		if (cpu >= nr_cpu_ids)
			cpu = cpumask_first(node);
		if (svc_rtc_cpu_eligible(cpu, ex, online, allowed)) {
			placed = atomic_read(per_cpu_ptr(&svc_rtc_placed, cpu));
			if (placed < least) {
				least = placed;
				best = cpu;
				if (!placed)
					break;
			}
		}
		cpu = cpumask_next(cpu, node);
	}
	return best;
}

/**
 * svc_rtc_place - Place the connection's work on its home CPU
 * @serv: service of @conn
 * @conn: connection taking a receive kick
 * @rx_cpu: CPU of the receive
 * @softirq: the receive was taken in the RX softirq
 *
 * Each connection has one home CPU, chosen by count: the CPU holding the
 * fewest connections on the node of the connection's receives, outside
 * svc_rtc_napi_mask.  Receives mark nothing, so receive steering (RPS,
 * RFS) on or off makes no difference to it, and the softirq path writes
 * no shared state while the home stands.
 *
 * The connection keeps its CPU unless that CPU went offline, is not on
 * the node of this softirq receive (it was first placed from process
 * context, or its queue's interrupt or steering moved to another node),
 * or is a CPU it may not use while the node has one it may.  The tiers:
 * svc_rtc_cpus off the NAPI CPUs; any CPU off the NAPI CPUs; any CPU of
 * the node; @rx_cpu.  A CPU that passes the first tier holding any CPU
 * is kept, so a node with nothing better never re-picks.  Enqueues from
 * process context (svc_xprt_received() after a recvfrom, socket backlog
 * processing, svc_reserve(), write space) keep the connection's CPU,
 * placing only a connection not yet placed, on the node of the CPU they
 * run on; the first softirq receive corrects that node.
 *
 * Return: the connection's work CPU.
 */
VISIBLE_IF_KUNIT int svc_rtc_place(struct svc_serv *serv,
				   struct svc_rtc_conn *conn, int rx_cpu,
				   bool softirq)
{
	const struct cpumask *allowed = svc_rtc_allowed();
	const struct cpumask *node;
	int cpu = READ_ONCE(conn->cpu), pick, tier;
	bool have = cpu >= 0 && cpu_online(cpu);

	if (have && !softirq)
		return cpu;
	node = cpumask_of_node(cpu_to_node(rx_cpu));
	if (have && !cpumask_test_cpu(cpu, node))
		have = false;
	for (tier = allowed ? 0 : 1; tier < 3; tier++) {
		const struct cpumask *al = tier ? NULL : allowed;
		const struct cpumask *ex = tier < 2 ? &svc_rtc_napi_mask :
						      cpu_none_mask;

		if (have && svc_rtc_cpu_eligible(cpu, ex, cpu_online_mask, al))
			return cpu;
		pick = svc_rtc_pick_least(conn->xprt, node, ex,
					  cpu_online_mask, al);
		if (pick >= 0)
			goto set;
	}
	pick = rx_cpu;
set:
	svc_rtc_set_cpu(conn, pick);
	return pick;
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_place);

static bool svc_rtc_divert(struct svc_xprt *xprt)
{
	struct svc_rtc_conn *conn;

	if (!svc_rtc_should_divert(xprt))
		return false;
	conn = xprt->xpt_rtc;
	svc_rtc_stat_inc(diverted);
	/* Run on the home CPU, on this receive's node, off the NAPI CPUs. */
	svc_rtc_place(xprt->xpt_server, conn, raw_smp_processor_id(),
		      in_serving_softirq());
	set_bit(SVC_RTC_RECV, &conn->flags);
	/*
	 * Re-diverted by the receive of this connection's own pass (its
	 * svc_xprt_received() found more data): that pass takes the next
	 * call itself, without queueing its work item again.  Only the
	 * pass runs in task context with the active work item as its
	 * current work, and it checks SVC_RTC_AGAIN last.
	 */
	if (in_task() && current_work() == READ_ONCE(conn->active)) {
		set_bit(SVC_RTC_AGAIN, &conn->flags);
		return true;
	}
	svc_rtc_kick(conn);
	return true;
}

/**
 * svc_rtc_recv_step - Decide what to do with a transport the work item owns
 * @xprt: transport; the work item holds its XPT_BUSY
 * @reason: OUT: why the transport is not served on the work item
 * @opsp: OUT (may be NULL): the hook, when the verdict is %SVC_RTC_FAST
 *
 * Return: %SVC_RTC_THREAD to queue @xprt on a thread (XPT_BUSY passes to
 * it), %SVC_RTC_WAIT to release @xprt until the rest of a partly received
 * call header (or the first bytes of a call, on an empty socket) arrives, or %SVC_RTC_IDLE when @xprt is dead (XPT_BUSY
 * stays set, as on any dead transport).
 */
VISIBLE_IF_KUNIT enum svc_rtc_verdict
svc_rtc_recv_step(struct svc_xprt *xprt, enum svc_rtc_reason *reason,
		  const struct svc_rtc_ops **opsp)
{
	const struct svc_rtc_ops *ops;
	struct svc_call_peek pk;
	bool want = false;

	if (test_bit(SVC_RTC_STOPPING, &xprt->xpt_rtc->flags) ||
	    test_bit(XPT_DEAD, &xprt->xpt_flags)) {
		*reason = SVC_RTC_FB_STOPPING;
		return SVC_RTC_IDLE;
	}
	if (READ_ONCE(xprt->xpt_flags) &
	    (BIT(XPT_CONN) | BIT(XPT_CLOSE) | BIT(XPT_HANDSHAKE) |
	     BIT(XPT_DEFERRED))) {
		*reason = SVC_RTC_FB_XPRT_STATE;
		return SVC_RTC_THREAD;
	}

	rcu_read_lock();
	ops = rcu_dereference(xprt->xpt_server->sv_rtc);
	if (ops)
		want = ops->want(xprt);
	rcu_read_unlock();

	if (!ops) {
		*reason = SVC_RTC_FB_NO_HOOK;
		return SVC_RTC_THREAD;
	}
	if (!want) {
		*reason = SVC_RTC_FB_DECLINED;
		return SVC_RTC_THREAD;
	}
	/*
	 * Classify the next call from its header, peeked without
	 * consuming it: a call the hook does not serve goes to a thread
	 * with nothing received, so the thread's receive is the only one.
	 * @ops stays valid after rcu_read_unlock(): this run holds
	 * sv_rtc_ref, which svc_rtc_unregister() waits for.
	 */
	if (!xprt->xpt_ops || !xprt->xpt_ops->xpo_peek_call) {
		*reason = SVC_RTC_FB_NO_PEEK;
		return SVC_RTC_THREAD;
	}
	switch (xprt->xpt_ops->xpo_peek_call(xprt, &pk)) {
	case 0:
		break;
	case -ENODATA:
		*reason = SVC_RTC_FB_EMPTY;
		return SVC_RTC_WAIT;
	case -EINPROGRESS:
		*reason = SVC_RTC_FB_PARTIAL;
		return SVC_RTC_WAIT;
	default:
		*reason = SVC_RTC_FB_NO_PEEK;
		return SVC_RTC_THREAD;
	}
	if (!ops->want_call || !ops->want_call(xprt, &pk)) {
		set_bit(SVC_RTC_THREAD_CALLS, &xprt->xpt_rtc->flags);
		*reason = SVC_RTC_FB_NOT_FAST;
		return SVC_RTC_THREAD;
	}
	svc_rtc_stat_inc(read_offered);
	/* Other flavors (GSS: upcalls, sequence windows) stay on threads. */
	if (pk.flavor != ops->flavor) {
		set_bit(SVC_RTC_THREAD_CALLS, &xprt->xpt_rtc->flags);
		*reason = SVC_RTC_FB_AUTH;
		return SVC_RTC_THREAD;
	}
	if (opsp)
		*opsp = ops;
	return SVC_RTC_FAST;
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_recv_step);

/* Take @conn's queued replies, oldest first, once the pending ones are sent. */
static bool svc_rtc_refill(struct svc_rtc_conn *conn)
{
	if (!conn->pending)
		conn->pending = llist_reverse_order(llist_del_all(&conn->sendq));
	return conn->pending;
}

/*
 * Release xpt_mutex after a FIFO batch.  A transport whose other senders
 * queue their replies for the mutex holder (TCP flat combining) hands
 * the holder's role to one of them, so none waits out its timeout behind
 * us; the work item itself sends no more than its budget.
 */
static void svc_rtc_send_unlock(struct svc_xprt *xprt)
{
	if (xprt->xpt_ops && xprt->xpt_ops->xpo_send_unlock)
		xprt->xpt_ops->xpo_send_unlock(xprt);
	else
		mutex_unlock(&xprt->xpt_mutex);
}

/*
 * S-0: the drain does not wait on xpt_mutex.  TCP holders (thread
 * senders, backchannel Calls, the rtc FIFO itself) release it through
 * svc_rtc_send_released(); a missing drain sets SVC_RTC_SEND_WANT, and
 * the next release clears it and kicks the work item.  Invariant: rtc
 * replies queued implies the work item is running or queued, or WANT is
 * set and a holder tests it after its unlock.  Store-then-check on both
 * sides: the drain sets WANT, then trylocks; a holder unlocks, then
 * tests WANT (both with a full barrier between), so at least one of the
 * two sees the other.  Only the work item sets WANT.
 *
 * A win, the blocking lock or a dead drain clears the miss: the calls
 * counted since it are zeroed and WANT is cleared if set.
 */
static void svc_rtc_drain_won(struct svc_rtc_conn *conn)
{
	/* A plain test of our own earlier set; a stale 1 is harmless. */
	if (test_bit(SVC_RTC_SEND_WANT, &conn->flags) &&
	    test_and_clear_bit(SVC_RTC_SEND_WANT, &conn->flags))
		svc_s0_stat_inc(drain_self_clear);
	conn->drain_missed = false;
	conn->calls_since_miss = 0;
}

/* Take xpt_mutex for a live drain; false: missed, replies stay queued. */
static bool svc_rtc_drain_lock(struct svc_rtc_conn *conn)
{
	struct svc_xprt *xprt = conn->xprt;
	struct mutex *mutex = &xprt->xpt_mutex;

	/* Only TCP holders release through svc_rtc_send_released(). */
	if (!xprt->xpt_ops->xpo_send_unlock) {
		mutex_lock(mutex);
		goto won;
	}
	if (mutex_trylock(mutex))
		goto won;
	if (!test_and_set_bit(SVC_RTC_SEND_WANT, &conn->flags))
		svc_s0_stat_inc(drain_miss);
	/* Order the set before the trylock; pairs with the holder's unlock+mb. */
	smp_mb__after_atomic();
	if (!mutex_trylock(mutex)) {
		conn->drain_missed = true;
		return false;
	}
	svc_s0_stat_inc(drain_second_win);
won:
	svc_rtc_drain_won(conn);
	return true;
}

/**
 * svc_rtc_send_released - A TCP xpt_mutex holder has released it
 * @xprt: the transport
 *
 * The caller has a full barrier between its mutex_unlock() and this
 * call.  If a drain missed the mutex meanwhile, kick the work item to
 * drain again.
 */
void svc_rtc_send_released(struct svc_xprt *xprt)
{
	struct svc_rtc_conn *conn = READ_ONCE(xprt->xpt_rtc);

	if (conn && test_bit(SVC_RTC_SEND_WANT, &conn->flags) &&
	    test_and_clear_bit(SVC_RTC_SEND_WANT, &conn->flags)) {
		svc_s0_stat_inc(drain_recheck_hit);
		svc_rtc_kick(conn);
	}
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_send_released);

/* The connection is being torn down: its replies are released unsent. */
static bool svc_rtc_conn_dead(struct svc_rtc_conn *conn)
{
	return test_bit(SVC_RTC_STOPPING, &conn->flags) ||
	       test_bit(XPT_DEAD, &conn->xprt->xpt_flags);
}

static void svc_rtc_send_reply(struct svc_xprt *xprt,
			       struct svc_rtc_send *send, bool dead);
static void svc_rtc_rqst_release(struct svc_rtc_rqst *r);

/*
 * Send up to @max of a live drain's replies with one call to the
 * transport (xpo_sendto_batch), xpt_mutex held, then release them.  On
 * TCP their records leave in one sendmsg, so a pass's replies go to the
 * device as one multi-segment skb rather than one skb a segment.
 * @more_on is svc_rtc_send_more.  Return: the number of replies sent.
 */
static unsigned int svc_rtc_send_batch(struct svc_rtc_conn *conn,
				       unsigned int max, bool more_on)
{
	struct svc_rqst *rqstps[SVC_RTC_SEND_BUDGET];
	struct svc_rtc_rqst *rs[SVC_RTC_SEND_BUDGET];
	int status[SVC_RTC_SEND_BUDGET];
	struct svc_xprt *xprt = conn->xprt;
	unsigned int n = 0, i;
	bool more;

	max = min_t(unsigned int, max, SVC_RTC_SEND_BUDGET);
	while (n < max && svc_rtc_refill(conn)) {
		struct svc_rtc_send *send = llist_entry(conn->pending,
							struct svc_rtc_send,
							node);

		if (send->fn != svc_rtc_send_reply)
			break;
		conn->pending = send->node.next;
		rs[n] = container_of(send, struct svc_rtc_rqst, send);
		rqstps[n] = rs[n]->rqstp;
		n++;
	}
	if (!n)
		return 0;
	/* as svc_rtc_drain_sends() decides it for one reply */
	more = more_on && (conn->pending || !llist_empty(&conn->sendq) ||
			   atomic_read(&conn->parked));
	xprt->xpt_ops->xpo_sendto_batch(xprt, rqstps, n, more_on, more,
					status);
	if (more_on)
		this_cpu_add(svc_rtc_send_more_n, n - 1 + more);
	for (i = 0; i < n; i++) {
		trace_svc_send(rqstps[i], status[i]);
		if (status[i] >= 0)
			svc_rtc_stat_inc(fast_completed);
		rs[i]->queued = false;
		svc_rtc_rqst_release(rs[i]);
	}
	return n;
}

/**
 * svc_rtc_drain_sends - Send (or, if @dead, release) queued replies
 * @conn: the transport's work item; called from it or with it idle
 * @dead: release every queued reply without sending
 *
 * Replies go out in the order they were queued.  A live drain sends at
 * most %SVC_RTC_SEND_BUDGET replies under one hold of xpt_mutex and
 * leaves the rest for the next pass; a dead drain releases them all.
 * A live drain that finds the connection stopping between two replies
 * releases the rest as a dead one would: each send may wait out the
 * socket's send timeout, and svc_rtc_xprt_stop() waits for the drain.
 * On TCP a live drain never waits on xpt_mutex: if it misses it (twice,
 * svc_rtc_drain_lock()) it sends nothing and sets @conn->drain_missed;
 * the holder's release kicks the work item.
 *
 * Return: the number of replies handled.
 */
VISIBLE_IF_KUNIT unsigned int svc_rtc_drain_sends(struct svc_rtc_conn *conn,
						  bool dead)
{
	unsigned int budget = dead ? UINT_MAX : SVC_RTC_SEND_BUDGET;
	bool more = READ_ONCE(svc_rtc_send_more);
	struct svc_xprt *xprt = conn->xprt;
	unsigned int n = 0;

	if (!svc_rtc_refill(conn)) {
		svc_rtc_drain_count(conn, 0);
		return 0;
	}
	if (dead)
		svc_rtc_drain_won(conn);
	else if (!svc_rtc_drain_lock(conn))
		return 0;
	if (!dead && xprt->xpt_ops->xpo_sendto_batch &&
	    !svc_rtc_conn_dead(conn))
		n = svc_rtc_send_batch(conn, budget, more);
	/* one by one: whatever the batch did not take */
	while (n < budget && svc_rtc_refill(conn)) {
		struct llist_node *node = conn->pending;
		struct svc_rtc_send *send;

		if (!dead && svc_rtc_conn_dead(conn)) {
			svc_s0_stat_batch(n);
			svc_rtc_send_unlock(xprt);
			dead = true;
			budget = UINT_MAX;
		}
		conn->pending = node->next;
		send = llist_entry(node, struct svc_rtc_send, node);
		/* a pass follows for each of these; see svc_rtc_send_more */
		if (!dead && more &&
		    (conn->pending || !llist_empty(&conn->sendq) ||
		     atomic_read(&conn->parked)))
			set_bit(SVC_RTC_SEND_MORE, &conn->flags);
		else
			clear_bit(SVC_RTC_SEND_MORE, &conn->flags);
		send->fn(xprt, send, dead);
		n++;
	}
	clear_bit(SVC_RTC_SEND_MORE, &conn->flags);
	if (!dead) {
		svc_s0_stat_batch(n);
		svc_rtc_send_unlock(xprt);
	}

	svc_rtc_stat_add(sends, n);
	svc_rtc_stat_inc(send_batches);
	svc_rtc_drain_count(conn, n);
	return n;
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_drain_sends);

static void svc_rtc_fast(struct svc_rtc_conn *conn);
static void svc_rtc_run_completions(struct svc_rtc_conn *conn);
static void svc_rtc_handoff_drain(struct svc_serv *serv);
static void svc_rtc_pool_free(struct svc_rtc_pool *pool);
static void svc_rtc_pool_fill(struct work_struct *work);
static void svc_rtc_pool_decay(struct work_struct *work);
static void svc_rtc_rebalance(struct work_struct *work);

/*
 * A connection moved to another CPU (svc_rtc_place(), svc_rtc_rebalance())
 * runs there from its next queue.  But a work item queued while it runs
 * is queued where it runs, so the workqueue never runs it on two CPUs at
 * once, and a busy connection's work item is kicked again before each
 * pass ends: queued to its new CPU, it would run on the old one for good.
 * So a pass on the wrong CPU does no work.  It makes the connection's
 * other work item the one kicks queue and queues that, which is not
 * running anywhere, on the connection's CPU with this pass's pin.  A
 * pass of the other one already queued, from before an earlier move,
 * finds it is no longer the active one and only kicks the active one.
 * Not while stopping: svc_rtc_xprt_stop() waits on a final pass.
 *
 * Returns true when this pass is to do nothing more.
 */
static bool svc_rtc_move(struct svc_rtc_conn *conn, struct work_struct *work)
{
	struct svc_xprt *xprt = conn->xprt;
	struct work_struct *next;
	int cpu;

	if (work != READ_ONCE(conn->active)) {
		svc_rtc_kick(conn);
		svc_rtc_run_done(xprt);
		return true;
	}
	cpu = READ_ONCE(conn->cpu);
	if (cpu < 0 || cpu == raw_smp_processor_id() || !cpu_online(cpu) ||
	    test_bit(SVC_RTC_STOPPING, &conn->flags))
		return false;
	next = work == &conn->work ? &conn->work_alt : &conn->work;
	WRITE_ONCE(conn->active, next);
	if (!queue_work_on(cpu, xprt->xpt_server->sv_rtc_wq, next))
		svc_rtc_run_done(xprt);
	return true;
}

/*
 * Calls one pass receives at most.  The receive of each re-diverts the
 * connection while more data is queued; up to this many the pass takes
 * the next one itself rather than queueing its work item again, so
 * other connections' work on the CPU waits at most this many calls.
 */
#define SVC_RTC_RECV_BUDGET	4

/*
 * One work item per connection: finish completed async calls (encode and
 * queue their replies), take the next receive (and, while the receive
 * re-diverts to this pass, the ones after it), then send the FIFO.
 */
static void svc_rtc_pass(struct svc_rtc_conn *conn, struct work_struct *work)
{
	struct svc_xprt *xprt = conn->xprt;
	unsigned int recvs = SVC_RTC_RECV_BUDGET;
	enum svc_rtc_reason reason;
	bool capped = false;
	bool hold = false;
	bool dead;

	if (svc_rtc_move(conn, work))
		return;
	svc_rtc_stat_inc(runs);
again:
	svc_rtc_run_completions(conn);

	/*
	 * S-0 cap: after a drain miss take at most SVC_RTC_MISS_CALLS calls,
	 * so rqsts held stay within those in flight at the miss plus the
	 * cap.  Tested before RECV is cleared: XPT_BUSY stays ours and RECV
	 * set, so nothing requeues; the holder's release kicks the pass that
	 * drains, zeroes the count and receives.
	 */
	if (conn->drain_missed &&
	    conn->calls_since_miss >= SVC_RTC_MISS_CALLS) {
		if (test_bit(SVC_RTC_RECV, &conn->flags))
			svc_s0_stat_inc(drain_rx_hold);
		capped = true;
		goto sends;
	}
	if (test_and_clear_bit(SVC_RTC_RECV, &conn->flags)) {
		if (svc_rtc_send_full(conn)) {
			hold = true;
			goto sends;
		}
		switch (svc_rtc_recv_step(xprt, &reason, NULL)) {
		case SVC_RTC_THREAD:
			conn->calls_since_miss += conn->drain_missed;
			svc_rtc_stat_inc(fallback[reason]);
			svc_xprt_enqueue_thread(xprt);
			break;
		case SVC_RTC_FAST:
			conn->calls_since_miss += conn->drain_missed;
			svc_rtc_fast(conn);
			break;
		case SVC_RTC_WAIT:
			/* Released last, as a held receive is. */
			svc_rtc_stat_inc(fallback[reason]);
			hold = true;
			break;
		default:
			svc_rtc_stat_inc(fallback[reason]);
			break;
		}
	}
	/* The receive re-diverted to this pass: take the next call here. */
	if (--recvs && test_and_clear_bit(SVC_RTC_AGAIN, &conn->flags))
		goto again;

sends:
	dead = svc_rtc_conn_dead(conn);
	svc_rtc_drain_sends(conn, dead);
	/* Capped and now won (a dead drain counts): receive on the kept RECV. */
	if (capped && !conn->drain_missed) {
		capped = false;
		goto again;
	}

	/*
	 * Replies left over the send budget go out on the next pass.  That
	 * includes replies queued on sendq while this pass sent a full
	 * budget from pending: svc_rtc_queue_reply() does not kick, and the
	 * svc_rtc_queue_send() kick that queued them may have been absorbed
	 * by this pass, so nothing else runs the work for them.  A dead
	 * drain left nothing; a reply queued since was queued with a kick.
	 * A drain that missed xpt_mutex is kicked by the holder's release:
	 * kicking here would requeue the pass for the whole hold.
	 */
	if (!dead && !conn->drain_missed &&
	    (conn->pending || !llist_empty(&conn->sendq))) {
		svc_rtc_stat_inc(budget_exhausted);
		svc_rtc_kick(conn);
	}
	/* Last: once released, the transport can be another's. */
	if (hold)
		svc_rtc_hold_recv(xprt);
	/*
	 * A re-divert this pass did not take (its receive budget spent, or
	 * one made since) is queued as svc_rtc_divert() would have.
	 */
	if (test_and_clear_bit(SVC_RTC_AGAIN, &conn->flags))
		svc_rtc_kick(conn);
	svc_rtc_run_done(xprt);
}

static void svc_rtc_work(struct work_struct *work)
{
	svc_rtc_pass(container_of(work, struct svc_rtc_conn, work), work);
}

static void svc_rtc_work_alt(struct work_struct *work)
{
	svc_rtc_pass(container_of(work, struct svc_rtc_conn, work_alt), work);
}

/**
 * svc_rtc_xprt_attach - Give a connected transport a work item
 * @xprt: new transport, not yet visible to svc_xprt_enqueue()
 * @gfp: allocation flags
 */
VISIBLE_IF_KUNIT int svc_rtc_xprt_attach(struct svc_xprt *xprt, gfp_t gfp)
{
	struct svc_rtc_conn_counted *cc;
	struct svc_rtc_conn *conn;

	cc = kzalloc(sizeof(*cc), gfp);
	if (!cc)
		return -ENOMEM;
	conn = &cc->conn;
	INIT_WORK(&conn->work, svc_rtc_work);
	INIT_WORK(&conn->work_alt, svc_rtc_work_alt);
	conn->active = &conn->work;
	conn->xprt = xprt;
	conn->cpu = -1;
	init_llist_head(&conn->sendq);
	init_llist_head(&conn->done);
	svc_reply_tx_attach(conn, gfp);
	spin_lock_bh(&svc_rtc_conns_lock);
	list_add_tail(&cc->node, &svc_rtc_conns);
	spin_unlock_bh(&svc_rtc_conns_lock);
	smp_store_release(&xprt->xpt_rtc, conn);
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_xprt_attach);

/**
 * svc_rtc_xprt_stop - Stop a dead transport's work item
 * @xprt: transport marked XPT_DEAD
 *
 * Runs a final pass that releases every queued reply unsent and waits
 * for it.  A reply queued later is released by the pass it queues, which
 * holds its own xprt reference.
 */
VISIBLE_IF_KUNIT void svc_rtc_xprt_stop(struct svc_xprt *xprt)
{
	struct svc_rtc_conn *conn = xprt->xpt_rtc;

	if (!conn)
		return;
	set_bit(SVC_RTC_STOPPING, &conn->flags);
	smp_mb__after_atomic();
	/*
	 * Only the work item touches conn->pending: run one more pass,
	 * which sees STOPPING and releases every queued reply unsent.
	 */
	svc_rtc_kick(conn);
	/*
	 * A pass that began before STOPPING was seen may move the work item
	 * once (svc_rtc_move()); the final pass is then the other one's.
	 */
	flush_work(&conn->work);
	flush_work(&conn->work_alt);
	flush_work(&conn->work);
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_xprt_stop);

/* Free the work item when the transport is freed: no run can be queued. */
VISIBLE_IF_KUNIT void svc_rtc_xprt_detach(struct svc_xprt *xprt)
{
	struct svc_rtc_conn *conn = xprt->xpt_rtc;
	struct svc_rtc_conn_counted *cc;

	if (!conn)
		return;
	/* Every pool rqst holds an xprt ref until its reply is released. */
	WARN_ON_ONCE(!llist_empty(&conn->sendq) || conn->pending ||
		     !llist_empty(&conn->done));
	svc_rtc_set_cpu(conn, -1);
	xprt->xpt_rtc = NULL;
	svc_reply_tx_detach(conn);
	cc = container_of(conn, struct svc_rtc_conn_counted, conn);
	spin_lock_bh(&svc_rtc_conns_lock);
	list_del(&cc->node);
	spin_unlock_bh(&svc_rtc_conns_lock);
	kfree(cc);
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_xprt_detach);

/**
 * svc_rtc_queue_send - Queue a reply for the transport's work item to send
 * @xprt: transport; the caller holds a reference
 * @send: reply; @send->fn is called exactly once
 */
void svc_rtc_queue_send(struct svc_xprt *xprt, struct svc_rtc_send *send)
{
	struct svc_rtc_conn *conn = READ_ONCE(xprt->xpt_rtc);

	if (WARN_ON_ONCE(!conn)) {
		send->fn(xprt, send, true);
		return;
	}
	xprt = svc_rtc_pin(conn);	/* before the send can be consumed */
	llist_add(&send->node, &conn->sendq);
	svc_rtc_published(conn->xprt);
	svc_rtc_queue_pinned(conn, xprt);
}
EXPORT_SYMBOL_GPL(svc_rtc_queue_send);

/*
 * Give @serv its work-item queue: per-CPU, so a connection's work stays on
 * the one CPU svc_rtc_place() chose for it, and WQ_MEM_RECLAIM, because
 * sending NFS replies can be what frees memory.  It outlives
 * svc_rtc_unregister() (work items of live connections may still send)
 * and is freed with the service, after every transport is gone.  So does
 * the in-use count sv_rtc_ref, which every work pass of a connection
 * takes: svc_rtc_unregister() kills it and a later svc_rtc_register()
 * revives it.
 *
 * PERCPU_REF_ALLOW_REINIT: without it the kill's RCU callback frees the
 * per-CPU counters (__percpu_ref_exit()), and percpu_ref_resurrect() in a
 * later svc_rtc_register() would hit BUG_ON(!percpu_count) in
 * __percpu_ref_switch_to_percpu().  With it the counters live until
 * percpu_ref_exit() in svc_rtc_serv_destroy().
 */
VISIBLE_IF_KUNIT int svc_rtc_serv_prepare(struct svc_serv *serv)
{
	if (serv->sv_rtc_wq)
		return 0;
	if (percpu_ref_init(&serv->sv_rtc_ref, svc_rtc_ref_release,
			    PERCPU_REF_ALLOW_REINIT, GFP_KERNEL))
		return -ENOMEM;
	serv->sv_rtc_ref_released = false;
	if (SVC_RTC_KUNIT_MIRROR) {
		serv->sv_rtc_active = alloc_percpu(int);
		if (!serv->sv_rtc_active)
			goto out_ref;
	}
	serv->sv_rtc_wq = alloc_workqueue("svc_rtc", WQ_MEM_RECLAIM | WQ_PERCPU,
					  0);
	if (!serv->sv_rtc_wq)
		goto out_active;
	return 0;

out_active:
	free_percpu(serv->sv_rtc_active);
	serv->sv_rtc_active = NULL;
out_ref:
	percpu_ref_exit(&serv->sv_rtc_ref);
	return -ENOMEM;
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_serv_prepare);

/**
 * svc_rtc_serv_destroy - Release a service's run-to-completion resources
 * @serv: service with no transports left
 */
void svc_rtc_serv_destroy(struct svc_serv *serv)
{
	/* An error path may destroy a serv its owner registered. */
	if (rcu_access_pointer(serv->sv_rtc) || serv->sv_rtc_pool)
		svc_rtc_unregister(serv);
	if (serv->sv_rtc_wq) {
		destroy_workqueue(serv->sv_rtc_wq);
		serv->sv_rtc_wq = NULL;
		/*
		 * No transport is left, so no run or rqst holds a count, and
		 * no putter may still be inside percpu_ref_put().  The kill's
		 * own put ran before the release that svc_rtc_unregister()
		 * waited for.  A later put, from a run of a connection that
		 * outlived the kill, came from a work item (flushed by
		 * destroy_workqueue() above) or an nfsd thread (stopped
		 * before svc_destroy()).
		 */
		percpu_ref_exit(&serv->sv_rtc_ref);
		free_percpu(serv->sv_rtc_active);
		serv->sv_rtc_active = NULL;
	}
}
EXPORT_SYMBOL_GPL(svc_rtc_serv_destroy);

/**
 * svc_rtc_register - Register a run-to-completion offer hook
 * @serv: service
 * @ops: hook; must stay valid until svc_rtc_unregister() returns
 *
 * Transports accepted from now on get a work item.  Register before
 * listeners are opened so every connection has one.  A registration
 * after svc_rtc_unregister() revives the in-use count that it killed.
 *
 * Return: 0, or -EBUSY if a hook is already registered.
 */
int svc_rtc_register(struct svc_serv *serv, const struct svc_rtc_ops *ops)
{
	struct svc_rtc_pool *pool;
	unsigned int i;
	int ret;

	pool = kzalloc(sizeof(*pool), GFP_KERNEL);
	if (!pool)
		return -ENOMEM;
	pool->ops = ops;
	pool->serv = serv;
	lwq_init(&pool->free);
	pool->nshard = nr_cpu_ids;
	pool->shard = kcalloc(pool->nshard, sizeof(*pool->shard), GFP_KERNEL);
	if (!pool->shard) {
		kfree(pool);
		return -ENOMEM;
	}
	for (i = 0; i < pool->nshard; i++)
		lwq_init(&pool->shard[i].free);
	INIT_LIST_HEAD(&pool->all);
	INIT_WORK(&pool->fill, svc_rtc_pool_fill);
	INIT_DELAYED_WORK(&pool->decay, svc_rtc_pool_decay);
	INIT_DELAYED_WORK(&pool->rebalance, svc_rtc_rebalance);
	svc_rtc_napi_scan();

	mutex_lock(&svc_rtc_mutex);
	ret = svc_rtc_serv_prepare(serv);
	if (!ret && (rcu_access_pointer(serv->sv_rtc) || serv->sv_rtc_pool))
		ret = -EBUSY;
	/*
	 * The previous svc_rtc_unregister() returned after the release: the
	 * killed ref is in atomic mode, as percpu_ref_resurrect() needs.
	 */
	if (!ret && percpu_ref_is_dying(&serv->sv_rtc_ref)) {
		WRITE_ONCE(serv->sv_rtc_ref_released, false);
		percpu_ref_resurrect(&serv->sv_rtc_ref);
	}
	if (!ret) {
		serv->sv_rtc_pool = pool;
		rcu_assign_pointer(serv->sv_rtc, ops);
	}
	mutex_unlock(&svc_rtc_mutex);
	if (ret) {
		kfree(pool->shard);
		kfree(pool);
	} else {
		queue_delayed_work(system_dfl_wq, &pool->rebalance, HZ);
	}
	/* The pool stays empty until svc_rtc_pool_arm(). */
	return ret;
}
EXPORT_SYMBOL_GPL(svc_rtc_register);

/* How often svc_rtc_unregister() reports a wait that has not ended. */
#define SVC_RTC_WAIT_REPORT	(10 * HZ)

/**
 * svc_rtc_unregister - Remove the offer hook and wait for its users
 * @serv: service
 *
 * On return no work item runs the hook or holds a run or pool rqst of
 * @serv; later svc_xprt_enqueue() calls go straight to threads.  A run
 * pinned on the dead ref after that is joined by svc_rtc_serv_destroy().
 * It may be called again after it returned: the ref is already killed
 * and released, so the second call returns at once.
 */
void svc_rtc_unregister(struct svc_serv *serv)
{
	unsigned long start = jiffies, next = start + SVC_RTC_WAIT_REPORT;
	struct svc_rtc_pool *pool;

	mutex_lock(&svc_rtc_mutex);
	RCU_INIT_POINTER(serv->sv_rtc, NULL);
	mutex_unlock(&svc_rtc_mutex);
	synchronize_rcu();
	/*
	 * Every run and pool rqst in use holds sv_rtc_ref.  One handed to a
	 * thread may find no thread left to run it: release it here (the
	 * client retransmits, as for any call dropped at shutdown).  The
	 * timeout only reruns that release.  A wait that does not end is
	 * reported, so that a shutdown that hangs here says so.
	 *
	 * Exact, unlike a sum over per-CPU counters read one CPU at a time:
	 * percpu_ref_kill() drops the base reference and switches the ref
	 * to atomic mode only after an RCU grace period, folding every
	 * CPU's count into one atomic.  A get on one CPU and its put on
	 * another (a pass pinned on one CPU, its rqst released on another)
	 * therefore cannot hide a held count.  The put that takes that
	 * atomic to zero calls svc_rtc_ref_release(), which sets the flag
	 * we wait on and wakes us.  Waiting on the flag and not on
	 * percpu_ref_is_zero(): the count reads zero before that put has
	 * finished with the ref's data, and the caller may go on to
	 * percpu_ref_exit().  New pool rqsts fail percpu_ref_tryget_live()
	 * from the kill.  Clear the flag before the kill: a run pinned and
	 * done on the dead ref after the previous unregister calls the
	 * release again and may have set it after the clear in
	 * svc_rtc_register().
	 */
	if (serv->sv_rtc_wq) {
		if (!percpu_ref_is_dying(&serv->sv_rtc_ref)) {
			WRITE_ONCE(serv->sv_rtc_ref_released, false);
			percpu_ref_kill(&serv->sv_rtc_ref);
		}
		for (;;) {
			svc_rtc_handoff_drain(serv);
			if (wait_var_event_timeout(&serv->sv_rtc_ref,
					READ_ONCE(serv->sv_rtc_ref_released),
					HZ / 10))
				break;
			if (time_after(jiffies, next)) {
				pr_warn("svc_rtc: %s: work passes and calls still in flight after %lus\n",
					serv->sv_name, (jiffies - start) / HZ);
				next = jiffies + SVC_RTC_WAIT_REPORT;
			}
		}
	}
	mutex_lock(&svc_rtc_mutex);
	pool = serv->sv_rtc_pool;
	serv->sv_rtc_pool = NULL;
	WRITE_ONCE(serv->sv_rtc_nr, 0);
	mutex_unlock(&svc_rtc_mutex);
	if (pool) {
		/* A fill that runs now finds no pool on @serv. */
		cancel_work_sync(&pool->fill);
		/* After the fill: it may queue the decay. */
		cancel_delayed_work_sync(&pool->decay);
		cancel_delayed_work_sync(&pool->rebalance);
		svc_rtc_pool_free(pool);
	}
}
EXPORT_SYMBOL_GPL(svc_rtc_unregister);

/*
 * Dequeue the first transport, if there is one.
 */
static struct svc_xprt *svc_xprt_dequeue(struct svc_pool *pool)
{
	struct svc_xprt	*xprt = NULL;

	xprt = lwq_dequeue(&pool->sp_xprts, struct svc_xprt, xpt_ready);
	if (xprt)
		svc_xprt_get(xprt);
	return xprt;
}

/**
 * svc_reserve - change the space reserved for the reply to a request.
 * @rqstp:  The request in question
 * @space: new max space to reserve
 *
 * Each request reserves some space on the output queue of the transport
 * to make sure the reply fits.  This function reduces that reserved
 * space to be the amount of space used already, plus @space.
 *
 * The transport's reservation is tracked only on classes that set
 * SVC_XPRT_FLAG_WSPACE_RESERVE.  On the others, only @rqstp's
 * reservation is updated.
 *
 */
void svc_reserve(struct svc_rqst *rqstp, int space)
{
	struct svc_xprt *xprt = rqstp->rq_xprt;

	space += rqstp->rq_res.head[0].iov_len;

	if (xprt && space < rqstp->rq_reserved) {
		if (xprt->xpt_class->xcl_flags & SVC_XPRT_FLAG_WSPACE_RESERVE) {
			atomic_sub((rqstp->rq_reserved - space),
				   &xprt->xpt_reserved);
			svc_xprt_resource_released(xprt);
		}
		rqstp->rq_reserved = space;
	}
}
EXPORT_SYMBOL_GPL(svc_reserve);

/*
 * svc_reply_recycle: the reply pages each CPU keeps for its next calls
 * (default 4 MiB of pages, 1024 with 4 KiB pages; 0 keeps none; at most
 * SVC_REPLY_RECYCLE_MAX).
 *
 * A reply's pages are spliced into TCP, which holds them until the
 * client acknowledges them.  Released as usual, a page's last reference
 * goes with the ACK, on the CPU that takes it, and the page goes to that
 * CPU's free lists, while the CPU that sent it refills its own from the
 * buddy lists under the zone lock: on a server whose receive CPUs are
 * not its service CPUs, every reply page makes that one-way trip.
 *
 * With svc_reply_recycle set, svc_xprt_release() keeps its references to
 * the reply's pages on a FIFO of the releasing CPU's, and svc_fill_pages()
 * takes pages from the head of its CPU's FIFO, once their count is back
 * to the one reference the FIFO holds, before it calls the page
 * allocator.  The ACK's put is then a decrement.  Only plain order-0
 * pages as svc_fill_pages() allocates them are kept, and a FIFO at its
 * limit lets its oldest page go.  Under memory pressure a shrinker lets
 * the FIFOs' oldest pages go, and lowering the limit trims every FIFO.
 */
static unsigned int svc_reply_recycle __read_mostly = SZ_4M >> PAGE_SHIFT;
static struct svc_reply_recycle __percpu *svc_reply_recycle_pcp;

/*
 * svc_reply_tx_volatile: a connection accepted while it is set reuses its
 * sent replies' pages once the device has sent them, without waiting for
 * the client's ACK (tcp_sock_set_tx_volatile()).  svc_xprt_release()
 * puts a reply's pages on the connection's sent ring with the socket's
 * write_seq; each release then moves the ring's pages that
 * tcp_tx_done_seq() has passed to this CPU's LIFO, and svc_fill_pages()
 * takes the newest of them first.  TCP may still hold those pages, but
 * will not read them again: it resets the connection rather than
 * retransmit them, and the client resends its calls on a new one.  The
 * LIFO is kept within svc_reply_recycle, and needs it set.
 */
static bool svc_reply_tx_volatile __read_mostly;
module_param(svc_reply_tx_volatile, bool, 0644);
MODULE_PARM_DESC(svc_reply_tx_volatile,
		 "Reuse a reply's pages once the device has sent them, on connections accepted from now on (needs svc_reply_recycle)");
static struct svc_reply_recycle __percpu *svc_reply_lifo_pcp;
static atomic_long_t svc_reply_sent_evicted;
static struct shrinker *svc_reply_recycle_shrinker;
static DEFINE_MUTEX(svc_reply_recycle_mutex);

static struct page *svc_reply_recycle_pop(struct svc_reply_recycle *rr)
{
	struct page *page = rr->pages[rr->head];

	rr->head = (rr->head + 1) & (SVC_REPLY_RECYCLE_MAX - 1);
	rr->count--;
	return page;
}

/* The newest page of @rr, @rr->lock held. */
static struct page *svc_reply_recycle_pop_tail(struct svc_reply_recycle *rr)
{
	rr->count--;
	return rr->pages[(rr->head + rr->count) & (SVC_REPLY_RECYCLE_MAX - 1)];
}

/*
 * Let @rr's oldest pages go until it holds at most @limit, @rr->lock
 * held.  Returns how many it let go.
 */
VISIBLE_IF_KUNIT unsigned long
svc_reply_recycle_shrink(struct svc_reply_recycle *rr, unsigned int limit)
{
	unsigned long n = 0;

	while (rr->count > limit) {
		put_page(svc_reply_recycle_pop(rr));
		rr->evicted++;
		n++;
	}
	return n;
}
EXPORT_SYMBOL_IF_KUNIT(svc_reply_recycle_shrink);

/*
 * Keep @page, with the reference its caller gives up, at the tail of
 * @rr, letting the oldest go to stay within @limit (at least 1),
 * @rr->lock held.
 */
VISIBLE_IF_KUNIT void svc_reply_recycle_push(struct svc_reply_recycle *rr,
					     struct page *page, unsigned int limit)
{
	svc_reply_recycle_shrink(rr, limit - 1);
	rr->pages[(rr->head + rr->count) & (SVC_REPLY_RECYCLE_MAX - 1)] = page;
	rr->count++;
	rr->kept++;
}
EXPORT_SYMBOL_IF_KUNIT(svc_reply_recycle_push);

/*
 * Fill the empty slots of @pages, in order, from the head of @rr while
 * its pages are free of TCP, @rr->lock held.  Returns true if every
 * slot of @pages is filled.
 */
VISIBLE_IF_KUNIT bool svc_reply_recycle_take(struct svc_reply_recycle *rr,
					     struct page **pages,
					     unsigned long npages)
{
	unsigned long i, ahead = min_t(unsigned long, rr->count, npages);

	/*
	 * Each page's reference count was last written by the CPU that
	 * took the client's ACK.  Fetch every line the fill will look at
	 * before testing the first, so that their misses overlap rather
	 * than follow one another.  The lines are fetched to be written,
	 * since the reply's send takes references on the pages taken.
	 */
	for (i = 0; i < ahead; i++)
		prefetchw(rr->pages[(rr->head + i) &
				    (SVC_REPLY_RECYCLE_MAX - 1)]);

	for (i = 0; i < npages; i++) {
		if (pages[i])
			continue;
		if (!rr->count)
			break;
		/* Ours alone once TCP's put of it is done. */
		if (page_ref_count(rr->pages[rr->head]) != 1) {
			rr->busy++;
			break;
		}
		smp_acquire__after_ctrl_dep();
		pages[i] = svc_reply_recycle_pop(rr);
		rr->reused++;
	}
	return i == npages;
}
EXPORT_SYMBOL_IF_KUNIT(svc_reply_recycle_take);

/*
 * Fill the empty slots of @pages, in order, from the tail of the LIFO @rr,
 * newest first, @rr->lock held: pages the device has sent, which TCP may
 * still hold but will not read again.  Returns true if every slot of
 * @pages is filled.
 */
VISIBLE_IF_KUNIT bool
svc_reply_recycle_take_lifo(struct svc_reply_recycle *rr, struct page **pages,
			    unsigned long npages)
{
	unsigned long i;

	for (i = 0; i < npages; i++) {
		if (pages[i])
			continue;
		if (!rr->count)
			break;
		pages[i] = svc_reply_recycle_pop_tail(rr);
		rr->reused++;
	}
	return i == npages;
}
EXPORT_SYMBOL_IF_KUNIT(svc_reply_recycle_take_lifo);

/*
 * Every FIFO and LIFO down to svc_reply_recycle, svc_reply_recycle_mutex
 * held.
 */
static void svc_reply_recycle_trim_all(void)
{
	unsigned int limit = READ_ONCE(svc_reply_recycle);
	int cpu;

	for_each_possible_cpu(cpu) {
		struct svc_reply_recycle *rr;

		rr = per_cpu_ptr(svc_reply_recycle_pcp, cpu);
		spin_lock(&rr->lock);
		svc_reply_recycle_shrink(rr, limit);
		spin_unlock(&rr->lock);
		rr = per_cpu_ptr(svc_reply_lifo_pcp, cpu);
		spin_lock(&rr->lock);
		svc_reply_recycle_shrink(rr, limit);
		spin_unlock(&rr->lock);
	}
}

static unsigned long svc_reply_recycle_count(struct shrinker *shrink,
					     struct shrink_control *sc)
{
	unsigned long held = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		held += READ_ONCE(per_cpu_ptr(svc_reply_recycle_pcp,
					      cpu)->count);
		held += READ_ONCE(per_cpu_ptr(svc_reply_lifo_pcp,
					      cpu)->count);
	}
	return held ? held : SHRINK_EMPTY;
}

/* Let the oldest pages go from @pcp's rings, up to @nr_to_scan. */
static unsigned long svc_reply_recycle_scan_pcp(struct svc_reply_recycle __percpu *pcp,
						unsigned long nr_to_scan)
{
	unsigned long freed = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		struct svc_reply_recycle *rr;
		unsigned long n;

		if (freed >= nr_to_scan)
			break;
		rr = per_cpu_ptr(pcp, cpu);
		spin_lock(&rr->lock);
		n = min_t(unsigned long, rr->count, nr_to_scan - freed);
		freed += svc_reply_recycle_shrink(rr, rr->count - n);
		spin_unlock(&rr->lock);
	}
	return freed;
}

/*
 * Let the oldest pages go, FIFO by FIFO, then LIFO by LIFO, as many as
 * reclaim asks for.
 */
static unsigned long svc_reply_recycle_scan(struct shrinker *shrink,
					    struct shrink_control *sc)
{
	unsigned long freed;

	freed = svc_reply_recycle_scan_pcp(svc_reply_recycle_pcp,
					   sc->nr_to_scan);
	if (freed < sc->nr_to_scan)
		freed += svc_reply_recycle_scan_pcp(svc_reply_lifo_pcp,
						    sc->nr_to_scan - freed);
	/*
	 * nr_scanned is left as reclaim set it: do_shrink_slab() counts
	 * down what it has left to scan by it, so a FIFO emptied while it
	 * scans must not leave it at 0.
	 */
	return freed ? freed : SHRINK_STOP;
}

static void svc_reply_recycle_free(struct svc_reply_recycle __percpu *pcp)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct svc_reply_recycle *rr = per_cpu_ptr(pcp, cpu);

		if (!rr->pages)
			continue;
		while (rr->count)
			put_page(svc_reply_recycle_pop(rr));
		kfree(rr->pages);
	}
	free_percpu(pcp);
}

static struct svc_reply_recycle __percpu *svc_reply_recycle_alloc_pcp(void)
{
	struct svc_reply_recycle __percpu *pcp;
	int cpu;

	pcp = alloc_percpu(struct svc_reply_recycle);
	if (!pcp)
		return NULL;
	for_each_possible_cpu(cpu) {
		struct svc_reply_recycle *rr = per_cpu_ptr(pcp, cpu);

		spin_lock_init(&rr->lock);
		rr->pages = kcalloc_node(SVC_REPLY_RECYCLE_MAX,
					 sizeof(*rr->pages), GFP_KERNEL,
					 cpu_to_node(cpu));
		if (!rr->pages) {
			svc_reply_recycle_free(pcp);
			return NULL;
		}
	}
	return pcp;
}

/* The FIFOs, the LIFOs and their shrinker, once. */
static int svc_reply_recycle_alloc(void)
{
	struct svc_reply_recycle __percpu *pcp, *lifo;
	struct shrinker *shrinker;

	pcp = svc_reply_recycle_alloc_pcp();
	if (!pcp)
		return -ENOMEM;
	lifo = svc_reply_recycle_alloc_pcp();
	if (!lifo)
		goto out_free;
	shrinker = shrinker_alloc(0, "sunrpc-reply-recycle");
	if (!shrinker)
		goto out_free_lifo;
	shrinker->count_objects = svc_reply_recycle_count;
	shrinker->scan_objects = svc_reply_recycle_scan;
	svc_reply_lifo_pcp = lifo;
	/*
	 * Pairs with the smp_load_acquire()s of the release and fill, which
	 * then see the LIFOs too.
	 */
	smp_store_release(&svc_reply_recycle_pcp, pcp);
	svc_reply_recycle_shrinker = shrinker;
	shrinker_register(shrinker);
	return 0;

out_free_lifo:
	svc_reply_recycle_free(lifo);
out_free:
	svc_reply_recycle_free(pcp);
	return -ENOMEM;
}

static int svc_reply_recycle_set(const char *val,
				 const struct kernel_param *kp)
{
	unsigned int n;
	int ret;

	ret = kstrtouint(val, 0, &n);
	if (ret)
		return ret;
	if (n > SVC_REPLY_RECYCLE_MAX)
		return -EINVAL;
	mutex_lock(&svc_reply_recycle_mutex);
	if (n && !svc_reply_recycle_pcp)
		ret = svc_reply_recycle_alloc();
	if (!ret) {
		WRITE_ONCE(svc_reply_recycle, n);
		if (svc_reply_recycle_pcp)
			svc_reply_recycle_trim_all();
	}
	mutex_unlock(&svc_reply_recycle_mutex);
	return ret;
}

static const struct kernel_param_ops svc_reply_recycle_ops = {
	.set = svc_reply_recycle_set,
	.get = param_get_uint,
};
module_param_cb(svc_reply_recycle, &svc_reply_recycle_ops,
		&svc_reply_recycle, 0644);
MODULE_PARM_DESC(svc_reply_recycle,
		 "Reply pages each CPU keeps for its next calls once TCP lets them go (default 4 MiB of pages; 0: none)");

static int svc_reply_recycle_stats_get(char *buf,
				       const struct kernel_param *kp)
{
	struct svc_reply_recycle __percpu *pcp;
	unsigned long kept = 0, reused = 0, evicted = 0, busy = 0, held = 0;
	int cpu;

	/* Pairs with svc_reply_recycle_alloc()'s smp_store_release(). */
	pcp = smp_load_acquire(&svc_reply_recycle_pcp);
	if (pcp) {
		for_each_possible_cpu(cpu) {
			struct svc_reply_recycle *rr = per_cpu_ptr(pcp, cpu);

			kept += READ_ONCE(rr->kept);
			reused += READ_ONCE(rr->reused);
			evicted += READ_ONCE(rr->evicted);
			busy += READ_ONCE(rr->busy);
			held += READ_ONCE(rr->count);
		}
	}
	return sysfs_emit(buf, "kept %lu reused %lu evicted %lu busy %lu held %lu\n",
			  kept, reused, evicted, busy, held);
}

static const struct kernel_param_ops svc_reply_recycle_stats_ops = {
	.get = svc_reply_recycle_stats_get,
};
module_param_cb(svc_reply_recycle_stats, &svc_reply_recycle_stats_ops,
		NULL, 0444);
MODULE_PARM_DESC(svc_reply_recycle_stats,
		 "Reply pages kept, reused, let go (at the limit or to the shrinker), found still held at the FIFO's head, and held now");

/* A page as svc_fill_pages() allocates it, that nothing else owns. */
VISIBLE_IF_KUNIT bool svc_reply_page_keepable(struct page *page)
{
	struct folio *folio = page_folio(page);

	return !folio_test_large(folio) && !folio->mapping &&
	       !folio_test_lru(folio) && !folio_memcg_charged(folio) &&
	       !page_pool_page_is_pp(page);
}
EXPORT_SYMBOL_IF_KUNIT(svc_reply_page_keepable);

/*
 * DROP: FLAMEGRAPH round 205's read-invalidate prototype.  A reply's
 * data pages sent on a svc_reply_tx_volatile connection are read by the
 * device once and never again (TCP resets in place of a retransmit, and
 * the page is not reused before the device has sent it), so the device's
 * driver may tell the system cache to drop their lines unwritten.  The
 * mark is PG_checked on a page svc_reply_page_keepable() calls ours; a
 * page sent on any other connection has it cleared.  The parameter is
 * read as a connection is accepted: its socket is then set never to
 * retransmit (tcp_sock_set_tx_read_once()), and only such a socket's
 * pages are marked.
 */
static bool svc_reply_tx_discard;

/*
 * Enabled the first time svc_reply_tx_discard is set, and never
 * disabled: until then no socket reads once, no page carries the mark,
 * and a reply need not look at its pages to set or clear it.
 */
static DEFINE_STATIC_KEY_FALSE(svc_reply_tx_discard_used);

static int svc_reply_tx_discard_set(const char *val,
				    const struct kernel_param *kp)
{
	int ret = param_set_bool(val, kp);

	if (!ret && *(bool *)kp->arg)
		static_branch_enable(&svc_reply_tx_discard_used);
	return ret;
}

static const struct kernel_param_ops svc_reply_tx_discard_ops = {
	.set	= svc_reply_tx_discard_set,
	.get	= param_get_bool,
};
module_param_cb(svc_reply_tx_discard, &svc_reply_tx_discard_ops,
		&svc_reply_tx_discard, 0644);
MODULE_PARM_DESC(svc_reply_tx_discard,
		 "DROP: mark reply data pages sent on a svc_reply_tx_volatile connection for the device to read and invalidate");

bool svc_reply_tx_discard_enabled(void)
{
	return READ_ONCE(svc_reply_tx_discard);
}

void svc_reply_tx_discard_mark(struct svc_rqst *rqstp)
{
	const struct xdr_buf *xdr = &rqstp->rq_res;
	struct svc_rtc_conn *conn;
	struct page **pp, **end;
	bool mark;

	if (!static_branch_unlikely(&svc_reply_tx_discard_used))
		return;
	if (!xdr->page_len)
		return;
	conn = READ_ONCE(rqstp->rq_xprt->xpt_rtc);
	/* as its socket was set when the connection was accepted */
	mark = conn && conn->tx_sk && READ_ONCE(svc_reply_recycle) &&
	       READ_ONCE(tcp_sk(conn->tx_sk)->tx_read_once);
	pp = xdr->pages + (xdr->page_base >> PAGE_SHIFT);
	end = xdr->pages + ((xdr->page_base + xdr->page_len + PAGE_SIZE - 1) >>
			    PAGE_SHIFT);
	for (; pp < end; pp++) {
		if (!svc_reply_page_keepable(*pp))
			continue;
		if (mark)
			SetPageChecked(*pp);
		else if (PageChecked(*pp))
			ClearPageChecked(*pp);
	}
}

/*
 * Move the pages on @conn's sent ring that the device has sent past to
 * this CPU's LIFO @rr, or let them go with svc_reply_recycle (@limit) 0:
 * at a release (svc_reply_tx_keep()) and at a fill
 * (svc_reply_recycle_fill()).  @conn's sent_lock and @rr's lock are
 * held, in that order.
 */
/*
 * DROP: FLAMEGRAPH round 205's age sweep.  A sent page moves to the LIFO
 * only this long after its release, so that its age at the take can be
 * set: 0 moves it as soon as the device has sent past it.
 */
static unsigned int svc_reply_tx_min_age_us;
module_param(svc_reply_tx_min_age_us, uint, 0644);
MODULE_PARM_DESC(svc_reply_tx_min_age_us,
		 "DROP: least time from a sent page's release to its move to the LIFO, in us");

/*
 * Each entry's release time, in an array allocated after the ring's
 * entries, so that struct svc_reply_sent and the exports' versions stay
 * as they are.
 */
static u64 *svc_reply_sent_t(struct svc_rtc_conn *conn, unsigned int i)
{
	return (u64 *)(conn->sent + SVC_REPLY_SENT_MAX) + i;
}

static void svc_reply_tx_drain(struct svc_rtc_conn *conn,
			       struct svc_reply_recycle *rr, unsigned int limit)
{
	u32 done = tcp_tx_done_seq(conn->tx_sk);
	u64 min_age = (u64)READ_ONCE(svc_reply_tx_min_age_us) * NSEC_PER_USEC;
	u64 now = min_age ? ktime_get_ns() : 0;

	while (conn->sent_count) {
		struct svc_reply_sent *e = &conn->sent[conn->sent_head];

		if (after(e->seq, done))
			break;
		if (min_age && now - *svc_reply_sent_t(conn, conn->sent_head) < min_age)
			break;
		if (limit)
			svc_reply_recycle_push(rr, e->page, limit);
		else
			put_page(e->page);
		conn->sent_head = (conn->sent_head + 1) &
				  (SVC_REPLY_SENT_MAX - 1);
		conn->sent_count--;
	}
}

/*
 * svc_reply_tx_volatile: move @conn's sent pages that the device has sent
 * to this CPU's LIFO (or let them go, with svc_reply_recycle 0), then
 * put @rqstp's reply pages on @conn's sent ring with the rqst's
 * references, each with the socket's write_seq, which its reply has been
 * sent within: a reply is released after its send.
 */
static void svc_reply_tx_keep(struct svc_rtc_conn *conn,
			      struct svc_rqst *rqstp, unsigned int limit)
{
	struct sock *sk = conn->tx_sk;
	u32 seq = READ_ONCE(tcp_sk(sk)->write_seq);
	struct svc_reply_recycle *rr = raw_cpu_ptr(svc_reply_lifo_pcp);
	u64 t = READ_ONCE(svc_reply_tx_min_age_us) ? ktime_get_ns() : 0;
	struct page **pp;
	unsigned int i;

	spin_lock(&conn->sent_lock);
	if (conn->sent_count) {
		spin_lock(&rr->lock);
		svc_reply_tx_drain(conn, rr, limit);
		spin_unlock(&rr->lock);
	}
	for (pp = rqstp->rq_respages; limit && pp < rqstp->rq_next_page; pp++) {
		struct svc_reply_sent *e;

		if (!*pp || !svc_reply_page_keepable(*pp))
			continue;
		if (conn->sent_count == SVC_REPLY_SENT_MAX) {
			/* The oldest goes as it would have: TCP's ACK frees it. */
			put_page(conn->sent[conn->sent_head].page);
			conn->sent_head = (conn->sent_head + 1) &
					  (SVC_REPLY_SENT_MAX - 1);
			conn->sent_count--;
			atomic_long_inc(&svc_reply_sent_evicted);
		}
		i = (conn->sent_head + conn->sent_count) &
		    (SVC_REPLY_SENT_MAX - 1);
		e = &conn->sent[i];
		e->seq = seq;
		e->page = *pp;
		*svc_reply_sent_t(conn, i) = t;
		conn->sent_count++;
		*pp = NULL;
	}
	spin_unlock(&conn->sent_lock);
}

/*
 * A new connection's work item: with svc_reply_tx_volatile and the
 * recycle set, its socket reuses sent pages (xpo_tx_volatile).  TCP is
 * told only once the sent ring is in place.
 */
static void svc_reply_tx_attach(struct svc_rtc_conn *conn, gfp_t gfp)
{
	struct svc_xprt *xprt = conn->xprt;

	spin_lock_init(&conn->sent_lock);
	if (!READ_ONCE(svc_reply_tx_volatile) ||
	    !xprt->xpt_ops->xpo_tx_volatile || !READ_ONCE(svc_reply_recycle))
		return;
	/* Pairs with svc_reply_recycle_alloc()'s smp_store_release(). */
	if (!smp_load_acquire(&svc_reply_recycle_pcp))
		return;
	conn->sent = kcalloc(SVC_REPLY_SENT_MAX,
			     sizeof(*conn->sent) + sizeof(u64), gfp);
	if (!conn->sent)
		return;
	conn->tx_sk = xprt->xpt_ops->xpo_tx_volatile(xprt);
	if (!conn->tx_sk) {
		kfree(conn->sent);
		conn->sent = NULL;
	}
}

/* The work item goes: its sent pages go as they would have, to TCP's ACK. */
static void svc_reply_tx_detach(struct svc_rtc_conn *conn)
{
	while (conn->sent_count) {
		put_page(conn->sent[conn->sent_head].page);
		conn->sent_head = (conn->sent_head + 1) &
				  (SVC_REPLY_SENT_MAX - 1);
		conn->sent_count--;
	}
	kfree(conn->sent);
	conn->sent = NULL;
	conn->tx_sk = NULL;
}

static int svc_reply_tx_volatile_stats_get(char *buf,
					   const struct kernel_param *kp)
{
	unsigned long kept = 0, reused = 0, evicted = 0, held = 0;
	int cpu;

	/* Pairs with svc_reply_recycle_alloc()'s smp_store_release(). */
	if (smp_load_acquire(&svc_reply_recycle_pcp)) {
		for_each_possible_cpu(cpu) {
			struct svc_reply_recycle *rr;

			rr = per_cpu_ptr(svc_reply_lifo_pcp, cpu);
			kept += READ_ONCE(rr->kept);
			reused += READ_ONCE(rr->reused);
			evicted += READ_ONCE(rr->evicted);
			held += READ_ONCE(rr->count);
		}
	}
	return sysfs_emit(buf, "sent %lu reused %lu evicted %lu held %lu sent_evicted %lu\n",
			  kept, reused, evicted, held,
			  atomic_long_read(&svc_reply_sent_evicted));
}

static const struct kernel_param_ops svc_reply_tx_volatile_stats_ops = {
	.get = svc_reply_tx_volatile_stats_get,
};
module_param_cb(svc_reply_tx_volatile_stats, &svc_reply_tx_volatile_stats_ops,
		NULL, 0444);
MODULE_PARM_DESC(svc_reply_tx_volatile_stats,
		 "Pages the device had sent moved to the LIFOs, reused from them, let go (at the limit or to the shrinker), held now, and let go from a full sent ring");

/*
 * Keep @rqstp's reply pages, [rq_respages, rq_next_page), on this CPU's
 * FIFO with the rqst's references, and empty their slots.
 */
static void svc_reply_recycle_keep(struct svc_rqst *rqstp)
{
	struct svc_rtc_conn *conn = READ_ONCE(rqstp->rq_xprt->xpt_rtc);
	struct svc_reply_recycle __percpu *pcp;
	unsigned int limit = READ_ONCE(svc_reply_recycle);
	struct svc_reply_recycle *rr;
	struct page **pp;

	/* Pairs with svc_reply_recycle_alloc()'s smp_store_release(). */
	pcp = smp_load_acquire(&svc_reply_recycle_pcp);
	if (conn && conn->tx_sk) {
		svc_reply_tx_keep(conn, rqstp, limit);
		return;
	}
	if (!pcp || !limit)
		return;
	/* Any CPU's FIFO is correct, under its lock; this one's is near. */
	rr = raw_cpu_ptr(pcp);
	spin_lock(&rr->lock);
	for (pp = rqstp->rq_respages; pp < rqstp->rq_next_page; pp++) {
		if (!*pp || !svc_reply_page_keepable(*pp))
			continue;
		svc_reply_recycle_push(rr, *pp, limit);
		*pp = NULL;
	}
	spin_unlock(&rr->lock);
}

/*
 * Fill the empty slots of @pages from this CPU's FIFO, and for a reply's
 * pages (@reply) first from its LIFO.  The LIFO's pages may still be held
 * by TCP: they are kept from the call's pages, which the receive path
 * trades with its own.  @conn, when the fill runs on a connection's work
 * item, has its sent ring moved to the LIFO first; the work item is
 * flushed before the ring is freed.  Returns true if every slot of
 * @pages is filled.
 */
static bool svc_reply_recycle_fill(struct page **pages, unsigned long npages,
				   bool reply, struct svc_rtc_conn *conn)
{
	struct svc_reply_recycle __percpu *pcp;
	struct svc_reply_recycle *rr;
	bool locked = false;
	bool all;

	/* Pairs with svc_reply_recycle_alloc()'s smp_store_release(). */
	pcp = smp_load_acquire(&svc_reply_recycle_pcp);
	if (!pcp)
		return false;
	/* The pages the device has sent, newest first. */
	rr = raw_cpu_ptr(svc_reply_lifo_pcp);
	if (reply && conn && conn->tx_sk && READ_ONCE(conn->sent_count)) {
		spin_lock(&conn->sent_lock);
		spin_lock(&rr->lock);
		svc_reply_tx_drain(conn, rr, READ_ONCE(svc_reply_recycle));
		spin_unlock(&conn->sent_lock);
		locked = true;
	} else if (reply && READ_ONCE(rr->count)) {
		spin_lock(&rr->lock);
		locked = true;
	}
	if (locked) {
		all = svc_reply_recycle_take_lifo(rr, pages, npages);
		spin_unlock(&rr->lock);
		if (all)
			return true;
	}
	rr = raw_cpu_ptr(pcp);
	if (!READ_ONCE(rr->count))
		return false;
	spin_lock(&rr->lock);
	all = svc_reply_recycle_take(rr, pages, npages);
	spin_unlock(&rr->lock);
	return all;
}

/*
 * At module init: the FIFOs for the default limit, unless a parameter set
 * them up already.  Without memory for them nothing is kept.
 */
void __init svc_reply_recycle_init(void)
{
	mutex_lock(&svc_reply_recycle_mutex);
	if (READ_ONCE(svc_reply_recycle) && !svc_reply_recycle_pcp &&
	    svc_reply_recycle_alloc())
		WRITE_ONCE(svc_reply_recycle, 0);
	mutex_unlock(&svc_reply_recycle_mutex);
}

/* At module exit: no rqst is left to release or fill. */
void svc_reply_recycle_exit(void)
{
	if (!svc_reply_recycle_pcp)
		return;
	shrinker_free(svc_reply_recycle_shrinker);
	svc_reply_recycle_free(svc_reply_lifo_pcp);
	svc_reply_recycle_free(svc_reply_recycle_pcp);
}

static void svc_deferred_free_pages(struct list_head *pages)
{
	struct page *page, *next;

	list_for_each_entry_safe(page, next, pages, lru) {
		list_del(&page->lru);
		put_page(page);
	}
}

static void free_deferred(struct svc_xprt *xprt, struct svc_deferred_req *dr)
{
	if (!dr)
		return;

	xprt->xpt_ops->xpo_release_ctxt(xprt, dr->xprt_ctxt);
	if (dr->rx_region.parked && xprt->xpt_ops->xpo_rx_region_park_free)
		xprt->xpt_ops->xpo_rx_region_park_free(&dr->rx_region);
	svc_deferred_free_pages(&dr->arg_pages);
	kfree(dr);
}

static void svc_xprt_release(struct svc_rqst *rqstp)
{
	struct svc_xprt	*xprt = rqstp->rq_xprt;

	xprt->xpt_ops->xpo_release_ctxt(xprt, rqstp->rq_xprt_ctxt);
	rqstp->rq_xprt_ctxt = NULL;

	free_deferred(xprt, rqstp->rq_deferred);
	rqstp->rq_deferred = NULL;

	/* An unsent confined reply returns its pages; a sent one left NULLs. */
	svc_rqst_rx_region_unconfine(rqstp, false);
	svc_reply_recycle_keep(rqstp);
	svc_rqst_release_pages(rqstp);
	svc_rqst_rx_region_restore(rqstp);
	rqstp->rq_res.page_len = 0;
	rqstp->rq_res.page_base = 0;

	/* Reset response buffer and release
	 * the reservation.
	 * But first, check that enough space was reserved
	 * for the reply, otherwise we have a bug!
	 */
	if ((rqstp->rq_res.len) >  rqstp->rq_reserved)
		printk(KERN_ERR "RPC request reserved %d but used %d\n",
		       rqstp->rq_reserved,
		       rqstp->rq_res.len);

	rqstp->rq_res.head[0].iov_len = 0;
	svc_reserve(rqstp, 0);
	svc_xprt_release_slot(rqstp);
	rqstp->rq_xprt = NULL;
	svc_xprt_put(xprt);
}

/**
 * svc_wake_up - Wake up a service thread for non-transport work
 * @serv: RPC service
 *
 * Some svc_serv's will have occasional work to do, even when a xprt is not
 * waiting to be serviced. This function is there to "kick" a task in one of
 * those services so that it can wake up and do that work. Note that we only
 * bother with one pool as we don't need to wake up more than one thread for
 * this purpose: pool 0, or the pool that serves it when pool 0 has no
 * threads (see svc_pool_ext_layout()).
 */
void svc_wake_up(struct svc_serv *serv)
{
	unsigned int pidx = serv->sv_is_pooled ?
			    READ_ONCE(serv->sv_pool_ext[0].serve) : 0;
	struct svc_pool *pool = &serv->sv_pools[pidx];

	set_bit(SP_TASK_PENDING, &pool->sp_flags);
	/*
	 * Order the flag update before the idle list and task state checks.
	 * Pairs with set_current_state() and llist_add() in
	 * svc_thread_wait_for_work().
	 */
	smp_mb__after_atomic();
	svc_pool_wake_idle_thread(pool);
}
EXPORT_SYMBOL_GPL(svc_wake_up);

int svc_port_is_privileged(struct sockaddr *sin)
{
	switch (sin->sa_family) {
	case AF_INET:
		return ntohs(((struct sockaddr_in *)sin)->sin_port)
			< PROT_SOCK;
	case AF_INET6:
		return ntohs(((struct sockaddr_in6 *)sin)->sin6_port)
			< PROT_SOCK;
	default:
		return 0;
	}
}

/*
 * Make sure that we don't have too many connections that have not yet
 * demonstrated that they have access to the NFS server. If we have,
 * something must be dropped. It's not clear what will happen if we allow
 * "too many" connections, but when dealing with network-facing software,
 * we have to code defensively. Here we do that by imposing hard limits.
 *
 * There's no point in trying to do random drop here for DoS
 * prevention. The NFS clients does 1 reconnect in 15 seconds. An
 * attacker can easily beat that.
 *
 * The only somewhat efficient mechanism would be if drop old
 * connections from the same IP first. But right now we don't even
 * record the client IP in svc_sock.
 */
static void svc_check_conn_limits(struct svc_serv *serv)
{
	if (serv->sv_tmpcnt > XPT_MAX_TMP_CONN) {
		struct svc_xprt *xprt = NULL, *xprti;
		spin_lock_bh(&serv->sv_lock);
		if (!list_empty(&serv->sv_tempsocks)) {
			/*
			 * Always select the oldest connection. It's not fair,
			 * but nor is life.
			 */
			list_for_each_entry_reverse(xprti, &serv->sv_tempsocks,
						    xpt_list) {
				if (!test_bit(XPT_PEER_VALID, &xprti->xpt_flags)) {
					xprt = xprti;
					set_bit(XPT_CLOSE, &xprt->xpt_flags);
					svc_xprt_get(xprt);
					break;
				}
			}
		}
		spin_unlock_bh(&serv->sv_lock);

		if (xprt) {
			svc_xprt_enqueue(xprt);
			svc_xprt_put(xprt);
		}
	}
}

static bool svc_fill_pages(struct svc_rqst *rqstp, struct page **pages,
			   unsigned long npages, bool reply,
			   struct svc_rtc_conn *conn)
{
	unsigned long filled, ret;

	/* A pool rqst fills on a work item, which must not reclaim. */
	gfp_t gfp = test_bit(RQ_RTC, &rqstp->rq_flags) ? GFP_NOWAIT : GFP_KERNEL;

	/* First the pages this CPU's sent replies gave back. */
	if (svc_reply_recycle_fill(pages, npages, reply, conn))
		return true;
	for (filled = 0; filled < npages; filled = ret) {
		ret = alloc_pages_bulk(gfp, npages, pages);
		if (ret > filled)
			/* Made progress, don't sleep yet */
			continue;

		/* A work item has no thread to stop and must not wait here. */
		if (test_bit(RQ_RTC, &rqstp->rq_flags)) {
			trace_svc_alloc_arg_err(npages, ret);
			return false;
		}
		set_current_state(TASK_IDLE);
		if (svc_thread_should_stop(rqstp)) {
			set_current_state(TASK_RUNNING);
			return false;
		}
		trace_svc_alloc_arg_err(npages, ret);
		memalloc_retry_wait(GFP_KERNEL);
	}
	return true;
}

/* @conn: the connection whose work item fills @rqstp, or NULL. */
static bool __svc_alloc_arg(struct svc_rqst *rqstp, struct svc_rtc_conn *conn)
{
	struct xdr_buf *arg = &rqstp->rq_arg;
	unsigned long pages, nfree;

	pages = rqstp->rq_maxpages;

	nfree = rqstp->rq_pages_nfree;
	if (nfree) {
		if (!svc_fill_pages(rqstp, rqstp->rq_pages, nfree, false, conn))
			return false;
		rqstp->rq_pages_nfree = 0;
	}

	if (WARN_ON_ONCE(rqstp->rq_next_page < rqstp->rq_respages))
		return false;
	nfree = rqstp->rq_next_page - rqstp->rq_respages;
	if (nfree) {
		if (!svc_fill_pages(rqstp, rqstp->rq_respages, nfree, true,
				    conn))
			return false;
	}

	rqstp->rq_next_page = rqstp->rq_respages;
	rqstp->rq_page_end = &rqstp->rq_respages[pages];
	/* svc_rqst_replace_page() dereferences *rq_next_page even
	 * at rq_page_end; NULL prevents releasing a garbage page.
	 */
	rqstp->rq_page_end[0] = NULL;

	/* Make arg->head point to first page and arg->pages point to rest */
	arg->head[0].iov_base = page_address(rqstp->rq_pages[0]);
	arg->head[0].iov_len = PAGE_SIZE;
	arg->pages = rqstp->rq_pages + 1;
	arg->page_base = 0;
	/* save at least one page for response */
	arg->page_len = (pages-2)*PAGE_SIZE;
	arg->len = (pages-1)*PAGE_SIZE;
	arg->tail[0].iov_len = 0;

	rqstp->rq_xid = xdr_zero;
	return true;
}

/**
 * svc_rqst_arg_iter_init - Map a range of rq_pages for a receive
 * @rqstp: RPC transaction context
 * @iter: set up as an ITER_DEST iterator backed by rq_bvec
 * @offset: byte offset into rq_pages of the first octet to receive
 * @len: count of octets to receive
 *
 * Maps only the pages that [@offset, @offset + @len) covers, so a transport
 * that receives a message in pieces does not re-map the untouched remainder on
 * every piece.
 *
 * Return: %0 on success, or %-EINVAL when the range does not fit in
 * rq_pages, in which case @iter is not touched.
 */
int svc_rqst_arg_iter_init(struct svc_rqst *rqstp, struct iov_iter *iter,
			   size_t offset, size_t len)
{
	unsigned int first = offset >> PAGE_SHIFT;
	size_t seek = offset_in_page(offset);
	unsigned int i, pages;
	size_t end;

	if (check_add_overflow(offset, len, &end) ||
	    end > (size_t)rqstp->rq_maxpages << PAGE_SHIFT)
		return -EINVAL;

	pages = DIV_ROUND_UP(seek + len, PAGE_SIZE);
	for (i = 0; i < pages; i++)
		bvec_set_page(&rqstp->rq_bvec[i], rqstp->rq_pages[first + i],
			      PAGE_SIZE, 0);

	iov_iter_bvec(iter, ITER_DEST, rqstp->rq_bvec, pages, seek + len);
	iov_iter_advance(iter, seek);
	return 0;
}
EXPORT_SYMBOL_GPL(svc_rqst_arg_iter_init);

/**
 * svc_rqst_arg_flush - Flush the dcache for a received Call
 * @rqstp: RPC transaction context
 * @len: count of octets received, measured from the start of rq_pages[0]
 *
 * A copy through the iterator that svc_rqst_arg_iter_init() sets up
 * does not flush the dcache. Call this once after the whole message
 * has been received.
 */
void svc_rqst_arg_flush(struct svc_rqst *rqstp, size_t len)
{
	unsigned int pg, pages = DIV_ROUND_UP(len, PAGE_SIZE);

	for (pg = 0; pg < pages; pg++)
		flush_dcache_page(rqstp->rq_pages[pg]);
}

/**
 * svc_rqst_set_arg_len - Trim the Call buffer to a received length
 * @rqstp: RPC transaction context
 * @len: count of octets received into rq_arg
 *
 * On entry head[0].iov_len and page_len give the capacity of rq_arg. On return
 * page_base is zero. The head and page buffers are not read or written, so the
 * helper works whatever memory backs rq_arg.
 *
 * Return: %true when @len fits, %false when it exceeds the capacity
 * and rq_arg was clamped to the capacity instead.
 */
bool svc_rqst_set_arg_len(struct svc_rqst *rqstp, unsigned int len)
{
	struct xdr_buf *arg = &rqstp->rq_arg;
	unsigned int capacity = arg->head[0].iov_len + arg->page_len;
	bool fits = len <= capacity;

	if (!fits)
		len = capacity;
	arg->len = len;
	arg->page_base = 0;
	if (len <= arg->head[0].iov_len) {
		arg->head[0].iov_len = len;
		arg->page_len = 0;
	} else {
		arg->page_len = len - arg->head[0].iov_len;
	}
	return fits;
}
EXPORT_SYMBOL_GPL(svc_rqst_set_arg_len);

VISIBLE_IF_KUNIT bool svc_alloc_arg(struct svc_rqst *rqstp)
{
	return __svc_alloc_arg(rqstp, NULL);
}
EXPORT_SYMBOL_IF_KUNIT(svc_alloc_arg);

/*
 * One idle period's steal walks.  The walk over the whole node (and the
 * other nodes) runs at most once per period, after the thread was claimed
 * or slept, when the work may have come anywhere; the look before the
 * thread sleeps (svc_thread_sibling_work()) and the walks after either in
 * the same period try the pool found, then only the SVC_POOL_STEAL_SPAN
 * nearest ring members.
 */
struct svc_steal_cycle {
	struct svc_pool		*found;		/* where a walk saw work */
	bool			walked;		/* no full walk is due */
};

/* Is there work this thread may take from a sibling pool? */
VISIBLE_IF_KUNIT bool svc_thread_sibling_work(struct svc_rqst *rqstp,
					      struct svc_steal_cycle *cyc)
{
	struct svc_serv *serv = rqstp->rq_server;

	KUNIT_STATIC_STUB_REDIRECT(svc_thread_sibling_work, rqstp, cyc);
	if (!svc_pool_may_steal(serv, rqstp->rq_pool))
		return false;
	/* transports and rtc calls, in one pass */
	cyc->walked = true;
	cyc->found = svc_pool_steal_source(serv->sv_pools, serv->sv_pool_ext,
					   rqstp->rq_pool->sp_id);
	return cyc->found;
}
EXPORT_SYMBOL_IF_KUNIT(svc_thread_sibling_work);

static struct svc_xprt *svc_thread_steal(struct svc_rqst *rqstp,
					 struct svc_pool **from,
					 struct svc_steal_cycle *cyc)
{
	struct svc_serv *serv = rqstp->rq_server;
	unsigned int self = rqstp->rq_pool->sp_id;
	struct svc_xprt *xprt = NULL;
	struct svc_pool *pool = cyc->found;
	unsigned int id;

	if (!svc_pool_may_steal(serv, rqstp->rq_pool))
		return NULL;
	if (!pool || !svc_pool_steal_one(pool, &xprt, SVC_STEAL_XPRT)) {
		if (cyc->walked) {
			pool = svc_pool_steal_scan(serv->sv_pools,
						   serv->sv_pool_ext, self,
						   &xprt, SVC_STEAL_XPRT, false);
		} else {
			xprt = svc_xprt_steal(serv->sv_pools, serv->sv_pool_ext,
					      self, &id);
			pool = xprt ? &serv->sv_pools[id] : NULL;
		}
	}
	cyc->walked = true;
	if (xprt) {
		percpu_counter_inc(&serv->sv_pool_ext[self].steals);
		*from = pool;
	}
	return xprt;
}

/*
 * Take the transport svc_pool_hand_idle_thread() gave this thread, if
 * any.  Its claim (RQ_HANDOFF) comes before its store of the transport,
 * a few instructions later with preemption off, so wait for the store.
 * The slot is emptied before RQ_HANDOFF is cleared, which a new claim
 * needs, so it is never filled twice.
 */
static struct svc_xprt *svc_thread_take_handoff(struct svc_rqst *rqstp)
{
	struct svc_xprt *xprt;

	if (!test_bit(RQ_HANDOFF, &rqstp->rq_flags))
		return NULL;
	xprt = smp_cond_load_acquire(&rqstp->rq_handoff, VAL);
	WRITE_ONCE(rqstp->rq_handoff, NULL);
	clear_bit_unlock(RQ_HANDOFF, &rqstp->rq_flags);
	return xprt;
}

/**
 * svc_thread_return_handoff - give back a transport handed to an exiting thread
 * @rqstp: a thread that is leaving its pool
 *
 * Setting RQ_WAKING closes the thread to claims, which need it clear;
 * a claim that came first is waited for and its transport queued again.
 */
void svc_thread_return_handoff(struct svc_rqst *rqstp)
{
	struct svc_xprt *xprt;

	set_bit(RQ_WAKING, &rqstp->rq_flags);
	xprt = svc_thread_take_handoff(rqstp);
	if (xprt)
		svc_xprt_enqueue_thread(xprt);
}

static bool
svc_thread_should_sleep(struct svc_rqst *rqstp)
{
	struct svc_pool		*pool = rqstp->rq_pool;

	/* was a transport handed to this thread? */
	if (test_bit(RQ_HANDOFF, &rqstp->rq_flags))
		return false;

	/* did someone call svc_wake_up? */
	if (test_bit(SP_TASK_PENDING, &pool->sp_flags))
		return false;

	/* was a socket queued? */
	if (!lwq_empty(&pool->sp_xprts))
		return false;

	/* was a received rtc call handed to a thread? */
	if (!lwq_empty(&pool->sp_rtc_rqsts))
		return false;

	/* are we shutting down? */
	if (svc_thread_should_stop(rqstp))
		return false;

#if defined(CONFIG_SUNRPC_BACKCHANNEL)
	if (svc_is_backchannel(rqstp)) {
		if (!lwq_empty(&rqstp->rq_server->sv_cb_list))
			return false;
	}
#endif

	return true;
}

/*
 * As svc_thread_should_sleep(), and the thread was not claimed for work
 * (RQ_WAKING), possibly a sibling pool's, since it went idle.
 */
static bool svc_thread_may_sleep(struct svc_rqst *rqstp)
{
	return svc_thread_should_sleep(rqstp) &&
	       !test_bit(RQ_WAKING, &rqstp->rq_flags);
}

/**
 * svc_thread_idle_spin - poll for work before sleeping
 * @rqstp: an idle thread, already on its pool's idle list
 * @max_us: the longest spin, SVC_IDLE_SPIN_US
 *
 * The thread stays running, so a waker that finds it first on the idle
 * list claims it (RQ_WAKING) without waking it.  Each iteration checks
 * only the thread's own pool and its own RQ_WAKING bit; sibling queues
 * were checked once before the spin.  Returns true when work turned up.
 */
VISIBLE_IF_KUNIT bool svc_thread_idle_spin(struct svc_rqst *rqstp,
					   unsigned int max_us)
{
	unsigned int budget = svc_idle_spin_budget(rqstp->rq_spin_ns, max_us);
	unsigned int cap = max_us * NSEC_PER_USEC;
	struct svc_pool *pool = rqstp->rq_pool;
	struct svc_pool_ext *ext;
	u64 start;

	if (!budget)
		return false;
	start = local_clock();
	do {
		cpu_relax();
		if (!svc_thread_may_sleep(rqstp)) {
			ext = &rqstp->rq_server->sv_pool_ext[pool->sp_id];
			rqstp->rq_spin_ns = svc_idle_spin_grow(budget, cap);
			percpu_counter_inc(&ext->spin_hits);
			return true;
		}
	} while (!need_resched() && local_clock() - start < budget);
	if (!need_resched())
		rqstp->rq_spin_ns = svc_idle_spin_shrink(budget);
	return false;
}
EXPORT_SYMBOL_IF_KUNIT(svc_thread_idle_spin);

/*
 * Claim another thread for the work a claim on this one stood for.  A
 * claim made for a sibling pool's work (@sib) stays one, so that a wake
 * for this pool's own work does not take it (svc_pool_wake_for_work()).
 */
VISIBLE_IF_KUNIT void svc_thread_pass_claim(struct svc_rqst *rqstp,
					    bool sib)
{
	struct svc_serv *serv = rqstp->rq_server;
	struct svc_pool *pool = rqstp->rq_pool;

	if (!svc_pool_claim_idle_thread(pool, sib) &&
	    svc_pool_has_siblings(serv, pool))
		svc_pool_wake_sibling(serv->sv_pools, serv->sv_pool_ext,
				      pool->sp_id);
}
EXPORT_SYMBOL_IF_KUNIT(svc_thread_pass_claim);

static bool svc_schedule_timeout(long timeo)
{
	return schedule_timeout(timeo ? timeo : MAX_SCHEDULE_TIMEOUT) == 0;
}

static bool svc_thread_wait_for_work(struct svc_rqst *rqstp, long timeo,
				     struct svc_steal_cycle *cyc)
{
	struct svc_pool *pool = rqstp->rq_pool;
	struct svc_pool_ext *ext = &rqstp->rq_server->sv_pool_ext[pool->sp_id];
	bool did_timeout = false;
	unsigned long wf;
	bool sib;

	if (svc_thread_should_sleep(rqstp)) {
		const unsigned int spin_us = SVC_IDLE_SPIN_US;

		/* Without a spin, the task state is set first, so that a
		 * waker that claims this thread once it is on the idle list
		 * either sees it sleeping or is seen by the checks below.
		 */
		if (likely(!spin_us))
			set_current_state(TASK_IDLE | TASK_FREEZABLE);
		/* Ordered before the llist_add() that makes this thread
		 * visible to svc_pool_wake_idle_thread(), the only setter.
		 */
		clear_bit(RQ_WAKING_SIB, &rqstp->rq_flags);
		clear_bit(RQ_WAKING, &rqstp->rq_flags);
		svc_pool_idle_add(ext, pool, rqstp);
		/* Once per idle period, after svc_pool_idle_add(): an
		 * enqueue on a sibling pool either sees this thread on the
		 * idle list or in the idle map and claims it, or its work
		 * is seen here or by its own pool's running threads (see
		 * svc_pool_idle_add()).
		 */
		if (svc_thread_sibling_work(rqstp, cyc))
			goto dequeue_self;
		if (spin_us) {
			/* On the idle list but running: a waker claims this
			 * thread without waking it.  The set_current_state()
			 * after the spin orders the state before the
			 * recheck below, so a waker that saw this thread
			 * running set RQ_WAKING where the recheck sees it.
			 */
			if (svc_thread_idle_spin(rqstp, spin_us))
				goto dequeue_self;
			set_current_state(TASK_IDLE | TASK_FREEZABLE);
		}
		if (likely(svc_thread_may_sleep(rqstp))) {
			unsigned int cap = spin_us * NSEC_PER_USEC;
			u64 slept = spin_us ? local_clock() : 0;

			did_timeout = svc_schedule_timeout(timeo);
			/* work that came while it slept may be anywhere */
			cyc->walked = false;
			cyc->found = NULL;
			/* A spin of the full budget would have found the
			 * work that ended this sleep.
			 */
			if (spin_us && !did_timeout &&
			    local_clock() - slept <= cap)
				rqstp->rq_spin_ns =
					svc_idle_spin_grow(rqstp->rq_spin_ns, cap);
		}
dequeue_self:
		/* a claim stands for work anywhere on the node */
		if (test_bit(RQ_WAKING, &rqstp->rq_flags)) {
			cyc->walked = false;
			cyc->found = NULL;
		}

		while (!svc_pool_idle_del(ext, pool, rqstp)) {
			/* Work just became available.  This thread can only
			 * handle it after removing rqstp from the idle
			 * list. If that attempt failed, some other thread
			 * must have queued itself after finding no
			 * work to do, so that thread has taken responsibly
			 * for this new work.  A claim (RQ_WAKING) that
			 * reached this thread while it was first on the
			 * list is passed on, as no waker will look at this
			 * thread again before it is first again.  Then this
			 * thread can safely sleep until woken again; each
			 * sleep follows set_current_state() and a test of
			 * RQ_WAKING, so a later claim is not lost.  A claim
			 * that brought a transport (RQ_HANDOFF) passes the
			 * transport on, queued again as an enqueue would.
			 */
			if (test_and_clear_bit(RQ_VICTIM, &rqstp->rq_flags)) {
				/* The stop token (SP_NEED_VICTIM) was taken
				 * by the recheck before the sleep, but a
				 * thread not first cannot leave the list to
				 * exit, and the stopper's wake went to the
				 * first, which then finds no token and lies
				 * down again in front of this thread: the
				 * stopper would wait forever.  Hand the token
				 * back to the first thread.  The barrier
				 * orders the token before the load of the
				 * first thread (svc_stop_kthreads() pairs).
				 */
				set_bit(SP_NEED_VICTIM, &pool->sp_flags);
				smp_mb__after_atomic();
				svc_pool_wake_idle_thread(pool);
				continue;
			}
			/* both bits in one step: a sibling claim landing
			 * between two clears would be passed on as local
			 */
			wf = READ_ONCE(rqstp->rq_flags);
			while (!try_cmpxchg(&rqstp->rq_flags, &wf,
					    wf & ~(BIT(RQ_WAKING) |
						   BIT(RQ_WAKING_SIB))))
				;
			sib = wf & BIT(RQ_WAKING_SIB);
			if (wf & BIT(RQ_WAKING)) {
				struct svc_xprt *xprt;

				xprt = svc_thread_take_handoff(rqstp);
				if (xprt)
					svc_xprt_enqueue_thread(xprt);
				else
					svc_thread_pass_claim(rqstp, sib);
			} else
				did_timeout = svc_schedule_timeout(timeo);
			cyc->walked = false;
			cyc->found = NULL;
			set_current_state(TASK_IDLE | TASK_FREEZABLE);
		}
		__set_current_state(TASK_RUNNING);
	} else {
		cond_resched();
	}
	try_to_freeze();
	return did_timeout;
}

static void svc_add_new_temp_xprt(struct svc_serv *serv, struct svc_xprt *newxpt)
{
	spin_lock_bh(&serv->sv_lock);
	set_bit(XPT_TEMP, &newxpt->xpt_flags);
	list_add(&newxpt->xpt_list, &serv->sv_tempsocks);
	serv->sv_tmpcnt++;
	if (serv->sv_temptimer.function == NULL) {
		/* setup timer to age temp transports */
		serv->sv_temptimer.function = svc_age_temp_xprts;
		mod_timer(&serv->sv_temptimer,
			  jiffies + svc_conn_age_period * HZ);
	}
	spin_unlock_bh(&serv->sv_lock);
	svc_xprt_received(newxpt);
}

/*
 * Receive one call on @xprt into @rqstp, which holds a request slot.
 * Shared by threads and run-to-completion work items.  Returns the
 * call's length, or <= 0 when there is nothing to process.
 */
/*
 * A thread received @rqstp's call on a connection whose calls go to
 * threads (SVC_RTC_THREAD_CALLS): if the hook would serve this one, as a
 * READ with only READs served, let the connection's next receive take the
 * work item again.  The call is classified as the peek classifies it
 * (svc_tcp_peek_parse()), so an NFSv4 COMPOUND is judged by its opnums
 * as an NFSv3 call is by its procedure.  The flavor is not checked: a
 * connection that sends another flavor is marked again by the next peek.
 */
VISIBLE_IF_KUNIT void svc_rtc_note_call(struct svc_rqst *rqstp,
					struct svc_xprt *xprt)
{
	struct svc_rtc_conn *conn = smp_load_acquire(&xprt->xpt_rtc);
	const struct svc_rtc_ops *ops;
	struct svc_call_peek pk;
	__be32 w[SVC_TCP_PEEK_WORDS];
	unsigned int n;
	bool want;

	if (likely(!conn) || !test_bit(SVC_RTC_THREAD_CALLS, &conn->flags) ||
	    rqstp->rq_deferred || test_bit(RQ_RTC_TRY, &rqstp->rq_flags))
		return;
	/* The head's first words from the xid on, behind their record marker */
	n = min_t(unsigned int, rqstp->rq_arg.head[0].iov_len / sizeof(*w),
		  ARRAY_SIZE(w) - 1);
	w[0] = cpu_to_be32(RPC_LAST_STREAM_FRAGMENT | (n * sizeof(*w)));
	memcpy(&w[1], rqstp->rq_arg.head[0].iov_base, n * sizeof(*w));
	if (svc_tcp_peek_parse(w, (n + 1) * sizeof(*w), &pk) < 0)
		return;
	rcu_read_lock();
	ops = rcu_dereference(xprt->xpt_server->sv_rtc);
	want = ops && ops->want_call && ops->want_call(xprt, &pk);
	rcu_read_unlock();
	if (want)
		clear_bit(SVC_RTC_THREAD_CALLS, &conn->flags);
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_note_call);

static int svc_xprt_recv_call(struct svc_rqst *rqstp, struct svc_xprt *xprt)
{
	struct svc_serv *serv = rqstp->rq_server;
	int len;

	assign_bit(RQ_LOCAL, &rqstp->rq_flags,
		   test_bit(XPT_LOCAL, &xprt->xpt_flags));
	/* A work item never takes a deferred call: XPT_DEFERRED sends the
	 * transport to a thread at the next enqueue.
	 */
	rqstp->rq_deferred = test_bit(RQ_RTC_TRY, &rqstp->rq_flags) ?
			     NULL : svc_deferred_dequeue(xprt);
	if (rqstp->rq_deferred)
		len = svc_deferred_recv(rqstp);
	else
		len = xprt->xpt_ops->xpo_recvfrom(rqstp);
	rqstp->rq_reserved = serv->sv_max_mesg;
	if (xprt->xpt_class->xcl_flags & SVC_XPRT_FLAG_WSPACE_RESERVE)
		atomic_add(rqstp->rq_reserved, &xprt->xpt_reserved);
	if (len <= 0)
		return len;

	trace_svc_xdr_recvfrom(&rqstp->rq_arg);
	svc_rtc_note_call(rqstp, xprt);

	clear_bit(XPT_OLD, &xprt->xpt_flags);

	rqstp->rq_chandle.defer = svc_defer;

	if (serv->sv_stats)
		svc_stat_inc(serv->sv_stats, netcnt);
	percpu_counter_inc(&rqstp->rq_pool->sp_messages_arrived);
	/*
	 * A thread's start time is listed by nfsd's rpc_status; an rtc
	 * rqst is on no thread list, so only svc_stats_latency reads its.
	 */
	if (!test_bit(RQ_RTC_TRY, &rqstp->rq_flags) ||
	    trace_svc_stats_latency_enabled())
		rqstp->rq_stime = ktime_get();
	return len;
}

static void svc_handle_xprt(struct svc_rqst *rqstp, struct svc_xprt *xprt)
{
	struct svc_serv *serv = rqstp->rq_server;

	if (test_bit(XPT_CLOSE, &xprt->xpt_flags)) {
		if (test_and_clear_bit(XPT_KILL_TEMP, &xprt->xpt_flags))
			xprt->xpt_ops->xpo_kill_temp_xprt(xprt);
		svc_delete_xprt(xprt);
		/* Leave XPT_BUSY set on the dead xprt: */
		goto out;
	}
	if (test_bit(XPT_LISTENER, &xprt->xpt_flags)) {
		struct svc_xprt *newxpt;
		/*
		 * We know this module_get will succeed because the
		 * listener holds a reference too
		 */
		__module_get(xprt->xpt_class->xcl_owner);
		svc_check_conn_limits(xprt->xpt_server);
		newxpt = xprt->xpt_ops->xpo_accept(xprt);
		if (newxpt) {
			newxpt->xpt_cred = get_cred(xprt->xpt_cred);
			/* No work item is not an error: threads serve it. */
			if (rcu_access_pointer(serv->sv_rtc) &&
			    newxpt->xpt_class->xcl_ident == XPRT_TRANSPORT_TCP)
				svc_rtc_xprt_attach(newxpt, GFP_KERNEL);
			trace_svc_xprt_accept(newxpt, serv->sv_name);
			svc_add_new_temp_xprt(serv, newxpt);
		} else {
			module_put(xprt->xpt_class->xcl_owner);
		}
		svc_xprt_received(xprt);
	} else if (test_bit(XPT_HANDSHAKE, &xprt->xpt_flags)) {
		xprt->xpt_ops->xpo_handshake(xprt);
		svc_xprt_received(xprt);
	} else if (svc_xprt_reserve_slot(rqstp, xprt)) {
		/* XPT_DATA|XPT_DEFERRED case: */
		if (svc_xprt_recv_call(rqstp, xprt) > 0)
			svc_process(rqstp);
	} else
		svc_xprt_received(xprt);

out:
	rqstp->rq_res.len = 0;
	svc_xprt_release(rqstp);
}

/*
 * Run-to-completion fast path.  The connection's work item owns XPT_BUSY,
 * takes a preallocated rqst from the service's pool, receives the call as
 * a thread does (svc_xprt_recv_call(), which releases XPT_BUSY) and runs
 * svc_process() with RQ_RTC_TRY set: lookups are lookup-only (svc_defer()
 * refuses, cache waits are zero) and the READ is submitted IOCB_NOWAIT.
 * svc_send() then queues the reply on the connection's FIFO instead of
 * sending it.  An RQ_RTC_ASYNC call returns at submit; its completion
 * (svc_rtc_complete(), any context) queues it on conn->done and kicks the
 * work item, which encodes and queues the reply.  An RQ_RTC_MISS call is
 * handed, received, to a thread of the transport's pool, which reruns it
 * from its first byte with svc_process().
 */
/*
 * An RQ_RTC_ASYNC call is parked from its submit until its rqst is
 * released (after its completion, encode and send) or handed to a
 * thread: count it on the connection (SVC_RTC_CONN_PARKED) and the pool
 * (svc_rtc_parked_max(), growth, decay).  Only the connection's work
 * item parks, so svc_rtc_fast() reads an exact per-connection count.
 * The pool's count is kept on the CPUs' free-list shards (struct
 * svc_rtc_shard) and summed where it is read.
 */
static atomic_t *svc_rtc_shard_parked(struct svc_rtc_pool *pool)
{
	return &pool->shard[raw_smp_processor_id() % pool->nshard].parked;
}

/* The calls parked on the pool, summed over the CPUs' shards. */
static unsigned int svc_rtc_pool_parked(struct svc_rtc_pool *pool)
{
	unsigned int i;
	int n = 0;

	for (i = 0; i < pool->nshard; i++)
		n += atomic_read(&pool->shard[i].parked);
	return max(n, 0);
}

/*
 * The calls handed to threads whose rqsts are still held: queued on
 * sp_rtc_rqsts or running.  They hold a pool rqst as a parked call does,
 * so they count toward growth and decay.  Kept as @parked is: a call is
 * counted on the CPU that hands it off and uncounted on the one whose
 * thread releases it, so one shard's value can go below 0 and only the
 * sum over the shards is meaningful.
 */
static atomic_t *svc_rtc_shard_handed(struct svc_rtc_pool *pool)
{
	return &pool->shard[raw_smp_processor_id() % pool->nshard].handed;
}

static unsigned int svc_rtc_pool_handed(struct svc_rtc_pool *pool)
{
	unsigned int i;
	int n = 0;

	for (i = 0; i < pool->nshard; i++)
		n += atomic_read(&pool->shard[i].handed);
	return max(n, 0);
}

static void svc_rtc_park(struct svc_rtc_rqst *r)
{
	if (r->parked)
		return;
	r->parked = true;
	atomic_inc(&r->conn->parked);
	/* nfsd's READ has narrowed rq_reserved to its reply (svc_reserve()). */
	r->promised = max(r->rqstp->rq_reserved, 0);
	atomic_long_add(r->promised, &r->conn->parked_bytes);
	atomic_inc(svc_rtc_shard_parked(r->rqstp->rq_server->sv_rtc_pool));
}

/*
 * The call left its async wait: released, or handed to a thread.  Its
 * promise goes back.  While the send bound holds the connection back
 * (SOCK_NOSPACE), enqueue the transport: a promise given back with no
 * ACK to come (a call handed to a thread, a reply dropped) would
 * otherwise leave nothing to call back, and svc_rtc_has_wspace() refuses
 * the enqueue cheaply while the connection is still over the bound.
 */
static void svc_rtc_unpark(struct svc_rtc_rqst *r)
{
	struct svc_rtc_conn *conn = r->conn;
	struct svc_sock *svsk;

	if (r->parked) {
		r->parked = false;
		atomic_dec(&conn->parked);
		atomic_dec(svc_rtc_shard_parked(r->rqstp->rq_server->sv_rtc_pool));
	} else if (!r->promised) {
		return;
	}
	/* A synchronous reply's promise (svc_rtc_queue_reply()) too. */
	atomic_long_sub(r->promised, &conn->parked_bytes);
	r->promised = 0;
	if (!READ_ONCE(svc_rtc_send_max))
		return;
	svsk = container_of(conn->xprt, struct svc_sock, sk_xprt);
	/* Pairs with svc_rtc_sk_full()'s barrier after its mark. */
	smp_mb__after_atomic();
	if (test_bit(SOCK_NOSPACE, &svsk->sk_sock->flags))
		svc_xprt_enqueue(conn->xprt);
}

/*
 * The service-wide ceiling on parked calls, derived from the thread
 * ceiling only: SVC_RTC_CONN_PARKED per thread the service may run
 * (svc_serv_maxthreads(); one connection's worth while it is 0).  Not
 * the running count: READs served here wake no thread, so a dynamic
 * service's running count stays at its floor under READ load.  The
 * pool's target is capped at it too (svc_rtc_pool_size()), so the pool
 * size does not depend on the number of connections.
 */
static unsigned int svc_rtc_parked_max(const struct svc_serv *serv)
{
	return SVC_RTC_CONN_PARKED *
	       max_t(unsigned int, svc_serv_maxthreads(serv), 1);
}

/*
 * A free rqst goes back to the list it was taken from (r->home, set by
 * svc_rtc_pool_get_live()), not to the releasing CPU's.  A call takes its
 * rqst on its connection's CPU, but a call handed to a thread is released
 * on the thread's CPU: releasing there moved the free rqsts onto the few
 * thread CPUs' lists, and every receiving CPU then took them from those
 * lists' locks.  Going home keeps each list to its own CPU.
 */
static void svc_rtc_pool_free_local(struct svc_rtc_pool *pool,
				    struct svc_rtc_rqst *r)
{
	lwq_enqueue(&r->qnode, &pool->shard[r->home].free);
}

/*
 * This CPU's list first, then the shared list (fill and resize use it),
 * then the other CPUs' lists, skipping empty ones unlocked.
 */
static struct svc_rtc_rqst *svc_rtc_pool_get(struct svc_rtc_pool *pool)
{
	unsigned int me = raw_smp_processor_id() % pool->nshard, i;
	struct svc_rtc_rqst *r;

	r = lwq_dequeue(&pool->shard[me].free, struct svc_rtc_rqst, qnode);
	if (r)
		return r;
	r = lwq_dequeue(&pool->free, struct svc_rtc_rqst, qnode);
	if (r)
		return r;
	for (i = 1; i < pool->nshard; i++) {
		struct lwq *q = &pool->shard[(me + i) % pool->nshard].free;

		if (lwq_empty(q))
			continue;
		r = lwq_dequeue(q, struct svc_rtc_rqst, qnode);
		if (r)
			return r;
	}
	return NULL;
}

/* Move every per-CPU free rqst to the shared list (resize, fill). */
static void svc_rtc_pool_gather(struct svc_rtc_pool *pool)
{
	struct svc_rtc_rqst *r;
	unsigned int i;

	for (i = 0; i < pool->nshard; i++)
		while ((r = lwq_dequeue(&pool->shard[i].free,
					struct svc_rtc_rqst, qnode)))
			lwq_enqueue(&r->qnode, &pool->free);
}

/*
 * svc_rtc_fast()'s get: a free rqst and its count.  A new pool rqst fails
 * once svc_rtc_unregister() has killed the count: it goes back on this
 * CPU's list and *@stopping is set (the STOPPING fallback).  Runs
 * (svc_rtc_pin()) always get: live connections still send after
 * unregister, and percpu_ref_get() is valid on a killed ref until
 * svc_rtc_serv_destroy() exits it.
 */
static struct svc_rtc_rqst *svc_rtc_pool_get_live(struct svc_serv *serv,
						  struct svc_rtc_pool *pool,
						  bool *stopping)
{
	struct svc_rtc_rqst *r = svc_rtc_pool_get(pool);

	*stopping = false;
	if (!r)
		return NULL;
	/* Taken here, so back here: a rqst taken from another list moves. */
	r->home = raw_smp_processor_id() % pool->nshard;
	if (!percpu_ref_tryget_live(&serv->sv_rtc_ref)) {
		svc_rtc_pool_free_local(pool, r);
		*stopping = true;
		return NULL;
	}
	if (SVC_RTC_KUNIT_MIRROR)
		this_cpu_inc(*serv->sv_rtc_active);
	return r;
}

static void svc_rtc_pool_put(struct svc_rtc_rqst *r)
{
	struct svc_serv *serv = r->rqstp->rq_server;

	svc_rtc_unpark(r);
	r->conn = NULL;
	svc_rtc_pool_free_local(serv->sv_rtc_pool, r);
	svc_rtc_active_put(serv);
}

static void svc_rtc_rqst_release(struct svc_rtc_rqst *r)
{
	struct svc_rqst *rqstp = r->rqstp;

	rqstp->rq_res.len = 0;
	svc_rtc_count_proc(rqstp);	/* once, for the attempt that ended it */
	clear_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	clear_bit(RQ_RTC_MISS, &rqstp->rq_flags);
	clear_bit(RQ_RTC_ASYNC, &rqstp->rq_flags);
	svc_xprt_release(rqstp);
	svc_rtc_pool_put(r);
}

static void svc_rtc_handoff(struct svc_rtc_rqst *r)
{
	struct svc_rqst *rqstp = r->rqstp;
	struct svc_serv *serv = rqstp->rq_server;
	struct svc_pool *pool = svc_pool_for_cpu(serv);

	/* Off the parked count, onto the handed one: both drive growth. */
	svc_rtc_unpark(r);
	atomic_inc(svc_rtc_shard_handed(serv->sv_rtc_pool));
	svc_rtc_stat_inc(fallback[rqstp->rq_rtc_reason]);
	/*
	 * The rerun admits its READ payload pages afresh: return the region
	 * share, the grant and the swapped reply pages taken by this attempt.
	 * The thread counts the call, so this attempt's count is dropped.
	 */
	svc_rqst_rx_region_unconfine(rqstp, false);
	svc_rqst_rx_region_restore(rqstp);
	clear_bit(RQ_RTC_COUNT, &rqstp->rq_flags);
	lwq_enqueue(&r->qnode, &pool->sp_rtc_rqsts);
	/* as svc_pool_enqueue_xprt(): a sibling's thread steals the call */
	svc_pool_wake_for_work(serv, pool);
}

/* Release rqsts handed to threads that never ran them (unregister). */
static void svc_rtc_handoff_drain(struct svc_serv *serv)
{
	unsigned int i, n = svc_serv_nrpools(serv);
	struct svc_rtc_rqst *r;

	if (!serv->sv_pools)
		return;
	for (i = 0; i < n; i++)
		while ((r = lwq_dequeue(&serv->sv_pools[i].sp_rtc_rqsts,
					struct svc_rtc_rqst, qnode))) {
			/*
			 * Not rerun: let the hook drop what the attempt kept
			 * for the rerun (nfsd: a WRITE's DRC entry).
			 */
			clear_bit(RQ_RTC_MISS, &r->rqstp->rq_flags);
			if (serv->sv_rtc_pool && serv->sv_rtc_pool->ops->rqst_done)
				serv->sv_rtc_pool->ops->rqst_done(r->rqstp);
			atomic_dec(svc_rtc_shard_handed(serv->sv_rtc_pool));
			svc_rtc_rqst_release(r);
		}
}

/* After svc_process() or a completion on the work item. */
static void svc_rtc_after_process(struct svc_rtc_rqst *r)
{
	struct svc_rqst *rqstp = r->rqstp;
	const struct svc_rtc_ops *ops = rqstp->rq_server->sv_rtc_pool->ops;

	if (ops->rqst_done)
		ops->rqst_done(rqstp);
	if (test_bit(RQ_RTC_ASYNC, &rqstp->rq_flags)) {
		svc_rtc_stat_inc(async_submitted);
		svc_rtc_park(r);
		return;
	}
	if (test_bit(RQ_RTC_MISS, &rqstp->rq_flags)) {
		svc_rtc_handoff(r);
		return;
	}
	if (!r->queued)
		svc_rtc_rqst_release(r);	/* dropped: no reply */
}

/* Send one FIFO reply (xpt_mutex held unless @dead) and release it. */
static void svc_rtc_send_reply(struct svc_xprt *xprt,
			       struct svc_rtc_send *send, bool dead)
{
	struct svc_rtc_rqst *r = container_of(send, struct svc_rtc_rqst, send);
	struct svc_rqst *rqstp = r->rqstp;
	int status = -ENOTCONN;

	if (!dead && !WARN_ON_ONCE(!xprt->xpt_ops->xpo_sendto_locked)) {
		if (test_bit(SVC_RTC_SEND_MORE, &r->conn->flags)) {
			set_bit(RQ_SEND_MORE, &rqstp->rq_flags);
			this_cpu_inc(svc_rtc_send_more_n);
		}
		status = xprt->xpt_ops->xpo_sendto_locked(rqstp);
		clear_bit(RQ_SEND_MORE, &rqstp->rq_flags);
	}
	trace_svc_send(rqstp, status);
	if (status >= 0)
		svc_rtc_stat_inc(fast_completed);
	r->queued = false;
	svc_rtc_rqst_release(r);
}

/* svc_send() on a work item: the reply joins the connection's FIFO. */
static void svc_rtc_queue_reply(struct svc_rqst *rqstp)
{
	struct svc_rtc_rqst *r = rqstp->rq_rtc;

	/*
	 * A parked call's reply is counted against the send bound until its
	 * rqst is released.  A synchronous one is counted from here: a pass
	 * may take further calls before it drains the FIFO.
	 */
	if (!r->parked && !r->promised) {
		r->promised = rqstp->rq_res.len;
		atomic_long_add(r->promised, &r->conn->parked_bytes);
	}
	r->queued = true;
	r->send.fn = svc_rtc_send_reply;
	/* The work item drains the FIFO after this call returns. */
	llist_add(&r->send.node, &r->conn->sendq);
}

/**
 * svc_rtc_complete - An RQ_RTC_ASYNC call's I/O finished
 * @rqstp: pool rqst; may be called in any context, including IRQ
 *
 * Only queues @rqstp for its connection's work item, which finishes it.
 */
void svc_rtc_complete(struct svc_rqst *rqstp)
{
	struct svc_rtc_rqst *r = rqstp->rq_rtc;
	struct svc_rtc_conn *conn = r->conn;
	struct svc_xprt *xprt = svc_rtc_pin(conn);

	/* Once published, a running pass may finish @r and reuse it. */
	llist_add(&r->node, &conn->done);
	svc_rtc_published(conn->xprt);
	svc_rtc_queue_pinned(conn, xprt);
}
EXPORT_SYMBOL_GPL(svc_rtc_complete);

static void svc_rtc_run_completions(struct svc_rtc_conn *conn)
{
	struct svc_serv *serv = conn->xprt->xpt_server;
	struct svc_rtc_rqst *r, *t;
	struct llist_node *list;

	if (llist_empty(&conn->done))
		return;
	list = llist_reverse_order(llist_del_all(&conn->done));
	llist_for_each_entry_safe(r, t, list, node) {
		struct svc_rqst *rqstp = r->rqstp;
		/* An rqst in use holds sv_rtc_ref: the pool stays. */
		const struct svc_rtc_ops *ops = serv->sv_rtc_pool->ops;
		int rc = ops->complete ? ops->complete(rqstp) : -EAGAIN;

		if (rc == -EAGAIN) {
			svc_rtc_process_abandon(rqstp);
			svc_rtc_miss(rqstp, SVC_RTC_FB_EAGAIN_COMPLETE);
		} else {
			svc_rtc_process_resume(rqstp, rc);
		}
		svc_rtc_after_process(r);
	}
}

#if IS_ENABLED(CONFIG_SUNRPC_SVC_RTC_KUNIT_TEST)
bool svc_rtc_kunit_no_mem, svc_rtc_kunit_no_slot, svc_rtc_kunit_no_grow;
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_kunit_no_mem);
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_kunit_no_slot);
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_kunit_no_grow);
unsigned int svc_rtc_kunit_no_grow_hits;	/* under svc_rtc_mutex */
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_kunit_no_grow_hits);
#define svc_rtc_inject_no_mem()		READ_ONCE(svc_rtc_kunit_no_mem)
#define svc_rtc_inject_no_slot()	READ_ONCE(svc_rtc_kunit_no_slot)
#define svc_rtc_inject_no_grow()	\
	(READ_ONCE(svc_rtc_kunit_no_grow) && ++svc_rtc_kunit_no_grow_hits)
#else
#define svc_rtc_inject_no_mem()		false
#define svc_rtc_inject_no_slot()	false
#define svc_rtc_inject_no_grow()	false
#endif

/*
 * The pool starts empty, so a service whose hook never wants a call
 * (nfsd with buffered reads) holds no rqsts.  The first call that wants
 * the fast path arms it; that call goes to a thread while the pool
 * fills.  Once armed the pool holds svc_rtc_pool_floor() rqsts until
 * unregistered.  A later call that finds no free rqst goes to a thread
 * too and asks the fill (SVC_RTC_POOL_GROW) to grow the pool if most of
 * it is parked on async I/O or handed to threads (see
 * %SVC_RTC_POOL_STEP).  After a failed growth (SVC_RTC_POOL_NOGROW) no
 * call queues the fill until the decay pass clears it.
 */
static void svc_rtc_pool_arm(struct svc_rtc_pool *pool)
{
	if (!test_bit(SVC_RTC_POOL_ARMED, &pool->flags)) {
		if (!test_and_set_bit(SVC_RTC_POOL_ARMED, &pool->flags))
			queue_work(system_dfl_wq, &pool->fill);
		return;
	}
	if (test_bit(SVC_RTC_POOL_NOGROW, &pool->flags))
		return;
	if (!test_bit(SVC_RTC_POOL_GROW, &pool->flags))
		set_bit(SVC_RTC_POOL_GROW, &pool->flags);
	queue_work(system_dfl_wq, &pool->fill);
}

static void svc_rtc_fast(struct svc_rtc_conn *conn)
{
	struct svc_xprt *xprt = conn->xprt;
	struct svc_serv *serv = xprt->xpt_server;
	struct svc_rtc_pool *pool = serv->sv_rtc_pool;
	enum svc_rtc_reason reason;
	struct svc_rtc_rqst *r = NULL;
	struct svc_rqst *rqstp;
	bool stopping = false;

	/* Only this work item parks calls: the count is exact here. */
	if (atomic_read(&conn->parked) >= SVC_RTC_CONN_PARKED) {
		reason = SVC_RTC_FB_CONN_FULL;
		goto thread;
	}
	/*
	 * Other connections park concurrently: a ceiling, not a count.
	 * Every parked call holds a pool rqst, so the ceiling can be
	 * reached only while the pool holds at least that many; the
	 * CPUs' counts are summed only then.  That test does not bound the
	 * cost: calls handed to threads also grow the pool to the cap with
	 * few calls parked, and for as long as the pool sits at the cap
	 * with parked below it every call here sums every CPU's shard
	 * (one cache line per CPU, lines other CPUs write) and goes on.
	 */
	if (pool && READ_ONCE(pool->nr) >= svc_rtc_parked_max(serv) &&
	    svc_rtc_pool_parked(pool) >= svc_rtc_parked_max(serv)) {
		reason = SVC_RTC_FB_SERV_FULL;
		goto thread;
	}
	if (pool)
		r = svc_rtc_pool_get_live(serv, pool, &stopping);
	/*
	 * A pass that took calls before this one holds their rqsts until it
	 * sends their replies: send them, as the pass between would have,
	 * before finding the pool empty.
	 */
	if (!r && !stopping && pool &&
	    (conn->pending || !llist_empty(&conn->sendq))) {
		svc_rtc_drain_sends(conn, svc_rtc_conn_dead(conn));
		r = svc_rtc_pool_get_live(serv, pool, &stopping);
	}
	if (stopping) {
		reason = SVC_RTC_FB_STOPPING;
		goto thread;
	}
	if (!r) {
		if (pool)
			svc_rtc_pool_arm(pool);
		reason = SVC_RTC_FB_POOL_EMPTY;
		goto thread;
	}
	r->conn = conn;
	r->queued = false;
	rqstp = r->rqstp;
	if (svc_rtc_inject_no_mem() || !__svc_alloc_arg(rqstp, conn)) {
		reason = SVC_RTC_FB_NO_MEM;
		goto put;
	}
	if (svc_rtc_inject_no_slot() || !svc_xprt_reserve_slot(rqstp, xprt)) {
		reason = SVC_RTC_FB_NO_SLOT;
		goto put;
	}
	svc_xprt_get(xprt);
	rqstp->rq_xprt = xprt;
	/* Lookup-only: a cache miss never waits on the work item. */
	rqstp->rq_chandle.thread_wait = 0;
	rqstp->rq_rtc_reason = SVC_RTC_FB_MISS;
	set_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	if (svc_xprt_recv_call(rqstp, xprt) <= 0) {
		svc_rtc_stat_inc(recv_empty);
		svc_rtc_rqst_release(r);
		return;
	}
	svc_process(rqstp);
	svc_rtc_after_process(r);
	return;

put:
	svc_rtc_pool_put(r);
thread:
	svc_rtc_stat_inc(fallback[reason]);
	svc_xprt_enqueue_thread(xprt);
}

/*
 * Pool rqst @i is spread across the serv's pools and allocated on its
 * pool's node; its per-pool counters land on that pool.
 */
static struct svc_rtc_rqst *svc_rtc_rqst_new(struct svc_serv *serv,
					     const struct svc_rtc_ops *ops,
					     unsigned int i)
{
	struct svc_pool *sp = &serv->sv_pools[i % svc_serv_nrpools(serv)];
	int node = svc_pool_node(serv, sp);
	struct svc_rtc_rqst *r = kzalloc_node(sizeof(*r), GFP_KERNEL, node);

	if (!r)
		return NULL;
	r->rqstp = svc_rqst_alloc(serv, sp, node);
	if (!r->rqstp)
		goto out_free;
	set_bit(RQ_RTC, &r->rqstp->rq_flags);
	r->rqstp->rq_rtc = r;
	if (ops->rqst_init && ops->rqst_init(r->rqstp))
		goto out_rqst;
	return r;

out_rqst:
	svc_rqst_free(r->rqstp);
out_free:
	kfree(r);
	return NULL;
}

static void svc_rtc_rqst_destroy(const struct svc_rtc_ops *ops,
				 struct svc_rtc_rqst *r)
{
	if (ops->rqst_free)
		ops->rqst_free(r->rqstp);
	svc_rqst_free(r->rqstp);
	kfree(r);
}

static void svc_rtc_pool_free(struct svc_rtc_pool *pool)
{
	struct svc_rtc_rqst *r, *t;

	atomic_sub(pool->nr, &svc_rtc_pool_rqsts);
	list_for_each_entry_safe(r, t, &pool->all, all) {
		list_del(&r->all);
		svc_rtc_rqst_destroy(pool->ops, r);
	}
	kfree(pool->shard);
	kfree(pool);
}

/*
 * Size @pool to @nr rqsts.  Grows with GFP_KERNEL in process context; on
 * an allocation failure keeps the rqsts it allocated.  Shrinks by
 * freeing idle rqsts only (rqsts in use stay until a later resize).
 */
static int svc_rtc_pool_set_locked(struct svc_serv *serv,
				   struct svc_rtc_pool *pool, unsigned int nr)
{
	unsigned int was = pool->nr;
	struct svc_rtc_rqst *r;
	int ret = 0;

	lockdep_assert_held(&svc_rtc_mutex);
	if (pool->nr > nr)
		svc_rtc_pool_gather(pool);	/* idle rqsts to the shared list */
	while (pool->nr < nr) {
		r = svc_rtc_inject_no_grow() ? NULL :
			svc_rtc_rqst_new(serv, pool->ops, pool->nr);
		if (!r) {
			ret = -ENOMEM;
			break;
		}
		list_add(&r->all, &pool->all);
		pool->nr++;
		lwq_enqueue(&r->qnode, &pool->free);
	}
	while (pool->nr > nr) {
		r = lwq_dequeue(&pool->free, struct svc_rtc_rqst, qnode);
		if (!r)
			break;
		list_del(&r->all);
		pool->nr--;
		svc_rtc_rqst_destroy(pool->ops, r);
	}
	WRITE_ONCE(serv->sv_rtc_nr, pool->nr);
	if (pool->nr > was) {
		unsigned int now = atomic_add_return(pool->nr - was,
						     &svc_rtc_pool_rqsts);

		atomic_long_add(pool->nr - was, &svc_rtc_pool_grown);
		if (now > svc_rtc_pool_peak)
			WRITE_ONCE(svc_rtc_pool_peak, now);
	} else if (pool->nr < was) {
		atomic_sub(was - pool->nr, &svc_rtc_pool_rqsts);
		atomic_long_add(was - pool->nr, &svc_rtc_pool_shrunk);
	}
	return ret;
}

#if IS_ENABLED(CONFIG_KUNIT)
/**
 * svc_rtc_pool_set - Size the service's preallocated rtc rqsts
 * @serv: service with a registered hook (otherwise a no-op)
 * @nr: wanted rqsts
 *
 * Return: 0, or -ENOMEM if the pool could not grow to @nr.
 */
VISIBLE_IF_KUNIT int svc_rtc_pool_set(struct svc_serv *serv, unsigned int nr)
{
	int ret = 0;

	mutex_lock(&svc_rtc_mutex);
	if (serv->sv_rtc_pool)
		ret = svc_rtc_pool_set_locked(serv, serv->sv_rtc_pool, nr);
	mutex_unlock(&svc_rtc_mutex);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_pool_set);

/*
 * KUnit: take a free rqst on this CPU through svc_rtc_fast()'s get.  After
 * the kill it fails, re-enqueues the rqst and sets *@stopping, as
 * svc_rtc_fast() falls back with SVC_RTC_FB_STOPPING.
 */
VISIBLE_IF_KUNIT struct svc_rtc_rqst *svc_rtc_pool_take(struct svc_serv *serv,
							bool *stopping)
{
	struct svc_rtc_pool *pool = serv->sv_rtc_pool;

	*stopping = false;
	if (!pool)
		return NULL;
	return svc_rtc_pool_get_live(serv, pool, stopping);
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_pool_take);

/* KUnit: release @r on this CPU as a finished call does. */
VISIBLE_IF_KUNIT void svc_rtc_pool_give(struct svc_rtc_rqst *r)
{
	svc_rtc_pool_put(r);
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_pool_give);

/* KUnit: pin @xprt's connection as a run pass does (svc_rtc_pin()). */
VISIBLE_IF_KUNIT void svc_rtc_kunit_pin(struct svc_xprt *xprt)
{
	svc_rtc_pin(xprt->xpt_rtc);
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_kunit_pin);

/* KUnit: drop that pin as the pass's end does (svc_rtc_run_done()). */
VISIBLE_IF_KUNIT void svc_rtc_kunit_unpin(struct svc_xprt *xprt)
{
	svc_rtc_run_done(xprt);
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_kunit_unpin);
#endif

#if IS_ENABLED(CONFIG_SUNRPC_SVC_RTC_KUNIT_TEST)
/*
 * KUnit: runs and rqsts of @serv in use, the sum of the CPUs' counts: a
 * get and its put may be on different CPUs, so one CPU's count can be
 * negative.  Exact while no get or put runs, which is when the suites
 * read it.  Same gate as SVC_RTC_KUNIT_MIRROR: other builds do not keep
 * the count.
 */
long svc_rtc_active_read(struct svc_serv *serv)
{
	long sum = 0;
	int cpu;

	if (!serv->sv_rtc_active)
		return 0;
	for_each_possible_cpu(cpu)
		sum += *per_cpu_ptr(serv->sv_rtc_active, cpu);
	return sum;
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_active_read);

/* KUnit: the calls handed to threads whose rqsts @serv's pool still holds. */
unsigned int svc_rtc_kunit_handed(struct svc_serv *serv)
{
	return svc_rtc_pool_handed(serv->sv_rtc_pool);
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_kunit_handed);
#endif

/* The target for @parked calls in flight: half again, at least a step. */
static unsigned int svc_rtc_pool_headroom(unsigned int parked)
{
	return parked ? parked + max_t(unsigned int, parked / 2,
				       SVC_RTC_POOL_STEP) : 0;
}

/*
 * The pool's floor: the headroom of one call per thread of the service's
 * ceiling (svc_serv_maxthreads()), not per running thread.  A free
 * rqst goes back to the list of the CPU that released it, and a CPU
 * whose list is empty takes one another CPU released, whose svc_rqst is
 * then cold in its cache.  With only one rqst per thread most of the
 * pool is in flight under load, so every CPU's list runs empty and
 * nearly every call takes such a rqst; the spare half keeps each CPU
 * reusing its own.
 */
static unsigned int svc_rtc_pool_floor(const struct svc_serv *serv)
{
	return svc_rtc_pool_headroom(svc_serv_maxthreads(serv));
}

static void svc_rtc_pool_decay_arm(struct svc_rtc_pool *pool)
{
	queue_delayed_work(system_dfl_wq, &pool->decay, SVC_RTC_POOL_DECAY);
}

/*
 * Move @serv's armed pool toward
 * max(svc_rtc_pool_floor(), min(@pool->want, svc_rtc_parked_max())), at most
 * %SVC_RTC_POOL_STEP allocations per svc_rtc_mutex hold.  The pool is
 * looked up under the mutex on every pass, so no pass touches a pool
 * svc_rtc_unregister() has taken off @serv.  An allocation failure keeps
 * what was allocated, lowers @pool->want to it and stops growth
 * (SVC_RTC_POOL_NOGROW) until the next decay pass.
 */
static void svc_rtc_pool_size(struct svc_serv *serv)
{
	struct svc_rtc_pool *pool;
	unsigned int target;
	bool more;

	do {
		more = false;
		mutex_lock(&svc_rtc_mutex);
		pool = serv->sv_rtc_pool;
		if (!pool || !test_bit(SVC_RTC_POOL_ARMED, &pool->flags)) {
			mutex_unlock(&svc_rtc_mutex);
			return;
		}
		target = max(svc_rtc_pool_floor(serv),
			     min(pool->want, svc_rtc_parked_max(serv)));
		if (test_bit(SVC_RTC_POOL_NOGROW, &pool->flags))
			target = min(target, pool->nr);
		if (target <= pool->nr) {
			svc_rtc_pool_set_locked(serv, pool, target);
		} else if (svc_rtc_pool_set_locked(serv, pool,
				min(target, pool->nr + SVC_RTC_POOL_STEP))) {
			pool->want = pool->nr;
			set_bit(SVC_RTC_POOL_NOGROW, &pool->flags);
			svc_rtc_pool_decay_arm(pool);
		} else {
			more = pool->nr < target;
		}
		mutex_unlock(&svc_rtc_mutex);
		if (more)
			cond_resched();
	} while (more);
}

/**
 * svc_rtc_pool_resize - Follow the service's thread ceiling
 * @serv: service
 *
 * An armed pool holds svc_rtc_pool_floor(), half again as many rqsts as
 * nfsd threads, or the target its parked calls set (@pool->want) if that
 * is larger, capped at
 * svc_rtc_parked_max(); see %SVC_RTC_POOL_STEP for the bound.  Failure
 * to grow only means more pool_empty fallbacks.  A pool no call has
 * wanted yet (not armed) stays empty.
 */
void svc_rtc_pool_resize(struct svc_serv *serv)
{
	/* Looks the pool up under svc_rtc_mutex on every pass. */
	svc_rtc_pool_size(serv);
}
EXPORT_SYMBOL_GPL(svc_rtc_pool_resize);

/*
 * A call found no free rqst (SVC_RTC_POOL_GROW): if the pool holds its
 * floor (svc_rtc_pool_floor()) and at least 3/4 of it is held by calls in
 * flight, parked on async I/O or handed to threads (stable WRITEs),
 * raise the target to those calls' headroom, capped at
 * svc_rtc_parked_max().  A handed call stays in the count until its
 * thread releases the rqst.  The free lists are not consulted: a release on
 * any CPU can refill one between the miss and this fill, which must
 * still grow the pool for the parked calls.
 */
static void svc_rtc_pool_fill(struct work_struct *work)
{
	struct svc_rtc_pool *pool = container_of(work, struct svc_rtc_pool,
						 fill);
	struct svc_serv *serv = pool->serv;
	unsigned int parked;

	mutex_lock(&svc_rtc_mutex);
	if (serv->sv_rtc_pool == pool &&
	    test_and_clear_bit(SVC_RTC_POOL_GROW, &pool->flags) &&
	    !test_bit(SVC_RTC_POOL_NOGROW, &pool->flags) &&
	    pool->nr >= svc_rtc_pool_floor(serv)) {
		parked = svc_rtc_pool_parked(pool) + svc_rtc_pool_handed(pool);
		/* The high water is taken here and at decay only. */
		if (parked > READ_ONCE(pool->hw))
			WRITE_ONCE(pool->hw, parked);
		if (parked * 4 >= pool->nr * 3) {
			pool->want = max(pool->want,
					 min(svc_rtc_pool_headroom(parked),
					     svc_rtc_parked_max(serv)));
			svc_rtc_pool_decay_arm(pool);
		}
	}
	mutex_unlock(&svc_rtc_mutex);
	svc_rtc_pool_size(serv);
}

/*
 * SVC_RTC_POOL_DECAY after a growth: drop the target to the headroom of
 * the parked high water of the period just ended, free idle rqsts above
 * it, lift a failed growth's back-off, and run again while above the
 * floor.
 */
static void svc_rtc_pool_decay(struct work_struct *work)
{
	struct svc_rtc_pool *pool = container_of(to_delayed_work(work),
						 struct svc_rtc_pool, decay);
	struct svc_serv *serv = pool->serv;
	unsigned int now, recent, floor;

	mutex_lock(&svc_rtc_mutex);
	if (serv->sv_rtc_pool != pool) {
		mutex_unlock(&svc_rtc_mutex);
		return;
	}
	now = svc_rtc_pool_parked(pool) + svc_rtc_pool_handed(pool);
	recent = max(READ_ONCE(pool->hw), now);
	WRITE_ONCE(pool->hw, now);
	pool->want = min(pool->want, svc_rtc_pool_headroom(recent));
	clear_bit(SVC_RTC_POOL_NOGROW, &pool->flags);
	floor = svc_rtc_pool_floor(serv);
	if (pool->want > floor || pool->nr > max(floor, pool->want))
		svc_rtc_pool_decay_arm(pool);
	mutex_unlock(&svc_rtc_mutex);
	svc_rtc_pool_size(serv);
}

/*
 * svc_rtc_rebalance_ms: placement counts work items, and connections that
 * connect at once can race to one CPU.  Every svc_rtc_rebalance_ms
 * (default 100; 0 is every second) the pool rereads the NAPI CPUs and, in
 * each node, moves one connection off a CPU it may not use, else from
 * the CPU holding the most to the CPU holding the fewest when they
 * differ by two or more.  Counts only, never across nodes, never onto a
 * NAPI CPU.  The counts cover every service; a CPU whose connections are
 * all another service's is left to that service's pass.  The work item
 * runs where the connection's CPU says at its next queue.
 */
static unsigned int svc_rtc_rebalance_ms __read_mostly = 100;
module_param(svc_rtc_rebalance_ms, uint, 0644);
MODULE_PARM_DESC(svc_rtc_rebalance_ms,
		 "Milliseconds between run-to-completion connection count rebalance passes (default 100; 0: every second)");

static void svc_rtc_rebalance(struct work_struct *work)
{
	struct svc_rtc_pool *pool = container_of(to_delayed_work(work),
						 struct svc_rtc_pool,
						 rebalance);
	unsigned int ms = READ_ONCE(svc_rtc_rebalance_ms);
	const struct cpumask *allowed = svc_rtc_allowed();
	struct svc_serv *serv = pool->serv;
	struct svc_xprt *xprt;
	int nid;

	svc_rtc_napi_scan();
	for_each_online_node(nid) {
		const struct cpumask *node = cpumask_of_node(nid);
		int cpu, hi = -1, lo = -1, bad = -1, tier;
		int hi_n = 0, lo_n = INT_MAX;

		for (tier = allowed ? 0 : 1; tier < 2 && lo < 0; tier++) {
			bad = -1;
			for_each_cpu_and(cpu, node, cpu_online_mask) {
				int n = atomic_read(per_cpu_ptr(&svc_rtc_placed,
								cpu));

				if (!svc_rtc_cpu_eligible(cpu, &svc_rtc_napi_mask,
							  cpu_online_mask,
							  tier ? NULL : allowed)) {
					if (n > 0)
						bad = cpu;
					continue;
				}
				if (n > hi_n) {
					hi_n = n;
					hi = cpu;
				}
				if (n < lo_n) {
					lo_n = n;
					lo = cpu;
				}
			}
		}
		if (lo < 0)
			continue;
		if (bad >= 0)
			hi = bad;
		else if (hi_n - lo_n < 2)
			continue;
		spin_lock_bh(&serv->sv_lock);
		list_for_each_entry(xprt, &serv->sv_tempsocks, xpt_list) {
			struct svc_rtc_conn *conn = READ_ONCE(xprt->xpt_rtc);

			if (conn && READ_ONCE(conn->cpu) == hi &&
			    !test_bit(XPT_DEAD, &xprt->xpt_flags)) {
				svc_rtc_set_cpu(conn, lo);
				atomic_long_inc(&svc_rtc_rebalanced);
				break;
			}
		}
		spin_unlock_bh(&serv->sv_lock);
	}
	queue_delayed_work(system_dfl_wq, &pool->rebalance,
			   ms ? msecs_to_jiffies(ms) : HZ);
}

#if IS_ENABLED(CONFIG_KUNIT)
/* Serve @xprt (XPT_BUSY held) as a thread would, for comparison tests. */
VISIBLE_IF_KUNIT bool svc_rtc_thread_serve(struct svc_rqst *rqstp,
					   struct svc_xprt *xprt)
{
	if (!svc_alloc_arg(rqstp))
		return false;
	svc_xprt_get(xprt);
	rqstp->rq_xprt = xprt;
	svc_handle_xprt(rqstp, xprt);
	return true;
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_thread_serve);
#endif

/*
 * More work is pending in @pool after this thread dequeued some: claim
 * another thread for it, in @pool or else in a sibling pool.  @pool is
 * this thread's own pool, or the pool it stole from.
 */
static void svc_thread_wake_next(struct svc_rqst *rqstp,
				 struct svc_pool *pool)
{
	struct svc_serv *serv = rqstp->rq_server;

	if (pool == rqstp->rq_pool ? svc_thread_should_sleep(rqstp) :
				     lwq_empty(&pool->sp_xprts) &&
				     lwq_empty(&pool->sp_rtc_rqsts))
		return;
	svc_pool_wake_for_work(serv, pool);
}

/* Run an rtc call handed to @pool on @thr; see svc_rtc_thread_run(). */
static bool svc_rtc_thread_run_from(struct svc_rqst *thr,
				    struct svc_pool *pool)
{
	struct svc_pool_ext *ext = thr->rq_server->sv_pool_ext;
	const struct svc_rtc_ops *ops;
	struct svc_rtc_rqst *r;
	struct svc_rqst *rqstp;

	if (likely(lwq_empty(&pool->sp_rtc_rqsts)))
		return false;
	r = lwq_dequeue(&pool->sp_rtc_rqsts, struct svc_rtc_rqst, qnode);
	if (!r)
		return false;
	if (pool != thr->rq_pool)
		percpu_counter_inc(&ext[thr->rq_pool->sp_id].steals);
	svc_thread_wake_next(thr, pool);
	rqstp = r->rqstp;
	/* The thread path's adaptive cache wait (svc_recv()). */
	rqstp->rq_chandle.thread_wait = thr->rq_pool->sp_idle_threads.first ?
					5 * HZ : 1 * HZ;
	clear_bit(RQ_RTC_TRY, &rqstp->rq_flags);
	clear_bit(RQ_RTC_MISS, &rqstp->rq_flags);
	svc_process(rqstp);
	/* An rqst in use holds sv_rtc_ref: the pool stays. */
	ops = rqstp->rq_server->sv_rtc_pool->ops;
	if (ops->rqst_done)
		ops->rqst_done(rqstp);
	/* Before the release: the rqst's sv_rtc_ref keeps the pool alive. */
	atomic_dec(svc_rtc_shard_handed(rqstp->rq_server->sv_rtc_pool));
	svc_rtc_rqst_release(r);
	return true;
}

/**
 * svc_rtc_thread_run - Run an rtc call handed to this thread's pool
 * @thr: an idle service thread
 *
 * The call was received on a work item and abandoned (lookup miss,
 * -EAGAIN); it reruns here from its first byte with the thread's cache
 * waits and deferral, and its reply goes out through svc_send() as any
 * thread's does.
 *
 * Return: true if a call was run.
 */
VISIBLE_IF_KUNIT bool svc_rtc_thread_run(struct svc_rqst *thr)
{
	return svc_rtc_thread_run_from(thr, thr->rq_pool);
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_thread_run);

/**
 * svc_rtc_thread_steal - Run an rtc call handed to a sibling pool
 * @thr: an idle service thread that found no transport
 *
 * Takes a call from the pools svc_xprt_steal() takes transports from,
 * so a call handed to a pool that has since lost its threads still runs.
 *
 * Return: true if a call was run.
 */
VISIBLE_IF_KUNIT bool svc_rtc_thread_steal(struct svc_rqst *thr)
{
	struct svc_serv *serv = thr->rq_server;
	struct svc_pool *pool;

	if (!svc_pool_may_steal(serv, thr->rq_pool))
		return false;
	pool = svc_pool_steal_scan(serv->sv_pools, serv->sv_pool_ext,
				   thr->rq_pool->sp_id, NULL, SVC_STEAL_RTC, true);
	return pool && svc_rtc_thread_run_from(thr, pool);
}
EXPORT_SYMBOL_IF_KUNIT(svc_rtc_thread_steal);

/* As svc_rtc_thread_steal(), within the idle period @cyc */
static bool svc_rtc_thread_steal_cycle(struct svc_rqst *thr,
				       struct svc_steal_cycle *cyc)
{
	struct svc_serv *serv = thr->rq_server;
	struct svc_pool *pool = cyc->found;

	if (!svc_pool_may_steal(serv, thr->rq_pool))
		return false;
	if (pool && svc_pool_steal_one(pool, NULL, SVC_STEAL_RTC))
		return svc_rtc_thread_run_from(thr, pool);
	if (!cyc->walked) {
		cyc->walked = true;
		return svc_rtc_thread_steal(thr);
	}
	pool = svc_pool_steal_scan(serv->sv_pools, serv->sv_pool_ext,
				   thr->rq_pool->sp_id, NULL, SVC_STEAL_RTC,
				   false);
	return pool && svc_rtc_thread_run_from(thr, pool);
}

/*
 * An idle thread may exit only while its pool has more threads than its
 * minimum, and a pool without a minimum keeps every thread.
 */
static bool svc_pool_can_shrink(const struct svc_pool *pool)
{
	return pool->sp_nrthrmin && pool->sp_nrthreads > pool->sp_nrthrmin;
}

/**
 * svc_recv - Receive and process the next request on any transport
 * @rqstp: an idle RPC service thread
 * @timeo: timeout (in jiffies) (0 means infinite timeout)
 *
 * This code is carefully organised not to touch any cachelines in
 * the shared svc_serv structure, only cachelines in the local
 * svc_pool.
 *
 * If the timeout is 0, then the sleep will never time out.  Nor does it
 * while the pool could not lose this thread, as the timeout is only there
 * to let it go.
 *
 * Returns -ETIMEDOUT if idle for an extended period
 *         -EBUSY if there is more work to do than available threads
 *         0 otherwise.
 */
int svc_recv(struct svc_rqst *rqstp, long timeo)
{
	struct svc_steal_cycle cyc = {};
	struct svc_pool *pool = rqstp->rq_pool;
	struct svc_xprt *handed;
	struct svc_pool *from;
	bool did_timeout;
	int ret = 0;

	/* Other CPUs write the queue's line on every arrival and dequeue;
	 * start its fetch before the work that comes before the dequeue.
	 */
	prefetch(&pool->sp_xprts);
	if (!svc_alloc_arg(rqstp))
		return ret;

	/*
	 * A busy server's threads go idle and are woken many times a
	 * millisecond, and a timed sleep arms a timer and deletes it each
	 * time.  A thread its pool could not lose sleeps without one.  The
	 * pool grows past its minimum only when svc_recv() finds no thread
	 * idle, so no thread is still asleep from before.  A thread asleep
	 * when the minimum is lowered may go from its next idle sleep.
	 */
	did_timeout = svc_thread_wait_for_work(rqstp,
					       svc_pool_can_shrink(pool) ?
					       timeo : 0, &cyc);
	handed = svc_thread_take_handoff(rqstp);

	if (!handed && did_timeout && svc_thread_should_sleep(rqstp) &&
	    svc_pool_can_shrink(pool))
		ret = -ETIMEDOUT;

	/*
	 * Every thread passes here each time it wakes, and the bit is
	 * rarely set: read it first, so the pool's flags are not written
	 * from every CPU.
	 */
	if (test_bit(SP_TASK_PENDING, &pool->sp_flags))
		clear_bit(SP_TASK_PENDING, &pool->sp_flags);

	if (svc_thread_should_stop(rqstp)) {
		if (handed)
			svc_xprt_enqueue_thread(handed);
		/*
		 * A pool losing its last thread leaves its queues to siblings;
		 * with svc_pool_siblings=N, svc_set_pool_threads() moves them to
		 * the serving pool once the thread is gone (svc_pool_rehome()).
		 */
		svc_thread_wake_next(rqstp, pool);
		return ret;
	}

	/* A handed transport first: svc_thread_wake_next() below finds
	 * the rtc work this skips, as it finds a queued transport.
	 */
	if (!handed && svc_rtc_thread_run(rqstp))
		return ret;

	from = pool;
	if (handed) {
		svc_xprt_get(handed);
		rqstp->rq_xprt = handed;
	} else {
		rqstp->rq_xprt = svc_xprt_dequeue(pool);
	}
	if (!rqstp->rq_xprt)
		rqstp->rq_xprt = svc_thread_steal(rqstp, &from, &cyc);
	if (rqstp->rq_xprt) {
		struct svc_xprt *xprt = rqstp->rq_xprt;

		svc_thread_wake_next(rqstp, from);
		/* Normally we will wait up to 5 seconds for any required
		 * cache information to be provided.  When there are no
		 * idle threads, we reduce the wait time.
		 */
		if (pool->sp_idle_threads.first) {
			rqstp->rq_chandle.thread_wait = 5 * HZ;
		} else {
			rqstp->rq_chandle.thread_wait = 1 * HZ;
			/*
			 * No idle threads: signal -EBUSY so the caller
			 * can consider spawning another thread. Use
			 * SP_TASK_STARTING to limit this signal to one
			 * thread at a time; the caller clears this flag
			 * after starting a new thread.
			 */
			if (!did_timeout && timeo &&
			    !test_and_set_bit(SP_TASK_STARTING,
					      &pool->sp_flags))
				ret = -EBUSY;
		}

		trace_svc_xprt_dequeue(rqstp);
		svc_handle_xprt(rqstp, xprt);
	} else if (svc_rtc_thread_steal_cycle(rqstp, &cyc)) {
		return ret;
	}

#if defined(CONFIG_SUNRPC_BACKCHANNEL)
	if (svc_is_backchannel(rqstp)) {
		struct svc_serv *serv = rqstp->rq_server;
		struct rpc_rqst *req;

		req = lwq_dequeue(&serv->sv_cb_list,
				  struct rpc_rqst, rq_bc_list);
		if (req) {
			svc_thread_wake_next(rqstp, pool);
			svc_process_bc(req, rqstp);
		}
	}
#endif
	return ret;
}
EXPORT_SYMBOL_GPL(svc_recv);

/**
 * svc_send - Return reply to client
 * @rqstp: RPC transaction context
 *
 */
void svc_send(struct svc_rqst *rqstp)
{
	struct svc_xprt	*xprt;
	struct xdr_buf	*xb;
	int status;

	xprt = rqstp->rq_xprt;

	/* calculate over-all length */
	xb = &rqstp->rq_res;
	xb->len = xb->head[0].iov_len +
		xb->page_len +
		xb->tail[0].iov_len;
	trace_svc_xdr_sendto(rqstp->rq_xid, xb);
	trace_svc_stats_latency(rqstp);

	if (test_bit(RQ_RTC_TRY, &rqstp->rq_flags)) {
		svc_rtc_queue_reply(rqstp);
		return;
	}
	status = xprt->xpt_ops->xpo_sendto(rqstp);

	trace_svc_send(rqstp, status);
}

/*
 * Timer function to close old temporary transports, using
 * a mark-and-sweep algorithm.
 */
static void svc_age_temp_xprts(struct timer_list *t)
{
	struct svc_serv *serv = timer_container_of(serv, t, sv_temptimer);
	struct svc_xprt *xprt;
	struct list_head *le, *next;

	dprintk("svc_age_temp_xprts\n");

	if (!spin_trylock_bh(&serv->sv_lock)) {
		/* busy, try again 1 sec later */
		dprintk("svc_age_temp_xprts: busy\n");
		mod_timer(&serv->sv_temptimer, jiffies + HZ);
		return;
	}

	list_for_each_safe(le, next, &serv->sv_tempsocks) {
		xprt = list_entry(le, struct svc_xprt, xpt_list);

		/* First time through, just mark it OLD. Second time
		 * through, close it. */
		if (!test_and_set_bit(XPT_OLD, &xprt->xpt_flags))
			continue;
		if (kref_read(&xprt->xpt_ref) > 1 ||
		    test_bit(XPT_BUSY, &xprt->xpt_flags))
			continue;
		list_del_init(le);
		set_bit(XPT_CLOSE, &xprt->xpt_flags);
		dprintk("queuing xprt %p for closing\n", xprt);

		/* a thread will dequeue and close it soon */
		svc_xprt_enqueue(xprt);
	}
	spin_unlock_bh(&serv->sv_lock);

	mod_timer(&serv->sv_temptimer, jiffies + svc_conn_age_period * HZ);
}

/* Close temporary transports whose xpt_local matches server_addr immediately
 * instead of waiting for them to be picked up by the timer.
 *
 * This is meant to be called from a notifier_block that runs when an ip
 * address is deleted.
 */
void svc_age_temp_xprts_now(struct svc_serv *serv, struct sockaddr *server_addr)
{
	struct svc_xprt *xprt;
	struct list_head *le, *next;

	spin_lock_bh(&serv->sv_lock);
	list_for_each_safe(le, next, &serv->sv_tempsocks) {
		xprt = list_entry(le, struct svc_xprt, xpt_list);
		if (!rpc_cmp_addr(server_addr, (struct sockaddr *)
				&xprt->xpt_local))
			continue;
		list_del_init(le);
		set_bit(XPT_CLOSE, &xprt->xpt_flags);
		set_bit(XPT_KILL_TEMP, &xprt->xpt_flags);
		dprintk("svc_age_temp_xprts_now: queuing xprt %p for closing\n",
				xprt);
		svc_xprt_enqueue(xprt);
	}
	spin_unlock_bh(&serv->sv_lock);
}
EXPORT_SYMBOL_GPL(svc_age_temp_xprts_now);

static void call_xpt_users(struct svc_xprt *xprt)
{
	struct svc_xpt_user *u;

	spin_lock(&xprt->xpt_lock);
	while (!list_empty(&xprt->xpt_users)) {
		u = list_first_entry(&xprt->xpt_users, struct svc_xpt_user, list);
		list_del_init(&u->list);
		u->callback(u);
	}
	spin_unlock(&xprt->xpt_lock);
}

/*
 * If rpcbind stops answering, every listener still to be destroyed would
 * only wait out the same timeout again. Drop the flag on the rest of this
 * teardown, which is every listener already marked for close.
 */
static void svc_xprt_clear_rpcb_unreg(struct svc_serv *serv, struct net *net)
{
	struct svc_xprt *xprt;

	spin_lock_bh(&serv->sv_lock);
	list_for_each_entry(xprt, &serv->sv_permsocks, xpt_list)
		if (xprt->xpt_net == net &&
		    test_bit(XPT_CLOSE, &xprt->xpt_flags))
			clear_bit(XPT_RPCB_UNREG, &xprt->xpt_flags);
	spin_unlock_bh(&serv->sv_lock);
}

/*
 * Remove a dead transport
 */
static void svc_delete_xprt(struct svc_xprt *xprt)
{
	struct svc_serv	*serv = xprt->xpt_server;
	struct svc_deferred_req *dr;

	/* unregister with rpcbind for when transport type is TCP or UDP.
	 */
	if (test_bit(XPT_RPCB_UNREG, &xprt->xpt_flags)) {
		struct svc_sock *svsk = container_of(xprt, struct svc_sock,
						     sk_xprt);
		struct socket *sock = svsk->sk_sock;
		unsigned int failures = svc_rpcb_failure_count(serv);

		if (svc_register(serv, xprt->xpt_net, sock->sk->sk_family,
				 sock->sk->sk_protocol, 0) < 0)
			pr_warn("failed to unregister %s with rpcbind\n",
				xprt->xpt_class->xcl_name);

		if (svc_rpcb_failure_count(serv) != failures)
			svc_xprt_clear_rpcb_unreg(serv, xprt->xpt_net);
	}

	if (test_and_set_bit(XPT_DEAD, &xprt->xpt_flags))
		return;

	trace_svc_xprt_detach(xprt);
	svc_rtc_xprt_stop(xprt);
	xprt->xpt_ops->xpo_detach(xprt);
	if (xprt->xpt_bc_xprt)
		xprt->xpt_bc_xprt->ops->close(xprt->xpt_bc_xprt);

	spin_lock_bh(&serv->sv_lock);
	list_del_init(&xprt->xpt_list);
	if (test_bit(XPT_TEMP, &xprt->xpt_flags) &&
	    !test_bit(XPT_PEER_VALID, &xprt->xpt_flags))
		serv->sv_tmpcnt--;
	spin_unlock_bh(&serv->sv_lock);

	while ((dr = svc_deferred_dequeue(xprt)) != NULL)
		free_deferred(xprt, dr);

	call_xpt_users(xprt);
	svc_xprt_put(xprt);
}

/**
 * svc_xprt_close - Close a client connection
 * @xprt: transport to disconnect
 *
 */
void svc_xprt_close(struct svc_xprt *xprt)
{
	trace_svc_xprt_close(xprt);
	set_bit(XPT_CLOSE, &xprt->xpt_flags);
	if (test_and_set_bit(XPT_BUSY, &xprt->xpt_flags))
		/* someone else will have to effect the close */
		return;
	/*
	 * We expect svc_close_xprt() to work even when no threads are
	 * running (e.g., while configuring the server before starting
	 * any threads), so if the transport isn't busy, we delete
	 * it ourself:
	 */
	svc_delete_xprt(xprt);
}
EXPORT_SYMBOL_GPL(svc_xprt_close);

static int svc_close_list(struct svc_serv *serv, struct list_head *xprt_list, struct net *net)
{
	struct svc_xprt *xprt;
	int ret = 0;

	spin_lock_bh(&serv->sv_lock);
	list_for_each_entry(xprt, xprt_list, xpt_list) {
		if (xprt->xpt_net != net)
			continue;
		ret++;
		set_bit(XPT_CLOSE, &xprt->xpt_flags);
		svc_xprt_enqueue(xprt);
	}
	spin_unlock_bh(&serv->sv_lock);
	return ret;
}

static void svc_clean_up_xprts(struct svc_serv *serv, struct net *net)
{
	struct svc_xprt *xprt;
	int i;

	for (i = 0; i < svc_serv_nrpools(serv); i++) {
		struct svc_pool *pool = &serv->sv_pools[i];
		struct llist_node *q, **t1, *t2;

		q = lwq_dequeue_all(&pool->sp_xprts);
		lwq_for_each_safe(xprt, t1, t2, &q, xpt_ready) {
			if (xprt->xpt_net == net) {
				set_bit(XPT_CLOSE, &xprt->xpt_flags);
				svc_delete_xprt(xprt);
				xprt = NULL;
			}
		}

		if (q) {
			lwq_enqueue_batch(q, &pool->sp_xprts);
			svc_pool_wake_idle_thread(pool);
		}
	}
}

/**
 * svc_xprt_destroy_all - Destroy transports associated with @serv
 * @serv: RPC service to be shut down
 * @net: target network namespace
 * @unregister: true if it is OK to unregister the destroyed xprts
 *
 * Server threads may still be running (especially in the case where the
 * service is still running in other network namespaces).
 *
 * So we shut down sockets the same way we would on a running server, by
 * setting XPT_CLOSE, enqueuing, and letting a thread pick it up to do
 * the close.  In the case there are no such other threads,
 * threads running, svc_clean_up_xprts() does a simple version of a
 * server's main event loop, and in the case where there are other
 * threads, we may need to wait a little while and then check again to
 * see if they're done.
 */
void svc_xprt_destroy_all(struct svc_serv *serv, struct net *net,
			  bool unregister)
{
	int delay = 0;

	while (svc_close_list(serv, &serv->sv_permsocks, net) +
	       svc_close_list(serv, &serv->sv_tempsocks, net)) {

		svc_clean_up_xprts(serv, net);
		msleep(delay++);
	}

	if (unregister && !serv->sv_no_rpcbind)
		svc_rpcb_cleanup(serv, net);
}
EXPORT_SYMBOL_GPL(svc_xprt_destroy_all);

/*
 * Handle defer and revisit of requests
 */

static void svc_revisit(struct cache_deferred_req *dreq, int too_many)
{
	struct svc_deferred_req *dr =
		container_of(dreq, struct svc_deferred_req, handle);
	struct svc_xprt *xprt = dr->xprt;

	spin_lock(&xprt->xpt_lock);
	set_bit(XPT_DEFERRED, &xprt->xpt_flags);
	if (too_many || test_bit(XPT_DEAD, &xprt->xpt_flags)) {
		spin_unlock(&xprt->xpt_lock);
		trace_svc_defer_drop(dr);
		free_deferred(xprt, dr);
		svc_xprt_put(xprt);
		return;
	}
	dr->xprt = NULL;
	trace_svc_defer_queue(dr);
	list_add(&dr->handle.recent, &xprt->xpt_deferred);
	spin_unlock(&xprt->xpt_lock);
	/*
	 * Order the list_add() above before the XPT_BUSY load in
	 * svc_xprt_enqueue().  spin_unlock() is only a release and does not
	 * order a later load.  svc_tcp_has_wspace() reads xpt_deferred
	 * locklessly; this pairs with the smp_mb__after_atomic() in
	 * svc_xprt_received(), so either that path sees the list entry or
	 * this waker sees XPT_BUSY clear and enqueues.
	 */
	smp_mb();
	svc_xprt_enqueue(xprt);
	svc_xprt_put(xprt);
}

/*
 * Save the request off for later processing. Only a Call that fits
 * entirely in rq_arg.head[0] can be deferred.
 */
static struct svc_deferred_req *__svc_defer(struct svc_rqst *rqstp, gfp_t gfp,
					    struct list_head *arg_pages,
					    unsigned int arg_page_len);

/*
 * Whether __svc_defer() can make a new deferral for @rqstp: on TCP the
 * call is head, payload and tail, and a __GFP_NOFAIL one fits order 1.
 */
static bool __svc_defer_fits(struct svc_rqst *rqstp, gfp_t gfp,
			     unsigned int arg_page_len)
{
	size_t head = rqstp->rq_arg.head[0].iov_len;
	size_t tail = arg_page_len ? rqstp->rq_arg.tail[0].iov_len : 0;

	return rqstp->rq_arg.len <= head + arg_page_len + tail &&
	       !WARN_ON_ONCE((gfp & __GFP_NOFAIL) &&
			     sizeof(struct svc_deferred_req) + head + tail >
			     (PAGE_SIZE << 1));
}

/**
 * svc_defer_rx_region_fits - Whether a first park of @rqstp can be made
 * @rqstp: RPC transaction context
 * @arg_page_len: its payload's length in bytes, 0 if none
 *
 * A caller that releases the payload before svc_defer_rx_region() asks
 * first, so a refusal leaves the call untouched.
 */
bool svc_defer_rx_region_fits(struct svc_rqst *rqstp,
			      unsigned int arg_page_len)
{
	return __svc_defer_fits(rqstp, GFP_KERNEL | __GFP_NOFAIL, arg_page_len);
}
EXPORT_SYMBOL_GPL(svc_defer_rx_region_fits);

static struct cache_deferred_req *svc_defer(struct cache_req *req)
{
	struct svc_rqst *rqstp = container_of(req, struct svc_rqst, rq_chandle);
	struct svc_deferred_req *dr;

	if (test_bit(RQ_RTC_TRY, &rqstp->rq_flags)) {
		/* Lookup-only: the thread it is handed to defers or waits. */
		svc_rtc_miss(rqstp, SVC_RTC_FB_MISS);
		return NULL;
	}
	if (!test_bit(RQ_USEDEFERRAL, &rqstp->rq_flags))
		return NULL;
	if (rqstp->rq_arg.page_len)
		return NULL; /* if more than a page, give up FIXME */
	dr = __svc_defer(rqstp, GFP_KERNEL, NULL, 0);
	return dr ? &dr->handle : NULL;
}

/**
 * svc_defer_rx_region - Park a request until region pages are free
 * @rqstp: RPC transaction context, its call decoded and nothing run yet
 * @arg_pages: at its first park, the copy of its WRITE payload, or NULL
 * @arg_page_len: the payload's length in bytes, 0 if none
 *
 * Unlike cache deferral this ignores RQ_USEDEFERRAL, which NFSv4 decoding
 * clears: no operation has run, so replaying the call is safe.  The parked
 * request is never dropped as "too many".  Its RQ_SECURE is saved at the
 * first park and restored on every replay.  On success the request is
 * marked RQ_DROPME and the caller sends no reply; svc_revisit_rx_region()
 * replays it.
 *
 * The deferral cannot fail: the call (head and tail) is in one head page,
 * so it is allocated __GFP_NOFAIL at order 1 at most, and a replay reuses
 * it.  The payload pages, if any, are owned by the deferral from here on.
 *
 * Return: the parked request, or NULL for a work item (RQ_RTC_TRY), which
 * cannot sleep and is marked RQ_RTC_MISS.
 */
struct svc_deferred_req *svc_defer_rx_region(struct svc_rqst *rqstp,
					     struct list_head *arg_pages,
					     unsigned int arg_page_len)
{
	/* A work item does not park (__svc_defer() may sleep). */
	if (test_bit(RQ_RTC_TRY, &rqstp->rq_flags)) {
		svc_rtc_miss(rqstp, SVC_RTC_FB_REGION_PARK);
		return NULL;
	}
	return __svc_defer(rqstp, GFP_KERNEL | __GFP_NOFAIL, arg_pages,
			   arg_page_len);
}
EXPORT_SYMBOL_GPL(svc_defer_rx_region);

/**
 * svc_revisit_rx_region - Replay a request parked by svc_defer_rx_region()
 * @dr: the parked request
 */
void svc_revisit_rx_region(struct svc_deferred_req *dr)
{
	svc_revisit(&dr->handle, 0);
}
EXPORT_SYMBOL_GPL(svc_revisit_rx_region);

/* Swap @dr's payload pages with the thread's rq_pages[1..k]. */
static void svc_deferred_swap_pages(struct svc_rqst *rqstp,
				    struct svc_deferred_req *dr)
{
	struct page **pp = rqstp->rq_pages + 1;
	struct page *page;
	LIST_HEAD(swapped);

	while (!list_empty(&dr->arg_pages)) {
		page = list_first_entry(&dr->arg_pages, struct page, lru);
		list_del(&page->lru);
		list_add_tail(&(*pp)->lru, &swapped);
		*pp++ = page;
	}
	list_splice(&swapped, &dr->arg_pages);
}

static struct svc_deferred_req *__svc_defer(struct svc_rqst *rqstp, gfp_t gfp,
					    struct list_head *arg_pages,
					    unsigned int arg_page_len)
{
	struct svc_deferred_req *dr;

	if (rqstp->rq_deferred) {
		dr = rqstp->rq_deferred;
		rqstp->rq_deferred = NULL;
		/* A re-park: the payload goes back to the deferral. */
		if (dr->arg_page_len)
			svc_deferred_swap_pages(rqstp, dr);
	} else {
		size_t head = rqstp->rq_arg.head[0].iov_len;
		size_t tail = arg_page_len ? rqstp->rq_arg.tail[0].iov_len : 0;
		size_t size = sizeof(struct svc_deferred_req) + head + tail;

		if (!__svc_defer_fits(rqstp, gfp, arg_page_len)) {
			if (arg_pages)
				svc_deferred_free_pages(arg_pages);
			return NULL;
		}
		dr = kmalloc(size, gfp);
		if (dr == NULL)
			return NULL;
		INIT_LIST_HEAD(&dr->arg_pages);
		if (arg_pages)
			list_splice_init(arg_pages, &dr->arg_pages);
		dr->arg_page_len = arg_page_len;
		dr->arg_head_len = head;

		dr->rx_region.parked = false;
		dr->handle.owner = rqstp->rq_server;
		dr->prot = rqstp->rq_prot;
		memcpy(&dr->addr, &rqstp->rq_addr, rqstp->rq_addrlen);
		dr->addrlen = rqstp->rq_addrlen;
		dr->daddr = rqstp->rq_daddr;
		dr->daddrlen = rqstp->rq_daddrlen;
		dr->secure = test_bit(RQ_SECURE, &rqstp->rq_flags);
		dr->argslen = (head + tail) >> 2;

		memcpy(dr->args, rqstp->rq_arg.head[0].iov_base, head);
		if (tail)
			memcpy((char *)dr->args + head,
			       rqstp->rq_arg.tail[0].iov_base, tail);
	}
	dr->xprt_ctxt = rqstp->rq_xprt_ctxt;
	rqstp->rq_xprt_ctxt = NULL;
	trace_svc_defer(rqstp);
	svc_xprt_get(rqstp->rq_xprt);
	dr->xprt = rqstp->rq_xprt;
	set_bit(RQ_DROPME, &rqstp->rq_flags);

	dr->handle.revisit = svc_revisit;
	return dr;
}

/*
 * recv data from a deferred request into an active one
 */
static noinline int svc_deferred_recv(struct svc_rqst *rqstp)
{
	struct svc_deferred_req *dr = rqstp->rq_deferred;

	trace_svc_defer_recv(dr);

	rqstp->rq_arg.head[0].iov_base = dr->args;
	rqstp->rq_arg.head[0].iov_len = dr->argslen << 2;
	rqstp->rq_arg.page_len = 0;
	rqstp->rq_arg.len     = dr->argslen << 2;
	if (dr->arg_page_len) {
		/* A region park's copied payload: head, pages, tail (§4). */
		struct xdr_buf *arg = &rqstp->rq_arg;

		svc_deferred_swap_pages(rqstp, dr);
		arg->head[0].iov_len = dr->arg_head_len;
		arg->pages = rqstp->rq_pages + 1;
		arg->page_base = 0;
		arg->page_len = dr->arg_page_len;
		arg->tail[0].iov_base = (char *)dr->args + dr->arg_head_len;
		arg->tail[0].iov_len = (dr->argslen << 2) - dr->arg_head_len;
		arg->len = (dr->argslen << 2) + dr->arg_page_len;
	}
	rqstp->rq_prot        = dr->prot;
	memcpy(&rqstp->rq_addr, &dr->addr, dr->addrlen);
	rqstp->rq_addrlen     = dr->addrlen;
	rqstp->rq_daddr       = dr->daddr;
	rqstp->rq_daddrlen    = dr->daddrlen;
	rqstp->rq_xprt_ctxt   = dr->xprt_ctxt;
	/*
	 * ->xpo_recvfrom() is bypassed for a deferred request, so the
	 * replaying thread's RQ_SECURE is stale from whatever request
	 * it handled last. Restore the value computed at receive time.
	 */
	assign_bit(RQ_SECURE, &rqstp->rq_flags, dr->secure);

	dr->xprt_ctxt = NULL;
	svc_xprt_received(rqstp->rq_xprt);
	return rqstp->rq_arg.len;
}

#if IS_ENABLED(CONFIG_KUNIT)
/* KUnit: receive the deferral in rqstp->rq_deferred, as a replay does. */
int svc_deferred_kunit_recv(struct svc_rqst *rqstp)
{
	return svc_deferred_recv(rqstp);
}
EXPORT_SYMBOL_IF_KUNIT(svc_deferred_kunit_recv);
#endif


static struct svc_deferred_req *svc_deferred_dequeue(struct svc_xprt *xprt)
{
	struct svc_deferred_req *dr = NULL;

	if (!test_bit(XPT_DEFERRED, &xprt->xpt_flags))
		return NULL;
	spin_lock(&xprt->xpt_lock);
	if (!list_empty(&xprt->xpt_deferred)) {
		dr = list_entry(xprt->xpt_deferred.next,
				struct svc_deferred_req,
				handle.recent);
		list_del_init(&dr->handle.recent);
	} else
		clear_bit(XPT_DEFERRED, &xprt->xpt_flags);
	spin_unlock(&xprt->xpt_lock);
	return dr;
}

/**
 * svc_find_listener - find an RPC transport instance
 * @serv: pointer to svc_serv to search
 * @xcl_name: C string containing transport's class name
 * @net: owner net pointer
 * @sa: sockaddr containing address
 *
 * Return the transport instance pointer for the endpoint accepting
 * connections/peer traffic from the specified transport class,
 * and matching sockaddr.
 */
struct svc_xprt *svc_find_listener(struct svc_serv *serv, const char *xcl_name,
				   struct net *net, const struct sockaddr *sa)
{
	struct svc_xprt *xprt;
	struct svc_xprt *found = NULL;

	spin_lock_bh(&serv->sv_lock);
	list_for_each_entry(xprt, &serv->sv_permsocks, xpt_list) {
		if (xprt->xpt_net != net)
			continue;
		if (strcmp(xprt->xpt_class->xcl_name, xcl_name))
			continue;
		if (!rpc_cmp_addr_port(sa, (struct sockaddr *)&xprt->xpt_local))
			continue;
		found = xprt;
		svc_xprt_get(xprt);
		break;
	}
	spin_unlock_bh(&serv->sv_lock);
	return found;
}
EXPORT_SYMBOL_GPL(svc_find_listener);

/**
 * svc_find_xprt - find an RPC transport instance
 * @serv: pointer to svc_serv to search
 * @xcl_name: C string containing transport's class name
 * @net: owner net pointer
 * @af: Address family of transport's local address
 * @port: transport's IP port number
 *
 * Return the transport instance pointer for the endpoint accepting
 * connections/peer traffic from the specified transport class,
 * address family and port.
 *
 * Specifying 0 for the address family or port is effectively a
 * wild-card, and will result in matching the first transport in the
 * service's list that has a matching class name.
 */
struct svc_xprt *svc_find_xprt(struct svc_serv *serv, const char *xcl_name,
			       struct net *net, const sa_family_t af,
			       const unsigned short port)
{
	struct svc_xprt *xprt;
	struct svc_xprt *found = NULL;

	/* Sanity check the args */
	if (serv == NULL || xcl_name == NULL)
		return found;

	spin_lock_bh(&serv->sv_lock);
	list_for_each_entry(xprt, &serv->sv_permsocks, xpt_list) {
		if (xprt->xpt_net != net)
			continue;
		if (strcmp(xprt->xpt_class->xcl_name, xcl_name))
			continue;
		if (af != AF_UNSPEC && af != xprt->xpt_local.ss_family)
			continue;
		if (port != 0 && port != svc_xprt_local_port(xprt))
			continue;
		found = xprt;
		svc_xprt_get(xprt);
		break;
	}
	spin_unlock_bh(&serv->sv_lock);
	return found;
}
EXPORT_SYMBOL_GPL(svc_find_xprt);

static int svc_one_xprt_name(const struct svc_xprt *xprt,
			     char *pos, int remaining)
{
	int len;

	len = snprintf(pos, remaining, "%s %u\n",
			xprt->xpt_class->xcl_name,
			svc_xprt_local_port(xprt));
	if (len >= remaining)
		return -ENAMETOOLONG;
	return len;
}

/**
 * svc_xprt_names - format a buffer with a list of transport names
 * @serv: pointer to an RPC service
 * @buf: pointer to a buffer to be filled in
 * @buflen: length of buffer to be filled in
 *
 * Fills in @buf with a string containing a list of transport names,
 * each name terminated with '\n'.
 *
 * Returns positive length of the filled-in string on success; otherwise
 * a negative errno value is returned if an error occurs.
 */
int svc_xprt_names(struct svc_serv *serv, char *buf, const int buflen)
{
	struct svc_xprt *xprt;
	int len, totlen;
	char *pos;

	/* Sanity check args */
	if (!serv)
		return 0;

	spin_lock_bh(&serv->sv_lock);

	pos = buf;
	totlen = 0;
	list_for_each_entry(xprt, &serv->sv_permsocks, xpt_list) {
		len = svc_one_xprt_name(xprt, pos, buflen - totlen);
		if (len < 0) {
			*buf = '\0';
			totlen = len;
		}
		if (len <= 0)
			break;

		pos += len;
		totlen += len;
	}

	spin_unlock_bh(&serv->sv_lock);
	return totlen;
}
EXPORT_SYMBOL_GPL(svc_xprt_names);

/*----------------------------------------------------------------------------*/

static void *svc_pool_stats_start(struct seq_file *m, loff_t *pos)
{
	unsigned int pidx = (unsigned int)*pos;
	struct svc_info *si = m->private;

	dprintk("svc_pool_stats_start, *pidx=%u\n", pidx);

	mutex_lock(si->mutex);

	if (!pidx)
		return SEQ_START_TOKEN;
	if (!si->serv)
		return NULL;
	return pidx > svc_serv_nrpools(si->serv) ? NULL
		: &si->serv->sv_pools[pidx - 1];
}

static void *svc_pool_stats_next(struct seq_file *m, void *p, loff_t *pos)
{
	struct svc_pool *pool = p;
	struct svc_info *si = m->private;
	struct svc_serv *serv = si->serv;

	dprintk("svc_pool_stats_next, *pos=%llu\n", *pos);

	if (!serv) {
		pool = NULL;
	} else if (p == SEQ_START_TOKEN) {
		pool = &serv->sv_pools[0];
	} else {
		unsigned int pidx = (pool - &serv->sv_pools[0]);
		if (pidx < svc_serv_nrpools(serv) - 1)
			pool = &serv->sv_pools[pidx+1];
		else
			pool = NULL;
	}
	++*pos;
	return pool;
}

static void svc_pool_stats_stop(struct seq_file *m, void *p)
{
	struct svc_info *si = m->private;

	mutex_unlock(si->mutex);
}

static int svc_pool_stats_show(struct seq_file *m, void *p)
{
	struct svc_info *si = m->private;
	struct svc_pool *pool = p;
	struct svc_pool_ext *ext;

	if (p == SEQ_START_TOKEN) {
		seq_puts(m, "# pool packets-arrived sockets-enqueued threads-woken threads-timedout sibling-wakes steals spin-hits\n");
		return 0;
	}

	ext = &si->serv->sv_pool_ext[pool->sp_id];
	seq_printf(m, "%u %llu %llu %llu 0 %llu %llu %llu\n",
		   pool->sp_id,
		   percpu_counter_sum_positive(&pool->sp_messages_arrived),
		   percpu_counter_sum_positive(&pool->sp_sockets_queued),
		   percpu_counter_sum_positive(&pool->sp_threads_woken),
		   percpu_counter_sum_positive(&ext->sibling_wakes),
		   percpu_counter_sum_positive(&ext->steals),
		   percpu_counter_sum_positive(&ext->spin_hits));

	return 0;
}

static const struct seq_operations svc_pool_stats_seq_ops = {
	.start	= svc_pool_stats_start,
	.next	= svc_pool_stats_next,
	.stop	= svc_pool_stats_stop,
	.show	= svc_pool_stats_show,
};

int svc_pool_stats_open(struct svc_info *info, struct file *file)
{
	struct seq_file *seq;
	int err;

	err = seq_open(file, &svc_pool_stats_seq_ops);
	if (err)
		return err;
	seq = file->private_data;
	seq->private = info;

	return 0;
}
EXPORT_SYMBOL(svc_pool_stats_open);

/*----------------------------------------------------------------------------*/
