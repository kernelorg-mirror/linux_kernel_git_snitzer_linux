/* SPDX-License-Identifier: GPL-2.0-only */
/******************************************************************************

(c) 2008 NetApp.  All Rights Reserved.


******************************************************************************/

/*
 * Functions and macros used internally by RPC
 */

#ifndef _NET_SUNRPC_SUNRPC_H
#define _NET_SUNRPC_SUNRPC_H

#include <linux/net.h>

/*
 * Header for dynamically allocated rpc buffers.
 */
struct rpc_buffer {
	size_t	len;	/* bytes in use by the current request */
	size_t	cap;	/* bytes allocated, header included */
	char	data[];
};

/*
 * Largest buffer rpc_free() keeps on its request slot: a fixed 4 KiB, not
 * PAGE_SIZE, so 64 KiB-page kernels make no high-order nonsleeping
 * kmalloc()s and retain no more per slot than 4 KiB-page ones.
 */
#define RPC_BUFFER_KEEP_MAX	4096

static inline int sock_is_loopback(struct sock *sk)
{
	struct dst_entry *dst;
	int loopback = 0;
	rcu_read_lock();
	dst = rcu_dereference(sk->sk_dst_cache);
	if (dst && dst->dev &&
	    (dst->dev->features & NETIF_F_LOOPBACK))
		loopback = 1;
	rcu_read_unlock();
	return loopback;
}

void rpc_free_spare_buf(struct rpc_rqst *rqst);
bool rpc_task_transmit_may_park(const struct rpc_task *task);

void rpc_pin_client(struct rpc_clnt *clnt);
void rpc_unpin_client(struct rpc_clnt *clnt);

struct svc_serv;
struct svc_rqst;
struct rpc_clnt;
struct rpc_task;
struct rpc_xprt;
int rpc_clients_notifier_register(void);
void rpc_clients_notifier_unregister(void);
int rpc_pm_notifier_register(void);
void rpc_pm_notifier_unregister(void);
void auth_domain_cleanup(void);
void svc_sock_update_bufs(struct svc_serv *serv);
void svc_reply_recycle_init(void);
void svc_reply_recycle_exit(void);
enum svc_auth_status svc_authenticate(struct svc_rqst *rqstp);
void xprt_mark_matching_reqs_disconnect_on_release(struct rpc_xprt *xprt,
						   const struct rpc_clnt *clnt,
						   bool (*fnmatch)(const struct rpc_task *,
								   const void *),
						   const void *data);
void svc_thread_return_handoff(struct svc_rqst *rqstp);
struct rpc_stat;
struct rpc_program;
void rpc_stat_alloc_version(struct rpc_stat *statp,
			    const struct rpc_program *program, u32 vers);
extern bool rpc_xprt_nconnect_percpu;
void rpc_xprt_numa_map_check(void);

/*
 * Retained request slots decay toward the per-period peak in use: at most
 * XPRT_SLOT_TRIM_BATCH slots per XPRT_SLOT_DECAY_PERIOD from xprt_free_slot(),
 * and the idle trim frees in batches of the same size per reserve_lock hold.
 */
#define XPRT_SLOT_DECAY_PERIOD	(2 * HZ)
#define XPRT_SLOT_TRIM_BATCH	128U

#if IS_ENABLED(CONFIG_KUNIT)
struct rpc_xprt;
struct socket;
struct msghdr;
struct xdr_buf;
bool xs_tcp_xmit_more(const struct rpc_xprt *xprt);
ssize_t xs_read_xdr_buf(struct socket *sock, struct msghdr *msg, int flags,
			struct xdr_buf *buf, size_t count, size_t seek,
			size_t *read, bool combine);
void xprt_trim_free_slots(struct rpc_xprt *xprt);
#endif
#endif /* _NET_SUNRPC_SUNRPC_H */
