// SPDX-License-Identifier: GPL-2.0-only
/*
 * linux/fs/nfs/direct.c
 *
 * Copyright (C) 2003 by Chuck Lever <cel@netapp.com>
 *
 * High-performance uncached I/O for the Linux NFS client
 *
 * There are important applications whose performance or correctness
 * depends on uncached access to file data.  Database clusters
 * (multiple copies of the same instance running on separate hosts)
 * implement their own cache coherency protocol that subsumes file
 * system cache protocols.  Applications that process datasets
 * considerably larger than the client's memory do not always benefit
 * from a local cache.  A streaming video server, for instance, has no
 * need to cache the contents of a file.
 *
 * When an application requests uncached I/O, all read and write requests
 * are made directly to the server; data stored or fetched via these
 * requests is not cached in the Linux page cache.  The client does not
 * correct unaligned requests from applications.  All requested bytes are
 * held on permanent storage before a direct write system call returns to
 * an application.
 *
 * Solaris implements an uncached I/O facility called directio() that
 * is used for backups and sequential I/O to very large files.  Solaris
 * also supports uncaching whole NFS partitions with "-o forcedirectio,"
 * an undocumented mount option.
 *
 * Designed by Jeff Kimmel, Chuck Lever, and Trond Myklebust, with
 * help from Andrew Morton.
 *
 * 18 Dec 2001	Initial implementation for 2.4  --cel
 * 08 Jul 2002	Version for 2.4.19, with bug fixes --trondmy
 * 08 Jun 2003	Port to 2.5 APIs  --cel
 * 31 Mar 2004	Handle direct I/O without VFS support  --cel
 * 15 Sep 2004	Parallel async reads  --cel
 * 04 May 2005	support O_DIRECT with aio  --cel
 *
 */

#include <linux/errno.h>
#include <linux/sched.h>
#include <linux/kernel.h>
#include <linux/file.h>
#include <linux/pagemap.h>
#include <linux/kref.h>
#include <linux/slab.h>
#include <linux/task_io_accounting_ops.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/rcupdate.h>
#include <linux/sched/signal.h>
#include <linux/task_work.h>
#include <linux/debugfs.h>

#include <linux/nfs_fs.h>
#include <linux/nfs_dio.h>
#include <linux/nfs_page.h>
#include <linux/sunrpc/clnt.h>

#include <linux/uaccess.h>
#include <linux/atomic.h>

#include "delegation.h"
#include "internal.h"
#include "iostat.h"
#include "pnfs.h"
#include "fscache.h"
#include "nfstrace.h"

#include <kunit/visibility.h>

#define NFSDBG_FACILITY		NFSDBG_VFS

static struct kmem_cache *nfs_direct_cachep;

static const struct nfs_pgio_completion_ops nfs_direct_write_completion_ops;
static const struct nfs_commit_completion_ops nfs_direct_commit_completion_ops;
VISIBLE_IF_KUNIT void nfs_direct_write_complete(struct nfs_direct_req *dreq);
VISIBLE_IF_KUNIT void nfs_direct_write_schedule_work(struct work_struct *work);

static inline void get_dreq(struct nfs_direct_req *dreq)
{
	atomic_inc(&dreq->io_count);
}

static inline int put_dreq(struct nfs_direct_req *dreq)
{
	return atomic_dec_and_test(&dreq->io_count);
}

static void
nfs_direct_handle_truncated(struct nfs_direct_req *dreq,
			    const struct nfs_pgio_header *hdr,
			    ssize_t dreq_len)
{
	if (!(test_bit(NFS_IOHDR_ERROR, &hdr->flags) ||
	      test_bit(NFS_IOHDR_EOF, &hdr->flags)))
		return;
	if (test_bit(NFS_IOHDR_ERROR, &hdr->flags) &&
	    (dreq->max_good_end >= 0 || test_bit(NFS_IOHDR_NOWAIT, &hdr->flags)) &&
	    dreq->error == -EAGAIN && hdr->error != -EAGAIN)
		dreq->error = hdr->error;
	if (dreq->max_count >= dreq_len) {
		dreq->max_count = dreq_len;
		if (dreq->count > dreq_len)
			dreq->count = dreq_len;
	}

	if (test_bit(NFS_IOHDR_ERROR, &hdr->flags) && !dreq->error)
		dreq->error = hdr->error;
}

static void
nfs_direct_count_bytes(struct nfs_direct_req *dreq,
		       const struct nfs_pgio_header *hdr)
{
	loff_t hdr_end = hdr->io_start + hdr->good_bytes;
	ssize_t dreq_len = 0;

	if (hdr_end > dreq->io_start)
		dreq_len = hdr_end - dreq->io_start;

	nfs_direct_handle_truncated(dreq, hdr, dreq_len);

	if (dreq_len > dreq->max_count)
		dreq_len = dreq->max_count;

	if (dreq->count < dreq_len)
		dreq->count = dreq_len;
}

static void nfs_direct_truncate_request(struct nfs_direct_req *dreq,
					struct nfs_page *req)
{
	loff_t offs = req_offset(req);
	size_t req_start = (size_t)(offs - dreq->io_start);

	if (req_start < dreq->max_count)
		dreq->max_count = req_start;
	if (req_start < dreq->count)
		dreq->count = req_start;
}

void nfs_direct_set_error(struct nfs_direct_req *dreq, int error, loff_t pos)
{
	ssize_t count = pos - dreq->io_start;

	spin_lock(&dreq->lock);
	if (count < dreq->max_count)
		dreq->max_count = count;
	if (!dreq->error || (dreq->error == -EAGAIN && error != -EAGAIN))
		dreq->error = error;
	if (dreq->count > dreq->max_count)
		dreq->count = dreq->max_count;
	spin_unlock(&dreq->lock);
}

static void nfs_direct_file_adjust_size_locked(struct inode *inode,
					       loff_t offset, size_t count)
{
	loff_t newsize = offset + (loff_t)count;
	loff_t oldsize = i_size_read(inode);

	if (newsize > oldsize) {
		i_size_write(inode, newsize);
		NFS_I(inode)->cache_validity &= ~NFS_INO_INVALID_SIZE;
		trace_nfs_size_grow(inode, newsize);
		nfs_inc_stats(inode, NFSIOS_EXTENDWRITE);
	}
}

static void nfs_direct_release_pages(struct page **pages, unsigned int npages,
				     bool pinned)
{
	if (pinned)
		unpin_user_pages(pages, npages);
}

static ssize_t nfs_direct_extract_pages(struct nfs_direct_req *dreq,
					struct iov_iter *iter,
					size_t size, loff_t *pos,
					struct list_head *list,
					unsigned int nowait_bsize)
{
	bool pinned = iov_iter_extract_will_pin(iter);
	struct page *stack_pages[16];
	struct page **pagevec = NULL;
	ssize_t result, bytes = 0;
	int err = 0;
	unsigned int npages, i;
	size_t pgbase;

	if (nowait_bsize) {
		/*
		 * IOCB_NOWAIT: no array allocation and no faulting GUP; only
		 * user-backed and bvec iterators can be extracted that way.
		 */
		if (!user_backed_iter(iter) && !iov_iter_is_bvec(iter))
			return -EAGAIN;
		pagevec = stack_pages;
		result = iov_iter_extract_pages(iter, &pagevec, size,
						ARRAY_SIZE(stack_pages),
						ITER_EXTRACT_FAST_ONLY, &pgbase);
	} else {
		result = iov_iter_extract_pages(iter, &pagevec, size, ~0U, 0,
						&pgbase);
	}
	if (result <= 0)
		return result;

	npages = (result + pgbase + PAGE_SIZE - 1) >> PAGE_SHIFT;
	for (i = 0; i < npages; ) {
		struct nfs_page *req;
		unsigned int req_len = min_t(size_t, result - bytes, PAGE_SIZE - pgbase);
		bool page_done;

		if (nowait_bsize)
			req_len = min(req_len, nowait_bsize);
		page_done = pgbase + req_len == PAGE_SIZE ||
			    bytes + req_len == result;

		req = nfs_page_create_from_page(dreq->l_ctx, pagevec[i],
						pinned, pgbase, *pos, req_len,
						nowait_bsize ? GFP_NOWAIT :
							       nfs_io_gfp_mask());
		if (IS_ERR(req)) {
			err = PTR_ERR(req);
			break;
		}

		list_add_tail(&req->wb_list, list);
		bytes += req_len;
		*pos += req_len;
		if (page_done) {
			pgbase = 0;
			i++;
		} else {
			/* Each request on a pinned page owns one pin. */
			if (pinned)
				folio_add_pins(page_folio(pagevec[i]), 1);
			pgbase += req_len;
		}
	}

	if (i < npages) {
		iov_iter_revert(iter, result - bytes);
		nfs_direct_release_pages(pagevec + i, npages - i, pinned);
	}

	if (pagevec != stack_pages)
		kvfree(pagevec);
	/*
	 * NOWAIT stops at the first failure: requests already built stay on
	 * @list for the caller to issue, then the error ends scheduling.
	 */
	if (nowait_bsize && err)
		return err;
	return bytes ? bytes : err;
}

#if IS_ENABLED(CONFIG_SUNRPC_XPRT_KUNIT_TEST)
/*
 * Test hook, built only with CONFIG_SUNRPC_XPRT_KUNIT_TEST (no module
 * parameter): a test writes 1 to <debugfs>/nfs_kunit/nowait_admit_hold to hold
 * the next NOWAIT direct I/O between admission and issue.  The submitter sets
 * it to 2, then spins without sleeping until the test sets 0.
 * The submitter is in task context with no spinlock held, so the spin may
 * cond_resched(); that is a preemption, not a voluntary sleep.
 */
static u32 nfs_nowait_admit_hold;
static struct dentry *nfs_kunit_dentry;

static void nfs_direct_nowait_admit_hold(void)
{
	if (READ_ONCE(nfs_nowait_admit_hold) != 1 ||
	    cmpxchg(&nfs_nowait_admit_hold, 1, 2) != 1)
		return;
	while (READ_ONCE(nfs_nowait_admit_hold) == 2)
		cond_resched();
}
#else
static inline void nfs_direct_nowait_admit_hold(void) {}
#endif

/*
 * Extend inode admission with empty-cache exclusion for the NOWAIT path.  The
 * nrpages check is unlocked, as is the one before invalidation in blocking
 * O_DIRECT: no lock held across issue could keep a folio out (an mmap fault
 * or a buffered read can insert one after the check), so a folio inserted
 * after the check is the race blocking O_DIRECT already has.  A read does
 * not change the file under it; a write drops it after issue
 * (nfs_direct_write_nowait_invalidate()).
 */
