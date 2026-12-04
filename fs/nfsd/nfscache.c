// SPDX-License-Identifier: GPL-2.0
/*
 * Request reply cache. This is currently a global cache, but this may
 * change in the future and be a per-client cache.
 *
 * This code is heavily inspired by the 44BSD implementation, although
 * it does things a bit differently.
 *
 * Copyright (C) 1995, 1996 Olaf Kirch <okir@monad.swb.de>
 */

#include <linux/sunrpc/svc_xprt.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/sunrpc/addr.h>
#include <linux/highmem.h>
#include <linux/log2.h>
#include <linux/hash.h>
#include <kunit/visibility.h>
#include <net/checksum.h>

#include "nfsd.h"
#include "nfserr.h"
#include "netns.h"
#include "stats.h"
#include "cache.h"
#include "trace.h"

/*
 * We use this value to determine the number of hash buckets from the max
 * cache size, the idea being that when the cache is at its maximum number
 * of entries, then this should be the average number of entries per bucket.
 * At 10M calls/s the cache is far larger than the LLC and every rb-tree
 * node a lookup visits is a cache miss, so the trees are kept at about 2.
 */
#define TARGET_BUCKET_SIZE	2

struct nfsd_drc_bucket {
	struct rb_root rb_head;
	struct list_head lru_head;
	spinlock_t cache_lock;
};

static struct kmem_cache	*drc_slab;

static int	nfsd_cache_append(struct svc_rqst *rqstp, struct kvec *vec);
static unsigned long nfsd_reply_cache_count(struct shrinker *shrink,
					    struct shrink_control *sc);
static unsigned long nfsd_reply_cache_scan(struct shrinker *shrink,
					   struct shrink_control *sc);

/*
 * Unless drc_max_entries says otherwise, put a cap on the size of the
 * DRC based on the amount of available low memory in the machine.
 *
 *  64MB:    8192
 * 128MB:   11585
 * 256MB:   16384
 * 512MB:   23170
 *   1GB:   32768
 *   2GB:   46340
 *   4GB:   65536
 *   8GB:   92681
 *  16GB:  131072
 *
 * ...with a hard cap of 256k entries. In the worst case, each entry will be
 * ~1k, so the above numbers should give a rough max of the amount of memory
 * used in k.
 *
 * XXX: these limits are per-container, so memory used will increase
 * linearly with number of containers.  Maybe that's OK.
 */
static unsigned int nfsd_drc_max_entries;
module_param_named(drc_max_entries, nfsd_drc_max_entries, uint, 0644);
MODULE_PARM_DESC(drc_max_entries,
		 "Most entries the duplicate reply cache of each net namespace holds (0: from memory size); read when the server starts");

static unsigned int
nfsd_cache_size_limit(void)
{
	unsigned int limit = READ_ONCE(nfsd_drc_max_entries);
	unsigned long low_pages = totalram_pages() - totalhigh_pages();

	if (limit)
		return clamp(limit, 2 * TARGET_BUCKET_SIZE, 256 * 1024);
	limit = (16 * int_sqrt(low_pages)) << (PAGE_SHIFT-10);
	return min_t(unsigned int, limit, 256*1024);
}

/*
 * Compute the number of hash buckets we need. Divide the max cachesize by
 * the "target" max bucket size, and round up to next power of two.
 */
static unsigned int
nfsd_hashsize(unsigned int limit)
{
	return roundup_pow_of_two(limit / TARGET_BUCKET_SIZE);
}

#if IS_ENABLED(CONFIG_NFSD_RTC_KUNIT_TEST)
/* KUnit: fail the work item's GFP_NOWAIT DRC allocations (NFSD_CACHE_KUNIT_*). */
unsigned int nfsd_cache_kunit_no_mem;
EXPORT_SYMBOL_IF_KUNIT(nfsd_cache_kunit_no_mem);

struct nfsd_net *nfsd_cache_kunit_nn(struct net *net)
{
	return net_generic(net, nfsd_net_id);
}
EXPORT_SYMBOL_IF_KUNIT(nfsd_cache_kunit_nn);
#define nfsd_cache_inject_no_mem(gfp, what) \
	(!gfpflags_allow_blocking(gfp) && \
	 (READ_ONCE(nfsd_cache_kunit_no_mem) & (what)))
