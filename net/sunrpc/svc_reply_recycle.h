/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The reply page recycle's per-CPU FIFO (svc_xprt.c), and what of it the
 * KUnit suites reach.
 */
#ifndef _NET_SUNRPC_SVC_REPLY_RECYCLE_H
#define _NET_SUNRPC_SVC_REPLY_RECYCLE_H

#include <linux/mm_types.h>
#include <linux/spinlock.h>

#define SVC_REPLY_RECYCLE_MAX	4096

/*
 * A connection's sent reply pages awaiting tcp_tx_done_seq()
 * (svc_reply_tx_volatile), oldest first.
 */
#define SVC_REPLY_SENT_MAX	1024

struct svc_reply_sent {
	u32		seq;	/* the socket's write_seq at the page's release */
	struct page	*page;
};

/*
 * One CPU's FIFO.  Its own CPU takes @lock to keep pages and to fill
 * from them; the shrinker and a write of svc_reply_recycle take it from
 * any CPU.
 */
struct svc_reply_recycle {
	spinlock_t	lock;
	unsigned int	head;
	unsigned int	count;
	unsigned long	kept;
	unsigned long	reused;
	unsigned long	evicted;
	unsigned long	busy;
	struct page	**pages;
};

#if IS_ENABLED(CONFIG_KUNIT)
unsigned long svc_reply_recycle_shrink(struct svc_reply_recycle *rr,
				       unsigned int limit);
void svc_reply_recycle_push(struct svc_reply_recycle *rr, struct page *page,
			    unsigned int limit);
bool svc_reply_recycle_take(struct svc_reply_recycle *rr, struct page **pages,
			    unsigned long npages);
bool svc_reply_recycle_take_lifo(struct svc_reply_recycle *rr,
				 struct page **pages, unsigned long npages);
bool svc_reply_page_keepable(struct page *page);
#endif

#endif /* _NET_SUNRPC_SVC_REPLY_RECYCLE_H */