static int nfs_direct_start_io_nowait(struct inode *inode)
{
	int ret = nfs_start_io_direct_nowait(inode);

	if (ret < 0)
		return ret;
	if (READ_ONCE(inode->i_mapping->nrpages))
		goto out_unlock;
	nfs_direct_nowait_admit_hold();
	/* Until the submitter returns, report any sleep (P1) */
	non_block_start();
	return ret;
out_unlock:
	if (ret == NFS_IO_DIRECT_LOCKLESS)
		inode_dio_end(inode);
	else
		nfs_end_io_direct(inode);
	return -EAGAIN;
}

void nfs_init_cinfo_from_dreq(struct nfs_commit_info *cinfo,
			      struct nfs_direct_req *dreq)
{
	cinfo->inode = dreq->inode;
	cinfo->mds = &dreq->mds_cinfo;
	cinfo->ds = &dreq->ds_cinfo;
	cinfo->dreq = dreq;
	cinfo->completion_ops = &nfs_direct_commit_completion_ops;
}

static inline struct nfs_direct_req *nfs_direct_req_alloc(gfp_t gfp)
{
	struct nfs_direct_req *dreq;

	dreq = kmem_cache_zalloc(nfs_direct_cachep, gfp);
	if (!dreq)
		return NULL;

	kref_init(&dreq->kref);
	dreq->max_good_end = -1;
	kref_get(&dreq->kref);
	init_completion(&dreq->completion);
	INIT_LIST_HEAD(&dreq->mds_cinfo.list);
	INIT_LIST_HEAD(&dreq->write_batches);
	pnfs_init_ds_commit_info(&dreq->ds_cinfo);
	INIT_WORK(&dreq->work, nfs_direct_write_schedule_work);
	spin_lock_init(&dreq->lock);

	return dreq;
}

static void nfs_direct_req_free(struct kref *kref)
{
	struct nfs_direct_req *dreq = container_of(kref, struct nfs_direct_req, kref);

	pnfs_release_ds_info(&dreq->ds_cinfo, dreq->inode);
	if (dreq->l_ctx != NULL)
		nfs_put_lock_context_async(dreq->l_ctx);
	if (dreq->ctx != NULL)
		put_nfs_open_context_async(dreq->ctx);
	kmem_cache_free(nfs_direct_cachep, dreq);
}

static void nfs_direct_req_release(struct nfs_direct_req *dreq)
{
	kref_put(&dreq->kref, nfs_direct_req_free);
}

ssize_t nfs_dreq_bytes_left(struct nfs_direct_req *dreq, loff_t offset)
{
	loff_t start = offset - dreq->io_start;
	return dreq->max_count - start;
}
EXPORT_SYMBOL_GPL(nfs_dreq_bytes_left);

/* Serialize IRQ producers with the synchronous waiter's unregister. */
bool nfs_direct_queue_task_work(struct nfs_direct_req *dreq,
				struct callback_head *work)
{
	struct task_struct *task;
	unsigned long flags;
	bool queued = false;

	raw_spin_lock_irqsave(&dreq->completion.wait.lock, flags);
	task = dreq->completion_task;
	if (task && !task_work_add(task, work, TWA_NONE)) {
		wake_up_process(task);
		queued = true;
	}
	raw_spin_unlock_irqrestore(&dreq->completion.wait.lock, flags);
	return queued;
}

/*
 * Collects and returns the final error value/byte-count.
 */
static ssize_t nfs_direct_wait(struct nfs_direct_req *dreq)
{
	DECLARE_SWAITQUEUE(wait);
	ssize_t result = -EIOCBQUEUED;

	/* Async requests don't wait here */
	if (dreq->iocb)
		goto out;

	/* Preserve the original wait when optimized completion is disabled. */
	if (!nfs_localio_optimized_completion_enabled() ||
	    (current->flags & PF_EXITING)) {
		result = wait_for_completion_killable(&dreq->completion);
		goto out_result;
	}

	raw_spin_lock_irq(&dreq->completion.wait.lock);
	dreq->completion_task = current;
	raw_spin_unlock_irq(&dreq->completion.wait.lock);

	result = 0;
	for (;;) {
		prepare_to_swait_exclusive(&dreq->completion.wait, &wait,
					   TASK_KILLABLE);
		if (try_wait_for_completion(&dreq->completion))
			break;
		if (fatal_signal_pending(current)) {
			result = -ERESTARTSYS;
			break;
		}
		if (!task_work_pending(current)) {
			schedule();
			continue;
		}
		finish_swait(&dreq->completion.wait, &wait);
		task_work_run();
	}
	finish_swait(&dreq->completion.wait, &wait);

	/* Drain every callback accepted before unregister, even on SIGKILL. */
	raw_spin_lock_irq(&dreq->completion.wait.lock);
	dreq->completion_task = NULL;
	raw_spin_unlock_irq(&dreq->completion.wait.lock);
	task_work_run();

out_result:
	if (!result) {
		result = dreq->count;
		WARN_ON_ONCE(dreq->count < 0);
	}
	if (!result)
		result = dreq->error;

out:
	return (ssize_t) result;
}

/*
 * Synchronous I/O uses a stack-allocated iocb.  Thus we can't trust
 * the iocb is still valid here if this is a synchronous request.
 */
static void nfs_direct_complete(struct nfs_direct_req *dreq)
{
	struct inode *inode = dreq->inode;

	inode_dio_end(inode);

	if (dreq->iocb) {
		long res = (long) dreq->error;
		if (dreq->count != 0) {
			res = (long) dreq->count;
			WARN_ON_ONCE(dreq->count < 0);
		}
		/* A short result must not invite replay of a later written extent. */
		if (dreq->max_good_end > dreq->count)
			res = dreq->error && dreq->error != -EAGAIN ? dreq->error : -EIO;
		if (dreq->max_good_end >= 0 && dreq->error && dreq->error != -EAGAIN)
			res = dreq->error;
		if (dreq->max_good_end > 0 && res == -EOPNOTSUPP)
			res = -EIO;
		dreq->iocb->ki_complete(dreq->iocb, res);
	}

	complete(&dreq->completion);

	nfs_direct_req_release(dreq);
}

/* Called by whoever drops the last I/O count of a read request */
static void nfs_direct_read_complete(struct nfs_direct_req *dreq)
{
	trace_nfs_direct_read_complete(dreq);
	nfs_direct_complete(dreq);
}

static void nfs_direct_read_completion(struct nfs_pgio_header *hdr)
{
	unsigned long bytes = 0;
	struct nfs_direct_req *dreq = hdr->dreq;

	trace_nfs_direct_read_completion(dreq);

	spin_lock(&dreq->lock);
	if (test_bit(NFS_IOHDR_REDO, &hdr->flags)) {
		spin_unlock(&dreq->lock);
		goto out_put;
	}

	nfs_direct_count_bytes(dreq, hdr);
	spin_unlock(&dreq->lock);

	nfs_update_delegated_atime(dreq->inode);

	if (test_bit(NFS_IOHDR_LOCAL_PAGES, &hdr->flags)) {
		unsigned int i, base = hdr->req->wb_pgbase;

		/* Only user memory is dirtied, and it is pinned. */
		for (i = 0; dreq->flags == NFS_ODIRECT_SHOULD_DIRTY &&
			    i < hdr->page_array.npages; i++) {
			struct page *page = hdr->page_array.pagevec[i];

			if (!PageCompound(page) && bytes < hdr->good_bytes)
				set_page_dirty(page);
			bytes += PAGE_SIZE - base;
			base = 0;
		}
		nfs_direct_release_batch(hdr->page_array.pagevec,
					 hdr->page_array.npages,
					 test_bit(NFS_IOHDR_PINNED_PAGES,
						  &hdr->flags));
		nfs_list_remove_request(hdr->req);
		nfs_release_request(hdr->req);
		goto out_put;
	}

	while (!list_empty(&hdr->pages)) {
		struct nfs_page *req = nfs_list_entry(hdr->pages.next);
		struct page *page = req->wb_page;

		if (!PageCompound(page) && bytes < hdr->good_bytes &&
		    (dreq->flags == NFS_ODIRECT_SHOULD_DIRTY))
			set_page_dirty(page);
		bytes += req->wb_bytes;
		nfs_list_remove_request(req);
		nfs_release_request(req);
	}
out_put:
	if (put_dreq(dreq))
		nfs_direct_read_complete(dreq);
	hdr->release(hdr);
}

static void nfs_read_sync_pgio_error(struct list_head *head, int error)
{
	nfs_release_request_list(head);
}

static void nfs_direct_pgio_init(struct nfs_pgio_header *hdr)
{
	get_dreq(hdr->dreq);
	__set_bit(NFS_IOHDR_ODIRECT, &hdr->flags);
}

static const struct nfs_pgio_completion_ops nfs_direct_read_completion_ops = {
	.error_cleanup = nfs_read_sync_pgio_error,
	.init_hdr = nfs_direct_pgio_init,
	.completion = nfs_direct_read_completion,
};

/*
 * For each rsize'd chunk of the user's buffer, dispatch an NFS READ
 * operation.  If nfs_readdata_alloc() or get_user_pages() fails,
 * bail and stop sending more reads.  Read length accounting is
 * handled automatically by nfs_direct_read_result().  Otherwise, if
 * no requests have been sent, just return an error.
 */

/*
 * Creating, coalescing and releasing an nfs_page for every page of a large
 * O_DIRECT READ is most of the client's work on it besides the copy, as for
 * LOCALIO (localio_direct_request_batching).  When set, a READ that goes by
 * RPC takes up to rsize bytes of the buffer's pages into one header with a
 * single context request instead.
 */
static bool direct_read_batching __read_mostly;
module_param(direct_read_batching, bool, 0644);
MODULE_PARM_DESC(direct_read_batching,
		 "Send an O_DIRECT READ's pages by RPC in one header, not one request per page");

/*
 * Give back @npages of a batch's pages: unpin them if they are pinned user
 * memory.  Otherwise no reference was taken on them, and nothing is to do.
 */
void nfs_direct_release_batch(struct page **pages, unsigned int npages,
			      bool pinned)
{
	if (pinned)
		unpin_user_pages(pages, npages);
}