#else
#define nfsd_cache_inject_no_mem(gfp, what)	false
#endif

/* The largest reply nfsd_cache_update() caches, in bytes. */
#define NFSD_CACHE_REPLBUFF_MAX	256

/*
 * An rtc attempt (RQ_RTC_TRY) runs on its connection's work item, which
 * must not enter direct reclaim: its DRC allocations do not block.
 */
static gfp_t nfsd_cache_gfp(const struct svc_rqst *rqstp)
{
	return test_bit(RQ_RTC_TRY, &rqstp->rq_flags) ?
	       GFP_NOWAIT | __GFP_NOWARN : GFP_KERNEL;
}

/* The key of the call @rqstp, with @csum the checksum of its arguments. */
static void nfsd_cache_key_init(struct nfsd_cache_key *key,
				struct svc_rqst *rqstp, __wsum csum)
{
	memset(key, 0, sizeof(*key));
	key->k_xid = rqstp->rq_xid;
	key->k_proc = rqstp->rq_proc;
	rpc_copy_addr((struct sockaddr *)&key->k_addr, svc_addr(rqstp));
	rpc_set_port((struct sockaddr *)&key->k_addr, rpc_get_port(svc_addr(rqstp)));
	key->k_prot = rqstp->rq_prot;
	key->k_vers = rqstp->rq_vers;
	key->k_len = rqstp->rq_arg.len;
	key->k_csum = csum;
}

/* Ready @rp, new or taken from the cache, to hold the call @key names. */
static void nfsd_cacherep_init(struct nfsd_cacherep *rp,
			       const struct nfsd_cache_key *key)
{
	rp->c_state = RC_UNUSED;
	rp->c_type = RC_NOCACHE;
	rp->c_prebuf = NULL;
	RB_CLEAR_NODE(&rp->c_node);
	INIT_LIST_HEAD(&rp->c_lru);
	rp->c_key = *key;
}

static struct nfsd_cacherep *
nfsd_cacherep_alloc(struct svc_rqst *rqstp, const struct nfsd_cache_key *key)
{
	gfp_t gfp = nfsd_cache_gfp(rqstp);
	struct nfsd_cacherep *rp;

	rp = nfsd_cache_inject_no_mem(gfp, NFSD_CACHE_KUNIT_NO_ENTRY) ? NULL :
	     kmem_cache_alloc(drc_slab, gfp);
	if (rp)
		nfsd_cacherep_init(rp, key);
	return rp;
}

/* A cached reply that is not kept in its entry has a buffer of its own. */
static bool nfsd_cacherep_reply_allocated(const struct nfsd_cacherep *rp)
{
	return rp->c_type == RC_REPLBUFF && rp->c_replvec.iov_base &&
	       rp->c_replvec.iov_base != rp->c_inline;
}

static void nfsd_cacherep_free(struct nfsd_cacherep *rp)
{
	if (nfsd_cacherep_reply_allocated(rp))
		kfree(rp->c_replvec.iov_base);
	kfree(rp->c_prebuf);
	kmem_cache_free(drc_slab, rp);
}

static unsigned long
nfsd_cacherep_dispose(struct list_head *dispose)
{
	struct nfsd_cacherep *rp;
	unsigned long freed = 0;

	while (!list_empty(dispose)) {
		rp = list_first_entry(dispose, struct nfsd_cacherep, c_lru);
		list_del(&rp->c_lru);
		nfsd_cacherep_free(rp);
		freed++;
	}
	return freed;
}

static void
nfsd_cacherep_unlink_locked(struct nfsd_net *nn, struct nfsd_drc_bucket *b,
			    struct nfsd_cacherep *rp)
{
	if (nfsd_cacherep_reply_allocated(rp))
		nfsd_stats_drc_mem_usage_sub(nn, rp->c_replvec.iov_len);
	if (rp->c_state != RC_UNUSED) {
		rb_erase(&rp->c_node, &b->rb_head);
		list_del(&rp->c_lru);
		percpu_counter_add_batch(&nn->num_drc_entries, -1,
					 nn->drc_count_batch);
	}
}

static void
nfsd_reply_cache_free_locked(struct nfsd_drc_bucket *b, struct nfsd_cacherep *rp,
				struct nfsd_net *nn)
{
	nfsd_cacherep_unlink_locked(nn, b, rp);
	nfsd_cacherep_free(rp);
}

static void
nfsd_reply_cache_free(struct nfsd_drc_bucket *b, struct nfsd_cacherep *rp,
			struct nfsd_net *nn)
{
	spin_lock(&b->cache_lock);
	nfsd_cacherep_unlink_locked(nn, b, rp);
	spin_unlock(&b->cache_lock);
	nfsd_cacherep_free(rp);
}

int nfsd_drc_slab_create(void)
{
	drc_slab = KMEM_CACHE(nfsd_cacherep, 0);
	return drc_slab ? 0: -ENOMEM;
}

void nfsd_drc_slab_free(void)
{
	kmem_cache_destroy(drc_slab);
}

int nfsd_reply_cache_init(struct nfsd_net *nn)
{
	unsigned int hashsize;
	unsigned int i;

	nn->max_drc_entries = nfsd_cache_size_limit();
	/*
	 * Each CPU folds its count into the shared one every drc_count_batch
	 * calls, so a percpu_counter_read() is within max_drc_entries / 16 of
	 * the true count: the cap below is that soft.
	 */
	nn->drc_count_batch = max_t(s32, 1,
			nn->max_drc_entries / (16 * nr_cpu_ids));
	if (percpu_counter_init(&nn->num_drc_entries, 0, GFP_KERNEL))
		return -ENOMEM;
	hashsize = nfsd_hashsize(nn->max_drc_entries);
	nn->maskbits = ilog2(hashsize);

	nn->drc_hashtbl = kvzalloc(array_size(hashsize,
				sizeof(*nn->drc_hashtbl)), GFP_KERNEL);
	if (!nn->drc_hashtbl)
		goto out_counter;

	nn->nfsd_reply_cache_shrinker = shrinker_alloc(0, "nfsd-reply:%s",
						       nn->nfsd_name);
	if (!nn->nfsd_reply_cache_shrinker)
		goto out_shrinker;

	nn->nfsd_reply_cache_shrinker->scan_objects = nfsd_reply_cache_scan;
	nn->nfsd_reply_cache_shrinker->count_objects = nfsd_reply_cache_count;
	nn->nfsd_reply_cache_shrinker->seeks = 1;
	nn->nfsd_reply_cache_shrinker->private_data = nn;

	for (i = 0; i < hashsize; i++) {
		INIT_LIST_HEAD(&nn->drc_hashtbl[i].lru_head);
		spin_lock_init(&nn->drc_hashtbl[i].cache_lock);
	}
	nn->drc_hashsize = hashsize;

	shrinker_register(nn->nfsd_reply_cache_shrinker);

	return 0;
out_shrinker:
	kvfree(nn->drc_hashtbl);
	nn->drc_hashtbl = NULL;
out_counter:
	percpu_counter_destroy(&nn->num_drc_entries);
	printk(KERN_ERR "nfsd: failed to allocate reply cache\n");
	return -ENOMEM;
}
EXPORT_SYMBOL_IF_KUNIT(nfsd_reply_cache_init);

void nfsd_reply_cache_shutdown(struct nfsd_net *nn)
{
	struct nfsd_cacherep *rp;
	unsigned int i;

	shrinker_free(nn->nfsd_reply_cache_shrinker);

	for (i = 0; i < nn->drc_hashsize; i++) {
		struct list_head *head = &nn->drc_hashtbl[i].lru_head;
		while (!list_empty(head)) {
			rp = list_first_entry(head, struct nfsd_cacherep, c_lru);
			nfsd_reply_cache_free_locked(&nn->drc_hashtbl[i],
									rp, nn);
		}
	}

	kvfree(nn->drc_hashtbl);
	nn->drc_hashtbl = NULL;
	nn->drc_hashsize = 0;
	percpu_counter_destroy(&nn->num_drc_entries);

}
EXPORT_SYMBOL_IF_KUNIT(nfsd_reply_cache_shutdown);

static void
lru_put_end(struct nfsd_drc_bucket *b, struct nfsd_cacherep *rp)
{
	rp->c_timestamp = jiffies;
	list_move_tail(&rp->c_lru, &b->lru_head);
}