/*
 * Extract up to @size bytes of @iter's pages for one batched header (a direct
 * READ by RPC, or LOCALIO's direct I/O), as nfs_direct_extract_pages() does
 * for an nfs_page a page: user memory is pinned, and the pages of a bvec or
 * kvec iterator are taken with no reference, their issuer keeping them until
 * the I/O completes (io_uring holds its registered buffers for the request).
 * *@pinned says which, for nfs_direct_release_batch().  A header's pages are
 * an array with one offset into the first, so after the first page only
 * whole pages are taken, and iov_iter_extract_pages() is called until @size
 * is reached or what it gives would not continue the array.  Returns the
 * bytes taken, with the array in @pagesp (to be kvfree()d, allocated with
 * @gfp) and the first page's offset in @pgbase, or an error.  For a bvec
 * iterator nothing here sleeps but the array's allocation.
 */
ssize_t nfs_direct_batch_pages(struct iov_iter *iter, size_t size,
			       struct page ***pagesp, size_t *pgbase,
			       bool *pinned, gfp_t gfp)
{
	unsigned int max = DIV_ROUND_UP(size, PAGE_SIZE) + 1, n = 0;
	struct page **pages;
	size_t bytes = 0;

	*pinned = iov_iter_extract_will_pin(iter);
	pages = kvmalloc_array(max, sizeof(*pages), gfp);
	if (!pages)
		return -ENOMEM;
	while (bytes < size && iov_iter_count(iter)) {
		struct page **next = pages + n;
		unsigned int got_pages;
		size_t start;
		ssize_t got;

		if (n && (*pgbase + bytes) % PAGE_SIZE)
			break;
		got = iov_iter_extract_pages(iter, &next, size - bytes,
					     max - n, 0, &start);
		if (got <= 0) {
			if (n)
				break;
			kvfree(pages);
			return got ?: -EIO;
		}
		got_pages = DIV_ROUND_UP(start + got, PAGE_SIZE);
		if (n && start) {
			/* It does not continue the array: give it back. */
			iov_iter_revert(iter, got);
			nfs_direct_release_batch(pages + n, got_pages,
						 *pinned);
			break;
		}
		if (!n)
			*pgbase = start;
		n += got_pages;
		bytes += got;
	}
	*pagesp = pages;
	return bytes;
}

/*
 * Send up to @rsize bytes of @iter as one READ whose header holds the pages,
 * instead of an nfs_page for each page.  Returns the bytes sent, an error, or
 * 0 having taken nothing from @iter, in which case the caller builds the READ
 * the usual way, an nfs_page a page (nfs_direct_extract_pages()).
 *
 * A NOWAIT READ (desc->pg_nowait) must not sleep and is all or nothing.  It
 * is batched only from a bvec iterator, whose pages are taken without
 * faulting, and only if one batch takes every byte of it (admission holds it
 * to one rsize, nfs_direct_nowait_multi_request()); otherwise the pages are
 * given back and 0 returned.  Its allocations are GFP_NOWAIT, and a failure
 * is -EAGAIN.
 *
 * Once the header holds the pages, its completion accounts for them.  A
 * NOWAIT header refused when it is issued (LOCALIO's -EAGAIN) is completed
 * with that error, so its bytes are reported as sent and the READ ends with
 * -EAGAIN, as it does when a NOWAIT READ built an nfs_page a page is refused
 * in nfs_pageio_complete().
 */
static ssize_t nfs_direct_read_batch(struct nfs_pageio_descriptor *desc,
				     struct iov_iter *iter, loff_t pos,
				     size_t rsize)
{
	struct nfs_direct_req *dreq = desc->pg_dreq;
	struct inode *inode = desc->pg_inode;
	unsigned short task_flags = RPC_TASK_CRED_NOREF;
	bool nowait = desc->pg_nowait;
	gfp_t gfp = nowait ? GFP_NOWAIT : nfs_io_gfp_mask();
	size_t count = iov_iter_count(iter);
	struct nfs_pgio_header *hdr;
	struct nfs_page *req;
	struct page **pages;
	unsigned int npages;
	size_t pgbase;
	ssize_t bytes, ret;
	bool pinned;

	/*
	 * A pNFS layout's READ goes through the layout, an nfs_page a page.
	 * A READ of no more than a page is a single nfs_page all the same,
	 * and a batch would only add the page array.
	 */
	if (desc->pg_ops != &nfs_pgio_rw_ops || count <= PAGE_SIZE ||
	    (nowait && !iov_iter_is_bvec(iter)))
		return 0;

	bytes = nfs_direct_batch_pages(iter, rsize, &pages, &pgbase, &pinned,
				       gfp);
	if (bytes < 0)
		return nowait && bytes == -ENOMEM ? -EAGAIN : bytes;
	npages = DIV_ROUND_UP(bytes + pgbase, PAGE_SIZE);
	if (nowait && bytes < count) {
		ret = 0;
		goto out_pages;
	}
	req = nfs_page_create_from_page(dreq->l_ctx, pages[0], false, pgbase,
					pos, min_t(size_t, bytes,
						   PAGE_SIZE - pgbase), gfp);
	if (IS_ERR(req)) {
		ret = PTR_ERR(req);
		goto out_pages;
	}
	hdr = nfs_pgio_header_from_pages(desc, req, pages, npages, bytes,
					 pinned);
	if (IS_ERR(hdr)) {
		ret = PTR_ERR(hdr);
		nfs_release_request(req);
		goto out_pages;
	}
	if (NFS_SERVER(inode)->nfs_client->cl_minorversion)
		task_flags |= RPC_TASK_MOVEABLE;
	ret = nfs_initiate_pgio(NFS_CLIENT(inode), hdr, hdr->cred,
				NFS_PROTO(inode), desc->pg_rpc_callops,
				desc->pg_ioflags, task_flags, NULL);
	return ret < 0 && !nowait ? ret : bytes;

out_pages:
	iov_iter_revert(iter, bytes);
	nfs_direct_release_batch(pages, npages, pinned);
	kvfree(pages);
	return nowait && ret == -ENOMEM ? -EAGAIN : ret;
}

static ssize_t nfs_direct_read_schedule_iovec(struct nfs_direct_req *dreq,
					      struct iov_iter *iter,
					      loff_t pos, bool dio_ref_held)
{
	struct nfs_pageio_descriptor desc;
	struct inode *inode = dreq->inode;
	ssize_t result = -EINVAL;
	size_t requested_bytes = 0;
	size_t rsize = max_t(size_t, NFS_SERVER(inode)->rsize, PAGE_SIZE);
	LIST_HEAD(nfs_page_list);
	bool nowait = dreq->iocb && (dreq->iocb->ki_flags & IOCB_NOWAIT);
	/* A NOWAIT read batches only from a bvec: nfs_direct_read_batch() */
	bool batch_ok = !nowait || iov_iter_is_bvec(iter);
	bool local = batch_ok && IS_ENABLED(CONFIG_NFS_LOCALIO) &&
		     localio_direct_request_batching &&
		     nfs_server_is_local(NFS_SERVER(inode)->nfs_client);
	bool batch = batch_ok && READ_ONCE(direct_read_batching);

	/* NOWAIT never takes a layout driver's pg_ops (pnfs_update_layout()) */
	nfs_pageio_init_read(&desc, dreq->inode, nowait,
			     &nfs_direct_read_completion_ops);
	desc.pg_nowait = nowait;
	get_dreq(dreq);
	desc.pg_dreq = dreq;
	/* A lockless nfs_start_io_direct() already took our i_dio_count ref */
	if (!dio_ref_held)
		inode_dio_begin(inode);

	while (iov_iter_count(iter)) {
		if (local) {
			result = nfs_local_direct_pgio(&desc, iter, pos);
			if (result < 0)
				break;
			if (result > 0) {
				requested_bytes += result;
				pos += result;
				continue;
			}
			local = false;
		}
		if (batch) {
			result = nfs_direct_read_batch(&desc, iter, pos, rsize);
			if (result < 0)
				break;
			if (result > 0) {
				requested_bytes += result;
				pos += result;
				continue;
			}
			batch = false;
		}

		result = nfs_direct_extract_pages(dreq, iter, rsize, &pos, &nfs_page_list,
						  nowait ? desc.pg_bsize : 0);
		if (result < 0 && list_empty(&nfs_page_list))
			break;

		while (!list_empty(&nfs_page_list)) {
			struct nfs_page *req = nfs_list_entry(nfs_page_list.next);
			size_t req_len = req->wb_bytes;

			nfs_list_remove_request(req);
			if (!nfs_pageio_add_request(&desc, req)) {
				result = desc.pg_error;
				nfs_release_request(req);
				nfs_release_request_list(&nfs_page_list);
				break;
			}
			requested_bytes += req_len;
		}
		if (result < 0)
			break;
	}

	if (nowait && result < 0) {
		if (result == -ENOMEM)
			result = -EAGAIN;
		/*
		 * A NOWAIT read is one request (see
		 * nfs_direct_nowait_multi_request()), issued only by
		 * nfs_pageio_complete(), so nothing has been issued yet: release
		 * it all and read nothing rather than complete short with the
		 * resident prefix.
		 */
		if (nfs_pageio_discard(&desc, result)) {
			requested_bytes = 0;
		} else {
			WARN_ON_ONCE(1);
			nfs_direct_set_error(dreq, result, pos);
		}
	}
	nfs_pageio_complete(&desc);
	if (nowait && desc.pg_error < 0)
		result = desc.pg_error;

	/*
	 * If no bytes were started, return the error, and let the
	 * generic layer handle the completion.
	 */
	if (requested_bytes == 0) {
		inode_dio_end(inode);
		nfs_direct_req_release(dreq);
		return result < 0 ? result : -EIO;
	}

	if (put_dreq(dreq))
		nfs_direct_read_complete(dreq);
	return requested_bytes;
}

/*
 * A NOWAIT direct read or write is all or nothing, as on XFS: it transfers
 * every byte or fails with -EAGAIN having issued nothing.
 *
 * Within one request that holds: the schedule loop pins every user page with
 * fast-only GUP and allocates every nfs_page before the request is issued, at
 * nfs_pageio_complete(), and nfs_pageio_discard() releases them all if any
 * step fails; LOCALIO admits the request, allocates its iocb and checks its
 * geometry before any I/O.  An I/O split into several requests cannot be made
 * all or nothing without blocking: the pageio layer issues each request as
 * soon as it is full, and LOCALIO admits, allocates for and checks a request
 * only when it is issued, so a later request could still be refused, or over
 * RPC fail to pin a page, after an earlier one was transferred.  So refuse up
 * front, over RPC as over LOCALIO, an I/O that needs more than one request:
 * more than @bsize (rsize or wsize) bytes, or several memory segments that
 * are not page aligned and so would not coalesce.
 */