static noinline struct nfsd_drc_bucket *
nfsd_cache_bucket_find(__be32 xid, struct nfsd_net *nn)
{
	unsigned int hash = hash_32((__force u32)xid, nn->maskbits);

	return &nn->drc_hashtbl[hash];
}

/*
 * Remove and return no more than @max expired entries in bucket @b.
 * If @max is zero, do not limit the number of removed entries.
 */
static void
nfsd_prune_bucket_locked(struct nfsd_net *nn, struct nfsd_drc_bucket *b,
			 unsigned int max, struct list_head *dispose)
{
	unsigned long expiry = jiffies - RC_EXPIRE;
	struct nfsd_cacherep *rp, *tmp;
	unsigned int freed = 0;

	lockdep_assert_held(&b->cache_lock);

	/* The bucket LRU is ordered oldest-first. */
	list_for_each_entry_safe(rp, tmp, &b->lru_head, c_lru) {
		/*
		 * Don't free entries attached to calls that are still
		 * in-progress (a thread's, or an rtc WRITE's kept for its
		 * rerun across the hand-off), but do keep scanning the list.
		 */
		if (rp->c_state == RC_INPROG)
			continue;
		if (percpu_counter_read(&nn->num_drc_entries) <=
		    nn->max_drc_entries &&
		    time_before(expiry, rp->c_timestamp))
			break;

		nfsd_cacherep_unlink_locked(nn, b, rp);
		list_add(&rp->c_lru, dispose);

		if (max && ++freed >= max)
			break;
	}
}

/**
 * nfsd_reply_cache_count - count_objects method for the DRC shrinker
 * @shrink: our registered shrinker context
 * @sc: garbage collection parameters
 *
 * Returns the total number of entries in the duplicate reply cache. To
 * keep things simple and quick, this is not the number of expired entries
 * in the cache (ie, the number that would be removed by a call to
 * nfsd_reply_cache_scan).
 */
static unsigned long
nfsd_reply_cache_count(struct shrinker *shrink, struct shrink_control *sc)
{
	struct nfsd_net *nn = shrink->private_data;

	return percpu_counter_read_positive(&nn->num_drc_entries);
}

/**
 * nfsd_reply_cache_scan - scan_objects method for the DRC shrinker
 * @shrink: our registered shrinker context
 * @sc: garbage collection parameters
 *
 * Free expired entries on each bucket's LRU list until we've released
 * nr_to_scan freed objects. Nothing will be released if the cache
 * has not exceeded it's max_drc_entries limit.
 *
 * Returns the number of entries released by this call.
 */
static unsigned long
nfsd_reply_cache_scan(struct shrinker *shrink, struct shrink_control *sc)
{
	struct nfsd_net *nn = shrink->private_data;
	unsigned long freed = 0;
	LIST_HEAD(dispose);
	unsigned int i;

	for (i = 0; i < nn->drc_hashsize; i++) {
		struct nfsd_drc_bucket *b = &nn->drc_hashtbl[i];

		if (list_empty(&b->lru_head))
			continue;

		spin_lock(&b->cache_lock);
		nfsd_prune_bucket_locked(nn, b, 0, &dispose);
		spin_unlock(&b->cache_lock);

		freed += nfsd_cacherep_dispose(&dispose);
		if (freed > sc->nr_to_scan)
			break;
	}
	return freed;
}

/**
 * nfsd_cache_csum - Checksum incoming NFS Call arguments
 * @buf: buffer containing a whole RPC Call message
 * @start: starting byte of the NFS Call header
 * @remaining: size of the NFS Call header, in bytes
 * @scratch: buffer of at least RC_CSUMLEN bytes
 *
 * Compute a weak checksum of the leading bytes of an NFS procedure
 * call header to help verify that a retransmitted Call matches an
 * entry in the duplicate reply cache.
 *
 * To avoid assumptions about how the RPC message is laid out in
 * @buf and what else it might contain (eg, a GSS MIC suffix), the
 * caller passes us the exact location and length of the NFS Call
 * header.
 *
 * Returns a 32-bit checksum value, as defined in RFC 793.
 */