static bool nfs_direct_nowait_multi_request(const struct iov_iter *iter,
					    size_t count, unsigned int bsize)
{
	return count > bsize ||
	       (!iter_is_ubuf(iter) && iter->nr_segs > 1 &&
		(iov_iter_alignment(iter) & ~PAGE_MASK));
}

/**
 * nfs_direct_open_nowait - admit NOWAIT direct reads on an NFSv4 open
 * @filp: file whose open context is set
 *
 * As nfs_file_open() does for NFSv3: a read-only open advertises
 * FMODE_NOWAIT and prepares what nfs_file_direct_read() admission needs,
 * the context's ll_cred and its LOCALIO nowait_file.  NOWAIT writes stay
 * NFSv3 only (nfs_file_direct_write()).  May sleep: open paths only.
 */
void nfs_direct_open_nowait(struct file *filp)
{
	if (filp->f_mode & FMODE_WRITE)
		return;
	filp->f_mode |= FMODE_NOWAIT;
	nfs_ctx_key_to_expire(nfs_file_open_context(filp), file_inode(filp));
	nfs_local_open_prepare(filp);
}
EXPORT_SYMBOL_GPL(nfs_direct_open_nowait);

/**
 * nfs_file_direct_read - file direct read operation for NFS files
 * @iocb: target I/O control block
 * @iter: vector of user buffers into which to read data
 * @swap: flag indicating this is swap IO, not O_DIRECT IO
 *
 * We use this function for direct reads instead of calling
 * generic_file_aio_read() in order to avoid gfar's check to see if
 * the request starts before the end of the file.  For that check
 * to work, we must generate a GETATTR before each direct read, and
 * even then there is a window between the GETATTR and the subsequent
 * READ where the file size could change.  Our preference is simply
 * to do all reads the application wants, and the server will take
 * care of managing the end of file boundary.
 *
 * This function also eliminates unnecessarily updating the file's
 * atime locally, as the NFS server sets the file's atime, and this
 * client must read the updated atime from the server back into its
 * cache.
 */
ssize_t nfs_file_direct_read(struct kiocb *iocb, struct iov_iter *iter,
			     bool swap)
{
	struct file *file = iocb->ki_filp;
	struct address_space *mapping = file->f_mapping;
	struct inode *inode = mapping->host;
	struct nfs_direct_req *dreq;
	struct nfs_lock_context *l_ctx;
	struct iov_iter nowait_iter;
	ssize_t result, requested;
	size_t count = iov_iter_count(iter);
	bool lockless = false;
	bool nowait = iocb->ki_flags & IOCB_NOWAIT;

	if (nowait) {
		if (is_sync_kiocb(iocb) || swap ||
		    nfs_direct_nowait_multi_request(iter, count,
						    NFS_SERVER(inode)->rsize))
			return -EAGAIN;
#if IS_ENABLED(CONFIG_NFS_V4)
		/* pNFS: layout get and recovery may sleep in the submitter */
		if (pnfs_enabled_sb(NFS_SERVER(inode)))
			return -EAGAIN;
#endif
		result = nfs_key_timeout_notify_nowait(file);
		if (result)
			return result;
		nowait_iter = *iter;
		iter = &nowait_iter;
	} else {
		nfs_add_stats(mapping->host, NFSIOS_DIRECTREADBYTES, count);
		task_io_account_read(count);
	}

	dfprintk(FILE, "NFS: direct read(%pD2, %zd@%Ld)\n",
		file, count, (long long) iocb->ki_pos);

	result = 0;
	if (!count)
		goto out;

	result = nowait ? -EAGAIN : -ENOMEM;
	dreq = nfs_direct_req_alloc(nowait ? GFP_NOWAIT : GFP_KERNEL);
	if (dreq == NULL)
		goto out;

	dreq->inode = inode;
	dreq->max_count = count;
	dreq->io_start = iocb->ki_pos;
	dreq->ctx = get_nfs_open_context(nfs_file_open_context(iocb->ki_filp));
	l_ctx = nfs_get_lock_context_gfp(dreq->ctx,
			nowait ? GFP_NOWAIT | __GFP_ACCOUNT : GFP_KERNEL_ACCOUNT);
	if (IS_ERR(l_ctx)) {
		result = PTR_ERR(l_ctx);
		if (nowait && result == -ENOMEM)
			result = -EAGAIN;
		nfs_direct_req_release(dreq);
		goto out_release;
	}
	dreq->l_ctx = l_ctx;
	if (!is_sync_kiocb(iocb))
		dreq->iocb = iocb;

	if (user_backed_iter(iter))
		dreq->flags = NFS_ODIRECT_SHOULD_DIRTY;

	if (!swap) {
		if (nowait)
			result = nfs_direct_start_io_nowait(inode);
		else
			result = nfs_start_io_direct(inode);
		if (result < 0) {
			/* release the reference that would usually be
			 * consumed by nfs_direct_read_schedule_iovec()
			 */
			nfs_direct_req_release(dreq);
			goto out_release;
		}
		lockless = result == NFS_IO_DIRECT_LOCKLESS;
	}

	nfs_account_read_io(inode, count);
	/* Consumes the i_dio_count reference of a lockless start */
	requested = nfs_direct_read_schedule_iovec(dreq, iter, iocb->ki_pos,
						   lockless);

	if (nowait) {
		/*
		 * Charge a NOWAIT read only once it is queued for issue: io-wq
		 * charges the retry of one refused before that.  One refused at
		 * issue, by LOCALIO admission or a no-wait allocation failure
		 * in nfs_pageio_complete(), is counted on both attempts.
		 */
		if (requested > 0) {
			nfs_add_stats(inode, NFSIOS_DIRECTREADBYTES, count);
			task_io_account_read(count);
		}
	}
	if (!swap && !lockless)
		nfs_end_io_direct(inode);

	if (requested > 0) {
		result = nfs_direct_wait(dreq);
		if (result > 0) {
			requested -= result;
			iocb->ki_pos += result;
		}
		/*
		 * Once an async request has been submitted, its ->ki_complete()
		 * may run at any time, and some callers free the memory behind
		 * @iter there (swap frees the bio_vec array with its swap_iocb,
		 * and so does the NVMe target's file backend).  Callers do not
		 * use @iter after -EIOCBQUEUED, so revert it only after waiting.
		 */
		if (result != -EIOCBQUEUED)
			iov_iter_revert(iter, requested);
	} else {
		result = requested;
	}
	if (nowait)
		non_block_end();

out_release:
	nfs_direct_req_release(dreq);
out:
	return result;
}

/*
 * As for READs (direct_read_batching), creating, coalescing and releasing an
 * nfs_page for every page of a large O_DIRECT WRITE is most of the client's
 * work on it.  When set, a WRITE that goes by RPC takes up to wsize bytes of
 * the buffer's pages into one header with a single context request instead.
 */
static bool direct_write_batching __read_mostly;
module_param(direct_write_batching, bool, 0644);
MODULE_PARM_DESC(direct_write_batching,
		 "Send an O_DIRECT WRITE's pages by RPC in one header, not one request per page");

/*
 * A batched WRITE by RPC, kept by its dreq until the write finishes.  Its one
 * request stands for the whole batch on the commit list.  An UNSTABLE WRITE
 * is sent again if its COMMIT finds the server's write verifier changed: an
 * nfs_page's request is added to a new WRITE, but a batch's request covers
 * only its first page, so the batch is sent again whole and stable, from the
 * pages kept here (nfs_direct_write_reschedule()).  The pages are given back
 * only when nothing can be sent again, as the write finishes.  The record
 * holds a reference on the request, so that its address is not reused by
 * another batch's request while the record is looked up by it.
 */
struct nfs_direct_write_batch {
	struct list_head	list;		/* on dreq->write_batches */
	struct nfs_page		*req;
	struct page		**pages;
	unsigned int		npages;
	unsigned int		count;
	bool			pinned;
};

static struct nfs_direct_write_batch *
nfs_direct_find_write_batch(struct nfs_direct_req *dreq, struct nfs_page *req)
{
	struct nfs_direct_write_batch *wb, *found = NULL;

	spin_lock(&dreq->lock);
	list_for_each_entry(wb, &dreq->write_batches, list) {
		if (wb->req == req) {
			found = wb;
			break;
		}
	}
	spin_unlock(&dreq->lock);
	return found;
}

static void nfs_direct_write_release_batches(struct nfs_direct_req *dreq)
{
	struct nfs_direct_write_batch *wb, *tmp;

	list_for_each_entry_safe(wb, tmp, &dreq->write_batches, list) {
		list_del(&wb->list);
		nfs_direct_release_batch(wb->pages, wb->npages, wb->pinned);
		kvfree(wb->pages);
		nfs_release_request(wb->req);
		kfree(wb);
	}
}

/*
 * Send a batch's WRITE, as nfs_direct_read_batch() sends a READ: a header
 * holding the pages, whose array the dreq keeps (NFS_IOHDR_KEPT_PAGES).
 * Returns 0 once the header owns @wb's request, or an error, the request
 * then still the caller's.
 */
static int nfs_direct_write_batch_send(struct nfs_pageio_descriptor *desc,
				       struct nfs_direct_write_batch *wb,
				       bool unstable)
{
	struct inode *inode = desc->pg_inode;
	unsigned short task_flags = RPC_TASK_CRED_NOREF;
	struct nfs_pgio_header *hdr;

	hdr = nfs_pgio_header_from_pages(desc, wb->req, wb->pages, wb->npages,
					 wb->count, wb->pinned);
	if (IS_ERR(hdr))
		return PTR_ERR(hdr);
	/*
	 * nfs_pgio_header_from_pages() asks for FILE_SYNC (DATA_SYNC for an
	 * O_DSYNC request, nfs_pgio_stable_how()).
	 */
	if (unstable)
		hdr->args.stable = NFS_UNSTABLE;
	set_bit(NFS_IOHDR_KEPT_PAGES, &hdr->flags);
	if (NFS_SERVER(inode)->nfs_client->cl_minorversion)
		task_flags |= RPC_TASK_MOVEABLE;
	/* A failure to start the RPC completes the header with it. */
	nfs_initiate_pgio(NFS_CLIENT(inode), hdr, hdr->cred, NFS_PROTO(inode),
			  desc->pg_rpc_callops, desc->pg_ioflags, task_flags,
			  NULL);
	return 0;
}