VISIBLE_IF_KUNIT __wsum nfsd_cache_csum(struct xdr_buf *buf,
					unsigned int start,
					unsigned int remaining,
					__be32 *scratch)
{
	if (remaining > RC_CSUMLEN)
		remaining = RC_CSUMLEN;
	if (read_bytes_from_xdr_buf(buf, start, scratch, remaining))
		return 0;
	return csum_partial(scratch, remaining, 0);
}
EXPORT_SYMBOL_IF_KUNIT(nfsd_cache_csum);

static int
nfsd_cache_key_cmp(const struct nfsd_cache_key *key,
		   const struct nfsd_cacherep *rp, struct nfsd_net *nn)
{
	if (key->k_xid == rp->c_key.k_xid &&
	    key->k_csum != rp->c_key.k_csum) {
		nfsd_stats_payload_misses_inc(nn);
		trace_nfsd_drc_mismatch(nn, key, rp);
	}

	return memcmp(key, &rp->c_key, sizeof(*key));
}

/*
 * Search @b's tree for @key, with cache_lock held.  Returns the entry
 * that matches, or NULL with *@parentp and *@linkp where an entry for
 * @key is to be linked.  *@entries is the number of entries compared.
 */
static struct nfsd_cacherep *
nfsd_cache_search(struct nfsd_drc_bucket *b, const struct nfsd_cache_key *key,
		  struct nfsd_net *nn, struct rb_node **parentp,
		  struct rb_node ***linkp, unsigned int *entries)
{
	struct rb_node		**p = &b->rb_head.rb_node,
				*parent = NULL;
	struct nfsd_cacherep	*rp;
	int cmp;

	*entries = 0;
	while (*p != NULL) {
		++*entries;
		parent = *p;
		rp = rb_entry(parent, struct nfsd_cacherep, c_node);

		cmp = nfsd_cache_key_cmp(key, rp, nn);
		if (cmp < 0)
			p = &parent->rb_left;
		else if (cmp > 0)
			p = &parent->rb_right;
		else
			return rp;
	}
	*parentp = parent;
	*linkp = p;
	return NULL;
}

/* Tally the hash chain length stats for a search of @entries entries. */
static void nfsd_cache_tally_chain(struct nfsd_net *nn, unsigned int entries)
{
	if (entries > nn->longest_chain) {
		nn->longest_chain = entries;
		nn->longest_chain_cachesize =
			percpu_counter_read_positive(&nn->num_drc_entries);
	} else if (entries == nn->longest_chain) {
		/* prefer to keep the smallest cachesize possible here */
		nn->longest_chain_cachesize = min_t(unsigned int,
				nn->longest_chain_cachesize,
				percpu_counter_read_positive(&nn->num_drc_entries));
	}
}

/* Whether the longest reply @rqstp's procedure can encode fits in its entry. */
static bool nfsd_cache_reply_fits_inline(const struct svc_rqst *rqstp)
{
	const struct svc_procedure *proc = rqstp->rq_procinfo;

	return proc && proc->pc_xdrressize &&
	       proc->pc_xdrressize <= NFSD_CACHE_INLINE_REPLY / sizeof(__be32);
}

/**
 * nfsd_cache_lookup - Find an entry in the duplicate reply cache
 * @rqstp: Incoming Call to find
 * @start: starting byte in @rqstp->rq_arg of the NFS Call header
 * @len: size of the NFS Call header, in bytes
 * @cacherep: OUT: DRC entry for this request
 *
 * Try to find an entry matching the current call in the cache. When none
 * is found, we try to grab the oldest expired entry off the LRU list. If
 * a suitable one isn't there, then drop the cache_lock and allocate a
 * new one, then search again in case one got inserted while this thread
 * didn't hold the lock.
 *
 * Return values:
 *   %RC_DOIT: Process the request normally
 *   %RC_REPLY: Reply from cache
 *   %RC_DROPIT: Do not process the request further
 */
int nfsd_cache_lookup(struct svc_rqst *rqstp, unsigned int start,
		      unsigned int len, struct nfsd_cacherep **cacherep)
{
	struct nfsd_net		*nn = net_generic(SVC_NET(rqstp), nfsd_net_id);
	struct nfsd_thread_local_info *ntli = rqstp->rq_private;
	struct nfsd_cacherep	*rp, *found;
	__be32			csum_scratch[RC_CSUMLEN / sizeof(__be32)];
	struct nfsd_cache_key	key;
	struct rb_node		*parent, **link;
	void			*prebuf = NULL, *old_reply = NULL, *old_prebuf = NULL;
	struct nfsd_drc_bucket	*b;
	unsigned int		entries;
	int type = ntli->ntli_cachetype;
	LIST_HEAD(dispose);
	int rtn = RC_DOIT;

	if (type == RC_NOCACHE) {
		nfsd_stats_rc_nocache_inc(nn);
		goto out;
	}

	nfsd_cache_key_init(&key, rqstp,
			    nfsd_cache_csum(&rqstp->rq_arg, start, len,
					    csum_scratch));

	/*
	 * An rtc attempt allocates its reply buffer now, while a miss is
	 * still free: nfsd_cache_update() runs after the call has executed,
	 * when a failed allocation could only leave the reply uncached.
	 * A cached reply is at most NFSD_CACHE_REPLBUFF_MAX bytes.  One
	 * that cannot be longer than NFSD_CACHE_INLINE_REPLY bytes is kept
	 * in the entry and needs no buffer.
	 */
	if (type == RC_REPLBUFF && test_bit(RQ_RTC_TRY, &rqstp->rq_flags) &&
	    !nfsd_cache_reply_fits_inline(rqstp)) {
		gfp_t gfp = nfsd_cache_gfp(rqstp);

		prebuf = nfsd_cache_inject_no_mem(gfp,
					NFSD_CACHE_KUNIT_NO_REPLY) ? NULL :
			 kmalloc(NFSD_CACHE_REPLBUFF_MAX, gfp);
		if (!prebuf) {
			svc_rtc_miss(rqstp, SVC_RTC_FB_NO_MEM);
			rtn = RC_DROPIT;
			goto out;
		}
	}

	b = nfsd_cache_bucket_find(rqstp->rq_xid, nn);
	spin_lock(&b->cache_lock);
	found = nfsd_cache_search(b, &key, nn, &parent, &link, &entries);
	nfsd_cache_tally_chain(nn, entries);
	if (found)
		goto found_entry;

	/*
	 * A miss prunes the bucket, as it always has, and the new call
	 * takes the first entry pruned rather than one newly allocated.
	 * Its search is made again: the prune may have rebalanced the tree.
	 */
	nfsd_prune_bucket_locked(nn, b, 3, &dispose);
	rp = list_first_entry_or_null(&dispose, struct nfsd_cacherep, c_lru);
	if (rp) {
		list_del(&rp->c_lru);
		if (nfsd_cacherep_reply_allocated(rp))
			old_reply = rp->c_replvec.iov_base;
		old_prebuf = rp->c_prebuf;
		nfsd_cacherep_init(rp, &key);
		found = nfsd_cache_search(b, &key, nn, &parent, &link,
					  &entries);
	} else {
		/*
		 * Nothing to take: allocate a new entry with the lock dropped,
		 * then search again, in case the same call was inserted
		 * meanwhile.
		 */
		spin_unlock(&b->cache_lock);
		rp = nfsd_cacherep_alloc(rqstp, &key);
		if (!rp) {
			kfree(prebuf);
			/*
			 * An rtc attempt reruns on a thread, whose GFP_KERNEL
			 * allocation may wait, rather than run uncached.
			 */
			if (test_bit(RQ_RTC_TRY, &rqstp->rq_flags)) {
				svc_rtc_miss(rqstp, SVC_RTC_FB_NO_MEM);
				rtn = RC_DROPIT;
			}
			goto out;
		}
		spin_lock(&b->cache_lock);
		found = nfsd_cache_search(b, &key, nn, &parent, &link,
					  &entries);
		if (found) {
			list_add(&rp->c_lru, &dispose);
			goto found_entry;
		}
	}
	*cacherep = rp;
	rp->c_prebuf = prebuf;
	rp->c_state = RC_INPROG;
	rb_link_node(&rp->c_node, parent, link);
	rb_insert_color(&rp->c_node, &b->rb_head);
	spin_unlock(&b->cache_lock);

	kfree(old_reply);
	kfree(old_prebuf);
	nfsd_cacherep_dispose(&dispose);

	nfsd_stats_rc_misses_inc(nn);
	percpu_counter_add_batch(&nn->num_drc_entries, 1, nn->drc_count_batch);
	goto out;

found_entry:
	/* We found a matching entry which is either in progress or done. */
	nfsd_stats_rc_hits_inc(nn);
	rtn = RC_DROPIT;
	rp = found;

	/* Request being processed */
	if (rp->c_state == RC_INPROG)
		goto out_trace;

	/* From the hall of fame of impractical attacks:
	 * Is this a user who tries to snoop on the cache? */
	rtn = RC_DOIT;
	if (!test_bit(RQ_SECURE, &rqstp->rq_flags) && rp->c_secure)
		goto out_trace;

	/* Compose RPC reply header */
	switch (rp->c_type) {
	case RC_NOCACHE:
		break;
	case RC_REPLSTAT:
		xdr_stream_encode_be32(&rqstp->rq_res_stream, rp->c_replstat);
		rtn = RC_REPLY;
		break;
	case RC_REPLBUFF:
		if (!nfsd_cache_append(rqstp, &rp->c_replvec))
			goto out_unlock; /* should not happen */
		rtn = RC_REPLY;
		break;
	default:
		WARN_ONCE(1, "nfsd: bad repcache type %d\n", rp->c_type);
	}

out_trace:
	trace_nfsd_drc_found(nn, rqstp, rtn);
out_unlock:
	spin_unlock(&b->cache_lock);
	kfree(prebuf);
	nfsd_cacherep_dispose(&dispose);
out:
	return rtn;
}
EXPORT_SYMBOL_IF_KUNIT(nfsd_cache_lookup);