static void nfs_direct_add_page_head(struct list_head *list,
				     struct nfs_page *req)
{
	struct nfs_page *head = req->wb_head;

	if (!list_empty(&head->wb_list) || !nfs_lock_request(head))
		return;
	if (!list_empty(&head->wb_list)) {
		nfs_unlock_request(head);
		return;
	}
	list_add(&head->wb_list, list);
	kref_get(&head->wb_kref);
	kref_get(&head->wb_kref);
}

static void nfs_direct_join_group(struct list_head *list,
				  struct nfs_commit_info *cinfo,
				  struct inode *inode)
{
	struct nfs_page *req, *subreq;

	list_for_each_entry(req, list, wb_list) {
		if (req->wb_head != req) {
			nfs_direct_add_page_head(&req->wb_list, req);
			continue;
		}
		subreq = req->wb_this_page;
		if (subreq == req)
			continue;
		do {
			/*
			 * Remove subrequests from this list before freeing
			 * them in the call to nfs_join_page_group().
			 */
			if (!list_empty(&subreq->wb_list)) {
				nfs_list_remove_request(subreq);
				nfs_release_request(subreq);
			}
		} while ((subreq = subreq->wb_this_page) != req);
		nfs_join_page_group(req, cinfo, inode);
	}
}

static void
nfs_direct_write_scan_commit_list(struct inode *inode,
				  struct list_head *list,
				  struct nfs_commit_info *cinfo)
{
	mutex_lock(&NFS_I(cinfo->inode)->commit_mutex);
	pnfs_recover_commit_reqs(list, cinfo);
	nfs_scan_commit_list(&cinfo->mds->list, list, cinfo, 0);
	mutex_unlock(&NFS_I(cinfo->inode)->commit_mutex);
}

static void nfs_direct_write_reschedule(struct nfs_direct_req *dreq)
{
	struct nfs_pageio_descriptor desc, batch_desc;
	struct nfs_direct_write_batch *wb;
	struct nfs_page *req;
	LIST_HEAD(reqs);
	struct nfs_commit_info cinfo;

	nfs_init_cinfo_from_dreq(&cinfo, dreq);
	nfs_direct_write_scan_commit_list(dreq->inode, &reqs, &cinfo);

	nfs_direct_join_group(&reqs, &cinfo, dreq->inode);

	nfs_clear_pnfs_ds_commit_verifiers(&dreq->ds_cinfo);
	get_dreq(dreq);

	nfs_pageio_init_write(&desc, dreq->inode, FLUSH_STABLE, false,
			      &nfs_direct_write_completion_ops);
	desc.pg_dreq = dreq;
	/* A batch is sent whole, from a descriptor no nfs_page is added to. */
	nfs_pageio_init_write(&batch_desc, dreq->inode, FLUSH_STABLE, false,
			      &nfs_direct_write_completion_ops);
	batch_desc.pg_dreq = dreq;

	while (!list_empty(&reqs)) {
		bool sent;

		req = nfs_list_entry(reqs.next);
		/* Bump the transmission count */
		req->wb_nio++;
		wb = list_empty(&dreq->write_batches) ? NULL :
			nfs_direct_find_write_batch(dreq, req);
		if (wb) {
			nfs_list_remove_request(req);
			desc.pg_error = nfs_direct_write_batch_send(&batch_desc,
								    wb, false);
			sent = !desc.pg_error;
			if (!sent)
				nfs_list_add_request(req, &reqs);
		} else {
			sent = nfs_pageio_add_request(&desc, req);
		}
		if (!sent) {
			spin_lock(&dreq->lock);
			if (dreq->error < 0) {
				desc.pg_error = dreq->error;
			} else if (desc.pg_error != -EAGAIN) {
				dreq->flags = 0;
				if (!desc.pg_error)
					desc.pg_error = -EIO;
				dreq->error = desc.pg_error;
			} else
				dreq->flags = NFS_ODIRECT_RESCHED_WRITES;
			spin_unlock(&dreq->lock);
			break;
		}
		nfs_release_request(req);
	}
	nfs_pageio_complete(&desc);
	nfs_pageio_complete(&batch_desc);

	while (!list_empty(&reqs)) {
		req = nfs_list_entry(reqs.next);
		nfs_list_remove_request(req);
		nfs_unlock_and_release_request(req);
		if (desc.pg_error == -EAGAIN) {
			nfs_mark_request_commit(req, NULL, &cinfo, 0);
		} else {
			spin_lock(&dreq->lock);
			nfs_direct_truncate_request(dreq, req);
			spin_unlock(&dreq->lock);
			nfs_release_request(req);
		}
	}

	if (put_dreq(dreq))
		nfs_direct_write_complete(dreq);
}

static void nfs_direct_commit_complete(struct nfs_commit_data *data)
{
	const struct nfs_writeverf *verf = data->res.verf;
	struct nfs_direct_req *dreq = data->dreq;
	struct nfs_commit_info cinfo;
	struct nfs_page *req;
	int status = data->task.tk_status;

	trace_nfs_direct_commit_complete(dreq);

	spin_lock(&dreq->lock);
	if (status < 0) {
		/* Errors in commit are fatal */
		dreq->error = status;
		dreq->flags = NFS_ODIRECT_DONE;
	} else if (dreq->max_good_end < 0 || dreq->error != -EAGAIN) {
		/* A NOWAIT admission refusal does not invalidate a committed prefix. */
		status = dreq->error;
	}
	spin_unlock(&dreq->lock);

	nfs_init_cinfo_from_dreq(&cinfo, dreq);

	while (!list_empty(&data->pages)) {
		req = nfs_list_entry(data->pages.next);
		nfs_list_remove_request(req);
		if (status < 0) {
			spin_lock(&dreq->lock);
			nfs_direct_truncate_request(dreq, req);
			spin_unlock(&dreq->lock);
			nfs_release_request(req);
		} else if (!nfs_write_match_verf(verf, req)) {
			spin_lock(&dreq->lock);
			if (dreq->flags == 0)
				dreq->flags = NFS_ODIRECT_RESCHED_WRITES;
			spin_unlock(&dreq->lock);
			/*
			 * Despite the reboot, the write was successful,
			 * so reset wb_nio.
			 */
			req->wb_nio = 0;
			nfs_mark_request_commit(req, NULL, &cinfo, 0);
		} else
			nfs_release_request(req);
		nfs_unlock_and_release_request(req);
	}

	if (nfs_commit_end(cinfo.mds))
		nfs_direct_write_complete(dreq);
}

static void nfs_direct_resched_write(struct nfs_commit_info *cinfo,
		struct nfs_page *req)
{
	struct nfs_direct_req *dreq = cinfo->dreq;

	trace_nfs_direct_resched_write(dreq);

	spin_lock(&dreq->lock);
	if (dreq->flags != NFS_ODIRECT_DONE)
		dreq->flags = NFS_ODIRECT_RESCHED_WRITES;
	spin_unlock(&dreq->lock);
	nfs_mark_request_commit(req, NULL, cinfo, 0);
}

static const struct nfs_commit_completion_ops nfs_direct_commit_completion_ops = {
	.completion = nfs_direct_commit_complete,
	.resched_write = nfs_direct_resched_write,
};

static void nfs_direct_commit_schedule(struct nfs_direct_req *dreq)
{
	int res;
	struct nfs_commit_info cinfo;
	LIST_HEAD(mds_list);

	nfs_init_cinfo_from_dreq(&cinfo, dreq);
	nfs_commit_begin(cinfo.mds);
	nfs_scan_commit(dreq->inode, &mds_list, &cinfo);
	res = nfs_generic_commit_list(dreq->inode, &mds_list, 0, &cinfo);
	if (res < 0) { /* res == -ENOMEM */
		spin_lock(&dreq->lock);
		if (dreq->flags == 0)
			dreq->flags = NFS_ODIRECT_RESCHED_WRITES;
		spin_unlock(&dreq->lock);
	}
	if (nfs_commit_end(cinfo.mds))
		nfs_direct_write_complete(dreq);
}

static void nfs_direct_write_clear_reqs(struct nfs_direct_req *dreq)
{
	struct nfs_commit_info cinfo;
	struct nfs_page *req;
	LIST_HEAD(reqs);

	nfs_init_cinfo_from_dreq(&cinfo, dreq);
	nfs_direct_write_scan_commit_list(dreq->inode, &reqs, &cinfo);

	while (!list_empty(&reqs)) {
		req = nfs_list_entry(reqs.next);
		nfs_list_remove_request(req);
		nfs_direct_truncate_request(dreq, req);
		nfs_release_request(req);
		nfs_unlock_and_release_request(req);
	}
}

/*
 * Final completion of an O_DIRECT write: nothing is left to commit or
 * resend.  Requests may still sit on the dreq's commit lists (e.g. after
 * a fatal COMMIT error, or a failed reschedule), and those need
 * nfsi->commit_mutex to be torn down.  Every request on the MDS list or
 * on a DS bucket's written list is counted in dreq->mds_cinfo.ncommit
 * (nfs_request_add_commit_list_locked / nfs_request_remove_commit_list),
 * and the DS committing lists are only non-empty for the duration of a
 * commit call, which holds its own reference on the dreq.  So when
 * ncommit is zero, nfs_direct_write_clear_reqs() would find nothing and
 * the commit_mutex round trip can be skipped.  The counter was last
 * modified before the final put_dreq()/nfs_commit_end(), whose
 * atomic_dec_and_test() orders it before this read.
 */
static void nfs_direct_write_finish(struct nfs_direct_req *dreq)
{
	if (atomic_long_read(&dreq->mds_cinfo.ncommit))
		nfs_direct_write_clear_reqs(dreq);
	/* Nothing is left to resend: give back the batches' pages. */
	nfs_direct_write_release_batches(dreq);
	nfs_zap_mapping(dreq->inode, dreq->inode->i_mapping);
	nfs_direct_complete(dreq);
}

/*
 * An aio O_DSYNC or O_SYNC write gets no generic_write_sync() after it, so
 * a LAYOUTCOMMIT that the layout driver owes a datasync (a flexfiles DS
 * write that extended the file) is sent here, from nfsiod, before
 * ki_complete.  A synchronous write sends it from generic_write_sync().
 * Such an aio write on these layouts therefore always finishes from nfsiod
 * and holds that worker for one LAYOUTCOMMIT round trip.
 */
static bool nfs_direct_write_needs_sync(struct nfs_direct_req *dreq)
{
	return dreq->iocb && iocb_is_dsync(dreq->iocb) &&
	       pnfs_ld_layoutcommit_on_datasync(dreq->inode);
}