/**
 * nfsd_cache_update - Update an entry in the duplicate reply cache.
 * @rqstp: svc_rqst with a finished Reply
 * @rp: IN: DRC entry for this request
 * @cachetype: which cache to update
 * @statp: pointer to Reply's NFS status code, or NULL
 *
 * This is called from nfsd_dispatch when the procedure has been
 * executed and the complete reply is in rqstp->rq_res.
 *
 * We're copying around data here rather than swapping buffers because
 * the toplevel loop requires max-sized buffers, which would be a waste
 * of memory for a cache with a max reply size of 100 bytes (diropokres).
 *
 * If we should start to use different types of cache entries tailored
 * specifically for attrstat and fh's, we may save even more space.
 *
 * Also note that a cachetype of RC_NOCACHE can legally be passed when
 * nfsd failed to encode a reply that otherwise would have been cached.
 * In this case, nfsd_cache_update is called with statp == NULL.
 */
void nfsd_cache_update(struct svc_rqst *rqstp, struct nfsd_cacherep *rp,
		       int cachetype, __be32 *statp)
{
	struct nfsd_net *nn = net_generic(SVC_NET(rqstp), nfsd_net_id);
	struct kvec	*resv = &rqstp->rq_res.head[0], *cachv;
	struct nfsd_drc_bucket *b;
	int		len;
	size_t		bufsize, allocated = 0;

	if (!rp)
		return;

	b = nfsd_cache_bucket_find(rp->c_key.k_xid, nn);

	len = resv->iov_len - ((char*)statp - (char*)resv->iov_base);
	len >>= 2;

	/* Don't cache excessive amounts of data and XDR failures */
	BUILD_BUG_ON(NFSD_CACHE_REPLBUFF_MAX % sizeof(__be32));
	if (!statp || len > (NFSD_CACHE_REPLBUFF_MAX >> 2)) {
		nfsd_reply_cache_free(b, rp, nn);
		return;
	}

	switch (cachetype) {
	case RC_REPLSTAT:
		if (len != 1)
			printk("nfsd: RC_REPLSTAT/reply len %d!\n",len);
		rp->c_replstat = *statp;
		break;
	case RC_REPLBUFF:
		cachv = &rp->c_replvec;
		bufsize = len << 2;
		/*
		 * A short reply is kept in the entry.  An entry from an rtc
		 * attempt whose reply may be longer carries the buffer it
		 * allocated at lookup (bufsize <= NFSD_CACHE_REPLBUFF_MAX
		 * here), also for its thread rerun; any other allocates as on
		 * a thread.
		 */
		if (bufsize <= NFSD_CACHE_INLINE_REPLY) {
			cachv->iov_base = rp->c_inline;
			kfree(rp->c_prebuf);
			rp->c_prebuf = NULL;
		} else if (rp->c_prebuf) {
			cachv->iov_base = rp->c_prebuf;
			rp->c_prebuf = NULL;
			allocated = bufsize;
		} else {
			cachv->iov_base = kmalloc(bufsize,
						  nfsd_cache_gfp(rqstp));
			allocated = bufsize;
		}
		if (!cachv->iov_base) {
			nfsd_reply_cache_free(b, rp, nn);
			return;
		}
		cachv->iov_len = bufsize;
		memcpy(cachv->iov_base, statp, bufsize);
		break;
	case RC_NOCACHE:
		nfsd_reply_cache_free(b, rp, nn);
		return;
	}
	if (allocated)
		nfsd_stats_drc_mem_usage_add(nn, allocated);
	spin_lock(&b->cache_lock);
	lru_put_end(b, rp);
	rp->c_secure = test_bit(RQ_SECURE, &rqstp->rq_flags);
	rp->c_type = cachetype;
	rp->c_state = RC_DONE;
	spin_unlock(&b->cache_lock);
	return;
}
EXPORT_SYMBOL_IF_KUNIT(nfsd_cache_update);