static void nfs_direct_write_sync(struct nfs_direct_req *dreq)
{
	int err = pnfs_sync_inode(dreq->inode,
				  !(dreq->iocb->ki_flags & IOCB_SYNC));

	/* As generic_write_sync(): a failed sync fails the write. */
	if (err < 0) {
		if (!dreq->error)
			dreq->error = err;
		dreq->count = 0;
	}
}

VISIBLE_IF_KUNIT void nfs_direct_write_schedule_work(struct work_struct *work)
{
	struct nfs_direct_req *dreq = container_of(work, struct nfs_direct_req, work);
	int flags = dreq->flags;

	dreq->flags = 0;
	switch (flags) {
		case NFS_ODIRECT_DO_COMMIT:
			/* dreq may be freed by a concurrent completion after this */
			nfs_direct_commit_schedule(dreq);
			break;
		case NFS_ODIRECT_RESCHED_WRITES:
			nfs_direct_write_reschedule(dreq);
			break;
		default:
			if (nfs_direct_write_needs_sync(dreq))
				nfs_direct_write_sync(dreq);
			nfs_direct_write_finish(dreq);
	}
}
EXPORT_SYMBOL_IF_KUNIT(nfs_direct_write_schedule_work);

/*
 * Called by whoever drops the last I/O reference on the dreq.
 *
 * Sending a COMMIT or resending WRITEs allocates memory, takes
 * nfsi->commit_mutex and issues new RPCs, so it must not run from RPC
 * completion context and is handed to nfsiod.  The common case, where
 * every WRITE came back stable and nothing is left on the commit lists,
 * only needs what the O_DIRECT read path already does inline from the
 * same contexts (inode_dio_end, ki_complete, complete(), dreq release)
 * plus nfs_zap_mapping() (inode->i_lock), so finish it right here and
 * save a trip through the nfsiod workqueue.  With optimized LOCALIO
 * completion enabled, inline finalization additionally requires a
 * sleepable task context. There are no concurrent
 * users of dreq->flags or the commit lists once the last I/O reference
 * has been dropped; nfs_direct_complete() drops the I/O side's kref
 * exactly as the nfsiod path did.
 */
VISIBLE_IF_KUNIT void nfs_direct_write_complete(struct nfs_direct_req *dreq)
{
	bool optimized = nfs_localio_optimized_completion_enabled();

	trace_nfs_direct_write_complete(dreq);
	switch (dreq->flags) {
	case NFS_ODIRECT_DO_COMMIT:
	case NFS_ODIRECT_RESCHED_WRITES:
		break;
	default:
		if (!atomic_long_read(&dreq->mds_cinfo.ncommit) &&
		    !nfs_direct_write_needs_sync(dreq)) {
			if (!optimized || (!IS_ENABLED(CONFIG_PREEMPT_RT) &&
			    preemptible() && !rcu_preempt_depth() &&
			    task_is_running(current) && !is_idle_task(current))) {
				dreq->flags = 0;
				nfs_direct_write_finish(dreq);
				return;
			}
		}
	}
	queue_work(nfsiod_workqueue, &dreq->work); /* Calls nfs_direct_write_schedule_work */
}
EXPORT_SYMBOL_IF_KUNIT(nfs_direct_write_complete);

static void nfs_direct_write_completion(struct nfs_pgio_header *hdr)
{
	struct nfs_direct_req *dreq = hdr->dreq;
	struct nfs_commit_info cinfo;
	struct inode *inode = dreq->inode;
	int flags = NFS_ODIRECT_DONE;
	bool localio_noattr;
	loff_t end;

	trace_nfs_direct_write_completion(dreq);

	nfs_init_cinfo_from_dreq(&cinfo, dreq);

	spin_lock(&dreq->lock);
	if (test_bit(NFS_IOHDR_REDO, &hdr->flags)) {
		spin_unlock(&dreq->lock);
		goto out_put;
	}

	if (dreq->max_good_end >= 0 && hdr->good_bytes)
		dreq->max_good_end = max_t(ssize_t, dreq->max_good_end,
				hdr->io_start + hdr->good_bytes - dreq->io_start);
	nfs_direct_count_bytes(dreq, hdr);
	if (test_bit(NFS_IOHDR_UNSTABLE_WRITES, &hdr->flags) &&
	    !test_bit(NFS_IOHDR_ERROR, &hdr->flags)) {
		if (!dreq->flags)
			dreq->flags = NFS_ODIRECT_DO_COMMIT;
		flags = dreq->flags;
	}
	end = dreq->io_start + (loff_t)dreq->count;
	spin_unlock(&dreq->lock);

	/*
	 * A completion that neither extends i_size nor has a delegated
	 * mtime to bring up to date would do nothing under inode->i_lock,
	 * so don't take it.  Checking locklessly is equivalent to taking
	 * i_lock at the time of the check: every i_size writer holds
	 * i_lock, i_size_read() only sees committed values, delegation
	 * state is RCU protected, and both helpers recheck under the lock.
	 * Note that i_size may also shrink here (e.g. nfs_update_inode()
	 * applying server attributes), so do not rely on it only growing.
	 * With a delegated mtime only the first completion in a coarse
	 * clock tick has anything to store, see
	 * nfs_delegated_mtime_needs_update().
	 *
	 * A LOCALIO direct write fetched no post-op attributes, so its
	 * completion always has cached attributes to invalidate.
	 */
	localio_noattr = IS_ENABLED(CONFIG_NFS_LOCALIO) && !hdr->fattr.valid &&
			 hdr->task.tk_ops && !hdr->task.tk_msg.rpc_proc;
	if (localio_noattr || end > i_size_read(inode) ||
	    nfs_delegated_mtime_needs_update(inode)) {
		spin_lock(&inode->i_lock);
		nfs_direct_file_adjust_size_locked(inode, dreq->io_start,
						   end - dreq->io_start);
		if (localio_noattr) {
			/* LOCALIO did not fetch post-op attributes for this direct write. */
			nfs_fattr_set_barrier(&hdr->fattr);
			NFS_I(inode)->attr_gencount = hdr->fattr.gencount;
			if (nfs_have_delegated_mtime(inode))
				nfs_set_cache_invalid(inode, NFS_INO_INVALID_BLOCKS);
			else
				nfs_post_op_update_inode_force_wcc_locked(inode,
									  &hdr->fattr);
			/* Revalidate even with an ordinary write delegation. */
			NFS_I(inode)->cache_validity |= NFS_INO_INVALID_CHANGE |
							NFS_INO_INVALID_SIZE;
		}
		nfs_update_delegated_mtime_locked(inode);
		spin_unlock(&inode->i_lock);
	}

	if (test_bit(NFS_IOHDR_KEPT_PAGES, &hdr->flags)) {
		/*
		 * A batch by RPC: the dreq keeps its pages for a resend
		 * (struct nfs_direct_write_batch), and its one request goes
		 * on the commit list below as an nfs_page's would.
		 */
		hdr->page_array.pagevec = hdr->page_array.page_array;
		hdr->page_array.npages = 0;
	} else if (test_bit(NFS_IOHDR_LOCAL_PAGES, &hdr->flags)) {
		/*
		 * LOCALIO batches request FILE_SYNC (DATA_SYNC for an O_DSYNC
		 * direct request) and never need a commit list.
		 */
		nfs_direct_release_batch(hdr->page_array.pagevec,
					 hdr->page_array.npages,
					 test_bit(NFS_IOHDR_PINNED_PAGES,
						  &hdr->flags));
		nfs_list_remove_request(hdr->req);
		nfs_unlock_and_release_request(hdr->req);
		goto out_put;
	}

	while (!list_empty(&hdr->pages)) {
		struct nfs_page *req;

		req = nfs_list_entry(hdr->pages.next);
		nfs_list_remove_request(req);
		if (flags == NFS_ODIRECT_DO_COMMIT) {
			kref_get(&req->wb_kref);
			memcpy(&req->wb_verf, &hdr->verf.verifier,
			       sizeof(req->wb_verf));
			nfs_mark_request_commit(req, hdr->lseg, &cinfo,
				hdr->ds_commit_idx);
		} else if (flags == NFS_ODIRECT_RESCHED_WRITES) {
			kref_get(&req->wb_kref);
			nfs_mark_request_commit(req, NULL, &cinfo, 0);
		}
		nfs_unlock_and_release_request(req);
	}

out_put:
	if (put_dreq(dreq))
		nfs_direct_write_complete(dreq);
	hdr->release(hdr);
}

static void nfs_write_sync_pgio_error(struct list_head *head, int error)
{
	struct nfs_page *req;

	while (!list_empty(head)) {
		req = nfs_list_entry(head->next);
		nfs_list_remove_request(req);
		nfs_unlock_and_release_request(req);
	}
}

static void nfs_direct_write_reschedule_io(struct nfs_pgio_header *hdr)
{
	struct nfs_direct_req *dreq = hdr->dreq;
	struct nfs_page *req;
	struct nfs_commit_info cinfo;

	trace_nfs_direct_write_reschedule_io(dreq);

	nfs_init_cinfo_from_dreq(&cinfo, dreq);
	spin_lock(&dreq->lock);
	if (dreq->error == 0)
		dreq->flags = NFS_ODIRECT_RESCHED_WRITES;
	set_bit(NFS_IOHDR_REDO, &hdr->flags);
	spin_unlock(&dreq->lock);
	while (!list_empty(&hdr->pages)) {
		req = nfs_list_entry(hdr->pages.next);
		nfs_list_remove_request(req);
		nfs_unlock_request(req);
		nfs_mark_request_commit(req, NULL, &cinfo, 0);
	}
}

static const struct nfs_pgio_completion_ops nfs_direct_write_completion_ops = {
	.error_cleanup = nfs_write_sync_pgio_error,
	.init_hdr = nfs_direct_pgio_init,
	.completion = nfs_direct_write_completion,
	.reschedule_io = nfs_direct_write_reschedule_io,
};


/*
 * The page cache invalidation of a NOWAIT direct write that found pages
 * after issue, run for its submitter, which must not sleep.  It holds the
 * write's dreq I/O reference, so the write, and with it the i_dio_count
 * reference, completes only after the invalidation, as on the blocking path.
 * The invalidation may wait on a folio that an RPC's release, an nfsiod work
 * item, unlocks or ends writeback on.  That is why this runs on its own
 * WQ_MEM_RECLAIM workqueue and never on nfsiod: with nfsiod down to its
 * rescuer, this item must not stand in front of that release.
 */
static void nfs_direct_write_nowait_invalidate(struct work_struct *work)
{
	struct nfs_direct_req *dreq = container_of(work, struct nfs_direct_req,
						   nowait_work);

	/*
	 * The range fixed at submit, as on the blocking path: completion
	 * may already have clamped max_count on an error or short write.
	 */
	invalidate_inode_pages2_range(dreq->inode->i_mapping,
				      dreq->io_start >> PAGE_SHIFT,
				      dreq->nowait_last);
	/* Not the submitter: no i_rwsem held and no iov_iter to outlive. */
	if (put_dreq(dreq))
		nfs_direct_write_complete(dreq);
}

/*
 * NB: Return the value of the first error return code.  Subsequent
 *     errors after the first one are ignored.
 */
/*
 * For each wsize'd chunk of the user's buffer, dispatch an NFS WRITE
 * operation.  If nfs_writedata_alloc() or get_user_pages() fails,
 * bail and stop sending more writes.  Write length accounting is
 * handled automatically by nfs_direct_write_result().  Otherwise, if
 * no requests have been sent, just return an error.
 */
/*
 * Send up to @wsize bytes of @iter as one WRITE whose header holds the pages,
 * instead of an nfs_page for each page.  Returns the bytes sent, an error, or
 * 0 having taken nothing from @iter, in which case the caller builds the
 * WRITE the usual way, an nfs_page a page (nfs_direct_extract_pages()).
 *
 * The WRITE is UNSTABLE, as an nfs_page's WRITE is (FLUSH_COND_STABLE),
 * unless it is all of the I/O (@first, and @iter is empty after it) with
 * nothing awaiting a COMMIT, or the I/O is stable (FLUSH_STABLE).  The dreq
 * keeps the pages until the write finishes, for a resend.
 */
static ssize_t nfs_direct_write_batch(struct nfs_pageio_descriptor *desc,
				      struct iov_iter *iter, loff_t pos,
				      size_t wsize, bool first)
{
	struct nfs_direct_req *dreq = desc->pg_dreq;
	gfp_t gfp = nfs_io_gfp_mask();
	struct nfs_direct_write_batch *wb;
	struct nfs_commit_info cinfo;
	struct nfs_page *req;
	size_t pgbase;
	bool unstable;
	ssize_t bytes;
	int ret;

	/* As nfs_direct_read_batch(): no layout, more than one page. */
	if (desc->pg_ops != &nfs_pgio_rw_ops ||
	    iov_iter_count(iter) <= PAGE_SIZE)
		return 0;

	wb = kmalloc(sizeof(*wb), gfp);
	if (!wb)
		return -ENOMEM;
	bytes = nfs_direct_batch_pages(iter, wsize, &wb->pages, &pgbase,
				       &wb->pinned, gfp);
	if (bytes < 0) {
		kfree(wb);
		return bytes;
	}
	wb->npages = DIV_ROUND_UP(bytes + pgbase, PAGE_SIZE);
	wb->count = bytes;
	req = nfs_page_create_from_page(dreq->l_ctx, wb->pages[0], false,
					pgbase, pos,
					min_t(size_t, bytes, PAGE_SIZE - pgbase),
					gfp);
	if (IS_ERR(req)) {
		ret = PTR_ERR(req);
		goto out_pages;
	}
	nfs_lock_request(req);
	wb->req = req;

	nfs_init_cinfo_from_dreq(&cinfo, dreq);
	unstable = !(desc->pg_ioflags & FLUSH_STABLE) &&
		   !((desc->pg_ioflags & FLUSH_COND_STABLE) && first &&
		     !iov_iter_count(iter) && !nfs_reqs_to_commit(&cinfo));

	/* The record's reference on the request, before the header's. */
	kref_get(&req->wb_kref);
	spin_lock(&dreq->lock);
	list_add_tail(&wb->list, &dreq->write_batches);
	spin_unlock(&dreq->lock);
	ret = nfs_direct_write_batch_send(desc, wb, unstable);
	if (ret) {
		spin_lock(&dreq->lock);
		list_del(&wb->list);
		spin_unlock(&dreq->lock);
		nfs_release_request(req);
		nfs_unlock_and_release_request(req);
		goto out_pages;
	}
	return bytes;

out_pages:
	iov_iter_revert(iter, bytes);
	nfs_direct_release_batch(wb->pages, wb->npages, wb->pinned);
	kvfree(wb->pages);
	kfree(wb);
	return ret;
}

static ssize_t nfs_direct_write_schedule_iovec(struct nfs_direct_req *dreq,
					       struct iov_iter *iter,
					       loff_t pos, int ioflags,
					       bool invalidate,
					       bool dio_ref_held)
{
	struct nfs_pageio_descriptor desc;
	struct inode *inode = dreq->inode;
	struct nfs_commit_info cinfo;
	ssize_t result = 0;
	size_t requested_bytes = 0;
	size_t wsize = max_t(size_t, NFS_SERVER(inode)->wsize, PAGE_SIZE);
	LIST_HEAD(nfs_page_list);
	pgoff_t first = pos >> PAGE_SHIFT;
	pgoff_t last = (pos + iov_iter_count(iter) - 1) >> PAGE_SHIFT;
	bool defer = false;
	bool nowait = dreq->iocb && (dreq->iocb->ki_flags & IOCB_NOWAIT);
	bool local = !nowait && IS_ENABLED(CONFIG_NFS_LOCALIO) &&
		     localio_direct_request_batching &&
		     nfs_server_is_local(NFS_SERVER(inode)->nfs_client);
	/* A NOWAIT write is not batched by RPC. */
	bool batch = !nowait && READ_ONCE(direct_write_batching);

	trace_nfs_direct_write_schedule_iovec(dreq);

	nfs_pageio_init_write(&desc, inode, ioflags, false,
			      &nfs_direct_write_completion_ops);
	desc.pg_nowait = nowait;
	desc.pg_dreq = dreq;
	/*
	 * Kernel bvec fragments, such as loaned receive pages, may share a
	 * header bound for LOCALIO, which writes them direct where they meet
	 * the backing file's policy; see nfs_page_frag_joinable().
	 */
	desc.pg_bvec_frags = iov_iter_is_bvec(iter) &&
			     nfs_server_is_local(NFS_SERVER(inode)->nfs_client);
	get_dreq(dreq);
	/* A lockless nfs_start_io_direct() already took our i_dio_count ref */
	if (!dio_ref_held)
		inode_dio_begin(inode);

	nfs_account_write_io(inode, iov_iter_count(iter));
	while (iov_iter_count(iter)) {
		if (local) {
			result = nfs_local_direct_pgio(&desc, iter, pos);
			if (result < 0)
				break;
			if (result > 0) {
				requested_bytes += result;
				pos += result;
				continue;
			}
			local = false;
		}
		if (batch) {
			result = nfs_direct_write_batch(&desc, iter, pos, wsize,
							!requested_bytes);
			if (result < 0)
				break;
			if (result > 0) {
				requested_bytes += result;
				pos += result;
				continue;
			}
			batch = false;
		}

		result = nfs_direct_extract_pages(dreq, iter, wsize, &pos, &nfs_page_list,
						  nowait ? desc.pg_bsize : 0);
		if (result < 0 && list_empty(&nfs_page_list))
			break;

		while (!list_empty(&nfs_page_list)) {
			struct nfs_page *req = nfs_list_entry(nfs_page_list.next);
			size_t req_len = req->wb_bytes;

			nfs_list_remove_request(req);
			if (nowait) {
				nfs_lock_request(req);
				if (!nfs_pageio_add_request(&desc, req)) {
					result = desc.pg_error;
					nfs_unlock_and_release_request(req);
					nfs_release_request_list(&nfs_page_list);
					break;
				}
				requested_bytes += req_len;
				continue;
			}
			if (defer) {
				nfs_mark_request_commit(req, NULL, &cinfo, 0);
				requested_bytes += req_len;
				continue;
			}

			nfs_lock_request(req);
			if (nfs_pageio_add_request(&desc, req)) {
				requested_bytes += req_len;
				continue;
			}

			/* Exit on hard errors */
			if (desc.pg_error < 0 && desc.pg_error != -EAGAIN) {
				result = desc.pg_error;
				nfs_unlock_and_release_request(req);
				nfs_release_request_list(&nfs_page_list);
				break;
			}

			/* If the error is soft, defer remaining requests */
			nfs_init_cinfo_from_dreq(&cinfo, dreq);
			spin_lock(&dreq->lock);
			dreq->flags = NFS_ODIRECT_RESCHED_WRITES;
			spin_unlock(&dreq->lock);
			nfs_unlock_request(req);
			nfs_mark_request_commit(req, NULL, &cinfo, 0);
			requested_bytes += req_len;
			desc.pg_error = 0;
			defer = true;
		}
		if (result < 0)
			break;
	}
	if (nowait && result < 0) {
		if (result == -ENOMEM)
			result = -EAGAIN;
		/*
		 * A NOWAIT write is one request (see
		 * nfs_direct_write_nowait_refused()), issued only by
		 * nfs_pageio_complete(), so nothing has been issued yet: release
		 * it all and write nothing.  Were a request issued, issued
		 * requests would still use @dreq and the write would complete
		 * short.
		 */
		if (nfs_pageio_discard(&desc, result)) {
			requested_bytes = 0;
		} else {
			WARN_ON_ONCE(1);
			nfs_direct_set_error(dreq, result, pos);
		}
	}
	nfs_pageio_complete(&desc);
	if (nowait && desc.pg_error < 0)
		result = desc.pg_error;

	/*
	 * Drop page cache pages (e.g. faulted in through mmap) over the range
	 * just written.  This is done while we still hold our i_dio_count
	 * reference and our dreq reference, so that it stays inside the
	 * O_DIRECT exclusion window also when nfs_start_io_direct() was
	 * lockless (the request may otherwise complete, and drop the
	 * reference, before we get here).  Completion of the request is
	 * therefore held until the invalidation is done; that only costs
	 * anything when the mapping has pages.  A NOWAIT submitter must not
	 * sleep, so a worker invalidates and finishes for it; one that
	 * started nothing has nothing to invalidate.
	 */
	if (invalidate && inode->i_mapping->nrpages) {
		if (!nowait) {
			invalidate_inode_pages2_range(inode->i_mapping, first,
						      last);
		} else if (requested_bytes) {
			dreq->nowait_last = last;
			INIT_WORK(&dreq->nowait_work,
				  nfs_direct_write_nowait_invalidate);
			queue_work(nfsiod_nowait_workqueue, &dreq->nowait_work);
			return requested_bytes;
		}
	}

	/*
	 * If no bytes were started, return the error, and let the
	 * generic layer handle the completion.
	 */
	if (requested_bytes == 0) {
		inode_dio_end(inode);
		nfs_direct_req_release(dreq);
		return result < 0 ? result : -EIO;
	}

	/*
	 * If the submitter drops the last reference of an async write, do
	 * not run ki_complete from here: i_rwsem may still be held (after a
	 * slow-path nfs_start_io_direct(); aio's kiocb_end_write() would take
	 * sb_writers under it, a lockdep inversion) and the caller still uses
	 * the iov_iter afterwards (swap's ki_complete frees the bvec it
	 * points at).  The page cache invalidation above has already run, so
	 * whichever context finishes the dreq (here, rpciod or nfsiod) may
	 * drop the i_dio_count reference, including the one taken by a
	 * lockless nfs_start_io_direct().
	 */
	if (put_dreq(dreq)) {
		if (dreq->iocb) {
			trace_nfs_direct_write_complete(dreq);
			queue_work(nfsiod_workqueue, &dreq->work);
		} else
			nfs_direct_write_complete(dreq);
	}
	return requested_bytes;
}