static int
nfsd_cache_append(struct svc_rqst *rqstp, struct kvec *data)
{
	__be32 *p;

	p = xdr_reserve_space(&rqstp->rq_res_stream, data->iov_len);
	if (unlikely(!p))
		return false;
	memcpy(p, data->iov_base, data->iov_len);
	xdr_commit_encode(&rqstp->rq_res_stream);
	return true;
}

/*
 * Note that fields may be added, removed or reordered in the future. Programs
 * scraping this file for info should test the labels to ensure they're
 * getting the correct field.
 */
int nfsd_reply_cache_stats_show(struct seq_file *m, void *v)
{
	struct nfsd_net *nn = net_generic(file_inode(m->file)->i_sb->s_fs_info,
					  nfsd_net_id);
	s64 entries = 0;
	s64 mem;

	/*
	 * num_drc_entries exists only while the reply cache is up (between
	 * nfsd_reply_cache_init() and _shutdown(), both under nn->nfsd_mutex);
	 * this file can be read at any time.  The exact sum serves both the
	 * entry count and the memory figure.
	 */
	mutex_lock(&nn->nfsd_mutex);
	if (nn->drc_hashtbl)
		entries = percpu_counter_sum_positive(&nn->num_drc_entries);
	mutex_unlock(&nn->nfsd_mutex);

	seq_printf(m, "max entries:           %u\n", nn->max_drc_entries);
	seq_printf(m, "num entries:           %lld\n", entries);
	seq_printf(m, "hash buckets:          %u\n", 1 << nn->maskbits);
	/* The entries themselves, then the reply buffers not kept in them. */
	mem = entries *
	      (s64)sizeof(struct nfsd_cacherep) +
	      percpu_counter_sum_positive(&nn->counter[NFSD_STATS_DRC_MEM_USAGE]);
	seq_printf(m, "mem usage:             %lld\n", mem);
	seq_printf(m, "cache hits:            %lld\n",
		   percpu_counter_sum_positive(&nn->counter[NFSD_STATS_RC_HITS]));
	seq_printf(m, "cache misses:          %lld\n",
		   percpu_counter_sum_positive(&nn->counter[NFSD_STATS_RC_MISSES]));
	seq_printf(m, "not cached:            %lld\n",
		   percpu_counter_sum_positive(&nn->counter[NFSD_STATS_RC_NOCACHE]));
	seq_printf(m, "payload misses:        %lld\n",
		   percpu_counter_sum_positive(&nn->counter[NFSD_STATS_PAYLOAD_MISSES]));
	seq_printf(m, "longest chain len:     %u\n", nn->longest_chain);
	seq_printf(m, "cachesize at longest:  %u\n", nn->longest_chain_cachesize);
	return 0;
}