/*
 * A NOWAIT direct write is all or nothing (see
 * nfs_direct_nowait_multi_request()), so refuse one that needs more than one
 * request.  For a write that would go to LOCALIO, also refuse one whose ends
 * LOCALIO would refuse: not aligned to the backing file's direct I/O offset
 * alignment, or inside a page (see nfs_dio_write_shares_page()).
 */
static bool nfs_direct_write_nowait_refused(struct kiocb *iocb,
					    struct iov_iter *iter,
					    struct inode *inode, size_t count)
{
	struct nfs_open_context *ctx = nfs_file_open_context(iocb->ki_filp);
	struct nfs_server *server = NFS_SERVER(inode);
	u32 align;

	if (nfs_direct_nowait_multi_request(iter, count, server->wsize))
		return true;
	if (!nfs_direct_write_may_go_local(ctx, server))
		return false;
	if (nfs_dio_write_shares_page(iocb->ki_pos, count))
		return true;
	align = READ_ONCE(ctx->nfl.nowait_offset_align);
	return align > PAGE_SIZE &&
	       ((iocb->ki_pos | (iocb->ki_pos + count)) & (align - 1));
}

/*
 * Wait for a synchronous write's WRITEs (an aio write returns -EIOCBQUEUED)
 * and sync it as O_DSYNC/O_SYNC ask.  As in generic_file_write_iter(), a
 * failed sync fails the write; ki_pos still moves past the bytes written, so
 * the caller reverts only the rest of @iter.
 */
VISIBLE_IF_KUNIT ssize_t nfs_direct_write_wait(struct nfs_direct_req *dreq,
					       struct kiocb *iocb, loff_t pos)
{
	ssize_t result = nfs_direct_wait(dreq);

	if (result > 0) {
		iocb->ki_pos = pos + result;
		/*
		 * O_DSYNC alone needs no barrier on other direct I/O: see
		 * nfs_file_fsync_direct().
		 */
		if ((iocb->ki_flags & (IOCB_DSYNC | IOCB_SYNC)) == IOCB_DSYNC &&
		    !IS_SYNC(file_inode(iocb->ki_filp))) {
			int err = nfs_file_fsync_direct(iocb->ki_filp, pos,
							iocb->ki_pos - 1);

			if (err < 0)
				result = err;
		} else {
			result = generic_write_sync(iocb, result);
		}
	}
	return result;
}
EXPORT_SYMBOL_IF_KUNIT(nfs_direct_write_wait);

/**
 * nfs_file_direct_write - file direct write operation for NFS files
 * @iocb: target I/O control block
 * @iter: vector of user buffers from which to write data
 * @swap: flag indicating this is swap IO, not O_DIRECT IO
 *
 * We use this function for direct writes instead of calling
 * generic_file_aio_write() in order to avoid taking the inode
 * semaphore and updating the i_size.  The NFS server will set
 * the new i_size and this client must read the updated size
 * back into its cache.  We let the server do generic write
 * parameter checking and report problems.
 *
 * We eliminate local atime updates, see direct read above.
 *
 * We avoid unnecessary page cache invalidations for normal cached
 * readers of this file.
 *
 * Note that O_APPEND is not supported for NFS direct writes, as there
 * is no atomic O_APPEND write facility in the NFS protocol.
 */
ssize_t nfs_file_direct_write(struct kiocb *iocb, struct iov_iter *iter,
			      bool swap)
{
	ssize_t result, requested;
	size_t count;
	struct file *file = iocb->ki_filp;
	struct address_space *mapping = file->f_mapping;
	struct inode *inode = mapping->host;
	struct nfs_direct_req *dreq;
	struct nfs_lock_context *l_ctx;
	struct nfs_open_context *ctx;
	struct iov_iter nowait_iter;
	loff_t pos;
	bool nowait = iocb->ki_flags & IOCB_NOWAIT;

	if (nowait) {
		if (is_sync_kiocb(iocb) || swap || NFS_PROTO(inode)->version != 3 ||
		    (iocb->ki_flags & IOCB_APPEND))
			return -EAGAIN;
		/* auto: LOCALIO may serve this write, so io-wq runs it blocking. */
		ctx = nfs_file_open_context(file);
		if (nfs_nowait_write_refuse_local(ctx, NFS_SERVER(inode)))
			return -EAGAIN;
		nowait_iter = *iter;
		iter = &nowait_iter;
	}

	dfprintk(FILE, "NFS: direct write(%pD2, %zd@%Ld)\n",
		file, iov_iter_count(iter), (long long) iocb->ki_pos);

	if (swap)
		/* bypass generic checks */
		result =  iov_iter_count(iter);
	else
		result = generic_write_checks(iocb, iter);
	if (result <= 0)
		return result;
	count = result;
	if (nowait && nfs_direct_write_nowait_refused(iocb, iter, inode, count))
		return -EAGAIN;
	nfs_add_stats(mapping->host, NFSIOS_DIRECTWRITTENBYTES, count);

	pos = iocb->ki_pos;

	task_io_account_write(count);

	result = nowait ? -EAGAIN : -ENOMEM;
	dreq = nfs_direct_req_alloc(nowait ? GFP_NOWAIT : GFP_KERNEL);
	if (!dreq)
		goto out;

	dreq->inode = inode;
	dreq->max_count = count;
	dreq->io_start = pos;
	if (nowait)
		dreq->max_good_end = 0;
	dreq->datasync = nfs_direct_iocb_datasync(iocb->ki_flags);
	dreq->ctx = get_nfs_open_context(nfs_file_open_context(iocb->ki_filp));
	l_ctx = nfs_get_lock_context_gfp(dreq->ctx,
			nowait ? GFP_NOWAIT | __GFP_ACCOUNT : GFP_KERNEL_ACCOUNT);
	if (IS_ERR(l_ctx)) {
		result = PTR_ERR(l_ctx);
		if (nowait && result == -ENOMEM)
			result = -EAGAIN;
		nfs_direct_req_release(dreq);
		goto out_release;
	}
	dreq->l_ctx = l_ctx;
	if (!is_sync_kiocb(iocb))
		dreq->iocb = iocb;
	pnfs_init_ds_commit_info_ops(&dreq->ds_cinfo, inode);

	if (swap) {
		requested = nfs_direct_write_schedule_iovec(dreq, iter, pos,
							    FLUSH_STABLE,
							    false, false);
	} else {
		bool lockless;

		result = nowait ? nfs_direct_start_io_nowait(inode) :
				  nfs_start_io_direct(inode);
		if (result < 0) {
			/* release the reference that would usually be
			 * consumed by nfs_direct_write_schedule_iovec()
			 */
			nfs_direct_req_release(dreq);
			goto out_release;
		}
		lockless = result == NFS_IO_DIRECT_LOCKLESS;

		/*
		 * Consumes the i_dio_count reference of a lockless start, and
		 * invalidates the page cache over the written range.
		 */
		requested = nfs_direct_write_schedule_iovec(dreq, iter, pos,
						    nfs_local_direct_write_flush(iocb),
						    true, lockless);

		if (!lockless)
			nfs_end_io_direct(inode);
	}

	if (requested > 0) {
		result = nfs_direct_write_wait(dreq, iocb, pos);
		/* See nfs_file_direct_read(): @iter may be gone by now */
		if (result != -EIOCBQUEUED)
			iov_iter_revert(iter, requested - (iocb->ki_pos - pos));
	} else {
		result = requested;
	}
	nfs_fscache_invalidate(inode, FSCACHE_INVAL_DIO_WRITE);
	if (nowait)
		non_block_end();
out_release:
	nfs_direct_req_release(dreq);
out:
	return result;
}

/**
 * nfs_init_directcache - create a slab cache for nfs_direct_req structures
 *
 * Also creates the LOCALIO direct I/O copy counters' debugfs file (and, under
 * the KUnit config, the nfs_kunit debugfs directory).
 */
int __init nfs_init_directcache(void)
{
	nfs_direct_cachep = kmem_cache_create("nfs_direct_cache",
						sizeof(struct nfs_direct_req),
						0, SLAB_RECLAIM_ACCOUNT,
						NULL);
	if (nfs_direct_cachep == NULL)
		return -ENOMEM;

	nfs_local_copies_init();
#if IS_ENABLED(CONFIG_SUNRPC_XPRT_KUNIT_TEST)
	nfs_kunit_dentry = debugfs_create_dir("nfs_kunit", NULL);
	debugfs_create_u32("nowait_admit_hold", 0600, nfs_kunit_dentry,
			   &nfs_nowait_admit_hold);
#endif
	return 0;
}

/**
 * nfs_destroy_directcache - destroy the slab cache for nfs_direct_req structures
 *
 * Also removes the LOCALIO direct I/O copy counters' debugfs file and, with
 * CONFIG_SUNRPC_XPRT_KUNIT_TEST, the nfs_kunit debugfs directory.
 */
void nfs_destroy_directcache(void)
{
	nfs_local_copies_exit();
#if IS_ENABLED(CONFIG_SUNRPC_XPRT_KUNIT_TEST)
	debugfs_remove(nfs_kunit_dentry);
#endif
	kmem_cache_destroy(nfs_direct_cachep);
}
