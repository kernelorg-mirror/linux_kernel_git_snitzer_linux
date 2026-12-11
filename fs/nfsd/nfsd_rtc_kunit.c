// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for nfsd's run-to-completion NFSv3 READ: nfsd_rtc_read(),
 * nfsd_rtc_read_file() (the fast path after the file-cache lookup),
 * nfsd3_rtc_complete() and nfsd_rtc_dispatch_finish().
 *
 * The file is an anonymous inode on an internal mount whose read_iter
 * finishes synchronously, returns -EIOCBQUEUED or returns -EAGAIN for an
 * IOCB_NOWAIT read.  A hit's READ3res is encoded with the real
 * nfs_svc_encode_READ3res() and compared byte for byte with the thread
 * path's (nfsd_iter_read() with io_cache_read direct) for the same READ.
 *
 * WRITE: the file's write_iter copies into a buffer, finishing synchronously,
 * returning -EIOCBQUEUED or returning -EAGAIN for IOCB_NOWAIT.  A hit's
 * WRITE3res (nfs_svc_encode_WRITE3res()) is compared byte for byte with the
 * thread path's (nfsd_vfs_write() with io_cache_write direct).
 *
 * Either file can also fail an IOCB_NOWAIT call with a chosen error, or
 * (write) stop short, to show that every outcome of the NOWAIT attempt
 * other than a whole transfer is a counted miss with no reply and no
 * verifier reset.  The superblock can be frozen (sb_start_write_trylock()
 * failing on the work item).  The DRC case uses real nfsd_cache_lookup()
 * entries in init_net's reply cache, set up and torn down by the test.
 *
 * The second suite, sunrpc-nfsd-rtc-lru, covers how the thread path keeps
 * READ and WRITE off the page cache LRU: direct I/O by default
 * (nfsd_iter_read(), nfsd_vfs_write()), the buffered fallback with
 * IOCB_DONTCACHE where the file system supports it, the alignment
 * thresholds, that bytes written either way read back intact, and
 * io_cache_read and io_cache_write set to buffered.  The file's f_op is
 * switched between variants with and without FOP_DONTCACHE; each I/O's
 * flags, position and length are logged.
 *
 * The third suite, sunrpc-nfsd-threads, covers nfsd_nrthreads_range(): the
 * thread range nfsd_set_nrthreads() gives a written count, self-sized for
 * a single count below the pool count and as given otherwise.
 *
 * The suites are named under "sunrpc" so that the one sunrpc* KUnit boot
 * that covers the transport half of the fast path runs them too.
 */
#include <kunit/test.h>
#include <kunit/test-bug.h>

#include <linux/file.h>
#include <linux/fs/super.h>
#include <linux/hash.h>
#include <linux/in.h>
#include <linux/debug_locks.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/random.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/highmem.h>
#include <linux/magic.h>
#include <linux/mount.h>
#include <linux/netdevice.h>
#include <linux/pagemap.h>
#include <linux/pseudo_fs.h>
#include <linux/rtnetlink.h>
#include <linux/nfs4.h>
#include <linux/sunrpc/svc.h>
#include <linux/sunrpc/svc_xprt.h>
#include <linux/sunrpc/xdr.h>
#include <linux/nfs_dio.h>
#include <linux/uio.h>

#include "nfsd.h"
#include "netns.h"
#include "cache.h"
#include "vfs.h"
#include "xdr3.h"
#include "nfs3xdr_gen.h"
#include "xdr4.h"
#include "filecache.h"
#include "nfserr.h"
#include "nfs4ctl.h"
#include "nfsd_kunit_svc.h"
#include "pnfs.h"

enum { RTCN_SYNC, RTCN_ASYNC, RTCN_EAGAIN };

#define RTCN_NFS_PROGRAM	100003
#define RTCN_SIZE	(3 * PAGE_SIZE + 100)
#define RTCN_ALIGN	512
#define RTCN_PAGES	8
#define RTCN_LOG	4
/* status, post_op_attr (absent), count, eof, opaque length */
#define RTCN_HDR	(5 * XDR_UNIT)

/*
 * A READ or WRITE as nfsd3_proc_read() and nfsd3_proc_write() hold it: the
 * file handle is the arguments', where nfsd3_rtc_complete() finds it, and
 * the result is filled into the xdrgen reply by nfsd3_read_reply() or
 * nfsd3_write_reply().
 */
struct rtcn_res {
	struct svc_fh	*fh;
	__be32		status;
	unsigned long	count;
	u32		eof;
	int		committed;
	__be32		*verf;		/* WRITE3resok's */
	struct page	**pages;
};

/* cache_put()'s detail for the fixture's export, which is never freed */
static struct cache_detail rtcn_export_cd;

struct rtcn {
	struct kunit		*test;
	struct vfsmount		*mnt;
	struct file		*file;
	u8			*data;
	int			mode;
	unsigned int		calls;
	int			flags;		/* ki_flags of the last read */
	struct kiocb		*pending;
	long			res;		/* what the async read returns */
	struct svc_serv		*serv;
	struct svc_rqst		*rq[2];		/* 0: thread path, 1: fast path */
	struct svc_xprt		xprt;
	struct nfsd_file	nf;
	struct svc_fh		fh;
	struct rtcn_res		call[2];	/* the call on rq[i] */
	struct svc_fh		*live_fh[2];	/* the handle rq[i]'s arguments hold */
	u64			saved_io_cache_read;
	bool			saved_rtc_read_on;
	bool			saved_rtc_write_on;
	u8			*reply[2];
	unsigned int		reply_len[2];
	u64			saved_io_cache_write;
	u8			*wdata;		/* what writes stored */
	struct page		*wpages[RTCN_PAGES];
	struct xdr_buf		payload;
	struct svc_export	*exp;
	int			nowait_err;	/* IOCB_NOWAIT I/O fails so */
	size_t			nowait_short;	/* IOCB_NOWAIT write stops here */
	int			werr;		/* any write fails so */
	int			sync_err;	/* next DSYNC write: sync fails so */
	bool			sync_nomap;	/* ... with no writeback error */
	bool			rd_wdata;	/* reads return what writes stored */
	/* ki_flags, position and length of the first RTCN_LOG I/Os */
	int			log_flags[RTCN_LOG];
	loff_t			log_pos[RTCN_LOG];
	size_t			log_len[RTCN_LOG];
	unsigned int		released;	/* xpo_release_payload calls */
	unsigned int		released_at_fsync;
	unsigned int		fsyncs;
};

static void rtcn_log(struct rtcn *t, const struct kiocb *iocb,
		     const struct iov_iter *iter)
{
	if (t->calls < RTCN_LOG) {
		t->log_flags[t->calls] = iocb->ki_flags;
		t->log_pos[t->calls] = iocb->ki_pos;
		t->log_len[t->calls] = iov_iter_count(iter);
	}
}

static ssize_t rtcn_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct rtcn *t = iocb->ki_filp->private_data;
	const u8 *src = t->rd_wdata ? t->wdata : t->data;
	loff_t pos = iocb->ki_pos;
	size_t n = 0;

	rtcn_log(t, iocb, to);
	t->calls++;
	t->flags = iocb->ki_flags;
	if (t->mode == RTCN_EAGAIN && (iocb->ki_flags & IOCB_NOWAIT))
		return -EAGAIN;
	if (t->nowait_err && (iocb->ki_flags & IOCB_NOWAIT))
		return t->nowait_err;
	if (pos < RTCN_SIZE)
		n = copy_to_iter(src + pos,
				 min_t(size_t, iov_iter_count(to),
				       RTCN_SIZE - pos), to);
	iocb->ki_pos += n;
	if (t->mode == RTCN_ASYNC && !is_sync_kiocb(iocb)) {
		t->pending = iocb;
		t->res = n;
		return -EIOCBQUEUED;
	}
	return n;
}

static ssize_t rtcn_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct rtcn *t = iocb->ki_filp->private_data;
	loff_t pos = iocb->ki_pos;
	ssize_t ret;
	size_t n;

	rtcn_log(t, iocb, from);
	t->calls++;
	t->flags = iocb->ki_flags;
	if (t->mode == RTCN_EAGAIN && (iocb->ki_flags & IOCB_NOWAIT))
		return -EAGAIN;
	if (t->nowait_err && (iocb->ki_flags & IOCB_NOWAIT))
		return t->nowait_err;
	if (pos >= RTCN_SIZE)
		return -EFBIG;
	/*
	 * A write that fails on either path (-ENOSPC, -EIO): from
	 * ->write_iter, or as the result ki_complete carries when async.
	 */
	ret = t->werr;
	if (ret)
		goto out;
	n = min_t(size_t, iov_iter_count(from), RTCN_SIZE - pos);
	if (t->nowait_short && (iocb->ki_flags & IOCB_NOWAIT))
		n = min(n, t->nowait_short);
	n = copy_from_iter(t->wdata + pos, n, from);
	iocb->ki_pos += n;
	ret = n;
	/*
	 * generic_write_sync() failing after the data was written: writeback
	 * recorded the error, file_write_and_wait_range() consumed it (f_wb_err
	 * advanced past it), or (@sync_nomap) the log force or cache flush
	 * failed with no writeback error.  iomap hands it to ki_complete
	 * (async) or returns it (sync).  Once: the next write's sync succeeds.
	 */
	if (t->sync_err && (iocb->ki_flags & IOCB_DSYNC)) {
		ret = t->sync_err;
		if (!t->sync_nomap) {
			mapping_set_error(iocb->ki_filp->f_mapping, ret);
			ret = file_check_and_advance_wb_err(iocb->ki_filp);
		}
		t->sync_err = 0;
	}
out:
	if (t->mode == RTCN_ASYNC && !is_sync_kiocb(iocb)) {
		t->pending = iocb;
		t->res = ret;
		return -EIOCBQUEUED;
	}
	return ret;
}

static const struct file_operations rtcn_fops = {
	.read_iter	= rtcn_read_iter,
	.write_iter	= rtcn_write_iter,
};

/* The same file on a file system that supports IOCB_DONTCACHE ... */
static const struct file_operations rtcn_dc_fops = {
	.read_iter	= rtcn_read_iter,
	.write_iter	= rtcn_write_iter,
	.fop_flags	= FOP_DONTCACHE,
};

/* ... and one with fsync, for a stable buffered WRITE. */
static int rtcn_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct rtcn *t = file->private_data;

	t->fsyncs++;
	t->released_at_fsync = t->released;
	return 0;
}

static const struct file_operations rtcn_fsync_fops = {
	.read_iter	= rtcn_read_iter,
	.write_iter	= rtcn_write_iter,
	.fsync		= rtcn_fsync,
};

static int rtcn_init_fs_context(struct fs_context *fc)
{
	return init_pseudo(fc, ANON_INODE_FS_MAGIC) ? 0 : -ENOMEM;
}

static struct file_system_type rtcn_fs_type = {
	.owner		= THIS_MODULE,
	.name		= "nfsd_rtc_kunit",
	.init_fs_context = rtcn_init_fs_context,
	.kill_sb	= kill_anon_super,
};

static int rtcn_result_payload(struct svc_rqst *rqstp, unsigned int offset,
			       unsigned int length)
{
	return 0;
}

static void rtcn_release_payload(struct svc_rqst *rqstp)
{
	struct rtcn *t = container_of(rqstp->rq_xprt, struct rtcn, xprt);

	t->released++;
}

static const struct svc_xprt_ops rtcn_xprt_ops = {
	.xpo_result_payload	= rtcn_result_payload,
	.xpo_release_payload	= rtcn_release_payload,
};

static const struct svc_version *rtcn_versions[4] = {
	[3] = &nfsd_version3,
};

static struct svc_program rtcn_program = {
	.pg_prog	= RTCN_NFS_PROGRAM,
	.pg_lovers	= 3,
	.pg_hivers	= 3,
	.pg_nvers	= ARRAY_SIZE(rtcn_versions),
	.pg_vers	= rtcn_versions,
	.pg_name	= "nfsd-rtc-kunit",
	.pg_class	= "nfsd",
};

static void rtcn_counts(unsigned long *hits, unsigned long *acq)
{
	nfsd_file_kunit_counts(hits, acq);
}

/* What svc_authenticate() leaves: AUTH_UNIX, so splice stays allowed. */
static struct auth_ops rtcn_auth_ops = {
	.name		= "rtcn",
	.flavour	= RPC_AUTH_UNIX,
};

static struct svc_rqst *rtcn_rqst(struct kunit *test, struct rtcn *t)
{
	struct nfsd_thread_local_info *ntli;
	struct nfsd_rtc_ctx *c;
	struct svc_rqst *r;
	unsigned int i;

	r = svc_rqst_alloc(t->serv, &t->serv->sv_pools[0], NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_NULL(test, r);
	KUNIT_ASSERT_GT(test, r->rq_maxpages, RTCN_PAGES);
	for (i = 0; i < RTCN_PAGES; i++) {
		r->rq_respages[i] = alloc_page(GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, r->rq_respages[i]);
	}
	r->rq_page_end = &r->rq_respages[RTCN_PAGES];
	ntli = kunit_kzalloc(test, sizeof(*ntli), GFP_KERNEL);
	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ntli);
	KUNIT_ASSERT_NOT_NULL(test, c);
	ntli->ntli_cachetype = RC_NOCACHE;
	c->rqstp = r;
	r->rq_private = ntli;
	r->rq_rtc_priv = c;
	r->rq_xprt = &t->xprt;
	r->rq_authop = &rtcn_auth_ops;
	r->rq_prog = RTCN_NFS_PROGRAM;
	r->rq_vers = 3;
	r->rq_proc = NFSPROC3_READ;
	r->rq_procinfo = &nfsd_version3.vs_proc[NFSPROC3_READ];
	return r;
}

static int rtcn_init(struct kunit *test)
{
	struct rtcn *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	struct inode *inode;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, t);
	t->test = test;
	test->priv = t;
	t->data = kunit_kmalloc(test, RTCN_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->data);
	for (i = 0; i < RTCN_SIZE; i++)
		t->data[i] = (u8)(i * 31U + 7U);

	t->mnt = kern_mount(&rtcn_fs_type);
	KUNIT_ASSERT_FALSE(test, IS_ERR(t->mnt));
	/* What the first thread-path direct I/O on a real mount leaves. */
	KUNIT_ASSERT_EQ(test, sb_init_dio_done_wq(t->mnt->mnt_sb), 0);
	inode = alloc_anon_inode(t->mnt->mnt_sb);
	KUNIT_ASSERT_FALSE(test, IS_ERR(inode));
	inode->i_mode = S_IFREG | 0644;
	/*
	 * Blocks of RTCN_ALIGN, as the alignment the file reports: a direct
	 * write's end is aligned only on a block, so the cases' sector units
	 * are block units too.
	 */
	inode->i_blkbits = ilog2(RTCN_ALIGN);
	i_size_write(inode, RTCN_SIZE);
	t->file = alloc_file_pseudo(inode, t->mnt, "nfsd-rtc-kunit", O_RDWR,
				    &rtcn_fops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(t->file));
	t->file->private_data = t;
	t->file->f_mode |= FMODE_NOWAIT;

	/* What nfsd_file_lookup_cached() returns: a constructed file. */
	refcount_set(&t->nf.nf_ref, 1);
	t->nf.nf_file = t->file;
	t->nf.nf_inode = inode;
	t->nf.nf_net = &init_net;
	t->nf.nf_may = NFSD_MAY_READ;
	t->nf.nf_dio_mem_align = RTCN_ALIGN;
	t->nf.nf_dio_offset_align = RTCN_ALIGN;
	t->nf.nf_dio_read_offset_align = RTCN_ALIGN;

	/* No wcc: post_op_attr is "absent" on both paths. */
	fh_init(&t->fh, NFS3_FHSIZE);
	t->fh.fh_dentry = t->file->f_path.dentry;
	t->fh.fh_no_wcc = true;

	/* In pages, so rq_maxpages exceeds RTCN_PAGES at any PAGE_SIZE. */
	t->serv = svc_create(&rtcn_program, 16 * PAGE_SIZE, NULL);
	KUNIT_ASSERT_NOT_NULL(test, t->serv);
	t->xprt.xpt_ops = &rtcn_xprt_ops;
	t->xprt.xpt_net = &init_net;
	t->rq[0] = rtcn_rqst(test, t);
	t->rq[1] = rtcn_rqst(test, t);

	t->saved_io_cache_read = nfsd_io_cache_read;
	nfsd_io_cache_read = NFSD_IO_DIRECT;
	t->saved_rtc_read_on = nfsd_rtc_read_on;
	t->saved_rtc_write_on = nfsd_rtc_write_on;
	nfsd_rtc_read_on = true;
	nfsd_rtc_write_on = true;

	/* WRITE: a sync export, a page-aligned payload, a write buffer. */
	t->wdata = kunit_kzalloc(test, RTCN_SIZE, GFP_KERNEL);
	t->exp = kunit_kzalloc(test, sizeof(*t->exp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->wdata);
	KUNIT_ASSERT_NOT_NULL(test, t->exp);
	/* a base reference: the puts of fh_put() never reach cd->cache_put */
	kref_init(&t->exp->h.ref);
	t->exp->cd = &rtcn_export_cd;
	/*
	 * Every request has an export, READs too: nfsd_rtc_read_file()
	 * reads its I/O mode.  No read_io= or write_io=, so the modes
	 * follow the nfsd_io_cache_read and _write knobs the cases set.
	 */
	t->exp->ex_read_io = NFSD_IO_DEFAULT;
	t->exp->ex_write_io = NFSD_IO_DEFAULT;
	t->fh.fh_export = t->exp;
	/*
	 * WRITE3res wcc_data: a saved post-op attr, so both paths encode
	 * the same bytes without fh_getattr() (this fs has no export ops).
	 */
	t->exp->ex_path = t->file->f_path;
	/* As a cache-built export without read_io=/write_io=: the knobs rule. */
	t->exp->ex_read_io = NFSD_IO_DEFAULT;
	t->exp->ex_write_io = NFSD_IO_DEFAULT;
	/* As fh_verify() leaves it: nfsd_read_io_mode() reads fh_export. */
	t->fh.fh_export = t->exp;
	KUNIT_ASSERT_EQ(test, vfs_getattr(&t->file->f_path,
					  &t->fh.fh_post_attr,
					  STATX_BASIC_STATS,
					  AT_STATX_SYNC_AS_STAT), 0);
	for (i = 0; i < RTCN_PAGES; i++) {
		unsigned int j;
		u8 *a;

		t->wpages[i] = alloc_page(GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, t->wpages[i]);
		a = page_address(t->wpages[i]);
		for (j = 0; j < PAGE_SIZE; j++)
			a[j] = (u8)(i * 13U + j * 5U + 3U);
	}
	t->saved_io_cache_write = nfsd_io_cache_write;
	nfsd_io_cache_write = NFSD_IO_DIRECT;
	return 0;
}

static void rtcn_fh_release(struct rtcn *t, unsigned int i);

static void rtcn_exit(struct kunit *test)
{
	struct rtcn *t = test->priv;
	unsigned int i;

	if (!t)
		return;
	rtcn_fh_release(t, 0);
	rtcn_fh_release(t, 1);
	nfsd_io_cache_read = t->saved_io_cache_read;
	nfsd_rtc_read_on = t->saved_rtc_read_on;
	nfsd_rtc_write_on = t->saved_rtc_write_on;
	if (t->wdata)
		nfsd_io_cache_write = t->saved_io_cache_write;
	for (i = 0; i < RTCN_PAGES; i++)
		if (t->wpages[i])
			__free_page(t->wpages[i]);
	for (i = 0; i < 2; i++) {
		if (!t->rq[i])
			continue;
		t->rq[i]->rq_xprt = NULL;
		t->rq[i]->rq_private = NULL;
		t->rq[i]->rq_rtc_priv = NULL;
		svc_rqst_free(t->rq[i]);
	}
	if (t->serv)
		svc_destroy(&t->serv);
	if (!IS_ERR_OR_NULL(t->file))
		fput(t->file);
	if (!IS_ERR_OR_NULL(t->mnt)) {
		flush_delayed_fput();
		kern_unmount(t->mnt);
	}
}

/*
 * The handle a call's arguments hold, as fh_verify() leaves it, with
 * references of its own: nfsd3_read_reply() and nfsd3_write_reply() put
 * it, as at the end of nfsd3_proc_read() and nfsd3_proc_write().
 */
static struct svc_fh *rtcn_fh_install(struct rtcn *t, unsigned int i,
				      struct svc_fh *fhp)
{
	*fhp = t->fh;	/* fh_copy() would warn: fh_dentry is set */
	dget(fhp->fh_dentry);
	if (fhp->fh_export)
		exp_get(fhp->fh_export);
	t->live_fh[i] = fhp;
	return fhp;
}

/* Put what a path that never reached a reply left in rq[i]'s arguments. */
static void rtcn_fh_release(struct rtcn *t, unsigned int i)
{
	if (t->live_fh[i])
		fh_put(t->live_fh[i]);
	t->live_fh[i] = NULL;
}

/* nfsd3_proc_read()'s reply for @res, encoded as nfsd_dispatch() would. */
static bool rtcn_encode_read(struct svc_rqst *r, struct rtcn_res *res)
{
	struct READ3res *x = r->rq_resp;

	x->status = res->status;
	nfsd3_read_reply(r, res->fh, res->count, res->eof);
	return nfs_svc_encode_READ3res(r, &r->rq_res_stream);
}

/* nfsd3_proc_write()'s reply for @res, encoded as nfsd_dispatch() would. */
static bool rtcn_encode_write(struct svc_rqst *r, struct rtcn_res *res)
{
	struct nfsd3_writeres *x = r->rq_resp;

	x->xdrgen.status = res->status;
	nfsd3_write_reply(r, res->fh, res->count);
	return nfs_svc_encode_WRITE3res(r, &r->rq_res_stream);
}

/* svc_process()'s reply setup, then nfsd3_proc_read() up to the read. */
static struct rtcn_res *rtcn_prep(struct rtcn *t, unsigned int i,
				       bool try, u32 count)
{
	struct svc_rqst *r = t->rq[i];
	struct READ3args_wrapper *argp = r->rq_argp;
	struct READ3res *rres = r->rq_resp;
	struct rtcn_res *resp = &t->call[i];
	struct kvec *resv = &r->rq_res.head[0];

	clear_bit(RQ_RTC_TRY, &r->rq_flags);
	clear_bit(RQ_RTC_ASYNC, &r->rq_flags);
	clear_bit(RQ_RTC_MISS, &r->rq_flags);
	r->rq_rtc_reason = 0;
	r->rq_next_page = &r->rq_respages[1];
	resv->iov_base = page_address(r->rq_respages[0]);
	resv->iov_len = 0;
	r->rq_res.pages = r->rq_next_page;
	r->rq_res.len = 0;
	r->rq_res.page_base = 0;
	r->rq_res.page_len = 0;
	r->rq_res.buflen = PAGE_SIZE;
	r->rq_res.tail[0].iov_base = NULL;
	r->rq_res.tail[0].iov_len = 0;
	svcxdr_init_encode(r);
	rtcn_fh_release(t, i);
	memset(argp, 0, sizeof(*argp));
	memset(rres, 0, sizeof(*rres));
	memset(resp, 0, sizeof(*resp));
	resp->pages = r->rq_next_page;
	resp->count = count;
	argp->xdrgen.count = count;
	/* where nfsd3_proc_read() keeps it for nfsd3_rtc_complete() */
	rres->u.resok.count = count;
	resp->fh = rtcn_fh_install(t, i, &argp->fh);
	if (try)
		set_bit(RQ_RTC_TRY, &r->rq_flags);
	t->calls = 0;
	t->flags = 0;
	t->pending = NULL;
	memset(t->log_flags, 0, sizeof(t->log_flags));
	return resp;
}

static void rtcn_capture(struct rtcn *t, unsigned int i)
{
	struct xdr_buf *buf = &t->rq[i]->rq_res;

	t->reply_len[i] = buf->len;
	t->reply[i] = kunit_kzalloc(t->test, buf->len + 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(t->test, t->reply[i]);
	KUNIT_ASSERT_EQ(t->test,
			read_bytes_from_xdr_buf(buf, 0, t->reply[i], buf->len), 0);
}

/* The thread path's READ3res for the same READ, into reply[0]. */
static void rtcn_thread_ref(struct rtcn *t, loff_t offset, u32 count)
{
	struct rtcn_res *resp = rtcn_prep(t, 0, false, count);

	resp->status = nfsd_iter_read(t->rq[0], resp->fh, &t->nf, offset,
				      &resp->count, &resp->eof, true);
	KUNIT_ASSERT_EQ(t->test, resp->status, nfs_ok);
	KUNIT_EXPECT_EQ(t->test, t->calls, 1);
	KUNIT_EXPECT_TRUE(t->test, t->flags & IOCB_DIRECT);
	KUNIT_ASSERT_TRUE(t->test, rtcn_encode_read(t->rq[0], resp));
	rtcn_capture(t, 0);
}

/* reply[1] is the thread path's reply and carries the file's bytes. */
static void rtcn_expect_reply(struct rtcn *t, loff_t offset, u32 count,
			      bool eof)
{
	struct kunit *test = t->test;
	__be32 *p;

	KUNIT_ASSERT_EQ(test, t->reply_len[0], t->reply_len[1]);
	KUNIT_EXPECT_EQ(test, memcmp(t->reply[0], t->reply[1], t->reply_len[0]), 0);
	KUNIT_ASSERT_GE(test, t->reply_len[1], RTCN_HDR + count);
	p = (__be32 *)t->reply[1];
	KUNIT_EXPECT_EQ(test, be32_to_cpu(p[0]), 0);		/* NFS3_OK */
	KUNIT_EXPECT_EQ(test, be32_to_cpu(p[1]), 0);		/* no attrs */
	KUNIT_EXPECT_EQ(test, be32_to_cpu(p[2]), count);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(p[3]), eof ? 1 : 0);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(p[4]), count);
	KUNIT_EXPECT_EQ(test, memcmp(t->reply[1] + RTCN_HDR, t->data + offset,
				     count), 0);
}

/* What nfsd_file_lookup_cached() hands nfsd_rtc_read_file(): a reference. */
static struct nfsd_file *rtcn_get(struct rtcn *t)
{
	refcount_inc(&t->nf.nf_ref);
	return &t->nf;
}

/* Every fast-path outcome puts the lookup's reference exactly once. */
static void rtcn_expect_ref_back(struct rtcn *t)
{
	KUNIT_EXPECT_EQ(t->test, refcount_read(&t->nf.nf_ref), 1);
}

/* A synchronous hit: the thread path's reply, counted once. */
static void nfsd_rtc_sync_hit(struct kunit *test)
{
	struct rtcn *t = test->priv;
	/* Unaligned start and a short read at EOF: pad and eof are mapped. */
	loff_t offset = PAGE_SIZE + 1000;
	/* In pages, so the READ reaches past EOF at any PAGE_SIZE. */
	u32 want = 2 * PAGE_SIZE, count = RTCN_SIZE - offset;
	unsigned long h0, a0, h1, a1;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];

	rtcn_thread_ref(t, offset, want);
	resp = rtcn_prep(t, 1, true, want);
	rtcn_counts(&h0, &a0);
	resp->status = nfsd_rtc_read_file(r, resp->fh, rtcn_get(t), offset,
					  &resp->count, &resp->eof);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, resp->status, nfs_ok);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	KUNIT_EXPECT_EQ(test, t->flags & (IOCB_DIRECT | IOCB_NOWAIT),
			IOCB_DIRECT | IOCB_NOWAIT);
	KUNIT_EXPECT_EQ(test, h1 - h0, 1);
	KUNIT_EXPECT_EQ(test, a1 - a0, 1);
	rtcn_expect_ref_back(t);
	KUNIT_ASSERT_TRUE(test, rtcn_encode_read(r, resp));
	rtcn_capture(t, 1);
	rtcn_expect_reply(t, offset, count, true);
}

/*
 * An async hit: no count until nfsd3_rtc_complete(), which encodes the
 * thread path's reply through nfsd_rtc_dispatch_finish().  The test
 * records the result as nfsd_rtc_read_complete() does; its queueing half,
 * svc_rtc_complete(), is covered by the sunrpc rtc e2e cases.
 */
static void nfsd_rtc_async_complete(struct kunit *test)
{
	struct rtcn *t = test->priv;
	loff_t offset = RTCN_ALIGN;
	u32 count = 2 * PAGE_SIZE;
	unsigned long h0, a0, h1, a1;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;

	rtcn_thread_ref(t, offset, count);
	t->mode = RTCN_ASYNC;
	resp = rtcn_prep(t, 1, true, count);
	rtcn_counts(&h0, &a0);
	nfsd_rtc_read_file(r, resp->fh, rtcn_get(t), offset, &resp->count,
			   &resp->eof);
	KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_ASSERT_PTR_EQ(test, t->pending, &c->kiocb);
	KUNIT_EXPECT_NOT_NULL(test, c->kiocb.ki_complete);
	KUNIT_EXPECT_PTR_EQ(test, c->nf, &t->nf);
	/* The reference stays with the in-flight read. */
	KUNIT_EXPECT_EQ(test, refcount_read(&t->nf.nf_ref), 2);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);

	c->res = t->res;
	KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), 1);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_EQ(test, h1 - h0, 1);
	KUNIT_EXPECT_EQ(test, a1 - a0, 1);
	KUNIT_EXPECT_NULL(test, c->nf);
	rtcn_expect_ref_back(t);
	rtcn_capture(t, 1);
	rtcn_expect_reply(t, offset, count, false);
}

/*
 * A hit on a file the fh borrow lent (fh_file_lent): no reference comes
 * with it, the read takes none and puts none, and the mark is cleared.
 */
static void nfsd_rtc_lent_sync_hit(struct kunit *test)
{
	struct rtcn *t = test->priv;
	loff_t offset = PAGE_SIZE + 1000;
	u32 want = 2 * PAGE_SIZE, count = RTCN_SIZE - offset;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];

	rtcn_thread_ref(t, offset, want);
	resp = rtcn_prep(t, 1, true, want);
	resp->fh->fh_file_lent = true;
	resp->status = nfsd_rtc_read_file(r, resp->fh, &t->nf, offset,
					  &resp->count, &resp->eof);
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, resp->status, nfs_ok);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	KUNIT_EXPECT_FALSE(test, resp->fh->fh_file_lent);
	rtcn_expect_ref_back(t);
	KUNIT_ASSERT_TRUE(test, rtcn_encode_read(r, resp));
	rtcn_capture(t, 1);
	rtcn_expect_reply(t, offset, count, true);
}

/* A lent file through an async read: still no reference, in flight or after. */
static void nfsd_rtc_lent_async_complete(struct kunit *test)
{
	struct rtcn *t = test->priv;
	loff_t offset = RTCN_ALIGN;
	u32 count = 2 * PAGE_SIZE;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;

	rtcn_thread_ref(t, offset, count);
	t->mode = RTCN_ASYNC;
	resp = rtcn_prep(t, 1, true, count);
	resp->fh->fh_file_lent = true;
	nfsd_rtc_read_file(r, resp->fh, &t->nf, offset, &resp->count,
			   &resp->eof);
	KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_PTR_EQ(test, c->nf, &t->nf);
	KUNIT_EXPECT_EQ(test, refcount_read(&t->nf.nf_ref), 1);
	KUNIT_EXPECT_TRUE(test, resp->fh->fh_file_lent);

	c->res = t->res;
	KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), 1);
	KUNIT_EXPECT_NULL(test, c->nf);
	KUNIT_EXPECT_FALSE(test, resp->fh->fh_file_lent);
	rtcn_expect_ref_back(t);
	rtcn_capture(t, 1);
	rtcn_expect_reply(t, offset, count, false);
}

/* A lent file that cannot be read here: the fallback puts no reference. */
static void nfsd_rtc_lent_unaligned(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];

	t->nf.nf_dio_read_offset_align = 0;
	resp = rtcn_prep(t, 1, true, PAGE_SIZE);
	resp->fh->fh_file_lent = true;
	nfsd_rtc_read_file(r, resp->fh, &t->nf, 0, &resp->count,
			   &resp->eof);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_UNALIGNED);
	KUNIT_EXPECT_FALSE(test, resp->fh->fh_file_lent);
	rtcn_expect_ref_back(t);
	t->nf.nf_dio_read_offset_align = RTCN_ALIGN;
}

/* The real lookup: fh_verify() rejects the handle, a thread reruns it. */
static void nfsd_rtc_file_miss(struct kunit *test)
{
	struct rtcn *t = test->priv;
	unsigned long h0, a0, h1, a1;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];
	struct svc_fh fh;

	resp = rtcn_prep(t, 1, true, PAGE_SIZE);
	fh_init(&fh, NFS3_FHSIZE);
	fh.fh_handle.fh_size = 8;
	fh.fh_handle.fh_version = 0;		/* nfserr_badhandle */
	rtcn_counts(&h0, &a0);
	KUNIT_EXPECT_EQ(test, nfsd_rtc_read(r, &fh, 0, &resp->count,
					    &resp->eof), nfs_ok);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_FILE_MISS);
	KUNIT_EXPECT_EQ(test, t->calls, 0);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);
	rtcn_expect_ref_back(t);
}

/* What the thread path would not read direct (or with NOWAIT) is a miss. */
static void nfsd_rtc_unaligned(struct kunit *test)
{
	struct rtcn *t = test->priv;
	unsigned long h0, a0, h1, a1;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];
	unsigned int i;

	for (i = 0; i < 3; i++) {
		u32 count = i == 1 ? RTCN_ALIGN - 1 : PAGE_SIZE;

		t->nf.nf_dio_read_offset_align = i == 0 ? 0 : RTCN_ALIGN;
		if (i == 2)
			t->file->f_mode &= ~FMODE_NOWAIT;
		resp = rtcn_prep(t, 1, true, count);
		rtcn_counts(&h0, &a0);
		nfsd_rtc_read_file(r, resp->fh, rtcn_get(t), 0, &resp->count,
				   &resp->eof);
		rtcn_counts(&h1, &a1);
		KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
		KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
		KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_UNALIGNED);
		KUNIT_EXPECT_EQ(test, t->calls, 0);
		KUNIT_EXPECT_EQ(test, h1 - h0, 0);
		KUNIT_EXPECT_EQ(test, a1 - a0, 0);
		rtcn_expect_ref_back(t);
	}
	t->file->f_mode |= FMODE_NOWAIT;
	t->nf.nf_dio_read_offset_align = RTCN_ALIGN;
}

/* IOCB_NOWAIT submit says -EAGAIN: a miss, nothing counted, ref put. */
static void nfsd_rtc_eagain_submit(struct kunit *test)
{
	struct rtcn *t = test->priv;
	unsigned long h0, a0, h1, a1;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;

	t->mode = RTCN_EAGAIN;
	resp = rtcn_prep(t, 1, true, PAGE_SIZE);
	rtcn_counts(&h0, &a0);
	nfsd_rtc_read_file(r, resp->fh, rtcn_get(t), 0, &resp->count,
			   &resp->eof);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_EAGAIN_SUBMIT);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	KUNIT_EXPECT_NULL(test, c->nf);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);
	rtcn_expect_ref_back(t);
	/* The thread rerun (no IOCB_NOWAIT) serves the same READ. */
	rtcn_thread_ref(t, 0, PAGE_SIZE);
}

/* The async read completes -EAGAIN: abandoned, nothing encoded or counted. */
static void nfsd_rtc_eagain_complete(struct kunit *test)
{
	struct rtcn *t = test->priv;
	unsigned long h0, a0, h1, a1;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;

	t->mode = RTCN_ASYNC;
	resp = rtcn_prep(t, 1, true, PAGE_SIZE);
	rtcn_counts(&h0, &a0);
	nfsd_rtc_read_file(r, resp->fh, rtcn_get(t), 0, &resp->count,
			   &resp->eof);
	KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	c->res = -EAGAIN;
	KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), -EAGAIN);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);
	KUNIT_EXPECT_NULL(test, c->nf);
	KUNIT_EXPECT_EQ(test, r->rq_res.len, 0);
	rtcn_expect_ref_back(t);
}

/* svc_process()'s reply setup, then nfsd3_proc_write() up to the write. */
static struct rtcn_res *rtcn_wprep(struct rtcn *t, unsigned int i,
					 bool try, u32 count, int stable)
{
	struct svc_rqst *r = t->rq[i];
	struct WRITE3args_wrapper *argp = r->rq_argp;
	struct nfsd3_writeres *wres = r->rq_resp;
	struct rtcn_res *resp = &t->call[i];

	r->rq_proc = NFSPROC3_WRITE;
	r->rq_procinfo = &nfsd_version3.vs_proc[NFSPROC3_WRITE];
	rtcn_prep(t, i, try, 0);
	rtcn_fh_release(t, i);
	memset(argp, 0, sizeof(*argp));
	memset(wres, 0, sizeof(*wres));
	memset(resp, 0, sizeof(*resp));
	resp->fh = rtcn_fh_install(t, i, &argp->fh);
	/* the export takes its own reference, which fh_put() drops */
	if (resp->fh->fh_export != t->exp)
		resp->fh->fh_export = exp_get(t->exp);
	resp->fh->fh_post_saved = true;
	resp->committed = stable;
	argp->xdrgen.stable = stable;
	resp->verf = (__be32 *)wres->xdrgen.u.resok.verf;
	memset(&t->payload, 0, sizeof(t->payload));
	t->payload.pages = t->wpages;
	t->payload.page_len = count;
	t->payload.len = count;
	t->payload.buflen = count;
	memset(t->wdata, 0, RTCN_SIZE);
	return resp;
}

/* nfsd3_iocb_flags() */
static int rtcn_iocb_flags(int stable)
{
	return stable == FILE_SYNC ? IOCB_DSYNC | IOCB_SYNC :
	       stable == DATA_SYNC ? IOCB_DSYNC : 0;
}

/* The thread path's WRITE3res for the same WRITE, into reply[0]. */
static void rtcn_wthread_ref(struct rtcn *t, loff_t offset, u32 count,
			     int stable)
{
	struct rtcn_res *resp = rtcn_wprep(t, 0, false, count, stable);
	unsigned long cnt = count;

	resp->status = nfsd_vfs_write(t->rq[0], resp->fh, &t->nf, offset,
				      &t->payload, &cnt,
				      rtcn_iocb_flags(stable), resp->verf);
	resp->count = cnt;
	KUNIT_ASSERT_EQ(t->test, resp->status, nfs_ok);
	KUNIT_EXPECT_EQ(t->test, t->calls, 1);
	KUNIT_EXPECT_TRUE(t->test, t->flags & IOCB_DIRECT);
	KUNIT_ASSERT_TRUE(t->test, rtcn_encode_write(t->rq[0], resp));
	rtcn_capture(t, 0);
}

/* reply[1] is the thread path's reply; the file holds the payload. */
static void rtcn_wexpect_reply(struct rtcn *t, loff_t offset, u32 count,
			       int stable)
{
	struct kunit *test = t->test;
	unsigned int k;
	__be32 *p;

	KUNIT_ASSERT_EQ(test, t->reply_len[0], t->reply_len[1]);
	KUNIT_EXPECT_EQ(test, memcmp(t->reply[0], t->reply[1], t->reply_len[0]), 0);
	/* status, wcc_data, count, committed, verf */
	KUNIT_ASSERT_GE(test, t->reply_len[1], 7 * XDR_UNIT);
	p = (__be32 *)t->reply[1];
	KUNIT_EXPECT_EQ(test, be32_to_cpu(p[0]), 0);
	p = (__be32 *)(t->reply[1] + t->reply_len[1]) - 4;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(p[0]), count);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(p[1]), stable);
	for (k = 0; k < count / PAGE_SIZE; k++)
		KUNIT_EXPECT_EQ(test, memcmp(t->wdata + offset + k * PAGE_SIZE,
					     page_address(t->wpages[k]),
					     PAGE_SIZE), 0);
}

/* A synchronous WRITE hit: the thread path's reply, counted once. */
static void rtcn_write_sync_hit(struct kunit *test, int stable)
{
	struct rtcn *t = test->priv;
	u32 count = 2 * PAGE_SIZE;
	unsigned long h0, a0, h1, a1, cnt = count;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];

	rtcn_wthread_ref(t, 0, count, stable);
	resp = rtcn_wprep(t, 1, true, count, stable);
	rtcn_counts(&h0, &a0);
	resp->status = nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0,
					   &t->payload, &cnt,
					   rtcn_iocb_flags(stable), resp->verf);
	resp->count = cnt;
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, resp->status, nfs_ok);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	KUNIT_EXPECT_EQ(test, t->flags & (IOCB_DIRECT | IOCB_NOWAIT | IOCB_DSYNC |
					  IOCB_SYNC),
			IOCB_DIRECT | IOCB_NOWAIT | rtcn_iocb_flags(stable));
	KUNIT_EXPECT_EQ(test, h1 - h0, 1);
	KUNIT_EXPECT_EQ(test, a1 - a0, 1);
	rtcn_expect_ref_back(t);
	KUNIT_ASSERT_TRUE(test, rtcn_encode_write(r, resp));
	rtcn_capture(t, 1);
	rtcn_wexpect_reply(t, 0, count, stable);
}

static void nfsd_rtc_write_sync_hit(struct kunit *test)
{
	rtcn_write_sync_hit(test, UNSTABLE);
}

/*
 * A stable WRITE whose write and sync finished before ->write_iter()
 * returned: served in place, the thread path's reply.
 */
static void nfsd_rtc_write_stable_sync_hit(struct kunit *test)
{
	struct rtcn *t = test->priv;

	rtcn_write_sync_hit(test, DATA_SYNC);
	t->mode = RTCN_SYNC;
	rtcn_write_sync_hit(test, FILE_SYNC);
}

/*
 * IOCB_LAZYTIME: both WRITE kiocb constructors set it unless the file
 * handle gathers writes (NFSv2 wgather); nfsd_rtc_write_file() builds no
 * kiocb for one (a miss).
 */
static void nfsd_rtc_write_lazytime(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct rtcn_res *resp;
	unsigned long cnt = PAGE_SIZE;
	int iocb_flags = 0;

	rtcn_wthread_ref(t, 0, PAGE_SIZE, DATA_SYNC);
	KUNIT_EXPECT_TRUE(test, t->flags & IOCB_LAZYTIME);
	t->flags = 0;
	rtcn_write_sync_hit(test, DATA_SYNC);
	KUNIT_EXPECT_TRUE(test, t->flags & IOCB_LAZYTIME);

	resp = rtcn_wprep(t, 0, false, cnt, UNSTABLE);
	resp->fh->fh_use_wgather = true;
	resp->status = nfsd_vfs_write(t->rq[0], resp->fh, &t->nf, 0,
				      &t->payload, &cnt, iocb_flags,
				      resp->verf);
	KUNIT_EXPECT_EQ(test, resp->status, nfs_ok);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	KUNIT_EXPECT_FALSE(test, t->flags & IOCB_LAZYTIME);

	cnt = PAGE_SIZE;
	resp = rtcn_wprep(t, 1, true, cnt, UNSTABLE);
	resp->fh->fh_use_wgather = true;
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    0, resp->verf);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, t->calls, 0);
	rtcn_expect_ref_back(t);
}

/* An async WRITE hit, finished by nfsd3_rtc_complete() on the work item. */
static void rtcn_write_async(struct kunit *test, int stable)
{
	struct rtcn *t = test->priv;
	u32 count = 2 * PAGE_SIZE;
	loff_t offset = PAGE_SIZE;
	unsigned long h0, a0, h1, a1, cnt = count;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;

	rtcn_wthread_ref(t, offset, count, stable);
	t->mode = RTCN_ASYNC;
	resp = rtcn_wprep(t, 1, true, count, stable);
	rtcn_counts(&h0, &a0);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), offset, &t->payload,
			    &cnt, rtcn_iocb_flags(stable), resp->verf);
	KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_ASSERT_PTR_EQ(test, t->pending, &c->kiocb);
	/* The client's stability rides on the one direct NOWAIT kiocb. */
	KUNIT_EXPECT_EQ(test, t->flags & (IOCB_DIRECT | IOCB_NOWAIT |
					  IOCB_DSYNC | IOCB_SYNC),
			IOCB_DIRECT | IOCB_NOWAIT | rtcn_iocb_flags(stable));
	KUNIT_EXPECT_EQ(test, refcount_read(&t->nf.nf_ref), 2);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);

	c->res = t->res;
	KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), 1);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_EQ(test, h1 - h0, 1);
	KUNIT_EXPECT_EQ(test, a1 - a0, 1);
	KUNIT_EXPECT_NULL(test, c->nf);
	rtcn_expect_ref_back(t);
	rtcn_capture(t, 1);
	rtcn_wexpect_reply(t, offset, count, stable);
}

static void nfsd_rtc_write_async_complete(struct kunit *test)
{
	rtcn_write_async(test, UNSTABLE);
}

/*
 * A stable WRITE on a sync export is served on the work item: the client's
 * IOCB_DSYNC (and IOCB_SYNC) ride on the one direct NOWAIT kiocb, the WRITE
 * parks until ki_complete (the file system's sync is done by then) and the
 * reply, committed as asked, is the thread path's.  No stable miss.
 */
static void nfsd_rtc_write_stable(struct kunit *test)
{
	struct rtcn *t = test->priv;

	rtcn_write_async(test, DATA_SYNC);
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &t->rq[1]->rq_flags));
}

static void nfsd_rtc_write_stable_file_sync(struct kunit *test)
{
	struct rtcn *t = test->priv;

	rtcn_write_async(test, FILE_SYNC);
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &t->rq[1]->rq_flags));
}

/* The thread path's WRITE3res for a WRITE that fails: its wire status. */
static __be32 rtcn_wthread_status(struct rtcn *t, loff_t offset, u32 count,
				  int stable)
{
	struct rtcn_res *resp;
	unsigned long cnt = count;
	int iocb_flags = rtcn_iocb_flags(stable);

	t->mode = RTCN_SYNC;
	resp = rtcn_wprep(t, 0, false, count, stable);
	resp->status = nfsd_vfs_write(t->rq[0], resp->fh, &t->nf, offset,
				      &t->payload, &cnt, iocb_flags,
				      resp->verf);
	resp->count = cnt;
	KUNIT_ASSERT_TRUE(t->test, rtcn_encode_write(t->rq[0], resp));
	rtcn_capture(t, 0);
	KUNIT_ASSERT_GE(t->test, t->reply_len[0], XDR_UNIT);
	return *(__be32 *)t->reply[0];
}

/*
 * Ordering, DATA_SYNC and FILE_SYNC: while the write is parked, before
 * ki_complete, submit has recorded no result, counted nothing and encoded
 * no reply byte; the OK reply exists only after the completion's result
 * (the whole write, its sync done) is recorded and the work item's
 * complete() ran.  ki_complete itself (record, svc_rtc_complete()) needs
 * a live connection: here its record step is done by hand, as elsewhere.
 */
static void nfsd_rtc_write_stable_order(struct kunit *test)
{
	static const int how[] = { DATA_SYNC, FILE_SYNC };
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;
	unsigned long h0, a0, h1, a1, cnt;
	struct rtcn_res *resp;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(how); i++) {
		t->mode = RTCN_ASYNC;
		cnt = PAGE_SIZE;
		resp = rtcn_wprep(t, 1, true, PAGE_SIZE, how[i]);
		c->res = LONG_MIN;
		rtcn_counts(&h0, &a0);
		nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload,
				    &cnt, rtcn_iocb_flags(how[i]), resp->verf);
		rtcn_counts(&h1, &a1);
		KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
		KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
		KUNIT_ASSERT_PTR_EQ(test, t->pending, &c->kiocb);
		KUNIT_EXPECT_NOT_NULL(test, c->kiocb.ki_complete);
		KUNIT_EXPECT_EQ(test, t->flags & (IOCB_DSYNC | IOCB_SYNC),
				rtcn_iocb_flags(how[i]));
		KUNIT_EXPECT_EQ(test, c->res, LONG_MIN);
		KUNIT_EXPECT_EQ(test, r->rq_res.len, 0);
		KUNIT_EXPECT_EQ(test, h1 - h0, 0);
		KUNIT_EXPECT_EQ(test, a1 - a0, 0);

		c->res = t->res;
		KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), 1);
		KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
		rtcn_capture(t, 1);
		KUNIT_ASSERT_GE(test, t->reply_len[1], XDR_UNIT);
		KUNIT_EXPECT_EQ(test, *(__be32 *)t->reply[1], nfs_ok);
		rtcn_expect_ref_back(t);
		t->mode = RTCN_SYNC;
	}
}

/*
 * A stable WRITE that fails with @err on the rtc path, at submit or as the
 * completion's result (@async), before any data (@sync_fail false) or in
 * the sync after the data was written (@sync_fail): never a reply from the
 * work item, so never NFS_OK; a counted nowait_err miss, and the thread
 * rerun replies @want.  The miss resets the verifier: after a failed sync
 * the rerun's own sync succeeds, so its NFS_OK carries the new verifier.
 */
static void rtcn_write_stable_err(struct kunit *test, int stable, int err,
				  __be32 want, bool async, bool sync_fail)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;
	unsigned long h0, a0, h1, a1, cnt = PAGE_SIZE;
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	__be32 v0[2], v1[2], *p;
	struct rtcn_res *resp;

	t->mode = async ? RTCN_ASYNC : RTCN_SYNC;
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, stable);
	nfsd_copy_write_verifier(v0, nn);
	if (sync_fail)
		t->sync_err = err;
	else
		t->werr = err;
	rtcn_counts(&h0, &a0);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    rtcn_iocb_flags(stable), resp->verf);
	if (async) {
		KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
		KUNIT_ASSERT_PTR_EQ(test, t->pending, &c->kiocb);
		KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
		KUNIT_EXPECT_EQ(test, r->rq_res.len, 0);
		KUNIT_EXPECT_EQ(test, t->res, err);
		c->res = t->res;
		KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), -EAGAIN);
	} else {
		KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	}
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_NOWAIT_ERR);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	KUNIT_EXPECT_EQ(test, t->flags & (IOCB_NOWAIT | IOCB_DSYNC | IOCB_SYNC),
			IOCB_NOWAIT | rtcn_iocb_flags(stable));
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);
	KUNIT_EXPECT_NULL(test, c->nf);
	KUNIT_EXPECT_EQ(test, r->rq_res.len, 0);
	if (sync_fail)
		KUNIT_EXPECT_EQ(test, memcmp(t->wdata,
					     page_address(t->wpages[0]),
					     PAGE_SIZE), 0);
	else
		KUNIT_EXPECT_NULL(test, memchr_inv(t->wdata, 0, RTCN_SIZE));
	rtcn_expect_ref_back(t);
	nfsd_copy_write_verifier(v1, nn);
	KUNIT_EXPECT_NE(test, memcmp(v0, v1, sizeof(v0)), 0);

	/* The rerun owns the status, on the wire. */
	KUNIT_EXPECT_EQ(test, rtcn_wthread_status(t, 0, PAGE_SIZE, stable),
			want);
	KUNIT_EXPECT_EQ(test, t->flags & (IOCB_DSYNC | IOCB_SYNC),
			rtcn_iocb_flags(stable));
	if (sync_fail) {
		/* OK under the new verifier, WRITE3resok's last field. */
		p = (__be32 *)(t->reply[0] + t->reply_len[0]) - 2;
		KUNIT_EXPECT_EQ(test, memcmp(p, v1, sizeof(v1)), 0);
	}
	t->werr = 0;
	t->sync_err = 0;
}

/*
 * The sync (generic_write_sync(), from the dio completion or before
 * ->write_iter() returned) fails with -EIO after consuming the writeback
 * error: the rerun's write and sync succeed, under a reset verifier.
 */
static void nfsd_rtc_write_stable_sync_err(struct kunit *test)
{
	rtcn_write_stable_err(test, DATA_SYNC, -EIO, nfs_ok, true, true);
	rtcn_write_stable_err(test, FILE_SYNC, -EIO, nfs_ok, true, true);
	rtcn_write_stable_err(test, DATA_SYNC, -EIO, nfs_ok, false, true);
	rtcn_write_stable_err(test, FILE_SYNC, -EIO, nfs_ok, false, true);
}

/* As above, the log force or cache flush failing: no writeback error. */
static void nfsd_rtc_write_stable_sync_err_nomap(struct kunit *test)
{
	struct rtcn *t = test->priv;

	t->sync_nomap = true;
	nfsd_rtc_write_stable_sync_err(test);
	t->sync_nomap = false;
}

/* -ENOSPC and -EIO from the NOWAIT submit of a stable WRITE. */
static void nfsd_rtc_write_stable_err_submit(struct kunit *test)
{
	rtcn_write_stable_err(test, DATA_SYNC, -ENOSPC, nfserr_nospc,
			      false, false);
	rtcn_write_stable_err(test, FILE_SYNC, -ENOSPC, nfserr_nospc,
			      false, false);
	rtcn_write_stable_err(test, DATA_SYNC, -EIO, nfserr_io, false,
			      false);
	rtcn_write_stable_err(test, FILE_SYNC, -EIO, nfserr_io, false,
			      false);
}

/* -ENOSPC and -EIO as the parked stable WRITE's completion result. */
static void nfsd_rtc_write_stable_err_complete(struct kunit *test)
{
	rtcn_write_stable_err(test, DATA_SYNC, -ENOSPC, nfserr_nospc,
			      true, false);
	rtcn_write_stable_err(test, FILE_SYNC, -ENOSPC, nfserr_nospc,
			      true, false);
	rtcn_write_stable_err(test, DATA_SYNC, -EIO, nfserr_io, true,
			      false);
	rtcn_write_stable_err(test, FILE_SYNC, -EIO, nfserr_io, true,
			      false);
}

/*
 * The whole write completed but a writeback error was recorded on the
 * mapping while it was parked: nfsd_rtc_write_end()'s
 * filemap_check_wb_err() makes the work item's own reply NFS3ERR_IO and
 * resets the verifier, DATA_SYNC and FILE_SYNC.
 */
static void nfsd_rtc_write_stable_wb_err(struct kunit *test)
{
	static const int how[] = { DATA_SYNC, FILE_SYNC };
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;
	struct rtcn_res *resp;
	__be32 v0[2], v1[2];
	unsigned long cnt;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(how); i++) {
		t->mode = RTCN_ASYNC;
		cnt = PAGE_SIZE;
		resp = rtcn_wprep(t, 1, true, PAGE_SIZE, how[i]);
		nfsd_copy_write_verifier(v0, nn);
		nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload,
				    &cnt, rtcn_iocb_flags(how[i]), resp->verf);
		KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
		KUNIT_EXPECT_EQ(test, r->rq_res.len, 0);
		mapping_set_error(t->file->f_mapping, -EIO);
		c->res = t->res;
		KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), 1);
		KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
		rtcn_capture(t, 1);
		KUNIT_ASSERT_GE(test, t->reply_len[1], XDR_UNIT);
		KUNIT_EXPECT_EQ(test, *(__be32 *)t->reply[1], nfserr_io);
		nfsd_copy_write_verifier(v1, nn);
		KUNIT_EXPECT_NE(test, memcmp(v0, v1, sizeof(v0)), 0);
		rtcn_expect_ref_back(t);
		/* Still pending; consume it, as a later sync would. */
		KUNIT_EXPECT_EQ(test, file_check_and_advance_wb_err(t->file),
				-EIO);
		t->mode = RTCN_SYNC;
	}
}

/*
 * A writeback error is pending when an UNSTABLE WRITE misses (-EAGAIN, no
 * sync): the miss resets the verifier, and the rerun, seeing the same
 * error, replies NFS3ERR_IO.
 */
static void nfsd_rtc_write_unstable_miss_wb_err(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	unsigned long cnt = PAGE_SIZE;
	struct rtcn_res *resp;
	__be32 v0[2], v1[2];

	t->mode = RTCN_EAGAIN;
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	nfsd_copy_write_verifier(v0, nn);
	mapping_set_error(t->file->f_mapping, -EIO);
	KUNIT_EXPECT_EQ(test, nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0,
				&t->payload, &cnt, 0, resp->verf), nfs_ok);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_EAGAIN_SUBMIT);
	rtcn_expect_ref_back(t);
	nfsd_copy_write_verifier(v1, nn);
	KUNIT_EXPECT_NE(test, memcmp(v0, v1, sizeof(v0)), 0);
	KUNIT_EXPECT_EQ(test, rtcn_wthread_status(t, 0, PAGE_SIZE,
						  UNSTABLE), nfserr_io);
	KUNIT_EXPECT_EQ(test, file_check_and_advance_wb_err(t->file), -EIO);
}

/* IOCB_NOWAIT write submit says -EAGAIN: a miss, nothing written or counted. */
static void nfsd_rtc_write_eagain_submit(struct kunit *test)
{
	struct rtcn *t = test->priv;
	unsigned long h0, a0, h1, a1, cnt = PAGE_SIZE;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;

	t->mode = RTCN_EAGAIN;
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	rtcn_counts(&h0, &a0);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    0, resp->verf);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_EAGAIN_SUBMIT);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	KUNIT_EXPECT_NULL(test, c->nf);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);
	KUNIT_EXPECT_NULL(test, memchr_inv(t->wdata, 0, RTCN_SIZE));
	rtcn_expect_ref_back(t);
	/* The thread rerun (no IOCB_NOWAIT) is the first write. */
	rtcn_wthread_ref(t, 0, PAGE_SIZE, UNSTABLE);
}

/* The async write completes -EAGAIN: abandoned, nothing encoded or counted. */
static void nfsd_rtc_write_eagain_complete(struct kunit *test)
{
	struct rtcn *t = test->priv;
	unsigned long h0, a0, h1, a1, cnt = PAGE_SIZE;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;

	t->mode = RTCN_ASYNC;
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	rtcn_counts(&h0, &a0);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    0, resp->verf);
	KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	c->res = -EAGAIN;
	KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), -EAGAIN);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);
	KUNIT_EXPECT_NULL(test, c->nf);
	KUNIT_EXPECT_EQ(test, r->rq_res.len, 0);
	rtcn_expect_ref_back(t);
}

/*
 * The allocation hint (nf_rtc_alloc): after an -EAGAIN a WRITE to a file
 * that still has holes goes to a thread without the NOWAIT try.  The
 * fixture inode's i_blocks is what generic_fillattr() reports as blocks.
 */
static void rtcn_set_blocks(struct rtcn *t, blkcnt_t sectors)
{
	file_inode(t->file)->i_blocks = sectors;
}

/* Hint set and holes: a counted allocating miss, no NOWAIT submit. */
static void nfsd_rtc_write_alloc_skip(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;
	unsigned long h0, a0, h1, a1, cnt = PAGE_SIZE;
	struct rtcn_res *resp;

	/* One sector short of the whole file pins both the `<` and the unit. */
	rtcn_set_blocks(t, DIV_ROUND_UP(round_up(RTCN_SIZE,
			i_blocksize(file_inode(t->file))), 512) - 1);
	t->nf.nf_rtc_alloc = true;
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	rtcn_counts(&h0, &a0);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    0, resp->verf);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_ALLOCATING);
	KUNIT_EXPECT_EQ(test, t->calls, 0);
	KUNIT_EXPECT_NULL(test, c->nf);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);
	KUNIT_EXPECT_TRUE(test, t->nf.nf_rtc_alloc);
	KUNIT_EXPECT_EQ(test, r->rq_res.len, 0);
	KUNIT_EXPECT_NULL(test, memchr_inv(resp->verf, 0, NFS3_WRITEVERFSIZE));
	KUNIT_EXPECT_NULL(test, memchr_inv(t->wdata, 0, RTCN_SIZE));
	rtcn_expect_ref_back(t);
	rtcn_wthread_ref(t, 0, PAGE_SIZE, UNSTABLE);
}

/* Hint set, blocks cover i_size, but the write extends it: still skipped. */
static void nfsd_rtc_write_alloc_extends(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	unsigned long h0, a0, h1, a1, cnt = 2 * PAGE_SIZE;
	struct rtcn_res *resp;

	rtcn_set_blocks(t, DIV_ROUND_UP(round_up(RTCN_SIZE,
			i_blocksize(file_inode(t->file))), 512));
	t->nf.nf_rtc_alloc = true;
	resp = rtcn_wprep(t, 1, true, 2 * PAGE_SIZE, UNSTABLE);
	rtcn_counts(&h0, &a0);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 2 * PAGE_SIZE,
			    &t->payload, &cnt, 0, resp->verf);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_ALLOCATING);
	KUNIT_EXPECT_EQ(test, t->calls, 0);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);
	KUNIT_EXPECT_TRUE(test, t->nf.nf_rtc_alloc);
	rtcn_expect_ref_back(t);
}

/* Hint set, blocks cover i_size, the write ends exactly at it: submitted. */
static void nfsd_rtc_write_alloc_ends_at_size(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct inode *inode = file_inode(t->file);
	u32 count = 2 * PAGE_SIZE;
	unsigned long h0, a0, h1, a1, cnt = count;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];

	/* A block-aligned i_size, so the write can end exactly at it. */
	i_size_write(inode, 3 * PAGE_SIZE);
	rtcn_set_blocks(t, DIV_ROUND_UP(3 * PAGE_SIZE, 512));
	t->nf.nf_rtc_alloc = true;
	rtcn_wthread_ref(t, PAGE_SIZE, count, UNSTABLE);
	resp = rtcn_wprep(t, 1, true, count, UNSTABLE);
	rtcn_counts(&h0, &a0);
	resp->status = nfsd_rtc_write_file(r, resp->fh, rtcn_get(t),
					   PAGE_SIZE, &t->payload, &cnt, 0,
					   resp->verf);
	resp->count = cnt;
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, resp->status, nfs_ok);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	KUNIT_EXPECT_EQ(test, h1 - h0, 1);
	KUNIT_EXPECT_FALSE(test, t->nf.nf_rtc_alloc);
	rtcn_expect_ref_back(t);
}

/* Hint set, no holes: the hint clears and the NOWAIT write is submitted. */
static void nfsd_rtc_write_alloc_clears(struct kunit *test)
{
	struct rtcn *t = test->priv;
	u32 count = 2 * PAGE_SIZE;
	unsigned long h0, a0, h1, a1, cnt = count;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];

	/* Sectors for the whole file, rounded up to the inode's block size. */
	rtcn_set_blocks(t, DIV_ROUND_UP(round_up(RTCN_SIZE,
			i_blocksize(file_inode(t->file))), 512));
	t->nf.nf_rtc_alloc = true;
	rtcn_wthread_ref(t, 0, count, UNSTABLE);
	resp = rtcn_wprep(t, 1, true, count, UNSTABLE);
	rtcn_counts(&h0, &a0);
	resp->status = nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0,
					   &t->payload, &cnt, 0, resp->verf);
	resp->count = cnt;
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, resp->status, nfs_ok);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	KUNIT_EXPECT_EQ(test, t->flags & (IOCB_DIRECT | IOCB_NOWAIT),
			IOCB_DIRECT | IOCB_NOWAIT);
	KUNIT_EXPECT_EQ(test, h1 - h0, 1);
	KUNIT_EXPECT_FALSE(test, t->nf.nf_rtc_alloc);
	rtcn_expect_ref_back(t);
}

/* Hint clear on a sparse file: no getattr test, the NOWAIT write goes. */
static void nfsd_rtc_write_alloc_unhinted(struct kunit *test)
{
	struct rtcn *t = test->priv;
	u32 count = 2 * PAGE_SIZE;
	unsigned long h0, a0, h1, a1, cnt = count;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];

	rtcn_set_blocks(t, 0);
	t->nf.nf_rtc_alloc = false;
	rtcn_wthread_ref(t, 0, count, UNSTABLE);
	resp = rtcn_wprep(t, 1, true, count, UNSTABLE);
	rtcn_counts(&h0, &a0);
	resp->status = nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0,
					   &t->payload, &cnt, 0, resp->verf);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	KUNIT_EXPECT_EQ(test, t->flags & (IOCB_DIRECT | IOCB_NOWAIT),
			IOCB_DIRECT | IOCB_NOWAIT);
	KUNIT_EXPECT_EQ(test, h1 - h0, 1);
	KUNIT_EXPECT_FALSE(test, t->nf.nf_rtc_alloc);
	rtcn_expect_ref_back(t);
}

/* -EAGAIN at submit or at completion sets the hint; a success leaves it. */
static void nfsd_rtc_write_alloc_learns(struct kunit *test)
{
	struct rtcn *t = test->priv;
	unsigned long cnt = PAGE_SIZE;
	struct rtcn_res *resp;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;

	rtcn_set_blocks(t, 0);
	/* Submit says -EAGAIN. */
	t->mode = RTCN_EAGAIN;
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    0, resp->verf);
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_EAGAIN_SUBMIT);
	KUNIT_EXPECT_TRUE(test, t->nf.nf_rtc_alloc);
	rtcn_expect_ref_back(t);

	/* The async write completes -EAGAIN. */
	t->nf.nf_rtc_alloc = false;
	t->mode = RTCN_ASYNC;
	cnt = PAGE_SIZE;
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    0, resp->verf);
	KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, t->nf.nf_rtc_alloc);
	c->res = -EAGAIN;
	KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), -EAGAIN);
	KUNIT_EXPECT_TRUE(test, t->nf.nf_rtc_alloc);
	rtcn_expect_ref_back(t);

	/* A non-EAGAIN error completion leaves a clear hint clear. */
	t->nf.nf_rtc_alloc = false;
	cnt = PAGE_SIZE;
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    0, resp->verf);
	KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	c->res = -EIO;
	KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), -EAGAIN);
	KUNIT_EXPECT_FALSE(test, t->nf.nf_rtc_alloc);
	rtcn_expect_ref_back(t);

	/* A successful completion leaves a clear hint clear. */
	t->nf.nf_rtc_alloc = false;
	cnt = PAGE_SIZE;
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    0, resp->verf);
	KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	c->res = PAGE_SIZE;
	KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), 1);
	KUNIT_EXPECT_FALSE(test, t->nf.nf_rtc_alloc);
	rtcn_expect_ref_back(t);
}

/* A DRC call header: what nfsd_cache_lookup() checksums and keys on. */
static void rtcn_drc_call(struct rtcn *t, struct svc_rqst *r, u32 xid,
			  bool try)
{
	struct sockaddr_in *sin = (struct sockaddr_in *)&r->rq_addr;

	rtcn_wprep(t, 1, try, PAGE_SIZE, UNSTABLE);
	r->rq_xid = cpu_to_be32(xid);
	r->rq_prot = IPPROTO_TCP;
	memset(&r->rq_addr, 0, sizeof(r->rq_addr));
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sin->sin_port = htons(700);
	r->rq_addrlen = sizeof(*sin);
}

/* A short encoded reply for nfsd_cache_update(): returns its statp. */
static __be32 *rtcn_drc_reply(struct svc_rqst *r)
{
	struct kvec *resv = &r->rq_res.head[0];
	__be32 *p = resv->iov_base;

	p[0] = 0;
	p[1] = cpu_to_be32(1);
	p[2] = cpu_to_be32(2);
	p[3] = cpu_to_be32(3);
	resv->iov_len = 4 * XDR_UNIT;
	return p;
}

/*
 * DRC init and shutdown under nn->nfsd_mutex, as nfsd's own start and stop
 * run them: reply_cache_stats reads the entry count under that mutex.
 */
static int rtcn_drc_init(struct nfsd_net *nn)
{
	int ret;

	mutex_lock(&nn->nfsd_mutex);
	ret = nfsd_reply_cache_init(nn);
	mutex_unlock(&nn->nfsd_mutex);
	return ret;
}

static void rtcn_drc_cleanup(void *ctx)
{
	struct nfsd_net *nn = ctx;

	nfsd_cache_kunit_no_mem = 0;
	mutex_lock(&nn->nfsd_mutex);
	nfsd_reply_cache_shutdown(nn);
	nn->drc_hashtbl = NULL;
	mutex_unlock(&nn->nfsd_mutex);
}

/*
 * At its entry limit the DRC holds at most two entries per bucket, so a
 * lookup walks an rb-tree of about two nodes (TARGET_BUCKET_SIZE).
 */
static void nfsd_rtc_drc_hash_size(struct kunit *test)
{
	struct nfsd_net *nn = nfsd_cache_kunit_nn(&init_net);

	if (nn->drc_hashtbl)
		kunit_skip(test, "init_net DRC already in use");
	KUNIT_ASSERT_EQ(test, rtcn_drc_init(nn), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcn_drc_cleanup,
							nn), 0);
	kunit_info(test, "max entries %u, buckets %u\n", nn->max_drc_entries,
		   nn->drc_hashsize);
	KUNIT_EXPECT_EQ(test, nn->drc_hashsize, 1U << nn->maskbits);
	KUNIT_EXPECT_LE(test, nn->drc_hashsize, nn->max_drc_entries);
	KUNIT_EXPECT_LE(test, nn->max_drc_entries / 2, nn->drc_hashsize);
}

/* The next xid after @xid whose DRC bucket is @xid's. */
static u32 rtcn_drc_same_bucket(struct nfsd_net *nn, u32 xid)
{
	u32 want = hash_32((__force u32)cpu_to_be32(xid), nn->maskbits);
	u32 x = xid + 1;

	while (hash_32((__force u32)cpu_to_be32(x), nn->maskbits) != want)
		x++;
	return x;
}

/* The next xid after @xid whose DRC bucket is not @other's. */
static u32 rtcn_drc_other_bucket(struct nfsd_net *nn, u32 xid, u32 other)
{
	u32 avoid = hash_32((__force u32)cpu_to_be32(other), nn->maskbits);
	u32 x = xid + 1;

	while (hash_32((__force u32)cpu_to_be32(x), nn->maskbits) == avoid)
		x++;
	return x;
}

/*
 * DRC, with real nfsd_cache_lookup() entries on init_net: an abandoned
 * WRITE keeps its RC_INPROG entry for the thread rerun, a retransmission
 * meanwhile is dropped, pruning skips the kept entry while it is handed
 * off and the next call takes the entry it pruned, the rerun's
 * nfsd_cache_update() caches the reply exactly once, in the entry, and
 * a hand-off no thread runs (svc_rtc_handoff_drain()) frees it exactly
 * once.  GFP_NOWAIT failures on the work item: no entry, with none to
 * take in the bucket, is a counted no_mem miss before the call runs; a
 * WRITE needs no reply buffer, so failing one does not stop it, and its
 * reply is cached in the entry.
 * A cleanup action clears the injection hook and tears the DRC down
 * even if the case aborts.
 *
 * The rerun's use of the kept entry inside nfsd_dispatch() (rp taken from
 * drc_rp, no second lookup) is not driven here: that needs a fully
 * decoded NFSv3 WRITE call in rq_arg.  The rerun is modelled by the
 * nfsd_cache_update() that nfsd_dispatch() then makes on that entry.
 */
static void nfsd_rtc_write_drc(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;
	struct nfsd_thread_local_info *ntli = r->rq_private;
	struct nfsd_net *nn = nfsd_cache_kunit_nn(&init_net);
	struct nfsd_cacherep *a = NULL, *b = NULL, *cc = NULL, *d = NULL;
	struct nfsd_cacherep *rp;
	u8 *arg;
	u32 xa = 0x5000, xb, xc;
	int n;

	if (nn->drc_hashtbl)
		kunit_skip(test, "init_net DRC already in use");
	arg = kunit_kzalloc(test, 64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, arg);
	memset(arg, 0x5a, 64);
	r->rq_arg.head[0].iov_base = arg;
	r->rq_arg.head[0].iov_len = 64;
	r->rq_arg.page_len = 0;
	r->rq_arg.tail[0].iov_len = 0;
	r->rq_arg.len = 64;
	KUNIT_ASSERT_EQ(test, rtcn_drc_init(nn), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcn_drc_cleanup,
							nn), 0);
	nn->max_drc_entries = 0;	/* every entry past its turn prunes */
	nn->drc_count_batch = 1;	/* ...as the exact count says */
	ntli->ntli_cachetype = RC_REPLBUFF;

	/* The rtc attempt (RQ_RTC_TRY) inserts A in progress. */
	rtcn_drc_call(t, r, xa, true);
	KUNIT_EXPECT_EQ(test, nfsd_cache_lookup(r, 0, 64, &a), RC_DOIT);
	KUNIT_ASSERT_NOT_NULL(test, a);
	KUNIT_EXPECT_EQ(test, a->c_state, RC_INPROG);
	KUNIT_EXPECT_NULL(test, a->c_prebuf);	/* a WRITE's reply fits */
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&nn->num_drc_entries), 1);
	/* The NOWAIT write misses at completion: A is kept for the rerun. */
	c->rp = a;
	KUNIT_EXPECT_EQ(test, nfsd_rtc_dispatch_finish(r, true), 0);
	KUNIT_EXPECT_PTR_EQ(test, c->drc_rp, a);
	KUNIT_EXPECT_NULL(test, c->rp);
	KUNIT_EXPECT_EQ(test, r->rq_res.len, 0);
	set_bit(RQ_RTC_MISS, &r->rq_flags);
	nfsd3_rtc_ops.rqst_done(r);	/* a MISS hands off: A stays */
	KUNIT_EXPECT_PTR_EQ(test, c->drc_rp, a);

	/* A retransmission while A is handed off is dropped, as for a thread. */
	rtcn_drc_call(t, r, xa, false);
	rp = NULL;
	KUNIT_EXPECT_EQ(test, nfsd_cache_lookup(r, 0, 64, &rp), RC_DROPIT);
	KUNIT_EXPECT_NULL(test, rp);

	/* B, same bucket, done; C's lookup prunes B but skips in-progress A. */
	xb = rtcn_drc_same_bucket(nn, xa);
	xc = rtcn_drc_same_bucket(nn, xb);
	rtcn_drc_call(t, r, xb, false);
	KUNIT_EXPECT_EQ(test, nfsd_cache_lookup(r, 0, 64, &b), RC_DOIT);
	KUNIT_ASSERT_NOT_NULL(test, b);
	nfsd_cache_update(r, b, RC_REPLBUFF, rtcn_drc_reply(r));
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&nn->num_drc_entries), 2);
	rtcn_drc_call(t, r, xc, false);
	KUNIT_EXPECT_EQ(test, nfsd_cache_lookup(r, 0, 64, &cc), RC_DOIT);
	KUNIT_ASSERT_NOT_NULL(test, cc);
	KUNIT_EXPECT_PTR_EQ(test, cc, b);	/* C took B's entry */
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&nn->num_drc_entries), 2);
	KUNIT_EXPECT_EQ(test, a->c_state, RC_INPROG);
	rtcn_drc_call(t, r, xa, false);
	rp = NULL;
	KUNIT_EXPECT_EQ(test, nfsd_cache_lookup(r, 0, 64, &rp), RC_DROPIT);

	/* The thread rerun answers on A: one cached reply, then replayed. */
	rtcn_drc_call(t, r, xa, false);
	rp = c->drc_rp;
	c->drc_rp = NULL;
	nfsd_cache_update(r, rp, RC_REPLBUFF, rtcn_drc_reply(r));
	KUNIT_EXPECT_EQ(test, a->c_state, RC_DONE);
	KUNIT_EXPECT_EQ(test, a->c_type, RC_REPLBUFF);
	KUNIT_EXPECT_NULL(test, a->c_prebuf);
	KUNIT_EXPECT_PTR_EQ(test, a->c_replvec.iov_base, (void *)a->c_inline);
	rtcn_drc_call(t, r, xa, false);
	rp = NULL;
	KUNIT_EXPECT_EQ(test, nfsd_cache_lookup(r, 0, 64, &rp), RC_REPLY);
	nfsd_cache_update(r, cc, RC_NOCACHE, NULL);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&nn->num_drc_entries), 1);

	/* A hand-off no thread runs: the drain's rqst_done frees D once. */
	rtcn_drc_call(t, r, xc + 1, true);
	KUNIT_EXPECT_EQ(test, nfsd_cache_lookup(r, 0, 64, &d), RC_DOIT);
	KUNIT_ASSERT_NOT_NULL(test, d);
	/* (D's insert may prune done A if they share a bucket.) */
	n = percpu_counter_sum(&nn->num_drc_entries);
	c->rp = d;
	KUNIT_EXPECT_EQ(test, nfsd_rtc_dispatch_finish(r, true), 0);
	KUNIT_EXPECT_PTR_EQ(test, c->drc_rp, d);
	clear_bit(RQ_RTC_MISS, &r->rq_flags);	/* svc_rtc_handoff_drain() */
	nfsd3_rtc_ops.rqst_done(r);
	KUNIT_EXPECT_NULL(test, c->drc_rp);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&nn->num_drc_entries), n - 1);
	nfsd3_rtc_ops.rqst_done(r);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&nn->num_drc_entries), n - 1);
	n--;

	/*
	 * No entry under GFP_NOWAIT: a counted miss, nothing inserted.  Only
	 * A can be left in the cache, so a bucket not A's has none to take.
	 */
	xb = rtcn_drc_other_bucket(nn, xc + 1, xa);
	nfsd_cache_kunit_no_mem = NFSD_CACHE_KUNIT_NO_ENTRY;
	rtcn_drc_call(t, r, xb, true);
	rp = NULL;
	KUNIT_EXPECT_EQ(test, nfsd_cache_lookup(r, 0, 64, &rp), RC_DROPIT);
	nfsd_cache_kunit_no_mem = 0;
	KUNIT_EXPECT_NULL(test, rp);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_NO_MEM);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&nn->num_drc_entries), n);

	/*
	 * A failed reply buffer under GFP_NOWAIT at lookup does not stop an
	 * rtc WRITE: its reply fits in the entry, so it asks for none.  The
	 * reply is cached there and a retransmission replays it.
	 */
	xb = rtcn_drc_other_bucket(nn, xb, xa);
	nfsd_cache_kunit_no_mem = NFSD_CACHE_KUNIT_NO_REPLY;
	clear_bit(RQ_RTC_MISS, &r->rq_flags);
	rtcn_drc_call(t, r, xb, true);
	rp = NULL;
	KUNIT_EXPECT_EQ(test, nfsd_cache_lookup(r, 0, 64, &rp), RC_DOIT);
	nfsd_cache_kunit_no_mem = 0;
	KUNIT_ASSERT_NOT_NULL(test, rp);
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_NULL(test, rp->c_prebuf);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&nn->num_drc_entries), n + 1);
	nfsd_cache_update(r, rp, RC_REPLBUFF, rtcn_drc_reply(r));
	KUNIT_EXPECT_EQ(test, rp->c_state, RC_DONE);
	KUNIT_EXPECT_EQ(test, rp->c_type, RC_REPLBUFF);
	KUNIT_EXPECT_PTR_EQ(test, rp->c_replvec.iov_base, (void *)rp->c_inline);
	rtcn_drc_call(t, r, xb, false);
	rp = NULL;
	KUNIT_EXPECT_EQ(test, nfsd_cache_lookup(r, 0, 64, &rp), RC_REPLY);


	ntli->ntli_cachetype = RC_NOCACHE;
	r->rq_arg.head[0].iov_base = NULL;
	r->rq_arg.head[0].iov_len = 0;
	r->rq_arg.len = 0;
	clear_bit(RQ_RTC_TRY, &r->rq_flags);
}

/*
 * The DRC entry count is per CPU, so no insert or unlink writes a line every
 * CPU shares.  Each CPU folds into the shared count every drc_count_batch
 * calls; init sizes the batch so the prune's soft-cap read is within
 * max_drc_entries / 16.  With the batch at 1 the read and the exact sum
 * both follow every insert and unlink.
 */
static void nfsd_rtc_drc_count(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_thread_local_info *ntli = r->rq_private;
	struct nfsd_net *nn = nfsd_cache_kunit_nn(&init_net);
	struct nfsd_cacherep **rp;
	unsigned int i, n;
	u8 *arg;

	if (nn->drc_hashtbl)
		kunit_skip(test, "init_net DRC already in use");
	arg = kunit_kzalloc(test, 64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, arg);
	memset(arg, 0x5a, 64);
	r->rq_arg.head[0].iov_base = arg;
	r->rq_arg.head[0].iov_len = 64;
	r->rq_arg.page_len = 0;
	r->rq_arg.tail[0].iov_len = 0;
	r->rq_arg.len = 64;
	KUNIT_ASSERT_EQ(test, rtcn_drc_init(nn), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcn_drc_cleanup,
							nn), 0);

	KUNIT_EXPECT_GE(test, nn->drc_count_batch, 1);
	if (nn->max_drc_entries >= 16 * nr_cpu_ids)
		KUNIT_EXPECT_LE(test, (u64)nn->drc_count_batch * 16 * nr_cpu_ids,
				(u64)nn->max_drc_entries);
	/*
	 * Batch 1: every add folds, so the read is exact on any number of
	 * CPUs; a count that never folds (percpu_counter_add_local()) reads 0
	 * and fails the read checks below.
	 */
	nn->drc_count_batch = 1;
	n = min(64U, nn->max_drc_entries / 2);
	KUNIT_ASSERT_GT(test, n, 1U);
	rp = kunit_kcalloc(test, n, sizeof(*rp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rp);
	ntli->ntli_cachetype = RC_REPLBUFF;

	/* n in-progress entries, under the cap: none pruned. */
	for (i = 0; i < n; i++) {
		rtcn_drc_call(t, r, 0x7000 + i, false);
		KUNIT_EXPECT_EQ(test, nfsd_cache_lookup(r, 0, 64, &rp[i]),
				RC_DOIT);
		KUNIT_ASSERT_NOT_NULL(test, rp[i]);
	}
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&nn->num_drc_entries), n);
	KUNIT_EXPECT_EQ(test, percpu_counter_read(&nn->num_drc_entries), n);

	/* Uncached replies unlink their entries, each counted once. */
	for (i = 0; i < n / 2; i++)
		nfsd_cache_update(r, rp[i], RC_NOCACHE, NULL);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&nn->num_drc_entries),
			n - n / 2);
	KUNIT_EXPECT_EQ(test, percpu_counter_read(&nn->num_drc_entries),
			n - n / 2);

	/*
	 * Complete the rest, as dispatch does before shutdown: an in-progress
	 * entry is only in the rbtree, and shutdown frees only the LRU.
	 */
	for (i = n / 2; i < n; i++)
		nfsd_cache_update(r, rp[i], RC_NOCACHE, NULL);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&nn->num_drc_entries), 0);
	KUNIT_EXPECT_EQ(test, percpu_counter_read(&nn->num_drc_entries), 0);

	ntli->ntli_cachetype = RC_NOCACHE;
	r->rq_arg.head[0].iov_base = NULL;
	r->rq_arg.head[0].iov_len = 0;
	r->rq_arg.len = 0;
	clear_bit(RQ_RTC_TRY, &r->rq_flags);
}

/* What nfsd_vfs_write() would do differently is a miss, nothing written. */
static void nfsd_rtc_write_unaligned(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	unsigned int i;

	for (i = 0; i < 4; i++) {
		unsigned long cnt = i == 1 ? RTCN_ALIGN - 1 : PAGE_SIZE;
		loff_t offset = i == 0 ? 100 : 0;
		struct rtcn_res *resp;

		if (i == 2)
			t->file->f_mode &= ~FMODE_NOWAIT;
		resp = rtcn_wprep(t, 1, true, cnt, UNSTABLE);
		if (i == 3)
			resp->fh->fh_use_wgather = true;
		nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), offset,
				    &t->payload, &cnt, 0, resp->verf);
		KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
		KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
		KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, i == 3 ?
				SVC_RTC_FB_WRITE_MODE : SVC_RTC_FB_UNALIGNED);
		KUNIT_EXPECT_EQ(test, t->calls, 0);
		rtcn_expect_ref_back(t);
	}
	t->file->f_mode |= FMODE_NOWAIT;
	/* io_cache_write not direct: nfsd_rtc_write() declines before lookup. */
	nfsd_io_cache_write = NFSD_IO_BUFFERED;
	{
		unsigned long cnt = PAGE_SIZE;

		rtcn_wprep(t, 1, true, cnt, UNSTABLE);
		nfsd_rtc_write(r, &t->fh, 0, &t->payload, &cnt, 0, NULL);
		KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_WRITE_MODE);
	}
	nfsd_io_cache_write = NFSD_IO_DIRECT;
}

/*
 * A 4K WRITE as the receive hands it to the fast path, on a PRP store
 * (dio_mem_align 4, a page-sized segment boundary), at file offset 0.
 * The copy lays the body out at its own offsets in page-tiled pages, so
 * the payload starts at its 4-aligned body offset (after the v3 WRITE
 * header, or after a v4.2 SEQUENCE, PUTFH and WRITE) and its one joint
 * is a page end and a page start: one direct segment, a hit.  The loan
 * of an ENA receive (4K pages: TCP payload at page offset 130 of the
 * first frag, later frags at offset 64 ending at 64 + 3712) starts the
 * payload at a 2 mod 4 offset with a mid-page joint: a miss, the
 * SVC_RTC_FB_UNALIGNED the receive gate (svc_tcp_rx_loan_tiles()) now
 * keeps from happening by copying that record.  A loan the gate keeps,
 * laid out as the copy would be, hits like the copy.
 */
#define RTCN_ENA_BODY	(130 + XDR_UNIT)	/* body at the first frag */
#define RTCN_ENA_END	(64 + 3712)		/* every frag's end */
#define RTCN_V3_HDR	(32 * XDR_UNIT)		/* payload's body offset */
#define RTCN_V42_HDR	(59 * XDR_UNIT)

static const struct rtcn_layout {
	const char	*name;
	bool		loan;		/* bvecs as loaned, else the copy's pages */
	unsigned int	base;		/* the copy's page_base */
	struct {
		unsigned int off, len;
	}		bv[2];
	bool		hit;
} rtcn_layouts[] = {
	{ "v3 copy", false, RTCN_V3_HDR, {}, true },
	{ "v4.2 copy", false, RTCN_V42_HDR, {}, true },
	{ "v3 ENA loan", true, 0,
	  { { RTCN_ENA_BODY + RTCN_V3_HDR,
	      RTCN_ENA_END - RTCN_ENA_BODY - RTCN_V3_HDR },
	    { 64, SZ_4K - (RTCN_ENA_END - RTCN_ENA_BODY - RTCN_V3_HDR) } },
	  false },
	{ "v4.2 ENA loan", true, 0,
	  { { RTCN_ENA_BODY + RTCN_V42_HDR,
	      RTCN_ENA_END - RTCN_ENA_BODY - RTCN_V42_HDR },
	    { 64, SZ_4K - (RTCN_ENA_END - RTCN_ENA_BODY - RTCN_V42_HDR) } },
	  false },
	{ "page-tiled loan", true, 0,
	  { { RTCN_V3_HDR, SZ_4K - RTCN_V3_HDR }, { 0, RTCN_V3_HDR } },
	  true },
};

static void nfsd_rtc_write_receive_layout(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct bio_vec bv[2];
	unsigned int i;

	if (PAGE_SIZE != SZ_4K)
		kunit_skip(test, "models a 4K-page receive");
	t->nf.nf_dio_mem_align = XDR_UNIT;
	t->nf.nf_dio_seg_boundary = nfs_dio_seg_boundary(true, PAGE_SIZE);
	for (i = 0; i < ARRAY_SIZE(rtcn_layouts); i++) {
		const struct rtcn_layout *l = &rtcn_layouts[i];
		unsigned long cnt = SZ_4K;
		struct rtcn_res *resp;

		kunit_info(test, "%s", l->name);
		t->calls = 0;
		resp = rtcn_wprep(t, 1, true, cnt, UNSTABLE);
		if (l->loan) {
			bvec_set_page(&bv[0], t->wpages[0], l->bv[0].len,
				      l->bv[0].off);
			bvec_set_page(&bv[1], t->wpages[1], l->bv[1].len,
				      l->bv[1].off);
			t->payload.page_mode = XDRBUF_PAGE_BVECS;
			t->payload.bvec = bv;
			t->payload.bvec_count = ARRAY_SIZE(bv);
		} else {
			t->payload.page_base = l->base;
		}
		resp->status = nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0,
						   &t->payload, &cnt, 0,
						   resp->verf);
		KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
		if (l->hit) {
			KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS,
							  &r->rq_flags));
			KUNIT_EXPECT_EQ(test, resp->status, nfs_ok);
			KUNIT_EXPECT_EQ(test, cnt, (unsigned long)SZ_4K);
			KUNIT_EXPECT_EQ(test, t->calls, 1);
			KUNIT_EXPECT_EQ(test, t->flags & (IOCB_DIRECT |
							  IOCB_NOWAIT),
					IOCB_DIRECT | IOCB_NOWAIT);
		} else {
			KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS,
							 &r->rq_flags));
			KUNIT_EXPECT_EQ(test, r->rq_rtc_reason,
					SVC_RTC_FB_UNALIGNED);
			KUNIT_EXPECT_EQ(test, t->calls, 0);
		}
		rtcn_expect_ref_back(t);
	}
}

/*
 * Any error of the NOWAIT read, at submit or completion, is a counted
 * miss; -EOPNOTSUPP (a !bdev_nowait() stack) and -EIO stand for the
 * errors that exist only because of IOCB_NOWAIT.  The rerun owns them.
 */
static void nfsd_rtc_read_nowait_errors(struct kunit *test)
{
	static const int errs[] = { -EOPNOTSUPP, -EIO };
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;
	unsigned long h0, a0, h1, a1;
	struct rtcn_res *resp;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(errs); i++) {
		t->mode = RTCN_SYNC;
		t->nowait_err = errs[i];
		resp = rtcn_prep(t, 1, true, PAGE_SIZE);
		rtcn_counts(&h0, &a0);
		nfsd_rtc_read_file(r, resp->fh, rtcn_get(t), 0, &resp->count,
				   &resp->eof);
		rtcn_counts(&h1, &a1);
		KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
		KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
		KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_NOWAIT_ERR);
		KUNIT_EXPECT_EQ(test, t->calls, 1);
		KUNIT_EXPECT_NULL(test, c->nf);
		KUNIT_EXPECT_EQ(test, h1 - h0, 0);
		KUNIT_EXPECT_EQ(test, a1 - a0, 0);
		KUNIT_EXPECT_EQ(test, r->rq_res.len, 0);
		rtcn_expect_ref_back(t);
		/* The thread rerun (no IOCB_NOWAIT) serves the same READ. */
		rtcn_thread_ref(t, 0, PAGE_SIZE);

		t->nowait_err = 0;
		t->mode = RTCN_ASYNC;
		resp = rtcn_prep(t, 1, true, PAGE_SIZE);
		rtcn_counts(&h0, &a0);
		nfsd_rtc_read_file(r, resp->fh, rtcn_get(t), 0, &resp->count,
				   &resp->eof);
		KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
		c->res = errs[i];
		KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), -EAGAIN);
		rtcn_counts(&h1, &a1);
		KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
		KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_NOWAIT_ERR);
		KUNIT_EXPECT_EQ(test, h1 - h0, 0);
		KUNIT_EXPECT_EQ(test, a1 - a0, 0);
		KUNIT_EXPECT_NULL(test, c->nf);
		KUNIT_EXPECT_EQ(test, r->rq_res.len, 0);
		rtcn_expect_ref_back(t);
	}
	t->mode = RTCN_SYNC;
}

/* The thread path's WRITE3res for (0, PAGE_SIZE, UNSTABLE), kept. */
static u8 *rtcn_wbaseline(struct rtcn *t, unsigned int *len)
{
	u8 *base;

	rtcn_wthread_ref(t, 0, PAGE_SIZE, UNSTABLE);
	base = kunit_kmalloc(t->test, t->reply_len[0], GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(t->test, base);
	memcpy(base, t->reply[0], t->reply_len[0]);
	*len = t->reply_len[0];
	return base;
}

/* The thread rerun's reply is the baseline's: no verifier reset. */
static void rtcn_wexpect_rerun(struct rtcn *t, const u8 *base,
			       unsigned int len)
{
	rtcn_wthread_ref(t, 0, PAGE_SIZE, UNSTABLE);
	KUNIT_ASSERT_EQ(t->test, t->reply_len[0], len);
	KUNIT_EXPECT_EQ(t->test, memcmp(t->reply[0], base, len), 0);
}

/*
 * The NOWAIT write submit fails in a way that is not -EAGAIN, or writes
 * short: a counted nowait_err miss with no reply, no count, no verifier
 * reset; the rerun's reply is the thread path's.
 */
static void nfsd_rtc_write_nowait_err_submit(struct kunit *test)
{
	static const int errs[] = { -EOPNOTSUPP, -EINVAL, -EIO, 0 };
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;
	unsigned long h0, a0, h1, a1, cnt;
	struct rtcn_res *resp;
	unsigned int i, len;
	u8 *base = rtcn_wbaseline(t, &len);

	for (i = 0; i < ARRAY_SIZE(errs); i++) {
		t->nowait_err = errs[i];
		t->nowait_short = errs[i] ? 0 : PAGE_SIZE / 2;
		cnt = PAGE_SIZE;
		resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
		rtcn_counts(&h0, &a0);
		KUNIT_EXPECT_EQ(test, nfsd_rtc_write_file(r, resp->fh,
				rtcn_get(t), 0, &t->payload, &cnt, 0,
				resp->verf), nfs_ok);
		rtcn_counts(&h1, &a1);
		KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
		KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
		KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_NOWAIT_ERR);
		KUNIT_EXPECT_EQ(test, t->calls, 1);
		KUNIT_EXPECT_NULL(test, c->nf);
		KUNIT_EXPECT_EQ(test, h1 - h0, 0);
		KUNIT_EXPECT_EQ(test, a1 - a0, 0);
		KUNIT_EXPECT_EQ(test, r->rq_res.len, 0);
		KUNIT_EXPECT_NULL(test, memchr_inv(t->wdata + t->nowait_short,
						   0, RTCN_SIZE - t->nowait_short));
		rtcn_expect_ref_back(t);
		t->nowait_err = 0;
		t->nowait_short = 0;
		rtcn_wexpect_rerun(t, base, len);
	}
}

/* As above, the async write completing so: abandoned, nothing encoded. */
static void nfsd_rtc_write_nowait_err_complete(struct kunit *test)
{
	static const long res[] = { -EOPNOTSUPP, -EINVAL, -EIO, PAGE_SIZE - 1 };
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;
	unsigned long h0, a0, h1, a1, cnt;
	struct rtcn_res *resp;
	unsigned int i, len;
	u8 *base = rtcn_wbaseline(t, &len);

	for (i = 0; i < ARRAY_SIZE(res); i++) {
		t->mode = RTCN_ASYNC;
		cnt = PAGE_SIZE;
		resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
		rtcn_counts(&h0, &a0);
		nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload,
				    &cnt, 0, resp->verf);
		KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
		c->res = res[i];
		KUNIT_EXPECT_EQ(test, nfsd3_rtc_ops.complete(r), -EAGAIN);
		rtcn_counts(&h1, &a1);
		KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
		KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_NOWAIT_ERR);
		KUNIT_EXPECT_EQ(test, h1 - h0, 0);
		KUNIT_EXPECT_EQ(test, a1 - a0, 0);
		KUNIT_EXPECT_NULL(test, c->nf);
		KUNIT_EXPECT_EQ(test, r->rq_res.len, 0);
		rtcn_expect_ref_back(t);
		t->mode = RTCN_SYNC;
		rtcn_wexpect_rerun(t, base, len);
	}
}

/* A fresh superblock, as before any direct I/O: no DIO completion wq. */
static void rtcn_drop_dio_wq(struct rtcn *t)
{
	struct super_block *sb = t->mnt->mnt_sb;

	destroy_workqueue(sb->s_dio_done_wq);
	sb->s_dio_done_wq = NULL;
}

/*
 * No DIO completion workqueue: an async IOCB_NOWAIT read would only say
 * -EAGAIN, so the fast path misses before submitting, and the thread
 * rerun's direct read creates the workqueue for the next call.
 */
static void nfsd_rtc_read_no_dio_wq(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;
	unsigned long h0, a0, h1, a1;
	struct rtcn_res *resp;

	rtcn_drop_dio_wq(t);
	resp = rtcn_prep(t, 1, true, PAGE_SIZE);
	rtcn_counts(&h0, &a0);
	nfsd_rtc_read_file(r, resp->fh, rtcn_get(t), 0, &resp->count,
			   &resp->eof);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_NO_DIO_WQ);
	KUNIT_EXPECT_EQ(test, t->calls, 0);
	KUNIT_EXPECT_NULL(test, c->nf);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);
	rtcn_expect_ref_back(t);
	rtcn_thread_ref(t, 0, PAGE_SIZE);
	KUNIT_EXPECT_NOT_NULL(test, t->mnt->mnt_sb->s_dio_done_wq);
}

/* The WRITE twin of nfsd_rtc_read_no_dio_wq(). */
static void nfsd_rtc_write_no_dio_wq(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;
	unsigned long h0, a0, h1, a1, cnt = PAGE_SIZE;
	struct rtcn_res *resp;

	rtcn_drop_dio_wq(t);
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	rtcn_counts(&h0, &a0);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    0, resp->verf);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_NO_DIO_WQ);
	KUNIT_EXPECT_EQ(test, t->calls, 0);
	KUNIT_EXPECT_NULL(test, c->nf);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);
	KUNIT_EXPECT_NULL(test, memchr_inv(t->wdata, 0, RTCN_SIZE));
	rtcn_expect_ref_back(t);
	rtcn_wthread_ref(t, 0, PAGE_SIZE, UNSTABLE);
	KUNIT_EXPECT_NOT_NULL(test, t->mnt->mnt_sb->s_dio_done_wq);
}

/*
 * A frozen superblock: sb_start_write_trylock() fails on the work item,
 * a counted sb_frozen miss before ->write_iter (no sleep in
 * sb_start_write() on the connection's work item).
 */
static void nfsd_rtc_write_frozen(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct super_block *sb = file_inode(t->file)->i_sb;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *c = r->rq_rtc_priv;
	unsigned long h0, a0, h1, a1, cnt = PAGE_SIZE;
	struct rtcn_res *resp;

	KUNIT_ASSERT_EQ(test, freeze_super(sb, FREEZE_HOLDER_KERNEL, NULL), 0);
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	rtcn_counts(&h0, &a0);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    0, resp->verf);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_EQ(test, thaw_super(sb, FREEZE_HOLDER_KERNEL, NULL), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_SB_FROZEN);
	KUNIT_EXPECT_EQ(test, t->calls, 0);
	KUNIT_EXPECT_NULL(test, c->nf);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);
	KUNIT_EXPECT_NULL(test, memchr_inv(t->wdata, 0, RTCN_SIZE));
	/* A frozen -EAGAIN is not an allocation miss: no hint. */
	KUNIT_EXPECT_FALSE(test, t->nf.nf_rtc_alloc);
	rtcn_expect_ref_back(t);
	/* Thawed, the thread rerun is the first write. */
	rtcn_wthread_ref(t, 0, PAGE_SIZE, UNSTABLE);
}

/*
 * The WRITE declines not covered above: a local (loopback) client, a
 * file-cache miss, O_APPEND, and a payload the split would bounce.
 */
static void nfsd_rtc_write_fallbacks(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	unsigned long h0, a0, h1, a1, cnt;
	struct rtcn_res *resp;
	struct svc_fh fh;

	cnt = PAGE_SIZE;
	rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	set_bit(RQ_LOCAL, &r->rq_flags);
	KUNIT_EXPECT_EQ(test, nfsd_rtc_write(r, &t->fh, 0, &t->payload, &cnt,
					     0, NULL), nfs_ok);
	clear_bit(RQ_LOCAL, &r->rq_flags);
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_WRITE_MODE);
	KUNIT_EXPECT_EQ(test, t->calls, 0);

	cnt = PAGE_SIZE;
	rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	fh_init(&fh, NFS3_FHSIZE);
	fh.fh_handle.fh_size = 8;
	fh.fh_handle.fh_version = 0;		/* nfserr_badhandle */
	rtcn_counts(&h0, &a0);
	KUNIT_EXPECT_EQ(test, nfsd_rtc_write(r, &fh, 0, &t->payload, &cnt, 0,
					     NULL), nfs_ok);
	rtcn_counts(&h1, &a1);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_FILE_MISS);
	KUNIT_EXPECT_EQ(test, t->calls, 0);
	KUNIT_EXPECT_EQ(test, h1 - h0, 0);
	KUNIT_EXPECT_EQ(test, a1 - a0, 0);
	rtcn_expect_ref_back(t);

	t->file->f_flags |= O_APPEND;
	cnt = PAGE_SIZE;
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    0, resp->verf);
	t->file->f_flags &= ~O_APPEND;
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_UNALIGNED);
	KUNIT_EXPECT_EQ(test, t->calls, 0);
	rtcn_expect_ref_back(t);

	/* Memory-misaligned payload: nfsd_vfs_write() would bounce it. */
	cnt = PAGE_SIZE;
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, UNSTABLE);
	t->payload.page_base = 100;
	nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0, &t->payload, &cnt,
			    0, resp->verf);
	t->payload.page_base = 0;
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_UNALIGNED);
	KUNIT_EXPECT_EQ(test, t->calls, 0);
	rtcn_expect_ref_back(t);
}

/*
 * An async (non-EX_ISSYNC) export: FILE_SYNC is not honoured, as in
 * nfsd_vfs_write(); a sync hit with no IOCB_DSYNC, the thread's reply.
 */
static void nfsd_rtc_write_async_export(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	unsigned long cnt = PAGE_SIZE;
	struct rtcn_res *resp;
	int saved = t->exp->ex_flags;

	t->exp->ex_flags |= NFSEXP_ASYNC;
	rtcn_wthread_ref(t, 0, PAGE_SIZE, FILE_SYNC);
	KUNIT_EXPECT_FALSE(test, t->flags & IOCB_DSYNC);
	resp = rtcn_wprep(t, 1, true, PAGE_SIZE, FILE_SYNC);
	resp->status = nfsd_rtc_write_file(r, resp->fh, rtcn_get(t), 0,
					   &t->payload, &cnt,
					   rtcn_iocb_flags(FILE_SYNC),
					   resp->verf);
	resp->count = cnt;
	t->exp->ex_flags = saved;
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, resp->status, nfs_ok);
	KUNIT_EXPECT_EQ(test, t->flags & (IOCB_DIRECT | IOCB_NOWAIT | IOCB_DSYNC),
			IOCB_DIRECT | IOCB_NOWAIT);
	rtcn_expect_ref_back(t);
	KUNIT_ASSERT_TRUE(test, rtcn_encode_write(r, resp));
	rtcn_capture(t, 1);
	rtcn_wexpect_reply(t, 0, PAGE_SIZE, FILE_SYNC);
}

static void rtcn_serv_destroy(void *unused)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);

	mutex_lock(&nn->nfsd_mutex);
	nfsd_destroy_serv(&init_net);
	mutex_unlock(&nn->nfsd_mutex);
}

static void rtcn_modes_restore(void *data)
{
	u64 *saved = data;

	nfsd_io_cache_read = saved[0];
	nfsd_io_cache_write = saved[1];
}

/*
 * nfsd_create_serv() registers the hook whatever the modes are, with an
 * empty pool.  Each receive asks want(): with neither mode direct it is not
 * diverted, and with either it is, going on to peek (this transport has no
 * xpo_peek_call, so the peek stops it there).  A receive diverted just before
 * a switch to buffered is declined on the work item.
 */
static void rtcn_flip(struct kunit *test, u64 from, u64 to)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct svc_xprt *x = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	u64 *saved = kunit_kcalloc(test, 2, sizeof(*saved), GFP_KERNEL);
	enum svc_rtc_reason reason;
	u64 io[2] = { from, to };
	struct svc_serv *serv;
	bool running;
	unsigned int i;
	int err;

	KUNIT_ASSERT_NOT_NULL(test, x);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	saved[0] = nfsd_io_cache_read;
	saved[1] = nfsd_io_cache_write;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcn_modes_restore,
							saved), 0);
	nfsd_io_cache_read = from;
	nfsd_io_cache_write = from;
	mutex_lock(&nn->nfsd_mutex);
	running = nn->nfsd_serv != NULL;
	err = running ? 0 : nfsd_create_serv(&init_net, true);
	serv = nn->nfsd_serv;
	mutex_unlock(&nn->nfsd_mutex);
	if (running)
		kunit_skip(test, "nfsd already serves init_net");
	KUNIT_ASSERT_EQ(test, err, 0);
	/* Destroyed even when an assert below ends the case early. */
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcn_serv_destroy,
							NULL), 0);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(serv->sv_rtc),
			    &nfsd3_rtc_ops);
	KUNIT_EXPECT_EQ(test, READ_ONCE(serv->sv_rtc_nr), 0);

	kref_init(&x->xpt_ref);
	mutex_init(&x->xpt_mutex);
	x->xpt_server = serv;
	x->xpt_ops = &rtcn_xprt_ops;
	x->xpt_net = &init_net;
	set_bit(XPT_TEMP, &x->xpt_flags);
	set_bit(XPT_DATA, &x->xpt_flags);
	set_bit(XPT_BUSY, &x->xpt_flags);
	KUNIT_ASSERT_EQ(test, svc_rtc_xprt_attach(x, GFP_KERNEL), 0);

	for (i = 0; i < ARRAY_SIZE(io); i++) {
		/* The debugfs interlock moves both modes together. */
		nfsd_io_cache_read = io[i];
		nfsd_io_cache_write = io[i];
		KUNIT_EXPECT_EQ(test, svc_rtc_should_divert(x),
				io[i] == NFSD_IO_DIRECT);
		reason = SVC_RTC_NR_REASONS;
		KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(x, &reason, NULL),
				SVC_RTC_THREAD);
		KUNIT_EXPECT_EQ(test, reason, io[i] == NFSD_IO_DIRECT ?
				SVC_RTC_FB_NO_PEEK : SVC_RTC_FB_DECLINED);
		KUNIT_EXPECT_TRUE(test, test_bit(XPT_BUSY, &x->xpt_flags));
	}

	/* Either mode direct diverts; the other mode's op misses per op. */
	nfsd_io_cache_read = NFSD_IO_BUFFERED;
	nfsd_io_cache_write = NFSD_IO_DIRECT;
	KUNIT_EXPECT_TRUE(test, svc_rtc_should_divert(x));
	nfsd_io_cache_read = NFSD_IO_DIRECT;
	nfsd_io_cache_write = NFSD_IO_BUFFERED;
	KUNIT_EXPECT_TRUE(test, svc_rtc_should_divert(x));

	nfsd_io_cache_write = NFSD_IO_DIRECT;
	KUNIT_EXPECT_TRUE(test, svc_rtc_should_divert(x));
	nfsd_io_cache_read = NFSD_IO_BUFFERED;
	nfsd_io_cache_write = NFSD_IO_BUFFERED;
	reason = SVC_RTC_NR_REASONS;
	KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(x, &reason, NULL),
			SVC_RTC_THREAD);
	KUNIT_EXPECT_EQ(test, reason, SVC_RTC_FB_DECLINED);

	svc_rtc_xprt_stop(x);
	KUNIT_EXPECT_EQ(test, kref_read(&x->xpt_ref), 1);
	svc_rtc_xprt_detach(x);
}

static void nfsd_rtc_flip_to_direct(struct kunit *test)
{
	rtcn_flip(test, NFSD_IO_BUFFERED, NFSD_IO_DIRECT);
}

static void nfsd_rtc_flip_to_buffered(struct kunit *test)
{
	rtcn_flip(test, NFSD_IO_DIRECT, NFSD_IO_BUFFERED);
}

static bool rtcn_want_call(const struct svc_rtc_ops *ops, struct svc_xprt *x,
			   u32 prog, u32 vers, u32 proc)
{
	struct svc_call_peek pk = { .prog = prog, .vers = vers, .proc = proc };

	return ops->want_call(x, &pk);
}

/*
 * rtc_read and rtc_write, both modes direct: a receive is diverted while
 * either direction is on, and the peek admits only an on direction's call.
 * A direction that is on but not direct does not divert alone.
 */
static void nfsd_rtc_switch_matrix(struct kunit *test)
{
	struct rtcn *t = test->priv;
	const struct svc_rtc_ops *ops = &nfsd3_rtc_ops;
	struct svc_xprt *x = &t->xprt;
	unsigned int i;

	for (i = 0; i < 4; i++) {
		bool rd = i & 1, wr = i & 2;

		nfsd_rtc_read_on = rd;
		nfsd_rtc_write_on = wr;
		KUNIT_EXPECT_EQ(test, ops->want(x), rd || wr);
		KUNIT_EXPECT_EQ(test, rtcn_want_call(ops, x, RTCN_NFS_PROGRAM, 3,
						     NFSPROC3_READ), rd);
		KUNIT_EXPECT_EQ(test, rtcn_want_call(ops, x, RTCN_NFS_PROGRAM, 3,
						     NFSPROC3_WRITE), wr);
		KUNIT_EXPECT_FALSE(test, rtcn_want_call(ops, x, RTCN_NFS_PROGRAM, 3,
							NFSPROC3_GETATTR));
		KUNIT_EXPECT_FALSE(test, rtcn_want_call(ops, x, RTCN_NFS_PROGRAM, 4,
							NFSPROC3_READ));
	}

	nfsd_rtc_read_on = true;
	nfsd_rtc_write_on = false;
	nfsd_io_cache_read = NFSD_IO_BUFFERED;
	KUNIT_EXPECT_FALSE(test, ops->want(x));
	nfsd_rtc_read_on = false;
	nfsd_rtc_write_on = true;
	nfsd_io_cache_read = NFSD_IO_DIRECT;
	nfsd_io_cache_write = NFSD_IO_BUFFERED;
	KUNIT_EXPECT_FALSE(test, ops->want(x));
	nfsd_io_cache_write = NFSD_IO_DIRECT;
}

/*
 * rtc_read N after the peek: the READ misses to a thread with dir_off
 * before the file lookup and leaves io_cache_read alone.
 */
static void nfsd_rtc_switch_read_off(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct rtcn_res *resp;

	nfsd_rtc_read_on = false;
	resp = rtcn_prep(t, 1, true, PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, nfsd_rtc_read(r, resp->fh, 0, &resp->count,
					    &resp->eof), nfs_ok);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_DIR_OFF);
	KUNIT_EXPECT_EQ(test, t->calls, 0);
	KUNIT_EXPECT_EQ(test, nfsd_io_cache_read, (u64)NFSD_IO_DIRECT);
}

/*
 * rtc_write N after the peek: the WRITE misses to a thread with dir_off
 * before the mode check and leaves io_cache_write alone.
 */
static void nfsd_rtc_switch_write_off(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	unsigned long cnt = PAGE_SIZE;

	nfsd_rtc_write_on = false;
	rtcn_wprep(t, 1, true, cnt, UNSTABLE);
	KUNIT_EXPECT_EQ(test, nfsd_rtc_write(r, &t->fh, 0, &t->payload, &cnt,
					     0, NULL), nfs_ok);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_ASYNC, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_DIR_OFF);
	KUNIT_EXPECT_EQ(test, t->calls, 0);
	KUNIT_EXPECT_EQ(test, nfsd_io_cache_write, (u64)NFSD_IO_DIRECT);
}

/* @n region pages held by t->rq[0] for @reads non-empty READs (§2.4). */
static struct page **rtcn_hold(struct rtcn *t, unsigned int n,
			       unsigned int reads)
{
	struct svc_rqst *r = t->rq[0];
	struct page **pg = kunit_kcalloc(t->test, n, sizeof(*pg), GFP_KERNEL);
	unsigned int j;

	KUNIT_ASSERT_NOT_NULL(t->test, pg);
	for (j = 0; j < n; j++) {
		pg[j] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		KUNIT_ASSERT_NOT_NULL(t->test, pg[j]);
		r->rq_rx_region_pages[j] = pg[j];
	}
	r->rq_rx_region_count = n;
	r->rq_rx_region_used = 0;
	r->rq_rx_region_reads = reads;
	/* opaque to nfsd: non-NULL means held */
	r->rq_rx_region_tx = kunit_kzalloc(t->test, 64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(t->test, r->rq_rx_region_tx);
	return pg;
}

static void rtcn_unhold(struct rtcn *t, struct page **pg, unsigned int n)
{
	struct svc_rqst *r = t->rq[0];
	unsigned int j;

	r->rq_rx_region_tx = NULL;
	svc_rqst_rx_region_uninstall(r, true);
	for (j = 0; j < n; j++)
		put_page(pg[j]);
}

/* rq_res.pages[@first, @last] are region pages; bytes from @at match. */
static void rtcn_expect_region(struct rtcn *t, unsigned int first,
			       unsigned int at, loff_t offset, u32 count)
{
	struct svc_rqst *r = t->rq[0];
	unsigned int slot = r->rq_res.pages - r->rq_respages;
	unsigned int k, last = (at + count - 1) >> PAGE_SHIFT;
	u8 *got = kunit_kzalloc(t->test, count, GFP_KERNEL);
	u32 done = 0, len;

	KUNIT_ASSERT_NOT_NULL(t->test, got);
	for (k = first; k <= last; k++) {
		KUNIT_EXPECT_TRUE(t->test, test_bit(slot + k, r->rq_rx_region_map));
		len = min_t(u32, count - done, PAGE_SIZE - ((at + done) & ~PAGE_MASK));
		memcpy(got + done, page_address(r->rq_res.pages[k]) +
		       ((at + done) & ~PAGE_MASK), len);
		done += len;
	}
	KUNIT_EXPECT_EQ(t->test, memcmp(got, t->data + offset, count), 0);
}

/*
 * Case 11 (design §3.1): a held READ that cannot go direct (no alignment,
 * below the alignment, a rounded-out span larger than its region pages,
 * buffered or dontcache export) is read buffered into its region pages.
 * The span rows (align 2 pages, 3-page READ rounds to 4) go direct with 4
 * region pages and buffered with 3 (the held bound in
 * nfsd_direct_read_ok()).  RED: the base serves it from ordinary pages
 * (nfsd_rx_region_read_unconfined()).
 */
static void nfsd_rtc_region_buffered(struct kunit *test)
{
	static const struct {
		u32 align, count; int mode; bool direct; unsigned int n;
	} c[] = {
		{ 0, 2 * PAGE_SIZE + 52, NFSD_IO_DIRECT, false, 4 },
		{ RTCN_ALIGN, 100, NFSD_IO_DIRECT, false, 4 },
		{ 2 * PAGE_SIZE, 3 * PAGE_SIZE, NFSD_IO_DIRECT, true, 4 },
		{ 2 * PAGE_SIZE, 3 * PAGE_SIZE, NFSD_IO_DIRECT, false, 3 },
		{ 0, PAGE_SIZE + 8, NFSD_IO_BUFFERED, false, 4 },
		{ 0, PAGE_SIZE + 8, NFSD_IO_DONTCACHE, false, 4 },
		{ RTCN_ALIGN, 2 * PAGE_SIZE, NFSD_IO_BUFFERED, true, 4 },
	};
	struct rtcn *t = test->priv;
	struct rtcn_res *resp;
	struct page **pg;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(c); i++) {
		t->nf.nf_dio_read_offset_align = c[i].align;
		nfsd_io_cache_read = c[i].mode;
		resp = rtcn_prep(t, 0, false, c[i].count);
		pg = rtcn_hold(t, c[i].n, 1);
		resp->status = nfsd_iter_read(t->rq[0], resp->fh, &t->nf, 0,
					      &resp->count, &resp->eof, true);
		KUNIT_EXPECT_EQ(test, resp->status, nfs_ok);
		KUNIT_EXPECT_EQ(test, resp->count, c[i].count);
		KUNIT_EXPECT_EQ(test, !!(t->flags & IOCB_DIRECT), c[i].direct);
		rtcn_expect_region(t, 0, t->rq[0]->rq_res.page_base, 0,
				   c[i].count);
		rtcn_unhold(t, pg, c[i].n);
	}
	t->nf.nf_dio_read_offset_align = RTCN_ALIGN;
	nfsd_io_cache_read = NFSD_IO_DIRECT;
}

/*
 * Case 12 (design §3.2): a v4 COMPOUND's second READ starts in the first's
 * last region page, which it uses as is; a READ after non-READ page data
 * gets that fragment copied into its first region page.  RED: the base
 * reads both into ordinary pages.
 */
static void nfsd_rtc_region_partial(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[0];
	struct rtcn_res *resp;
	unsigned long count;
	struct page **pg;
	u32 eof;
	u8 *frag;

	resp = rtcn_prep(t, 0, false, PAGE_SIZE + 100);
	pg = rtcn_hold(t, 3, 2);
	resp->status = nfsd_iter_read(r, resp->fh, &t->nf, 0, &resp->count,
				      &resp->eof, false);
	KUNIT_EXPECT_EQ(test, resp->status, nfs_ok);
	KUNIT_EXPECT_EQ(test, resp->count, PAGE_SIZE + 100);
	r->rq_res.page_len = PAGE_SIZE + 100;
	count = 200;
	KUNIT_EXPECT_EQ(test, nfsd_iter_read(r, resp->fh, &t->nf, 0, &count,
					     &eof, false), nfs_ok);
	KUNIT_EXPECT_EQ(test, count, 200UL);
	KUNIT_EXPECT_EQ(test, r->rq_rx_region_used, 2U);
	KUNIT_EXPECT_TRUE(test, r->rq_res.pages[1] == pg[1]);
	rtcn_expect_region(t, 0, 0, 0, PAGE_SIZE + 100);
	rtcn_expect_region(t, 1, PAGE_SIZE + 100, 0, 200);
	rtcn_unhold(t, pg, 3);

	/* 100 bytes of non-READ data in an ordinary page, then a READ. */
	rtcn_prep(t, 0, false, 200);
	pg = rtcn_hold(t, 2, 1);
	frag = page_address(r->rq_res.pages[0]);
	memset(frag, 0x6b, 100);
	r->rq_res.page_len = 100;
	count = 200;
	KUNIT_EXPECT_EQ(test, nfsd_iter_read(r, resp->fh, &t->nf, 8, &count,
					     &eof, true), nfs_ok);
	KUNIT_EXPECT_EQ(test, count, 200UL);
	KUNIT_EXPECT_TRUE(test, r->rq_res.pages[0] == pg[0]);
	KUNIT_EXPECT_NULL(test, memchr_inv(page_address(pg[0]), 0x6b, 100));
	rtcn_expect_region(t, 0, 100, 8, 200);
	rtcn_unhold(t, pg, 2);
}

/*
 * Case 16 (design §2.4): two READs, region pages for one largest READ
 * (scaled: 3 pages, READs of 3 pages): READ 1 is clamped short to leave
 * READ 2 a page, READ 2 gets that page; both fills succeed, no error,
 * neither short READ reports eof.  A third READ finds no page left:
 * nfserr_resource, its count and the pages untouched.  RED: the base gives
 * READ 1 every page and serves READ 2 unconfined.
 */
static void nfsd_rtc_region_multi_clamp(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[0];
	struct rtcn_res *resp;
	unsigned long count;
	struct page **pg, **next;
	u32 eof;

	resp = rtcn_prep(t, 0, false, 3 * PAGE_SIZE);
	pg = rtcn_hold(t, 3, 2);
	resp->eof = 1;
	resp->status = nfsd_iter_read(r, resp->fh, &t->nf, 0, &resp->count,
				      &resp->eof, false);
	KUNIT_EXPECT_EQ(test, resp->status, nfs_ok);
	KUNIT_EXPECT_EQ(test, resp->count, 2 * PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, resp->eof, 0U);
	KUNIT_EXPECT_EQ(test, r->rq_rx_region_reads, 1U);
	rtcn_expect_region(t, 0, 0, 0, 2 * PAGE_SIZE);
	r->rq_res.page_len = 2 * PAGE_SIZE;
	count = 3 * PAGE_SIZE;
	eof = 1;
	KUNIT_EXPECT_EQ(test, nfsd_iter_read(r, resp->fh, &t->nf, 0, &count,
					     &eof, false), nfs_ok);
	KUNIT_EXPECT_EQ(test, count, PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, eof, 0U);
	KUNIT_EXPECT_EQ(test, r->rq_rx_region_used, 3U);
	KUNIT_EXPECT_EQ(test, r->rq_rx_region_reads, 0U);
	rtcn_expect_region(t, 2, 2 * PAGE_SIZE, 0, PAGE_SIZE);
	/* READ 3: no region page left, not even a partial first one. */
	r->rq_res.page_len = 3 * PAGE_SIZE;
	next = r->rq_next_page;
	count = 2 * PAGE_SIZE;
	KUNIT_EXPECT_EQ(test, nfsd_iter_read(r, resp->fh, &t->nf, 0, &count,
					     &eof, false), nfserr_resource);
	KUNIT_EXPECT_EQ(test, count, 2 * PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, r->rq_rx_region_used, 3U);
	KUNIT_EXPECT_PTR_EQ(test, r->rq_next_page, next);
	rtcn_unhold(t, pg, 3);
}

static struct kunit_case nfsd_rtc_cases[] = {
	KUNIT_CASE(nfsd_rtc_region_buffered),
	KUNIT_CASE(nfsd_rtc_region_partial),
	KUNIT_CASE(nfsd_rtc_region_multi_clamp),
	KUNIT_CASE(nfsd_rtc_sync_hit),
	KUNIT_CASE(nfsd_rtc_async_complete),
	KUNIT_CASE(nfsd_rtc_file_miss),
	KUNIT_CASE(nfsd_rtc_lent_sync_hit),
	KUNIT_CASE(nfsd_rtc_lent_async_complete),
	KUNIT_CASE(nfsd_rtc_lent_unaligned),
	KUNIT_CASE(nfsd_rtc_unaligned),
	KUNIT_CASE(nfsd_rtc_eagain_submit),
	KUNIT_CASE(nfsd_rtc_eagain_complete),
	KUNIT_CASE(nfsd_rtc_write_sync_hit),
	KUNIT_CASE(nfsd_rtc_write_async_complete),
	KUNIT_CASE(nfsd_rtc_write_stable),
	KUNIT_CASE(nfsd_rtc_write_stable_file_sync),
	KUNIT_CASE(nfsd_rtc_write_stable_order),
	KUNIT_CASE(nfsd_rtc_write_stable_sync_hit),
	KUNIT_CASE(nfsd_rtc_write_lazytime),
	KUNIT_CASE(nfsd_rtc_write_stable_sync_err),
	KUNIT_CASE(nfsd_rtc_write_stable_sync_err_nomap),
	KUNIT_CASE(nfsd_rtc_write_stable_err_submit),
	KUNIT_CASE(nfsd_rtc_write_stable_err_complete),
	KUNIT_CASE(nfsd_rtc_write_stable_wb_err),
	KUNIT_CASE(nfsd_rtc_write_unstable_miss_wb_err),
	KUNIT_CASE(nfsd_rtc_write_eagain_submit),
	KUNIT_CASE(nfsd_rtc_write_eagain_complete),
	KUNIT_CASE(nfsd_rtc_write_alloc_skip),
	KUNIT_CASE(nfsd_rtc_write_alloc_extends),
	KUNIT_CASE(nfsd_rtc_write_alloc_ends_at_size),
	KUNIT_CASE(nfsd_rtc_write_alloc_clears),
	KUNIT_CASE(nfsd_rtc_write_alloc_unhinted),
	KUNIT_CASE(nfsd_rtc_write_alloc_learns),
	KUNIT_CASE(nfsd_rtc_write_drc),
	KUNIT_CASE(nfsd_rtc_drc_count),
	KUNIT_CASE(nfsd_rtc_drc_hash_size),
	KUNIT_CASE(nfsd_rtc_write_unaligned),
	KUNIT_CASE(nfsd_rtc_write_receive_layout),
	KUNIT_CASE(nfsd_rtc_read_nowait_errors),
	KUNIT_CASE(nfsd_rtc_write_nowait_err_submit),
	KUNIT_CASE(nfsd_rtc_write_nowait_err_complete),
	KUNIT_CASE(nfsd_rtc_write_frozen),
	KUNIT_CASE(nfsd_rtc_read_no_dio_wq),
	KUNIT_CASE(nfsd_rtc_write_no_dio_wq),
	KUNIT_CASE(nfsd_rtc_write_fallbacks),
	KUNIT_CASE(nfsd_rtc_write_async_export),
	KUNIT_CASE(nfsd_rtc_flip_to_direct),
	KUNIT_CASE(nfsd_rtc_flip_to_buffered),
	KUNIT_CASE(nfsd_rtc_switch_matrix),
	KUNIT_CASE(nfsd_rtc_switch_read_off),
	KUNIT_CASE(nfsd_rtc_switch_write_off),
	{}
};

static struct kunit_suite nfsd_rtc_suite = {
	.name		= "sunrpc-nfsd-rtc",
	.init		= rtcn_init,
	.exit		= rtcn_exit,
	.test_cases	= nfsd_rtc_cases,
};

/*
 * Page cache LRU: READ and WRITE on the thread path.
 */

/* Switch the open file to another file system's f_op (same I/O methods). */
static void rtcn_set_fops(struct rtcn *t, const struct file_operations *fops)
{
	t->file->f_op = fops;
}

/* I/O @i was at @pos for @len, direct, else buffered and DONTCACHE iff @dc. */
static void rtcn_expect_io(struct rtcn *t, unsigned int i, loff_t pos,
			   size_t len, bool direct, bool dc)
{
	struct kunit *test = t->test;

	KUNIT_ASSERT_LT(test, i, RTCN_LOG);
	KUNIT_EXPECT_EQ(test, t->log_pos[i], pos);
	KUNIT_EXPECT_EQ(test, t->log_len[i], len);
	KUNIT_EXPECT_EQ(test, !!(t->log_flags[i] & IOCB_DIRECT), direct);
	if (!direct)
		KUNIT_EXPECT_EQ(test, !!(t->log_flags[i] & IOCB_DONTCACHE), dc);
}

/*
 * nfsd_iter_read() of @count bytes at @offset on the thread path, encoded
 * as READ3res into reply[1]; the READ returns all @count bytes.
 */
static void rtcn_lru_read(struct rtcn *t, loff_t offset, u32 count)
{
	struct rtcn_res *resp = rtcn_prep(t, 1, false, count);
	struct svc_rqst *r = t->rq[1];

	resp->status = nfsd_iter_read(r, resp->fh, &t->nf, offset,
				      &resp->count, &resp->eof, true);
	KUNIT_ASSERT_EQ(t->test, resp->status, nfs_ok);
	KUNIT_ASSERT_EQ(t->test, resp->count, count);
	KUNIT_ASSERT_TRUE(t->test, rtcn_encode_read(r, resp));
	rtcn_capture(t, 1);
	KUNIT_ASSERT_GE(t->test, t->reply_len[1], RTCN_HDR + count);
	KUNIT_EXPECT_EQ(t->test, be32_to_cpu(((__be32 *)t->reply[1])[4]),
			count);
}

/* The READ's reply carries exactly @want. */
static void rtcn_expect_read_bytes(struct rtcn *t, const u8 *want, u32 count)
{
	KUNIT_EXPECT_EQ(t->test, memcmp(t->reply[1] + RTCN_HDR, want, count), 0);
}

/* The @count payload bytes from @page_base on, as one buffer. */
static u8 *rtcn_payload_bytes(struct rtcn *t, unsigned int page_base,
			      u32 count)
{
	u8 *buf = kunit_kmalloc(t->test, count, GFP_KERNEL);
	u32 k;

	KUNIT_ASSERT_NOT_NULL(t->test, buf);
	KUNIT_ASSERT_LE(t->test, page_base + count, RTCN_PAGES * PAGE_SIZE);
	for (k = 0; k < count; k++) {
		unsigned int b = page_base + k;

		buf[k] = ((u8 *)page_address(t->wpages[b / PAGE_SIZE]))
				[b % PAGE_SIZE];
	}
	return buf;
}

/*
 * nfsd_vfs_write() of @count payload bytes, starting @page_base into the
 * payload pages, at @offset, UNSTABLE.  The file then holds exactly those
 * bytes there and nothing else.  Returns the bytes written.
 */
static u8 *rtcn_lru_write(struct rtcn *t, loff_t offset, u32 count,
			  unsigned int page_base)
{
	struct kunit *test = t->test;
	struct rtcn_res *resp;
	int iocb_flags = rtcn_iocb_flags(UNSTABLE);
	unsigned long cnt = count;
	u8 *want;

	KUNIT_ASSERT_LE(test, offset + count, RTCN_SIZE);
	want = rtcn_payload_bytes(t, page_base, count);
	resp = rtcn_wprep(t, 0, false, count, UNSTABLE);
	t->payload.page_base = page_base;
	resp->status = nfsd_vfs_write(t->rq[0], resp->fh, &t->nf, offset,
				      &t->payload, &cnt, iocb_flags,
				      resp->verf);
	t->payload.page_base = 0;
	KUNIT_ASSERT_EQ(test, resp->status, nfs_ok);
	KUNIT_ASSERT_EQ(test, cnt, (unsigned long)count);
	KUNIT_EXPECT_EQ(test, memcmp(t->wdata + offset, want, count), 0);
	KUNIT_EXPECT_NULL(test, memchr_inv(t->wdata, 0, offset));
	KUNIT_EXPECT_NULL(test, memchr_inv(t->wdata + offset + count, 0,
					   RTCN_SIZE - offset - count));
	return want;
}

/*
 * Default selection, READ: an aligned READ is read direct, with or without
 * DONTCACHE support, as one I/O over exactly its range.
 */
static void nfsd_rtc_lru_read_default(struct kunit *test)
{
	struct rtcn *t = test->priv;
	unsigned int i;

	for (i = 0; i < 2; i++) {
		rtcn_set_fops(t, i ? &rtcn_dc_fops : &rtcn_fops);
		rtcn_lru_read(t, PAGE_SIZE, 2 * PAGE_SIZE);
		KUNIT_EXPECT_EQ(test, t->calls, 1);
		rtcn_expect_io(t, 0, PAGE_SIZE, 2 * PAGE_SIZE, true, false);
		KUNIT_EXPECT_FALSE(test, t->log_flags[0] & IOCB_DONTCACHE);
		rtcn_expect_read_bytes(t, t->data + PAGE_SIZE, 2 * PAGE_SIZE);
	}
}

/*
 * Fallback, READ: a file without direct I/O, or a READ after page data
 * already in the reply, is read buffered, IOCB_DONTCACHE iff the file
 * system supports it.
 */
static void nfsd_rtc_lru_read_fallback(struct kunit *test)
{
	struct rtcn *t = test->priv;
	loff_t offset = PAGE_SIZE + 100;
	u32 count = 2 * PAGE_SIZE;
	unsigned int i;

	t->nf.nf_dio_read_offset_align = 0;
	for (i = 0; i < 2; i++) {
		rtcn_set_fops(t, i ? &rtcn_dc_fops : &rtcn_fops);
		rtcn_lru_read(t, offset, count);
		KUNIT_EXPECT_EQ(test, t->calls, 1);
		rtcn_expect_io(t, 0, offset, count, false, i);
		rtcn_expect_read_bytes(t, t->data + offset, count);
	}
	t->nf.nf_dio_read_offset_align = RTCN_ALIGN;

	/* Earlier page data in the reply (rq_res.page_len): buffered. */
	for (i = 0; i < 2; i++) {
		struct rtcn_res *resp;
		struct svc_rqst *r = t->rq[1];

		rtcn_set_fops(t, i ? &rtcn_dc_fops : &rtcn_fops);
		resp = rtcn_prep(t, 1, false, count);
		r->rq_res.page_len = 8;
		resp->status = nfsd_iter_read(r, resp->fh, &t->nf, 0,
					      &resp->count, &resp->eof, true);
		KUNIT_EXPECT_EQ(test, resp->status, nfs_ok);
		KUNIT_EXPECT_EQ(test, t->calls, 1);
		rtcn_expect_io(t, 0, 0, count, false, i);
	}
}

/*
 * Threshold, READ: one byte below the alignment unit is buffered; exactly
 * one unit is direct, also from an offset one byte past an alignment
 * multiple (the window is rounded out to [0, 2 * align)).
 */
static void nfsd_rtc_lru_read_threshold(struct kunit *test)
{
	struct rtcn *t = test->priv;

	rtcn_set_fops(t, &rtcn_dc_fops);

	rtcn_lru_read(t, 0, RTCN_ALIGN - 1);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	rtcn_expect_io(t, 0, 0, RTCN_ALIGN - 1, false, true);
	rtcn_expect_read_bytes(t, t->data, RTCN_ALIGN - 1);

	rtcn_lru_read(t, 0, RTCN_ALIGN);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	rtcn_expect_io(t, 0, 0, RTCN_ALIGN, true, false);
	rtcn_expect_read_bytes(t, t->data, RTCN_ALIGN);

	rtcn_lru_read(t, 1, RTCN_ALIGN - 1);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	rtcn_expect_io(t, 0, 1, RTCN_ALIGN - 1, false, true);
	rtcn_expect_read_bytes(t, t->data + 1, RTCN_ALIGN - 1);

	rtcn_lru_read(t, 1, RTCN_ALIGN);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	rtcn_expect_io(t, 0, 0, 2 * RTCN_ALIGN, true, false);
	rtcn_expect_read_bytes(t, t->data + 1, RTCN_ALIGN);
}

/*
 * Default selection, WRITE: an aligned WRITE is one direct write over
 * exactly its range, with or without DONTCACHE support.
 */
static void nfsd_rtc_lru_write_default(struct kunit *test)
{
	struct rtcn *t = test->priv;
	unsigned int i;

	for (i = 0; i < 2; i++) {
		rtcn_set_fops(t, i ? &rtcn_dc_fops : &rtcn_fops);
		rtcn_lru_write(t, PAGE_SIZE, 2 * PAGE_SIZE, 0);
		KUNIT_EXPECT_EQ(test, t->calls, 1);
		rtcn_expect_io(t, 0, PAGE_SIZE, 2 * PAGE_SIZE, true, false);
	}
}

/*
 * Fallback, WRITE: a file without direct I/O, or a WRITE too small to go
 * direct, is one buffered write, IOCB_DONTCACHE iff the file system
 * supports it.
 */
static void nfsd_rtc_lru_write_fallback(struct kunit *test)
{
	struct rtcn *t = test->priv;
	unsigned int i;

	for (i = 0; i < 2; i++) {
		rtcn_set_fops(t, i ? &rtcn_dc_fops : &rtcn_fops);

		t->nf.nf_dio_offset_align = 0;
		rtcn_lru_write(t, PAGE_SIZE, 2 * PAGE_SIZE, 0);
		t->nf.nf_dio_offset_align = RTCN_ALIGN;
		KUNIT_EXPECT_EQ(test, t->calls, 1);
		rtcn_expect_io(t, 0, PAGE_SIZE, 2 * PAGE_SIZE, false, i);

		rtcn_lru_write(t, 100, 300, 100);
		KUNIT_EXPECT_EQ(test, t->calls, 1);
		rtcn_expect_io(t, 0, 100, 300, false, i);
	}
}

/*
 * Threshold, WRITE: one byte below the alignment unit is buffered, exactly
 * one unit is direct, and one unit one byte past an alignment multiple has
 * no aligned middle (buffered).  A misaligned WRITE is split only when its
 * aligned middle reaches nfsd_direct_misaligned_min_bytes: one alignment
 * unit short of it, it is one buffered write; at it, a buffered DONTCACHE
 * head and a direct middle.
 */
static void nfsd_rtc_lru_write_threshold(struct kunit *test)
{
	struct rtcn *t = test->priv;
	u32 min = nfsd_direct_misaligned_min_bytes;
	u32 head = PAGE_SIZE - 100;

	rtcn_set_fops(t, &rtcn_dc_fops);

	rtcn_lru_write(t, 0, RTCN_ALIGN - 1, 0);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	rtcn_expect_io(t, 0, 0, RTCN_ALIGN - 1, false, true);

	rtcn_lru_write(t, 0, RTCN_ALIGN, 0);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	rtcn_expect_io(t, 0, 0, RTCN_ALIGN, true, false);

	rtcn_lru_write(t, 1, RTCN_ALIGN, 1);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	rtcn_expect_io(t, 0, 1, RTCN_ALIGN, false, true);

	/* The payload starts as far into its page as the WRITE does. */
	KUNIT_ASSERT_TRUE(test, IS_ALIGNED(min, RTCN_ALIGN));
	KUNIT_ASSERT_GT(test, min, RTCN_ALIGN);
	KUNIT_ASSERT_LE(test, 100 + head + min, RTCN_SIZE);

	rtcn_lru_write(t, 100, head + min - RTCN_ALIGN, 100);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	rtcn_expect_io(t, 0, 100, head + min - RTCN_ALIGN, false, true);

	rtcn_lru_write(t, 100, head + min, 100);
	KUNIT_EXPECT_EQ(test, t->calls, 2);
	rtcn_expect_io(t, 0, 100, head, false, true);
	rtcn_expect_io(t, 1, PAGE_SIZE, min, true, false);
}

/*
 * READ after WRITE: what a direct, a split and a buffered WRITE stored
 * reads back byte for byte, through the direct and the buffered READ.
 */
static void nfsd_rtc_lru_read_after_write(struct kunit *test)
{
	static const struct {
		loff_t		offset;
		u32		count;
		bool		wdirect, rdirect;
		unsigned int	wcalls;
	} c[] = {
		{ PAGE_SIZE, 2 * PAGE_SIZE, true, true, 1 },	/* direct */
		{ 100, 3 * PAGE_SIZE - 100, true, true, 2 },	/* split */
		{ 7, 300, false, false, 1 },			/* buffered */
	};
	struct rtcn *t = test->priv;
	unsigned int i;

	rtcn_set_fops(t, &rtcn_dc_fops);
	t->rd_wdata = true;
	for (i = 0; i < ARRAY_SIZE(c); i++) {
		u32 page_base = offset_in_page(c[i].offset);
		u8 *want;

		want = rtcn_lru_write(t, c[i].offset, c[i].count, page_base);
		KUNIT_EXPECT_EQ(test, t->calls, c[i].wcalls);
		KUNIT_EXPECT_EQ(test,
				!!(t->log_flags[c[i].wcalls - 1] & IOCB_DIRECT),
				c[i].wdirect);
		rtcn_lru_read(t, c[i].offset, c[i].count);
		KUNIT_EXPECT_EQ(test, t->calls, 1);
		KUNIT_EXPECT_EQ(test, !!(t->log_flags[0] & IOCB_DIRECT),
				c[i].rdirect);
		rtcn_expect_read_bytes(t, want, c[i].count);
	}
	t->rd_wdata = false;
}

/* read buffered with write direct: the READ still misses to a thread. */
static void nfsd_rtc_lru_mixed_modes(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct rtcn_res *resp;

	nfsd_io_cache_read = NFSD_IO_BUFFERED;
	nfsd_io_cache_write = NFSD_IO_DIRECT;
	resp = rtcn_prep(t, 1, true, PAGE_SIZE);
	resp->status = nfsd_rtc_read(r, resp->fh, 0, &resp->count, &resp->eof);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_READ_MODE);
	KUNIT_EXPECT_EQ(test, t->calls, 0);
}

/*
 * io_cache_read and io_cache_write NFSD_IO_BUFFERED, selectable at run time:
 * READ and WRITE miss back to a thread before touching the file, and the
 * thread path's stable WRITE returns its receive loan before its fsync.
 */
static void nfsd_rtc_lru_buffered(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct rtcn_res *wresp;
	struct rtcn_res *resp;
	unsigned long cnt = 2 * PAGE_SIZE;
	int iocb_flags = rtcn_iocb_flags(FILE_SYNC);

	nfsd_io_cache_read = NFSD_IO_BUFFERED;
	nfsd_io_cache_write = NFSD_IO_BUFFERED;

	resp = rtcn_prep(t, 1, true, PAGE_SIZE);
	resp->status = nfsd_rtc_read(r, resp->fh, 0, &resp->count, &resp->eof);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_READ_MODE);
	KUNIT_EXPECT_EQ(test, t->calls, 0);

	rtcn_wprep(t, 1, true, cnt, UNSTABLE);
	nfsd_rtc_write(r, &t->fh, 0, &t->payload, &cnt, 0, NULL);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &r->rq_flags));
	KUNIT_EXPECT_EQ(test, r->rq_rtc_reason, SVC_RTC_FB_WRITE_MODE);
	KUNIT_EXPECT_EQ(test, t->calls, 0);

	rtcn_set_fops(t, &rtcn_fsync_fops);
	wresp = rtcn_wprep(t, 0, false, cnt, FILE_SYNC);
	t->released = 0;
	t->fsyncs = 0;
	wresp->status = nfsd_vfs_write(t->rq[0], wresp->fh, &t->nf, PAGE_SIZE,
				       &t->payload, &cnt, iocb_flags,
				       wresp->verf);
	KUNIT_EXPECT_EQ(test, wresp->status, nfs_ok);
	KUNIT_EXPECT_EQ(test, t->calls, 1);
	rtcn_expect_io(t, 0, PAGE_SIZE, 2 * PAGE_SIZE, false, false);
	KUNIT_EXPECT_EQ(test, t->fsyncs, 1);
	KUNIT_EXPECT_EQ(test, t->released_at_fsync, 1);
}

static struct kunit_case nfsd_rtc_lru_cases[] = {
	KUNIT_CASE(nfsd_rtc_lru_read_default),
	KUNIT_CASE(nfsd_rtc_lru_read_fallback),
	KUNIT_CASE(nfsd_rtc_lru_read_threshold),
	KUNIT_CASE(nfsd_rtc_lru_write_default),
	KUNIT_CASE(nfsd_rtc_lru_write_fallback),
	KUNIT_CASE(nfsd_rtc_lru_write_threshold),
	KUNIT_CASE(nfsd_rtc_lru_read_after_write),
	KUNIT_CASE(nfsd_rtc_lru_buffered),
	KUNIT_CASE(nfsd_rtc_lru_mixed_modes),
	{}
};

static struct kunit_suite nfsd_rtc_lru_suite = {
	.name		= "sunrpc-nfsd-rtc-lru",
	.init		= rtcn_init,
	.exit		= rtcn_exit,
	.test_cases	= nfsd_rtc_lru_cases,
};

/*
 * NFSv4 COMPOUND on the rtc path, without nfsd state: the peek reads the
 * first opnums (svc_tcp_peek_parse()), the hook's want_call admits only the
 * fast shapes, and the decoder (nfsd4_rtc_decode_op()) or the compound's
 * shape check (nfsd4_rtc_shape()) misses before SEQUENCE with v4_shape or
 * v4_stateid.
 */
enum { RTCV4_SID_OPEN, RTCV4_SID_ZERO, RTCV4_SID_ONE, RTCV4_SID_CURRENT };

struct rtcv4_call {
	const char	*name;
	u32		minor;
	u32		opcnt;
	u32		ops[4];
	u32		bm[2];		/* GETATTR bitmap words 0 and 1 */
	int		sid;
	bool		fast;		/* want_call admits it */
	int		reason;		/* the attempt's miss reason */
};

/*
 * rtcv4_wire() buffer, in words.  Fixed part: marker, xid..proc (6),
 * AUTH_UNIX flavor and length (2), the cred, verifier (2), tag, minorversion
 * and opcnt (3), the ops (at most SEQUENCE 9 + PUTFH 9 + WRITE 10 + GETATTR 4).
 * RTCV4_MAX_CRED, the oversize credential case, is the largest cred a test
 * encodes.
 */
#define RTCV4_MAX_CRED		(RPC_MAX_AUTH_SIZE + 4)
#define RTCV4_FIXED_WORDS	(1 + 6 + 2 + 2 + 3 + (9 + 9 + 10 + 4))
#define RTCV4_WORDS	(RTCV4_FIXED_WORDS + XDR_QUADLEN(RTCV4_MAX_CRED))

static const struct rtcv4_call rtcv4_calls[] = {
	{ "seq-putfh-getattr", 1, 3, { OP_SEQUENCE, OP_PUTFH, OP_GETATTR },
	  { FATTR4_WORD0_SIZE, 0 }, RTCV4_SID_OPEN, false, SVC_RTC_FB_V4_SHAPE },
	{ "seq-putfh-lookup", 1, 3, { OP_SEQUENCE, OP_PUTFH, OP_LOOKUP },
	  { 0, 0 }, RTCV4_SID_OPEN, false, SVC_RTC_FB_V4_SHAPE },
	{ "seq-putfh-read-getattr", 1, 4,
	  { OP_SEQUENCE, OP_PUTFH, OP_READ, OP_GETATTR },
	  { FATTR4_WORD0_SIZE, 0 }, RTCV4_SID_OPEN, false, SVC_RTC_FB_V4_SHAPE },
	{ "v40-putfh-read", 0, 2, { OP_PUTFH, OP_READ },
	  { 0, 0 }, RTCV4_SID_OPEN, false, SVC_RTC_FB_V4_SHAPE },
	{ "write-getattr-owner", 1, 4,
	  { OP_SEQUENCE, OP_PUTFH, OP_WRITE, OP_GETATTR },
	  { 0, FATTR4_WORD1_OWNER }, RTCV4_SID_OPEN, true, SVC_RTC_FB_V4_SHAPE },
	{ "read-zero-stateid", 1, 3, { OP_SEQUENCE, OP_PUTFH, OP_READ },
	  { 0, 0 }, RTCV4_SID_ZERO, true, SVC_RTC_FB_V4_STATEID },
	{ "read-one-stateid", 1, 3, { OP_SEQUENCE, OP_PUTFH, OP_READ },
	  { 0, 0 }, RTCV4_SID_ONE, true, SVC_RTC_FB_V4_STATEID },
	{ "write-current-stateid", 1, 3, { OP_SEQUENCE, OP_PUTFH, OP_WRITE },
	  { 0, 0 }, RTCV4_SID_CURRENT, true, SVC_RTC_FB_V4_STATEID },
	{ "write-getattr-zero-stateid", 1, 4,
	  { OP_SEQUENCE, OP_PUTFH, OP_WRITE, OP_GETATTR },
	  { FATTR4_WORD0_CHANGE | FATTR4_WORD0_SIZE,
	    FATTR4_WORD1_TIME_METADATA | FATTR4_WORD1_TIME_MODIFY },
	  RTCV4_SID_ZERO, true, SVC_RTC_FB_V4_STATEID },
	/* READ_PLUS: v4.2 only, and last, as READ */
	{ "read-plus-zero-stateid", 2, 3,
	  { OP_SEQUENCE, OP_PUTFH, OP_READ_PLUS },
	  { 0, 0 }, RTCV4_SID_ZERO, true, SVC_RTC_FB_V4_STATEID },
	{ "v41-read-plus", 1, 3, { OP_SEQUENCE, OP_PUTFH, OP_READ_PLUS },
	  { 0, 0 }, RTCV4_SID_OPEN, false, SVC_RTC_FB_V4_SHAPE },
	{ "read-plus-getattr", 2, 4,
	  { OP_SEQUENCE, OP_PUTFH, OP_READ_PLUS, OP_GETATTR },
	  { FATTR4_WORD0_SIZE, 0 }, RTCV4_SID_OPEN, false, SVC_RTC_FB_V4_SHAPE },
};

/* A v4.2 READ_PLUS the peek admits (the window-edge case) */
static const struct rtcv4_call rtcv4_read_plus = {
	"seq-putfh-read-plus", 2, 3, { OP_SEQUENCE, OP_PUTFH, OP_READ_PLUS },
	{ 0, 0 }, RTCV4_SID_OPEN, true, 0
};

static __be32 *rtcv4_stateid(__be32 *p, int sid)
{
	static const u8 other[3][12] = {
		{ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 },
		{ 0 },
		{ [0 ... 11] = 0xff },
	};

	switch (sid) {
	case RTCV4_SID_OPEN:
		*p++ = cpu_to_be32(1);
		return xdr_encode_opaque_fixed(p, other[0], 12);
	case RTCV4_SID_ZERO:
		*p++ = 0;
		return xdr_encode_opaque_fixed(p, other[1], 12);
	case RTCV4_SID_ONE:
		*p++ = cpu_to_be32(~0U);
		return xdr_encode_opaque_fixed(p, other[2], 12);
	default:
		*p++ = cpu_to_be32(1);
		return xdr_encode_opaque_fixed(p, other[1], 12);
	}
}

/*
 * The record of @c (marker, RPC call header with an AUTH_UNIX credential
 * of @credlen bytes, COMPOUND): returns its length, *@args the offset of
 * the COMPOUND arguments.
 */
static unsigned int rtcv4_wire(__be32 *w, const struct rtcv4_call *c,
			       u32 credlen, unsigned int *args)
{
	static const u8 fh[28] = { 1, 0, 1, 0, 7, 7, 7, 7 };
	static const u8 sessionid[16] = { 0x5e, 0x55 };
	struct kunit *test = kunit_get_current_test();
	__be32 *p = w + 1;
	unsigned int i, len;

	/* The only variable-size input; the ops are bounded by the fixed part. */
	KUNIT_ASSERT_LE(test, RTCV4_FIXED_WORDS + XDR_QUADLEN(credlen),
			(unsigned int)RTCV4_WORDS);
	*p++ = cpu_to_be32(0x1234);		/* xid */
	*p++ = rpc_call;
	*p++ = cpu_to_be32(RPC_VERSION);
	*p++ = cpu_to_be32(NFS_PROGRAM);
	*p++ = cpu_to_be32(4);
	*p++ = cpu_to_be32(NFSPROC4_COMPOUND);
	*p++ = cpu_to_be32(RPC_AUTH_UNIX);
	*p++ = cpu_to_be32(credlen);
	memset(p, 0, XDR_QUADLEN(credlen) * 4);
	p += XDR_QUADLEN(credlen);
	*p++ = cpu_to_be32(RPC_AUTH_NULL);
	*p++ = 0;
	*args = (p - w) * 4;
	*p++ = 0;				/* tag */
	*p++ = cpu_to_be32(c->minor);
	*p++ = cpu_to_be32(c->opcnt);
	for (i = 0; i < c->opcnt; i++) {
		*p++ = cpu_to_be32(c->ops[i]);
		switch (c->ops[i]) {
		case OP_SEQUENCE:
			p = xdr_encode_opaque_fixed(p, sessionid, 16);
			*p++ = cpu_to_be32(1);
			*p++ = 0;
			*p++ = 0;
			*p++ = cpu_to_be32(1);
			break;
		case OP_PUTFH:
			p = xdr_encode_opaque(p, fh, sizeof(fh));
			break;
		case OP_READ:
		case OP_READ_PLUS:
			p = rtcv4_stateid(p, c->sid);
			p = xdr_encode_hyper(p, 0);
			*p++ = cpu_to_be32(RTCN_ALIGN);
			break;
		case OP_WRITE:
			p = rtcv4_stateid(p, c->sid);
			p = xdr_encode_hyper(p, 0);
			*p++ = cpu_to_be32(UNSTABLE);
			p = xdr_encode_opaque(p, "data", 4);
			break;
		case OP_GETATTR:
			*p++ = cpu_to_be32(2);
			*p++ = cpu_to_be32(c->bm[0]);
			*p++ = cpu_to_be32(c->bm[1]);
			break;
		case OP_LOOKUP:
			p = xdr_encode_opaque(p, "a", 1);
			break;
		}
	}
	/* Backstop: detects (after the stores) an op set past the fixed part. */
	KUNIT_ASSERT_LE(test, (unsigned int)(p - w), (unsigned int)RTCV4_WORDS);
	len = (p - w) * 4;
	w[0] = cpu_to_be32(RPC_LAST_STREAM_FRAGMENT | (len - 4));
	return len;
}

static void nfsd_rtc_v4_peek_parse(struct kunit *test)
{
	__be32 *w = kunit_kzalloc(test, RTCV4_WORDS * 4, GFP_KERNEL);
	struct svc_call_peek pk;
	unsigned int len, args, i;

	KUNIT_ASSERT_NOT_NULL(test, w);
	for (i = 0; i < ARRAY_SIZE(rtcv4_calls); i++) {
		const struct rtcv4_call *c = &rtcv4_calls[i];

		len = rtcv4_wire(w, c, 40, &args);
		KUNIT_ASSERT_EQ(test, svc_tcp_peek_parse(w, len, &pk), 0);
		KUNIT_EXPECT_EQ(test, pk.prog, NFS_PROGRAM);
		KUNIT_EXPECT_EQ(test, pk.vers, 4U);
		KUNIT_EXPECT_EQ(test, pk.proc, NFSPROC4_COMPOUND);
		KUNIT_EXPECT_EQ(test, pk.flavor, RPC_AUTH_UNIX);
		KUNIT_EXPECT_EQ(test, pk.minorversion, c->minor);
		KUNIT_EXPECT_EQ(test, pk.opcnt, c->opcnt);
		KUNIT_EXPECT_EQ(test, pk.ops[0], c->ops[0]);
		/* op[1] only after SEQUENCE, op[2] only after SEQUENCE, PUTFH */
		KUNIT_EXPECT_EQ(test, pk.ops[1],
				c->ops[0] == OP_SEQUENCE ? c->ops[1] : 0);
		KUNIT_EXPECT_EQ(test, pk.ops[2],
				c->ops[0] == OP_SEQUENCE ? c->ops[2] : 0);
	}
	/* Fewer bytes at hand than op[2]: the header, no opnums past them. */
	len = rtcv4_wire(w, &rtcv4_calls[0], 40, &args);
	KUNIT_ASSERT_EQ(test, svc_tcp_peek_parse(w, args + 16, &pk), 0);
	KUNIT_EXPECT_EQ(test, pk.ops[0], (u32)OP_SEQUENCE);
	KUNIT_EXPECT_EQ(test, pk.ops[1], 0U);
	KUNIT_ASSERT_EQ(test, svc_tcp_peek_parse(w, args, &pk), 0);
	KUNIT_EXPECT_EQ(test, pk.opcnt, 0U);
	KUNIT_EXPECT_EQ(test, pk.ops[0], 0U);
	/* A credential larger than RPC_MAX_AUTH_SIZE: no opnums. */
	len = rtcv4_wire(w, &rtcv4_calls[0], RTCV4_MAX_CRED, &args);
	KUNIT_ASSERT_EQ(test, svc_tcp_peek_parse(w, len, &pk), 0);
	KUNIT_EXPECT_EQ(test, pk.ops[0], 0U);
	/* A record shorter than the bytes read stops the parse at its end. */
	len = rtcv4_wire(w, &rtcv4_calls[0], 40, &args);
	w[0] = cpu_to_be32(RPC_LAST_STREAM_FRAGMENT | (args + 8 - 4));
	KUNIT_ASSERT_EQ(test, svc_tcp_peek_parse(w, len, &pk), 0);
	KUNIT_EXPECT_EQ(test, pk.ops[0], 0U);
	/* Less than a call header, or not a single-fragment call: -EAGAIN. */
	KUNIT_EXPECT_EQ(test, svc_tcp_peek_parse(w, 28, &pk), -EAGAIN);
	w[0] = cpu_to_be32(len - 4);
	KUNIT_EXPECT_EQ(test, svc_tcp_peek_parse(w, len, &pk), -EAGAIN);
	/* An NFSv3 call: its header, no COMPOUND fields. */
	len = rtcv4_wire(w, &rtcv4_calls[0], 40, &args);
	w[5] = cpu_to_be32(3);
	w[6] = cpu_to_be32(NFSPROC3_READ);
	KUNIT_ASSERT_EQ(test, svc_tcp_peek_parse(w, len, &pk), 0);
	KUNIT_EXPECT_EQ(test, pk.vers, 3U);
	KUNIT_EXPECT_EQ(test, pk.proc, (u32)NFSPROC3_READ);
	KUNIT_EXPECT_EQ(test, pk.opcnt, 0U);
	/*
	 * The header's words only: an NFSv3 call is classified (0), an
	 * NFSv4 COMPOUND asks for its opnums' window (1).
	 */
	KUNIT_EXPECT_EQ(test, svc_tcp_peek_parse(w, SVC_TCP_PEEK_HDR_WORDS * 4,
						 &pk), 0);
	len = rtcv4_wire(w, &rtcv4_calls[0], 40, &args);
	KUNIT_EXPECT_EQ(test, svc_tcp_peek_parse(w, SVC_TCP_PEEK_HDR_WORDS * 4,
						 &pk), 1);
	KUNIT_EXPECT_EQ(test, pk.ops[0], 0U);
}

static const __be32 *rtcv4_cur_wire;
static unsigned int rtcv4_cur_len, rtcv4_recvs;

/* svc_tcp_peek_call() on rtcv4_cur_wire: the header, then for v4 the window */
static int rtcv4_peek(struct svc_xprt *xprt, struct svc_call_peek *pk)
{
	__be32 w[SVC_TCP_PEEK_WORDS];
	unsigned int n = min_t(unsigned int, rtcv4_cur_len,
			       SVC_TCP_PEEK_HDR_WORDS * sizeof(*w));
	int ret;

	memcpy(w, rtcv4_cur_wire, n);
	ret = svc_tcp_peek_parse(w, n, pk);
	if (ret <= 0)
		return ret;
	n = min_t(unsigned int, rtcv4_cur_len, sizeof(w));
	memcpy(w, rtcv4_cur_wire, n);
	ret = svc_tcp_peek_parse(w, n, pk);
	return ret > 0 ? 0 : ret;
}

/* The reference: a header-only peek, as before NFSv4 opnums were peeked */
static int rtcv4_peek_hdr(struct svc_xprt *xprt, struct svc_call_peek *pk)
{
	__be32 w[SVC_TCP_PEEK_HDR_WORDS];
	unsigned int n = min_t(unsigned int, rtcv4_cur_len, sizeof(w));
	int ret;

	memcpy(w, rtcv4_cur_wire, n);
	ret = svc_tcp_peek_parse(w, n, pk);
	return ret > 0 ? 0 : ret;
}

static int rtcv4_recvfrom(struct svc_rqst *rqstp)
{
	rtcv4_recvs++;
	return 0;
}

static const struct svc_xprt_ops rtcv4_xprt_ops = {
	.xpo_peek_call	= rtcv4_peek,
	.xpo_recvfrom	= rtcv4_recvfrom,
};

static const struct svc_xprt_ops rtcv4_xprt_ops_hdr = {
	.xpo_peek_call	= rtcv4_peek_hdr,
	.xpo_recvfrom	= rtcv4_recvfrom,
};

static u64 rtcv4_step_ns(struct svc_xprt *x, unsigned int n)
{
	enum svc_rtc_reason reason;
	unsigned int i;
	u64 t0 = ktime_get_ns();

	for (i = 0; i < n; i++)
		svc_rtc_recv_step(x, &reason, NULL);
	return div_u64(ktime_get_ns() - t0, n);
}

/*
 * Cost row (MO#060133).  Each non-fast COMPOUND is declined at the peek
 * (not_fast): the work item hands the transport to a thread with nothing
 * received, so a thread receives and decodes it once (the work-item run
 * after a not_fast step receives nothing: sunrpc_svc_rtc's
 * NOT_FAST e2e case).  The fast shapes are offered.  The per-call
 * classifier time is printed against a v3 call's and the hook-off step
 * (no_hook), and each declined call against a reference peek of the
 * header's 32 bytes only (the peek before NFSv4 opnums were read: v3 pays
 * the same, v4 its window's second copy); UML timings are functional and
 * relative only, not product performance evidence.
 */
static void nfsd_rtc_v4_peek_decline(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_xprt *x = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	__be32 *w = kunit_kzalloc(test, RTCV4_WORDS * 4, GFP_KERNEL);
	__be32 *w3 = kunit_kzalloc(test, RTCV4_WORDS * 4, GFP_KERNEL);
	enum svc_rtc_reason reason;
	unsigned int i, args, len3;
	u64 ns_v4, ns_v3, ns_off, ns_v4_hdr, ns_v3_hdr;

	KUNIT_ASSERT_NOT_NULL(test, x);
	KUNIT_ASSERT_NOT_NULL(test, w);
	KUNIT_ASSERT_NOT_NULL(test, w3);
	KUNIT_ASSERT_EQ(test, svc_rtc_register(t->serv, &nfsd3_rtc_ops),
			0);
	kref_init(&x->xpt_ref);
	mutex_init(&x->xpt_mutex);
	x->xpt_server = t->serv;
	x->xpt_ops = &rtcv4_xprt_ops;
	x->xpt_net = &init_net;
	set_bit(XPT_TEMP, &x->xpt_flags);
	set_bit(XPT_DATA, &x->xpt_flags);
	set_bit(XPT_BUSY, &x->xpt_flags);
	KUNIT_ASSERT_EQ(test, svc_rtc_xprt_attach(x, GFP_KERNEL), 0);
	rtcv4_recvs = 0;

	for (i = 0; i < ARRAY_SIZE(rtcv4_calls); i++) {
		const struct rtcv4_call *c = &rtcv4_calls[i];

		rtcv4_cur_wire = w;
		rtcv4_cur_len = rtcv4_wire(w, c, 40, &args);
		reason = SVC_RTC_NR_REASONS;
		KUNIT_EXPECT_EQ_MSG(test, svc_rtc_recv_step(x, &reason, NULL),
				    c->fast ? SVC_RTC_FAST : SVC_RTC_THREAD,
				    "%s", c->name);
		if (!c->fast)
			KUNIT_EXPECT_EQ_MSG(test, reason, SVC_RTC_FB_NOT_FAST,
					    "%s", c->name);
	}
	/* A direction switched off declines its compound at the peek too. */
	rtcv4_cur_len = rtcv4_wire(w, &rtcv4_calls[5], 40, &args);
	nfsd_rtc_read_on = false;
	nfsd_rtc_write_on = true;
	reason = SVC_RTC_NR_REASONS;
	KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(x, &reason, NULL),
			SVC_RTC_THREAD);
	KUNIT_EXPECT_EQ(test, reason, SVC_RTC_FB_NOT_FAST);
	nfsd_rtc_read_on = true;
	KUNIT_EXPECT_EQ(test, rtcv4_recvs, 0U);

	/*
	 * The peek's window: op[2]'s opnum is read only within its
	 * SVC_TCP_PEEK_WORDS.  Here op[2] is word 32 + the cred's words (an
	 * AUTH_UNIX cred is 5 + N machinename + G gids words, a 28-byte fh
	 * 7 + 1): at the window's last word the compound is offered, one
	 * word further it is declined (not_fast) with nothing received.
	 */
	rtcv4_cur_len = rtcv4_wire(w, &rtcv4_read_plus,
				   (SVC_TCP_PEEK_WORDS - 33) * 4, &args);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(w[SVC_TCP_PEEK_WORDS - 1]),
			(u32)OP_READ_PLUS);
	KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(x, &reason, NULL),
			SVC_RTC_FAST);
	rtcv4_cur_len = rtcv4_wire(w, &rtcv4_read_plus,
				   (SVC_TCP_PEEK_WORDS - 32) * 4, &args);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(w[SVC_TCP_PEEK_WORDS]),
			(u32)OP_READ_PLUS);
	reason = SVC_RTC_NR_REASONS;
	KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(x, &reason, NULL),
			SVC_RTC_THREAD);
	KUNIT_EXPECT_EQ(test, reason, SVC_RTC_FB_NOT_FAST);
	KUNIT_EXPECT_EQ(test, rtcv4_recvs, 0U);

	/* Classifier cost: v4 GETATTR declined, v3 GETATTR declined, no hook */
	len3 = rtcv4_wire(w3, &rtcv4_calls[0], 40, &args);
	w3[5] = cpu_to_be32(3);
	w3[6] = cpu_to_be32(NFSPROC3_GETATTR);
	rtcv4_cur_len = rtcv4_wire(w, &rtcv4_calls[0], 40, &args);
	ns_v4 = rtcv4_step_ns(x, 100000);
	rtcv4_cur_wire = w3;
	rtcv4_cur_len = len3;
	ns_v3 = rtcv4_step_ns(x, 100000);
	x->xpt_ops = &rtcv4_xprt_ops_hdr;
	ns_v3_hdr = rtcv4_step_ns(x, 100000);
	rtcv4_cur_wire = w;
	rtcv4_cur_len = rtcv4_wire(w, &rtcv4_calls[0], 40, &args);
	ns_v4_hdr = rtcv4_step_ns(x, 100000);
	x->xpt_ops = &rtcv4_xprt_ops;
	svc_rtc_unregister(t->serv);
	ns_off = rtcv4_step_ns(x, 100000);
	reason = SVC_RTC_NR_REASONS;
	KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(x, &reason, NULL),
			SVC_RTC_THREAD);
	KUNIT_EXPECT_EQ(test, reason, SVC_RTC_FB_NO_HOOK);
	KUNIT_EXPECT_EQ(test, rtcv4_recvs, 0U);
	kunit_info(test,
		   "cost-row (UML, functional/relative only): v4 SEQ+PUTFH+GETATTR declined %llu ns/step (32-byte reference peek %llu), v3 GETATTR declined %llu ns/step (32-byte reference peek %llu), hook off %llu ns/step, work-item receives %u, second decodes 0\n",
		   ns_v4, ns_v4_hdr, ns_v3, ns_v3_hdr, ns_off, rtcv4_recvs);

	svc_rtc_xprt_stop(x);
	KUNIT_EXPECT_EQ(test, kref_read(&x->xpt_ref), 1);
	svc_rtc_xprt_detach(x);
}

/*
 * A thread receives @len bytes of @w (a record, marker first) on @x, as
 * svc_xprt_recv_call() leaves it: rq_arg's head from the xid on.
 */
static void rtcv4_note(struct kunit *test, struct svc_xprt *x,
		       const __be32 *w, unsigned int len)
{
	struct svc_rqst *r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, r);
	r->rq_arg.head[0].iov_base = (void *)(w + 1);
	r->rq_arg.head[0].iov_len = len - 4;
	svc_rtc_note_call(r, x);
}

/*
 * The thread path re-arms an NFSv4 connection (MO-014471): a non-READ
 * COMPOUND the peek declines sends the connection's calls to threads
 * (SVC_RTC_THREAD_CALLS, not diverted); a thread's receive of another
 * non-READ COMPOUND keeps them there, of SEQUENCE, PUTFH, READ diverts its
 * next receive again.  An NFSv3 READ re-arms as before.
 */
static void nfsd_rtc_v4_rearm(struct kunit *test)
{
	static const struct rtcv4_call read = {
		"seq-putfh-read", 1, 3, { OP_SEQUENCE, OP_PUTFH, OP_READ },
		{ 0, 0 }, RTCV4_SID_OPEN, true, 0 };
	struct rtcn *t = test->priv;
	struct svc_xprt *x = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	__be32 *w = kunit_kzalloc(test, RTCV4_WORDS * 4, GFP_KERNEL);
	enum svc_rtc_reason reason;
	unsigned int args, len;

	KUNIT_ASSERT_NOT_NULL(test, x);
	KUNIT_ASSERT_NOT_NULL(test, w);
	KUNIT_ASSERT_EQ(test, svc_rtc_register(t->serv, &nfsd3_rtc_ops), 0);
	kref_init(&x->xpt_ref);
	mutex_init(&x->xpt_mutex);
	x->xpt_server = t->serv;
	x->xpt_ops = &rtcv4_xprt_ops;
	x->xpt_net = &init_net;
	set_bit(XPT_TEMP, &x->xpt_flags);
	set_bit(XPT_DATA, &x->xpt_flags);
	set_bit(XPT_BUSY, &x->xpt_flags);
	KUNIT_ASSERT_EQ(test, svc_rtc_xprt_attach(x, GFP_KERNEL), 0);
	KUNIT_EXPECT_TRUE(test, svc_rtc_should_divert(x));

	/* SEQUENCE, PUTFH, GETATTR: declined at the peek, calls to threads */
	rtcv4_cur_wire = w;
	rtcv4_cur_len = len = rtcv4_wire(w, &rtcv4_calls[0], 40, &args);
	reason = SVC_RTC_NR_REASONS;
	KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(x, &reason, NULL),
			SVC_RTC_THREAD);
	KUNIT_EXPECT_EQ(test, reason, SVC_RTC_FB_NOT_FAST);
	KUNIT_EXPECT_TRUE(test, test_bit(SVC_RTC_THREAD_CALLS,
					 &x->xpt_rtc->flags));
	KUNIT_EXPECT_FALSE(test, svc_rtc_should_divert(x));

	/* A thread receives another non-READ COMPOUND: still threads */
	rtcv4_note(test, x, w, len);
	KUNIT_EXPECT_FALSE(test, svc_rtc_should_divert(x));
	/* ... and SEQUENCE, PUTFH, READ: the next receive diverts */
	len = rtcv4_wire(w, &read, 40, &args);
	rtcv4_note(test, x, w, len);
	KUNIT_EXPECT_FALSE(test, test_bit(SVC_RTC_THREAD_CALLS,
					  &x->xpt_rtc->flags));
	KUNIT_EXPECT_TRUE(test, svc_rtc_should_divert(x));

	/* NFSv3: GETATTR marks the connection, a received READ re-arms it */
	len = rtcv4_wire(w, &rtcv4_calls[0], 40, &args);
	w[5] = cpu_to_be32(3);
	w[6] = cpu_to_be32(NFSPROC3_GETATTR);
	rtcv4_cur_len = len;
	KUNIT_EXPECT_EQ(test, svc_rtc_recv_step(x, &reason, NULL),
			SVC_RTC_THREAD);
	KUNIT_EXPECT_FALSE(test, svc_rtc_should_divert(x));
	w[6] = cpu_to_be32(NFSPROC3_READ);
	rtcv4_note(test, x, w, len);
	KUNIT_EXPECT_TRUE(test, svc_rtc_should_divert(x));

	svc_rtc_unregister(t->serv);
	svc_rtc_xprt_stop(x);
	KUNIT_EXPECT_EQ(test, kref_read(&x->xpt_ref), 1);
	svc_rtc_xprt_detach(x);
}

/* The READ decoder sizes its reply by the transport's class. */
static struct svc_xprt_class rtcv4_class = {
	.xcl_name		= "rtcv4",
	.xcl_max_payload	= RPCSVC_MAXPAYLOAD_TCP,
};

/* Run @c's COMPOUND on @r as an rtc attempt; returns its args. */
static struct nfsd4_compoundargs *rtcv4_attempt(struct kunit *test,
						struct svc_rqst *r,
						const struct rtcv4_call *c,
						__be32 *w)
{
	struct nfsd4_compoundargs *args;
	struct kvec *resv = &r->rq_res.head[0];
	unsigned int len, off;

	args = kunit_kzalloc(test, sizeof(*args), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, args);
	r->rq_resp = kunit_kzalloc(test, sizeof(struct nfsd4_compoundres),
				   GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r->rq_resp);
	r->rq_argp = args;
	len = rtcv4_wire(w, c, 40, &off);
	memset(&r->rq_arg, 0, sizeof(r->rq_arg));
	r->rq_arg.head[0].iov_base = (u8 *)w + off;
	r->rq_arg.head[0].iov_len = len - off;
	r->rq_arg.len = len - off;
	r->rq_arg.buflen = len - off;
	xdr_init_decode(&r->rq_arg_stream, &r->rq_arg,
			r->rq_arg.head[0].iov_base, NULL);
	clear_bit(RQ_RTC_MISS, &r->rq_flags);
	set_bit(RQ_RTC_TRY, &r->rq_flags);
	KUNIT_ASSERT_TRUE(test, nfs4svc_decode_compoundargs(r,
							    &r->rq_arg_stream));

	r->rq_vers = 4;
	r->rq_proc = NFSPROC4_COMPOUND;
	r->rq_procinfo = nfsd4_procedure(NFSPROC4_COMPOUND);
	r->rq_next_page = &r->rq_respages[1];
	resv->iov_base = page_address(r->rq_respages[0]);
	resv->iov_len = 0;
	r->rq_res.pages = r->rq_next_page;
	r->rq_res.len = 0;
	r->rq_res.page_base = 0;
	r->rq_res.page_len = 0;
	r->rq_res.tail[0].iov_base = NULL;
	r->rq_res.tail[0].iov_len = 0;
	svcxdr_init_encode(r);
	/* As nfsd_dispatch(): a decode that missed runs nothing. */
	if (!test_bit(RQ_RTC_MISS, &r->rq_flags))
		KUNIT_EXPECT_EQ(test, (__force u32)r->rq_procinfo->pc_func(r),
				(__force u32)rpc_success);
	clear_bit(RQ_RTC_TRY, &r->rq_flags);
	return args;
}

/*
 * The compound's shape check: each decoded COMPOUND the fast path does not
 * serve misses before SEQUENCE runs, so no slot is claimed and nothing is
 * carried or encoded; a special stateid misses with v4_stateid.
 */
static void nfsd_rtc_v4_shape(struct kunit *test)
{
	struct rtcn *t = test->priv;
	struct svc_rqst *r = t->rq[1];
	struct nfsd_rtc_ctx *rc = r->rq_rtc_priv;
	void *argp = r->rq_argp, *resp = r->rq_resp;
	__be32 *w = kunit_kzalloc(test, RTCV4_WORDS * 4, GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, w);
	t->xprt.xpt_class = &rtcv4_class;
	for (i = 0; i < ARRAY_SIZE(rtcv4_calls); i++) {
		const struct rtcv4_call *c = &rtcv4_calls[i];
		struct nfsd4_compoundres *res;

		rtcv4_attempt(test, r, c, w);
		res = r->rq_resp;
		KUNIT_EXPECT_TRUE_MSG(test, test_bit(RQ_RTC_MISS, &r->rq_flags),
				      "%s", c->name);
		KUNIT_EXPECT_EQ_MSG(test, r->rq_rtc_reason, c->reason,
				    "%s", c->name);
		KUNIT_EXPECT_EQ_MSG(test, res->opcnt, 0U, "%s", c->name);
		KUNIT_EXPECT_FALSE(test, res->cstate.slot_owned);
		KUNIT_EXPECT_PTR_EQ(test, res->cstate.session, NULL);
		KUNIT_EXPECT_PTR_EQ(test, rc->v4_slot, NULL);
		KUNIT_EXPECT_PTR_EQ(test, rc->v4_ses, NULL);
		nfsd4_release_compoundargs(r);
	}
	clear_bit(RQ_RTC_MISS, &r->rq_flags);
	t->xprt.xpt_class = NULL;
	r->rq_argp = argp;
	r->rq_resp = resp;
}

static struct kunit_case nfsd_rtc_v4_cases[] = {
	KUNIT_CASE(nfsd_rtc_v4_peek_parse),
	KUNIT_CASE(nfsd_rtc_v4_peek_decline),
	KUNIT_CASE(nfsd_rtc_v4_rearm),
	KUNIT_CASE(nfsd_rtc_v4_shape),
	{}
};

static int rtcv4_suite_init(struct kunit_suite *suite)
{
	WRITE_ONCE(nfsd4_kunit_slot_ceiling, 0);
	return 0;
}

static void rtcv4_suite_exit(struct kunit_suite *suite)
{
	WRITE_ONCE(nfsd4_kunit_slot_ceiling, NFSD_MAX_SLOTS_PER_SESSION);
}

/* No case grows a session: the slot suite owns growth (RTCS_CEILING) */
static struct kunit_suite nfsd_rtc_v4_suite = {
	.name		= "sunrpc-nfsd-rtc-v4",
	.suite_init	= rtcv4_suite_init,
	.suite_exit	= rtcv4_suite_exit,
	.init		= rtcn_init,
	.exit		= rtcn_exit,
	.test_cases	= nfsd_rtc_v4_cases,
};


/*
 * The SEQUENCE slot an rtc attempt claims, against a real session: nfsd's
 * NFSv4 state comes up in init_net for the test (nfsd4_kunit_state_up()),
 * and EXCHANGE_ID and CREATE_SESSION make a client and a one-slot session
 * on a connected transport, as on a server.  Each call is decoded and run
 * as nfsd_dispatch() runs it: an attempt with RQ_RTC_TRY set ends at a
 * miss with no reply; a thread call is encoded, which ends its SEQUENCE
 * (nfsd4_sequence_done() caches the reply and frees the slot).
 */
#define RTCS_PROGRAM	0x2000f4b5
#define RTCS_PAGES	3

static const struct svc_version rtcs_version = {
	.vs_vers	= 4,
	.vs_xdrsize	= NFS4_SVC_XDRSIZE,
	.vs_hidden	= true,
};

static const struct svc_version *rtcs_versions[] = {
	[4] = &rtcs_version,
};

static struct svc_program rtcs_program = {
	.pg_prog	= RTCS_PROGRAM,
	.pg_lovers	= 4,
	.pg_hivers	= 4,
	.pg_nvers	= ARRAY_SIZE(rtcs_versions),
	.pg_vers	= rtcs_versions,
	.pg_name	= "nfsd-rtc-v4-slot-kunit",
	.pg_rpcbind_set	= svc_generic_rpcbind_set,
};

struct rtcs {
	struct kunit		*test;
	struct svc_rqst		*r;
	struct nfsd_rtc_ctx	*rc;
	struct nfsd4_session	*ses;
	struct nfsd4_slot	*slot;		/* slot 0 */
	__be32			*w;
	clientid_t		clientid;
	struct nfs4_sessionid	sessionid;
	bool			client_live;
	bool			session_live;
	/* rtcs_io_setup(): an exported file, opened; argument pages */
	struct rtcn		*t;		/* the file's I/O */
	struct vfsmount		*mnt;
	struct file		*pf;		/* holds the file's dentry */
	struct auth_domain	*dom;
	struct svc_export	*exp;
	u8			fh[NFS4_FHSIZE];
	unsigned int		fhlen;
	stateid_t		sid;		/* the OPEN's */
	u32			seq;		/* slot 0's last seqid */
	u32			cs_seq;		/* the next CREATE_SESSION's seqid */
	struct page		*apage;		/* a WRITE's payload */
	unsigned int		plen;
	__be32			*tail;		/* what follows the payload */
	unsigned int		tail_len;
	u8			*reply[2];	/* 0: thread path, 1: rtc */
	unsigned int		reply_len[2];
	u64			saved_io_cache_read;
	u64			saved_io_cache_write;
	bool			saved_rtc_read_on;
	bool			saved_rtc_write_on;
};

static void rtcs_umount(void *mnt)
{
	kern_unmount(mnt);
}

/* nfsd's own fs in init_net: a client's directory goes in its clients/. */
static void rtcs_nfsdfs(struct kunit *test)
{
	struct file_system_type *type = get_fs_type("nfsd");
	struct vfsmount *mnt;

	KUNIT_ASSERT_NOT_NULL(test, type);
	mnt = kern_mount(type);
	module_put(type->owner);
	KUNIT_ASSERT_FALSE(test, IS_ERR(mnt));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_umount, mnt),
			0);
}

static void rtcs_state_down(void *unused)
{
	nfsd4_kunit_state_down(&init_net);
}

static void rtcs_free_cred(void *data)
{
	free_svc_cred(data);
}

/* DESTROY_SESSION of @s's session, @cs naming the compound it runs in. */
static noinline_for_stack __be32
rtcs_destroy(struct rtcs *s, struct nfsd4_compound_state *cs)
{
	union nfsd4_op_u u = {};

	u.destroy_session.sessionid = s->sessionid;
	return nfsd4_kunit_destroy_session(s->r, cs, &u);
}

static void rtcs_cleanup(void *data)
{
	struct rtcs *s = data;
	struct nfsd4_compound_state cs = {};
	union nfsd4_op_u u;

	nfsd4_rtc_kunit_encode_miss = false;
	clear_bit(RQ_RTC_TRY, &s->r->rq_flags);
	clear_bit(RQ_RTC_MISS, &s->r->rq_flags);
	/* Every session reference was dropped, else DESTROY_SESSION delays. */
	if (s->session_live) {
		KUNIT_EXPECT_EQ(s->test, (__force u32)rtcs_destroy(s, &cs),
				(__force u32)nfs_ok);
	}
	if (s->client_live) {
		memset(&u, 0, sizeof(u));
		memset(&cs, 0, sizeof(cs));
		u.destroy_clientid.clientid = s->clientid;
		KUNIT_EXPECT_EQ(s->test, (__force u32)nfsd4_kunit_destroy_clientid(
					s->r, &cs, &u), (__force u32)nfs_ok);
	}
	s->r->rq_rtc_priv = NULL;
	s->r->rq_private = NULL;
}

/*
 * Decode @len bytes of COMPOUND arguments at s->w and run them, an rtc
 * attempt if @try; returns whether the call missed.
 */
static bool rtcs_run(struct rtcs *s, unsigned int len, bool try)
{
	struct kunit *test = s->test;
	struct svc_rqst *r = s->r;
	struct kvec *resv = &r->rq_res.head[0];
	unsigned int i;
	bool miss;

	memset(r->rq_argp, 0, sizeof(struct nfsd4_compoundargs));
	memset(r->rq_resp, 0, sizeof(struct nfsd4_compoundres));
	memset(&r->rq_arg, 0, sizeof(r->rq_arg));
	r->rq_arg.head[0].iov_base = s->w;
	r->rq_arg.head[0].iov_len = len;
	/* A WRITE's payload in a page and the rest in the tail, as received */
	if (s->plen) {
		r->rq_arg.pages = &s->apage;
		r->rq_arg.page_len = s->plen;
		r->rq_arg.tail[0].iov_base = s->tail;
		r->rq_arg.tail[0].iov_len = s->tail_len;
	}
	r->rq_arg.len = len + s->plen + (s->plen ? s->tail_len : 0);
	r->rq_arg.buflen = r->rq_arg.len;
	xdr_init_decode(&r->rq_arg_stream, &r->rq_arg, s->w, NULL);
	for (i = 0; i < RTCS_PAGES; i++) {
		if (!r->rq_respages[i])
			r->rq_respages[i] = alloc_page(GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, r->rq_respages[i]);
	}
	r->rq_vers = 4;
	r->rq_proc = NFSPROC4_COMPOUND;
	r->rq_procinfo = nfsd4_procedure(NFSPROC4_COMPOUND);
	r->rq_next_page = &r->rq_respages[1];
	r->rq_page_end = &r->rq_respages[RTCS_PAGES];
	resv->iov_base = page_address(r->rq_respages[0]);
	resv->iov_len = 0;
	r->rq_res.pages = r->rq_next_page;
	r->rq_res.page_mode = XDRBUF_PAGE_ARRAY;
	r->rq_res.len = 0;
	r->rq_res.page_base = 0;
	r->rq_res.page_len = 0;
	r->rq_res.tail[0].iov_base = NULL;
	r->rq_res.tail[0].iov_len = 0;
	svcxdr_init_encode(r);
	clear_bit(RQ_RTC_MISS, &r->rq_flags);
	if (try)
		set_bit(RQ_RTC_TRY, &r->rq_flags);

	KUNIT_ASSERT_TRUE(test, r->rq_procinfo->pc_decode(r,
							  &r->rq_arg_stream));
	if (!test_bit(RQ_RTC_MISS, &r->rq_flags))
		KUNIT_EXPECT_EQ(test, (__force u32)r->rq_procinfo->pc_func(r),
				(__force u32)rpc_success);
	/* I/O in flight: rtcs_complete() finishes the call. */
	if (test_bit(RQ_RTC_ASYNC, &r->rq_flags))
		return false;
	miss = test_bit(RQ_RTC_MISS, &r->rq_flags);
	if (miss)
		KUNIT_EXPECT_TRUE(test, try);
	if (!miss)
		KUNIT_EXPECT_TRUE(test, r->rq_procinfo->pc_encode(r,
							&r->rq_res_stream));
	r->rq_procinfo->pc_release(r);
	clear_bit(RQ_RTC_TRY, &r->rq_flags);
	return miss;
}

/* channel_attrs4: @slots slots, calls and replies of a page of data */
static __be32 *rtcs_channel(__be32 *p, u32 slots)
{
	*p++ = 0;
	*p++ = cpu_to_be32(2 * PAGE_SIZE);
	*p++ = cpu_to_be32(2 * PAGE_SIZE);
	*p++ = cpu_to_be32(PAGE_SIZE);
	*p++ = cpu_to_be32(8);
	*p++ = cpu_to_be32(slots);
	*p++ = 0;
	return p;
}

/* CREATE_SESSION of @slots slots for s->clientid; s->sessionid names it */
static __be32 rtcs_new_session(struct rtcs *s, u32 slots)
{
	struct nfsd4_compoundargs *args = s->r->rq_argp;
	__be32 *p = s->w;
	__be32 status;

	*p++ = 0;
	*p++ = cpu_to_be32(1);
	*p++ = cpu_to_be32(1);
	*p++ = cpu_to_be32(OP_CREATE_SESSION);
	p = xdr_encode_opaque_fixed(p, &s->clientid, sizeof(s->clientid));
	*p++ = cpu_to_be32(s->cs_seq);
	*p++ = 0;				/* flags: no back channel */
	p = rtcs_channel(p, slots);
	p = rtcs_channel(p, 1);
	*p++ = 0;				/* cb_program */
	*p++ = cpu_to_be32(1);
	*p++ = cpu_to_be32(RPC_AUTH_NULL);
	rtcs_run(s, (p - s->w) * 4, false);
	status = args->ops[0].status;
	if (status != nfs_ok)
		return status;
	s->cs_seq++;
	s->sessionid = args->ops[0].u.create_session.sessionid;
	s->session_live = true;
	s->seq = 0;
	return nfs_ok;
}

/*
 * EXCHANGE_ID for the suite's client name, verifier @verf (a new one
 * replaces a confirmed client at its CREATE_SESSION): s->clientid.
 */
static __be32 rtcs_exchange_id(struct rtcs *s, u8 verf)
{
	static const char name[] = "nfsd-rtc-v4-slot";
	u8 verifier[NFS4_VERIFIER_SIZE] = { 'r', 't', 'c', verf };
	struct nfsd4_compoundargs *args = s->r->rq_argp;
	__be32 *p = s->w;
	__be32 status;

	*p++ = 0;
	*p++ = cpu_to_be32(1);
	*p++ = cpu_to_be32(1);
	*p++ = cpu_to_be32(OP_EXCHANGE_ID);
	p = xdr_encode_opaque_fixed(p, verifier, sizeof(verifier));
	p = xdr_encode_opaque(p, name, sizeof(name) - 1);
	*p++ = 0;				/* flags */
	*p++ = cpu_to_be32(SP4_NONE);
	*p++ = 0;				/* no impl id */
	rtcs_run(s, (p - s->w) * 4, false);
	status = args->ops[0].status;
	if (status != nfs_ok)
		return status;
	s->clientid = args->ops[0].u.exchange_id.clientid;
	s->cs_seq = args->ops[0].u.exchange_id.seqid;
	s->client_live = true;
	return nfs_ok;
}

/* A new client, rtcs_exchange_id(), and a session of @slots slots */
static __be32 rtcs_new_client(struct rtcs *s, u8 verf, u32 slots)
{
	__be32 status = rtcs_exchange_id(s, verf);

	return status != nfs_ok ? status : rtcs_new_session(s, slots);
}

/* SEQUENCE (slot 0, @seqid, cachethis), PUTFH, READ; returns its length */
static unsigned int rtcs_read(struct rtcs *s, u32 seqid,
			      const struct nfs4_sessionid *sessionid)
{
	static const struct rtcv4_call c = {
		"seq-putfh-read", 1, 3, { OP_SEQUENCE, OP_PUTFH, OP_READ },
		{ 0, 0 }, RTCV4_SID_OPEN, true, 0
	};
	__be32 *w = kunit_kzalloc(s->test, RTCV4_WORDS * 4, GFP_KERNEL);
	unsigned int len, off;
	__be32 *p;

	KUNIT_ASSERT_NOT_NULL(s->test, w);
	len = rtcv4_wire(w, &c, 40, &off);
	len -= off;
	memcpy(s->w, (u8 *)w + off, len);
	p = s->w + 4;				/* tag, minor, opcnt, opnum */
	memcpy(p, sessionid, NFS4_MAX_SESSIONID_LEN);
	p += XDR_QUADLEN(NFS4_MAX_SESSIONID_LEN);
	*p++ = cpu_to_be32(seqid);
	*p++ = 0;				/* slotid */
	*p++ = 0;				/* highest slotid */
	*p++ = cpu_to_be32(1);			/* cachethis */
	return len;
}

/*
 * Slot 0 free at @seqid, nothing carried; after an attempt, its compound
 * state holds no slot or session either.
 */
static void rtcs_expect_free(struct kunit *test, struct rtcs *s, u32 seqid,
			     bool attempt)
{
	struct nfsd4_compoundres *res = s->r->rq_resp;

	KUNIT_EXPECT_EQ(test, s->slot->sl_seqid, seqid);
	KUNIT_EXPECT_EQ(test, s->slot->sl_flags & NFSD4_SLOT_INUSE, 0U);
	KUNIT_EXPECT_PTR_EQ(test, s->rc->v4_slot, NULL);
	KUNIT_EXPECT_PTR_EQ(test, s->rc->v4_ses, NULL);
	if (attempt) {
		KUNIT_EXPECT_FALSE(test, res->cstate.slot_owned);
		KUNIT_EXPECT_PTR_EQ(test, res->cstate.session, NULL);
	}
}

static void rtcs_io_init(struct kunit *test, struct rtcs *s);
static void rtcs_io_open(struct kunit *test, struct rtcs *s);

static struct rtcs *__rtcs_setup(struct kunit *test, bool io, u32 slots)
{
	struct nfsd4_compoundres *res;
	struct nfsd_kunit_env *env;
	struct nfsd4_compoundargs *args;
	struct nfsd_thread_local_info *ntli;
	struct rtcs *s;

	nfsd_kunit_env_init(test, &rtcs_program);
	env = test->priv;
	rtcs_nfsdfs(test);
	KUNIT_ASSERT_EQ(test, nfsd4_kunit_state_up(&init_net, env->serv), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_state_down,
							NULL), 0);
	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	ntli = kunit_kzalloc(test, sizeof(*ntli), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_NOT_NULL(test, ntli);
	s->rc = kunit_kzalloc(test, sizeof(*s->rc), GFP_KERNEL);
	s->w = kunit_kzalloc(test, RTCV4_WORDS * 4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->rc);
	KUNIT_ASSERT_NOT_NULL(test, s->w);
	s->test = test;
	s->r = nfsd_kunit_rqst(test);
	s->rc->rqstp = s->r;
	s->r->rq_rtc_priv = s->rc;
	s->r->rq_private = ntli;
	s->r->rq_prot = IPPROTO_TCP;
	s->r->rq_cred.cr_uid = current_uid();
	s->r->rq_cred.cr_gid = current_gid();
	s->r->rq_cred.cr_group_info = get_current_groups();
	s->r->rq_cred.cr_flavor = RPC_AUTH_UNIX;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_free_cred,
							&s->r->rq_cred), 0);
	/* Torn down after rtcs_cleanup() has destroyed the client's state */
	if (io)
		rtcs_io_init(test, s);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_cleanup, s),
			0);
	args = s->r->rq_argp;
	KUNIT_ASSERT_EQ(test, (__force u32)rtcs_new_client(s, 0, slots),
			(__force u32)nfs_ok);

	/* A first call on slot 0 (seqid 1) caches a reply: the slot is set. */
	nfsd4_rtc_kunit_slot_stores = 0;
	KUNIT_ASSERT_FALSE(test, rtcs_run(s, rtcs_read(s, 1, &s->sessionid),
					  false));
	res = s->r->rq_resp;
	KUNIT_ASSERT_EQ(test, (__force u32)args->ops[0].status,
			(__force u32)nfs_ok);
	KUNIT_ASSERT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	s->ses = res->cstate.session;
	s->slot = res->cstate.slot;
	KUNIT_ASSERT_NOT_NULL(test, s->slot);
	nfsd4_rtc_kunit_slot_stores = 0;
	rtcs_expect_free(test, s, 1, false);
	s->seq = 1;
	if (io)
		rtcs_io_open(test, s);
	return s;
}

static struct rtcs *rtcs_setup(struct kunit *test)
{
	return __rtcs_setup(test, false, 1);
}

/* A session of @slots slots, slot 0 set as rtcs_setup() leaves it */
static struct rtcs *rtcs_setup_slots(struct kunit *test, u32 slots)
{
	struct rtcs *s = __rtcs_setup(test, false, slots);

	KUNIT_ASSERT_EQ(test, s->ses->se_fchannel.maxreqs, slots);
	return s;
}

/*
 * A miss after SEQUENCE claimed the slot: the slot (in use, seqid taken)
 * and the session reference go to the rtc context, nothing is cached; the
 * thread rerun takes them and caches its reply once, and a retransmission
 * is answered from that cache with no second store.
 */
static void nfsd_rtc_v4_slot_carry(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct nfsd4_compoundargs *args = s->r->rq_argp;
	struct nfsd4_compoundres *res = s->r->rq_resp;
	unsigned int len = rtcs_read(s, 2, &s->sessionid);
	__be32 status;

	KUNIT_ASSERT_TRUE(test, rtcs_run(s, len, true));
	KUNIT_EXPECT_EQ(test, s->r->rq_rtc_reason, SVC_RTC_FB_V4_SHAPE);
	KUNIT_EXPECT_PTR_EQ(test, s->rc->v4_slot, s->slot);
	KUNIT_EXPECT_PTR_EQ(test, s->rc->v4_ses, s->ses);
	KUNIT_EXPECT_EQ(test, s->slot->sl_seqid, 2U);
	KUNIT_EXPECT_NE(test, s->slot->sl_flags & NFSD4_SLOT_INUSE, 0U);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 0U);

	KUNIT_EXPECT_FALSE(test, rtcs_run(s, len, false));
	KUNIT_EXPECT_EQ(test, (__force u32)args->ops[0].status,
			(__force u32)nfs_ok);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	KUNIT_EXPECT_NE(test, s->slot->sl_flags & NFSD4_SLOT_CACHED, 0U);
	rtcs_expect_free(test, s, 2, false);
	status = res->cstate.status;		/* PUTFH's: no export here */

	/* The retransmission: the cached reply, no store, slot free. */
	KUNIT_EXPECT_FALSE(test, rtcs_run(s, len, false));
	KUNIT_EXPECT_EQ(test, (__force u32)args->ops[0].status,
			(__force u32)status);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	rtcs_expect_free(test, s, 2, false);
}

/*
 * A carry no rerun took (rqst_done's nfsd4_rtc_carry_release()) puts the
 * slot back exactly as before the attempt's claim (seqid, flags with
 * REUSED and CACHED, generation): the retransmission runs as a new request
 * on a thread, as if the attempt never ran, and is cached once.
 */
static void nfsd_rtc_v4_slot_release(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct nfsd4_compoundargs *args = s->r->rq_argp;
	unsigned int len = rtcs_read(s, 2, &s->sessionid);
	u16 gen;
	u8 flags;

	/* Fields the claim changes, set so their restore shows */
	s->slot->sl_flags |= NFSD4_SLOT_REUSED;
	s->slot->sl_generation = s->ses->se_slot_gen + 1;
	gen = s->slot->sl_generation;
	flags = s->slot->sl_flags;
	KUNIT_ASSERT_NE(test, flags & NFSD4_SLOT_CACHED, 0);

	KUNIT_ASSERT_TRUE(test, rtcs_run(s, len, true));
	KUNIT_ASSERT_PTR_EQ(test, s->rc->v4_slot, s->slot);
	KUNIT_EXPECT_EQ(test, s->slot->sl_seqid, 2U);
	nfsd4_rtc_carry_release(s->r);
	KUNIT_EXPECT_EQ(test, s->slot->sl_flags, flags);
	KUNIT_EXPECT_EQ(test, s->slot->sl_generation, gen);
	rtcs_expect_free(test, s, 1, true);

	KUNIT_EXPECT_FALSE(test, rtcs_run(s, len, false));
	KUNIT_EXPECT_EQ(test, (__force u32)args->ops[0].status,
			(__force u32)nfs_ok);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	KUNIT_EXPECT_NE(test, s->slot->sl_flags & NFSD4_SLOT_CACHED, 0U);
	rtcs_expect_free(test, s, 2, false);
}

/*
 * A carried rerun whose SEQUENCE fails (too many ops for the session)
 * answers that error as the thread path would, and the slot goes back to
 * its state before the attempt's claim: the retransmission then runs and
 * is cached once.
 */
static void nfsd_rtc_v4_slot_rerun_seq_error(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct nfsd4_compoundargs *args = s->r->rq_argp;
	unsigned int len = rtcs_read(s, 2, &s->sessionid);
	u32 maxops = s->ses->se_fchannel.maxops;
	u8 flags = s->slot->sl_flags;

	KUNIT_ASSERT_TRUE(test, rtcs_run(s, len, true));
	KUNIT_ASSERT_PTR_EQ(test, s->rc->v4_slot, s->slot);
	s->ses->se_fchannel.maxops = 2;
	KUNIT_EXPECT_FALSE(test, rtcs_run(s, len, false));
	s->ses->se_fchannel.maxops = maxops;
	KUNIT_EXPECT_EQ(test, (__force u32)args->ops[0].status,
			(__force u32)nfserr_too_many_ops);
	KUNIT_EXPECT_EQ(test, s->slot->sl_flags, flags);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 0U);
	rtcs_expect_free(test, s, 1, false);

	KUNIT_EXPECT_FALSE(test, rtcs_run(s, len, false));
	KUNIT_EXPECT_EQ(test, (__force u32)args->ops[0].status,
			(__force u32)nfs_ok);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	rtcs_expect_free(test, s, 2, false);
}

/*
 * A SEQUENCE error on an attempt (a misordered seqid, an unknown session,
 * a retransmission of the cached reply) misses with v4_seq and claims
 * nothing: no carry, no session reference, the slot as it was.
 */
static void nfsd_rtc_v4_slot_seq_error(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct nfs4_sessionid bad = s->sessionid;
	u32 seqids[] = { 7, 2, 1 };
	unsigned int i;

	bad.data[0] ^= 0xff;
	for (i = 0; i < ARRAY_SIZE(seqids); i++) {
		KUNIT_ASSERT_TRUE(test, rtcs_run(s, rtcs_read(s, seqids[i],
				  i == 1 ? &bad : &s->sessionid), true));
		KUNIT_EXPECT_EQ_MSG(test, s->r->rq_rtc_reason,
				    SVC_RTC_FB_V4_SEQ, "seqid %u", seqids[i]);
		rtcs_expect_free(test, s, 1, true);
	}
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 0U);
}

/*
 * The attempt allocates no connection: on a transport not bound to the
 * session (its first SEQUENCE there) it misses, v4_seq, before the claim;
 * the thread call on the bound transport claims the slot itself.
 */
static void nfsd_rtc_v4_slot_conn_unbound(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct svc_xprt *xprt = s->r->rq_xprt;
	struct svc_xprt *other = kunit_kmalloc(test, sizeof(*other),
					       GFP_KERNEL);
	unsigned int len = rtcs_read(s, 2, &s->sessionid);

	KUNIT_ASSERT_NOT_NULL(test, other);
	memcpy(other, xprt, sizeof(*other));
	/* a real transport starts uncached (svc_xprt_init() zeroes it) */
	atomic64_set(&other->xpt_nfsd4_conn_gen, 0);
	s->r->rq_xprt = other;
	KUNIT_EXPECT_TRUE(test, rtcs_run(s, len, true));
	s->r->rq_xprt = xprt;
	KUNIT_EXPECT_EQ(test, s->r->rq_rtc_reason, SVC_RTC_FB_V4_SEQ);
	rtcs_expect_free(test, s, 1, true);
	KUNIT_EXPECT_FALSE(test, rtcs_run(s, len, false));
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	rtcs_expect_free(test, s, 2, false);
}

/* Word of op[2]'s opnum in rtcs_read(): header, SEQUENCE, PUTFH of 28 */
#define RTCS_OP2	(4 + XDR_QUADLEN(NFS4_MAX_SESSIONID_LEN) + 4 + 2 + 7)

/*
 * The decoder on an attempt allocates nothing: an op outside the fast
 * shapes is not decoded (its decoder may allocate), and a decode that
 * would copy out of the scratch buffer misses instead; both v4_shape,
 * nothing claimed.
 */
static void nfsd_rtc_v4_decode_nowait(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct nfsd4_compoundargs *args = s->r->rq_argp;
	unsigned int len = rtcs_read(s, 2, &s->sessionid);

	KUNIT_ASSERT_EQ(test, be32_to_cpu(s->w[RTCS_OP2]), (u32)OP_READ);
	s->w[RTCS_OP2] = cpu_to_be32(OP_SETATTR);
	KUNIT_ASSERT_TRUE(test, rtcs_run(s, len, true));
	KUNIT_EXPECT_EQ(test, s->r->rq_rtc_reason, SVC_RTC_FB_V4_SHAPE);
	KUNIT_EXPECT_PTR_EQ(test, args->to_free, NULL);
	rtcs_expect_free(test, s, 1, true);

	memset(args, 0, sizeof(*args));
	args->rqstp = s->r;
	args->xdr = &s->r->rq_arg_stream;
	set_bit(RQ_RTC_TRY, &s->r->rq_flags);
	clear_bit(RQ_RTC_MISS, &s->r->rq_flags);
	KUNIT_EXPECT_PTR_EQ(test, nfsd4_kunit_savemem(args,
				args->xdr->scratch.iov_base, 8), NULL);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_RTC_MISS, &s->r->rq_flags));
	KUNIT_EXPECT_EQ(test, s->r->rq_rtc_reason, SVC_RTC_FB_V4_SHAPE);
	KUNIT_EXPECT_PTR_EQ(test, args->to_free, NULL);
	clear_bit(RQ_RTC_TRY, &s->r->rq_flags);
	clear_bit(RQ_RTC_MISS, &s->r->rq_flags);
}

/*
 * The I/O fixture (rtcs_io_setup()): a file on a pseudo fs with export
 * ops, exported through init_net's expkey and export caches as mountd
 * would answer (FSID_NUM, no_subtree_check), on a file cache that is up,
 * opened for read and write by a real OPEN (CLAIM_FH, no delegation), with
 * io_cache_read and io_cache_write direct.  The file's read_iter and
 * write_iter are the NFSv3 suite's (struct rtcn): synchronous, deferred
 * (RTCN_ASYNC) or -EAGAIN under IOCB_NOWAIT (RTCN_EAGAIN).
 */
#define RTCS_FSID	7
#define RTCS_EX_FLAGS	(NFSEXP_NOSUBTREECHECK | NFSEXP_INSECURE_PORT | \
			 NFSEXP_FSID)
#define RTCS_REPLY	(4 * PAGE_SIZE)
/* Byte offset of SEQUENCE's sr_status_flags in a COMPOUND reply */
#define RTCS_SEQ_FLAGS	(4 * (3 + 2 + XDR_QUADLEN(NFS4_MAX_SESSIONID_LEN) + 4))
/* Byte offset of a SEQUENCE, PUTFH, READ reply's data */
#define RTCS_READ_DATA	(RTCS_SEQ_FLAGS + 4 + 8 + 16)

static struct dentry *rtcs_dentry;	/* what the fixture's handles decode to */

static struct dentry *rtcs_fh_to_dentry(struct super_block *sb,
					struct fid *fid, int fh_len,
					int fh_type)
{
	return rtcs_dentry ? dget(rtcs_dentry) : ERR_PTR(-ESTALE);
}

static const struct export_operations rtcs_export_ops = {
	.encode_fh	= generic_encode_ino32_fh,
	.fh_to_dentry	= rtcs_fh_to_dentry,
};

static int rtcs_init_fs_context(struct fs_context *fc)
{
	struct pseudo_fs_context *ctx = init_pseudo(fc, ANON_INODE_FS_MAGIC);

	if (!ctx)
		return -ENOMEM;
	ctx->eops = &rtcs_export_ops;
	return 0;
}

static struct file_system_type rtcs_fs_type = {
	.owner		= THIS_MODULE,
	.name		= "nfsd_rtc_v4_kunit",
	.init_fs_context = rtcs_init_fs_context,
	.kill_sb	= kill_anon_super,
};

/* A local fs's ->getattr: the inode, and its direct I/O alignment */
static int rtcs_getattr(const struct mnt_idmap *idmap,
			const struct path *path, struct kstat *stat,
			u32 request_mask,
			unsigned int query_flags)
{
	generic_fillattr(idmap, request_mask, d_inode(path->dentry), stat);
	stat->result_mask |= STATX_DIOALIGN;
	stat->dio_mem_align = RTCN_ALIGN;
	stat->dio_offset_align = RTCN_ALIGN;
	return 0;
}

static const struct inode_operations rtcs_iops = {
	.getattr	= rtcs_getattr,
};

static int rtcs_fopen(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	file->f_mode |= FMODE_NOWAIT;
	return 0;
}

static const struct file_operations rtcs_fops = {
	.open		= rtcs_fopen,
	.read_iter	= rtcn_read_iter,
	.write_iter	= rtcn_write_iter,
};

static void rtcs_io_umount(void *data)
{
	struct rtcs *s = data;

	rtcs_dentry = NULL;
	if (s->pf)
		fput(s->pf);
	flush_delayed_fput();
	kern_unmount(s->mnt);
}

static void rtcs_dom_put(void *dom)
{
	auth_domain_put(dom);
}

static void rtcs_io_purge(void *data)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs *s = data;

	s->r->rq_client = NULL;
	cache_purge(nn->svc_expkey_cache);
	cache_purge(nn->svc_export_cache);
}

static void rtcs_fcache_down(void *unused)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);

	mutex_lock(&nn->nfsd_mutex);
	mutex_lock(&nfsd_global_mutex);
	nfs4_state_shutdown();
	nfsd_file_cache_shutdown_net(&init_net);
	nfsd_file_cache_shutdown();
	mutex_unlock(&nfsd_global_mutex);
	mutex_unlock(&nn->nfsd_mutex);
}

static void rtcs_io_restore(void *data)
{
	struct rtcs *s = data;

	nfsd4_rtc_kunit_post_write_miss = false;
	nfsd_io_cache_read = s->saved_io_cache_read;
	nfsd_io_cache_write = s->saved_io_cache_write;
	nfsd_rtc_read_on = s->saved_rtc_read_on;
	nfsd_rtc_write_on = s->saved_rtc_write_on;
	/* fh_verify()'s nfsd_setuser() overrode this thread's creds. */
	put_cred(revert_creds(get_cred(current_real_cred())));
	__free_page(s->apage);
}

/* The file, its export and the file cache; before rtcs_cleanup(). */
static void rtcs_io_init(struct kunit *test, struct rtcs *s)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct svc_expkey ekey = { }, *ek;
	struct svc_export xkey = { }, *exp;
	struct inode *inode;
	struct svc_fh fh;
	struct path root;
	unsigned int i;
	u8 *a;
	int ret;

	s->t = kunit_kzalloc(test, sizeof(*s->t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->t);
	s->t->test = test;
	s->t->data = kunit_kmalloc(test, RTCN_SIZE, GFP_KERNEL);
	s->t->wdata = kunit_kzalloc(test, RTCN_SIZE, GFP_KERNEL);
	s->tail = kunit_kzalloc(test, 16 * 4, GFP_KERNEL);
	s->reply[0] = kunit_kzalloc(test, RTCS_REPLY, GFP_KERNEL);
	s->reply[1] = kunit_kzalloc(test, RTCS_REPLY, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->t->data);
	KUNIT_ASSERT_NOT_NULL(test, s->t->wdata);
	KUNIT_ASSERT_NOT_NULL(test, s->tail);
	KUNIT_ASSERT_NOT_NULL(test, s->reply[0]);
	KUNIT_ASSERT_NOT_NULL(test, s->reply[1]);
	for (i = 0; i < RTCN_SIZE; i++)
		s->t->data[i] = (u8)(i * 31U + 7U);

	s->mnt = kern_mount(&rtcs_fs_type);
	KUNIT_ASSERT_FALSE(test, IS_ERR(s->mnt));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_io_umount,
							s), 0);
	KUNIT_ASSERT_EQ(test, sb_init_dio_done_wq(s->mnt->mnt_sb), 0);
	inode = alloc_anon_inode(s->mnt->mnt_sb);
	KUNIT_ASSERT_FALSE(test, IS_ERR(inode));
	inode->i_mode = S_IFREG | 0644;
	inode->i_op = &rtcs_iops;
	inode->i_fop = &rtcs_fops;
	inode->i_private = s->t;
	i_size_write(inode, RTCN_SIZE);
	s->pf = alloc_file_pseudo(inode, s->mnt, "nfsd-rtc-v4-io", O_RDWR,
				  &rtcs_fops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(s->pf));
	s->pf->private_data = s->t;
	rtcs_dentry = s->pf->f_path.dentry;

	/* What mountd answers: fsid 7 of this client is the fs's root ... */
	s->dom = unix_domain_find("nfsd-rtc-v4-io");
	KUNIT_ASSERT_NOT_NULL(test, s->dom);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_dom_put,
							s->dom), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_io_purge,
							s), 0);
	root.mnt = s->mnt;
	root.dentry = s->mnt->mnt_root;
	ekey.ek_client = s->dom;
	ekey.ek_fsidtype = FSID_NUM;
	ekey.ek_fsid[0] = RTCS_FSID;
	ek = svc_expkey_lookup(nn->svc_expkey_cache, &ekey);
	KUNIT_ASSERT_NOT_NULL(test, ek);
	ekey.h.expiry_time = seconds_since_boot() + 3600;
	ekey.ek_path = root;
	ek = svc_expkey_update(nn->svc_expkey_cache, &ekey, ek);
	KUNIT_ASSERT_NOT_NULL(test, ek);
	cache_put(&ek->h, nn->svc_expkey_cache);
	/* ... exported to it, sync, with fsid=7. */
	xkey.ex_client = s->dom;
	xkey.ex_path = root;
	xkey.cd = nn->svc_export_cache;
	exp = svc_export_lookup(&xkey);
	KUNIT_ASSERT_NOT_NULL(test, exp);
	xkey.ex_flags = RTCS_EX_FLAGS;
	xkey.ex_fsid = RTCS_FSID;
	xkey.ex_xprtsec_modes = NFSEXP_XPRTSEC_ALL;
	/* As svc_export_parse() leaves it: no read_io=/write_io=. */
	xkey.ex_read_io = NFSD_IO_DEFAULT;
	xkey.ex_write_io = NFSD_IO_DEFAULT;
	xkey.h.expiry_time = seconds_since_boot() + 3600;
	exp = svc_export_update(&xkey, exp);
	KUNIT_ASSERT_NOT_NULL(test, exp);
	s->exp = exp;			/* the hash keeps it */
	exp_put(exp);

	/* What nfsd_startup_generic() brings up: the file caches */
	mutex_lock(&nn->nfsd_mutex);
	mutex_lock(&nfsd_global_mutex);
	ret = nfsd_file_cache_init();
	if (!ret)
		ret = nfsd_file_cache_start_net(&init_net);
	if (!ret) {
		ret = nfs4_state_start();
		if (ret)
			nfsd_file_cache_shutdown();
	}
	mutex_unlock(&nfsd_global_mutex);
	mutex_unlock(&nn->nfsd_mutex);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_fcache_down,
							NULL), 0);

	s->apage = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->apage);
	a = page_address(s->apage);
	for (i = 0; i < PAGE_SIZE; i++)
		a[i] = (u8)(i * 5U + 3U);
	s->saved_io_cache_read = nfsd_io_cache_read;
	s->saved_io_cache_write = nfsd_io_cache_write;
	s->saved_rtc_read_on = nfsd_rtc_read_on;
	s->saved_rtc_write_on = nfsd_rtc_write_on;
	nfsd_io_cache_read = NFSD_IO_DIRECT;
	nfsd_io_cache_write = NFSD_IO_DIRECT;
	nfsd_rtc_read_on = true;
	nfsd_rtc_write_on = true;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_io_restore,
							s), 0);

	fh_init(&fh, NFS4_FHSIZE);
	KUNIT_ASSERT_EQ(test, (__force u32)fh_compose(&fh, s->exp, rtcs_dentry,
						      NULL),
			(__force u32)nfs_ok);
	s->fhlen = fh.fh_handle.fh_size;
	memcpy(s->fh, fh.fh_handle.fh_raw, s->fhlen);
	fh_put(&fh);
}

/*
 * COMPOUND v4.1 header, SEQUENCE (slot 0, @seqid, not cachethis, as the
 * Linux client sends READ and WRITE), PUTFH
 */
static __be32 *rtcs_seq_putfh(struct rtcs *s, u32 seqid, u32 opcnt)
{
	__be32 *p = s->w;

	*p++ = 0;
	*p++ = cpu_to_be32(1);
	*p++ = cpu_to_be32(opcnt);
	*p++ = cpu_to_be32(OP_SEQUENCE);
	p = xdr_encode_opaque_fixed(p, &s->sessionid, NFS4_MAX_SESSIONID_LEN);
	*p++ = cpu_to_be32(seqid);
	*p++ = 0;
	*p++ = 0;
	*p++ = 0;
	*p++ = cpu_to_be32(OP_PUTFH);
	return xdr_encode_opaque(p, s->fh, s->fhlen);
}

static __be32 *rtcs_put_stateid(__be32 *p, const stateid_t *sid)
{
	*p++ = cpu_to_be32(sid->si_generation);
	return xdr_encode_opaque_fixed(p, &sid->si_opaque,
				       sizeof(sid->si_opaque));
}

static void rtcs_expect_ok(struct kunit *test, struct rtcs *s, u32 opcnt)
{
	struct nfsd4_compoundargs *args = s->r->rq_argp;
	struct nfsd4_compoundres *res = s->r->rq_resp;
	unsigned int i;

	KUNIT_EXPECT_EQ(test, res->opcnt, opcnt);
	for (i = 0; i < opcnt; i++)
		KUNIT_EXPECT_EQ_MSG(test, (__force u32)args->ops[i].status,
				    (__force u32)nfs_ok, "op %u", i);
}

/* CLOSE the open, else DESTROY_CLIENTID finds the client busy */
static void rtcs_io_close(void *data)
{
	struct rtcs *s = data;
	struct nfsd4_compoundargs *args = s->r->rq_argp;
	__be32 *p;

	clear_bit(RQ_RTC_TRY, &s->r->rq_flags);
	s->t->mode = RTCN_SYNC;
	p = rtcs_seq_putfh(s, s->slot->sl_seqid + 1, 3);
	*p++ = cpu_to_be32(OP_CLOSE);
	*p++ = 0;
	p = rtcs_put_stateid(p, &s->sid);
	s->plen = 0;
	KUNIT_EXPECT_FALSE(s->test, rtcs_run(s, (p - s->w) * 4, false));
	KUNIT_EXPECT_EQ(s->test, (__force u32)args->ops[2].status,
			(__force u32)nfs_ok);
}

/* A real OPEN of the file, by its handle: the open stateid for I/O */
static void rtcs_io_open(struct kunit *test, struct rtcs *s)
{
	struct nfsd4_compoundargs *args = s->r->rq_argp;
	__be32 *p;

	/*
	 * The client, from here on: setup's first call has a handle of no
	 * export, whose lookup would upcall (this cache has no mountd).
	 */
	s->r->rq_client = s->dom;

	/* RECLAIM_COMPLETE (not one fs): a new OPEN is no longer refused. */
	p = rtcs_seq_putfh(s, ++s->seq, 2);
	p = s->w + 3 + 1 + XDR_QUADLEN(NFS4_MAX_SESSIONID_LEN) + 4;
	*p++ = cpu_to_be32(OP_RECLAIM_COMPLETE);
	*p++ = 0;
	s->plen = 0;
	KUNIT_ASSERT_FALSE(test, rtcs_run(s, (p - s->w) * 4, false));
	rtcs_expect_ok(test, s, 2);

	p = rtcs_seq_putfh(s, ++s->seq, 3);
	*p++ = cpu_to_be32(OP_OPEN);
	*p++ = 0;				/* seqid */
	*p++ = cpu_to_be32(NFS4_SHARE_ACCESS_BOTH | NFS4_SHARE_WANT_NO_DELEG);
	*p++ = 0;				/* deny none */
	p = xdr_encode_opaque_fixed(p, &s->clientid, sizeof(s->clientid));
	p = xdr_encode_opaque(p, "rtc-v4-owner", 12);
	*p++ = cpu_to_be32(NFS4_OPEN_NOCREATE);
	*p++ = cpu_to_be32(NFS4_OPEN_CLAIM_FH);
	s->plen = 0;
	KUNIT_ASSERT_FALSE(test, rtcs_run(s, (p - s->w) * 4, false));
	rtcs_expect_ok(test, s, 3);
	KUNIT_ASSERT_EQ(test, (__force u32)args->ops[2].status,
			(__force u32)nfs_ok);
	s->sid = args->ops[2].u.open.op_stateid;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_io_close,
							s), 0);
	KUNIT_ASSERT_EQ(test, nfsd4_rtc_kunit_slot_stores, 2U);
	nfsd4_rtc_kunit_slot_stores = 0;
}

static struct rtcs *rtcs_io_setup(struct kunit *test)
{
	return __rtcs_setup(test, true, 1);
}

/* WRITE of the payload page at @offset [+ GETATTR of the client's mask] */
static unsigned int rtcs_write(struct rtcs *s, u32 seqid, loff_t offset,
			       bool getattr, const stateid_t *sid)
{
	__be32 *p = rtcs_seq_putfh(s, seqid, getattr ? 4 : 3);
	__be32 *q = s->tail;

	*p++ = cpu_to_be32(OP_WRITE);
	p = rtcs_put_stateid(p, sid ? sid : &s->sid);
	p = xdr_encode_hyper(p, offset);
	*p++ = cpu_to_be32(UNSTABLE);
	*p++ = cpu_to_be32(PAGE_SIZE);
	s->plen = PAGE_SIZE;
	if (getattr) {
		/* The Linux client's WRITE cache_consistency_bitmask */
		*q++ = cpu_to_be32(OP_GETATTR);
		*q++ = cpu_to_be32(2);
		*q++ = cpu_to_be32(FATTR4_WORD0_CHANGE | FATTR4_WORD0_SIZE);
		*q++ = cpu_to_be32(FATTR4_WORD1_TIME_METADATA |
				   FATTR4_WORD1_TIME_MODIFY);
	}
	s->tail_len = (q - s->tail) * 4;
	return (p - s->w) * 4;
}

static unsigned int rtcs_rd(struct rtcs *s, u32 seqid, loff_t offset,
			    u32 count, const stateid_t *sid)
{
	__be32 *p = rtcs_seq_putfh(s, seqid, 3);

	*p++ = cpu_to_be32(OP_READ);
	p = rtcs_put_stateid(p, sid ? sid : &s->sid);
	p = xdr_encode_hyper(p, offset);
	*p++ = cpu_to_be32(count);
	s->plen = 0;
	s->tail_len = 0;
	return (p - s->w) * 4;
}

static void rtcs_capture(struct rtcs *s, unsigned int i)
{
	struct xdr_buf *res = &s->r->rq_res;

	KUNIT_ASSERT_LE(s->test, res->len, RTCS_REPLY);
	KUNIT_ASSERT_GT(s->test, res->len, RTCS_SEQ_FLAGS + 4);
	KUNIT_ASSERT_EQ(s->test, read_bytes_from_xdr_buf(res, 0, s->reply[i],
							 res->len), 0);
	s->reply_len[i] = res->len;
}

/*
 * The two replies are the same bytes.  sr_status_flags alone is masked:
 * SEQ4_STATUS_CB_PATH_DOWN follows the callback probe CREATE_SESSION
 * queued, which runs on a workqueue between the two calls.
 */
static void rtcs_expect_same(struct kunit *test, struct rtcs *s)
{
	KUNIT_ASSERT_EQ(test, s->reply_len[0], s->reply_len[1]);
	memset(s->reply[0] + RTCS_SEQ_FLAGS, 0, 4);
	memset(s->reply[1] + RTCS_SEQ_FLAGS, 0, 4);
	KUNIT_EXPECT_EQ(test, memcmp(s->reply[0], s->reply[1],
				     s->reply_len[0]), 0);
}

/* Finish an rtc call whose I/O was deferred, as the work item does. */
static void rtcs_complete(struct kunit *test, struct rtcs *s)
{
	KUNIT_ASSERT_TRUE(test, test_bit(RQ_RTC_ASYNC, &s->r->rq_flags));
	KUNIT_ASSERT_PTR_EQ(test, s->t->pending, &s->rc->kiocb);
	s->t->pending = NULL;
	s->rc->res = s->t->res;
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_complete(s->r), 1);
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_RTC_MISS, &s->r->rq_flags));
	s->r->rq_procinfo->pc_release(s->r);
	clear_bit(RQ_RTC_TRY, &s->r->rq_flags);
}

/* The payload landed at @offset, the rest of the file is untouched. */
static void rtcs_expect_written(struct kunit *test, struct rtcs *s,
				loff_t offset)
{
	u8 *w = s->t->wdata;

	KUNIT_EXPECT_EQ(test, memcmp(w + offset, page_address(s->apage),
				     PAGE_SIZE), 0);
	KUNIT_EXPECT_NULL(test, memchr_inv(w, 0, offset));
	KUNIT_EXPECT_NULL(test, memchr_inv(w + offset + PAGE_SIZE, 0,
					   RTCN_SIZE - offset - PAGE_SIZE));
}

/*
 * One call on a thread, then the same call (slot 0 back at the seqid
 * before it) as an rtc attempt, @mode for its I/O: the attempt is served
 * on the work item, and both replies are the same bytes.  Each caches its
 * reply once.
 */
static void rtcs_pair(struct kunit *test, struct rtcs *s, unsigned int len,
		      u32 opcnt, int mode, bool write)
{
	unsigned int calls;

	nfsd4_rtc_kunit_slot_stores = 0;
	KUNIT_ASSERT_FALSE(test, rtcs_run(s, len, false));
	rtcs_expect_ok(test, s, opcnt);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	rtcs_capture(s, 0);
	rtcs_expect_free(test, s, s->seq, false);

	if (write)
		memset(s->t->wdata, 0, RTCN_SIZE);
	s->slot->sl_seqid = s->seq - 1;
	s->t->mode = mode;
	calls = s->t->calls;
	nfsd4_rtc_kunit_slot_stores = 0;
	KUNIT_ASSERT_FALSE(test, rtcs_run(s, len, true));
	if (mode == RTCN_ASYNC)
		rtcs_complete(test, s);
	s->t->mode = RTCN_SYNC;
	rtcs_expect_ok(test, s, opcnt);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	KUNIT_EXPECT_EQ(test, s->t->calls, calls + 1);
	KUNIT_EXPECT_TRUE(test, s->t->flags & IOCB_NOWAIT);
	KUNIT_EXPECT_TRUE(test, s->t->flags & IOCB_DIRECT);
	rtcs_capture(s, 1);
	rtcs_expect_free(test, s, s->seq, false);
	rtcs_expect_same(test, s);
}

/* SEQUENCE, PUTFH, WRITE [, GETATTR]: served, byte-identical, written */
static void nfsd_rtc_v4_write_hit(struct kunit *test)
{
	struct rtcs *s = rtcs_io_setup(test);
	static const int modes[] = { RTCN_SYNC, RTCN_ASYNC };
	unsigned int m, g;

	for (m = 0; m < ARRAY_SIZE(modes); m++)
		for (g = 0; g < 2; g++) {
			unsigned int len = rtcs_write(s, ++s->seq, PAGE_SIZE,
						      g, NULL);

			rtcs_pair(test, s, len, 3 + g, modes[m], true);
			rtcs_expect_written(test, s, PAGE_SIZE);
		}
}

/* SEQUENCE, PUTFH, READ: served and byte-identical, at and before EOF */
static void nfsd_rtc_v4_read_hit(struct kunit *test)
{
	struct rtcs *s = rtcs_io_setup(test);
	static const struct { loff_t off; u32 count, n, eof; } c[] = {
		{ PAGE_SIZE, PAGE_SIZE, PAGE_SIZE, 0 },
		{ 3 * PAGE_SIZE, RTCN_ALIGN, RTCN_SIZE - 3 * PAGE_SIZE, 1 },
	};
	static const int modes[] = { RTCN_SYNC, RTCN_ASYNC };
	unsigned int i, m;
	__be32 *w;

	for (m = 0; m < ARRAY_SIZE(modes); m++)
		for (i = 0; i < ARRAY_SIZE(c); i++) {
			rtcs_pair(test, s, rtcs_rd(s, ++s->seq, c[i].off,
						   c[i].count, NULL),
				  3, modes[m], false);
			w = (__be32 *)(s->reply[1] + RTCS_READ_DATA - 8);
			KUNIT_EXPECT_EQ(test, be32_to_cpu(w[0]), c[i].eof);
			KUNIT_EXPECT_EQ(test, be32_to_cpu(w[1]), c[i].n);
			KUNIT_EXPECT_EQ(test, memcmp(s->reply[1] +
						     RTCS_READ_DATA,
						     s->t->data + c[i].off,
						     c[i].n), 0);
		}
}

/* rtcs_rd() as a v4.2 READ_PLUS (the same arguments) */
static unsigned int rtcs_rd_plus(struct rtcs *s, u32 seqid, loff_t offset,
				 u32 count)
{
	unsigned int len = rtcs_rd(s, seqid, offset, count, NULL);

	s->w[1] = cpu_to_be32(2);
	/* opnum, stateid (4), offset (2), count */
	s->w[len / 4 - 8] = cpu_to_be32(OP_READ_PLUS);
	return len;
}

/* READ_PLUS4resok after SEQUENCE and PUTFH: eof, segment count, ... */
#define RTCS_RDP_EOF	(RTCS_SEQ_FLAGS + 4 + 8 + 8)
/* ... NFS4_CONTENT_DATA, offset, count, then the data */
#define RTCS_RDP_DATA	(RTCS_RDP_EOF + 4 * 6)

/*
 * SEQUENCE, PUTFH, READ_PLUS (v4.2, as the Linux client reads): served,
 * one DATA segment byte-identical to the thread's reply, before and at
 * EOF; from EOF on, no segment and no I/O on either path.
 */
static void nfsd_rtc_v4_read_plus_hit(struct kunit *test)
{
	struct rtcs *s = rtcs_io_setup(test);
	static const struct { loff_t off; u32 count, n, eof; } c[] = {
		{ PAGE_SIZE, PAGE_SIZE, PAGE_SIZE, 0 },
		{ 3 * PAGE_SIZE, RTCN_ALIGN, RTCN_SIZE - 3 * PAGE_SIZE, 1 },
	};
	static const int modes[] = { RTCN_SYNC, RTCN_ASYNC };
	unsigned int i, m, len, calls;
	__be32 *w;

	for (m = 0; m < ARRAY_SIZE(modes); m++)
		for (i = 0; i < ARRAY_SIZE(c); i++) {
			rtcs_pair(test, s, rtcs_rd_plus(s, ++s->seq, c[i].off,
							c[i].count),
				  3, modes[m], false);
			KUNIT_EXPECT_EQ(test, s->reply_len[1],
					RTCS_RDP_DATA + round_up(c[i].n, 4));
			w = (__be32 *)(s->reply[1] + RTCS_RDP_EOF);
			KUNIT_EXPECT_EQ(test, be32_to_cpu(w[0]), c[i].eof);
			KUNIT_EXPECT_EQ(test, be32_to_cpu(w[1]), 1U);
			KUNIT_EXPECT_EQ(test, be32_to_cpu(w[2]),
					(u32)NFS4_CONTENT_DATA);
			KUNIT_EXPECT_EQ(test, get_unaligned_be64(&w[3]),
					(u64)c[i].off);
			KUNIT_EXPECT_EQ(test, be32_to_cpu(w[5]), c[i].n);
			KUNIT_EXPECT_EQ(test, memcmp(s->reply[1] +
						     RTCS_RDP_DATA,
						     s->t->data + c[i].off,
						     c[i].n), 0);
		}

	len = rtcs_rd_plus(s, ++s->seq, RTCN_SIZE, PAGE_SIZE);
	calls = s->t->calls;
	KUNIT_ASSERT_FALSE(test, rtcs_run(s, len, false));
	rtcs_expect_ok(test, s, 3);
	rtcs_capture(s, 0);
	s->slot->sl_seqid = s->seq - 1;
	KUNIT_ASSERT_FALSE(test, rtcs_run(s, len, true));
	rtcs_expect_ok(test, s, 3);
	rtcs_capture(s, 1);
	rtcs_expect_free(test, s, s->seq, false);
	rtcs_expect_same(test, s);
	KUNIT_EXPECT_EQ(test, s->t->calls, calls);
	KUNIT_EXPECT_EQ(test, s->reply_len[1], RTCS_RDP_EOF + 8);
	w = (__be32 *)(s->reply[1] + RTCS_RDP_EOF);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(w[0]), 1U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(w[1]), 0U);
}

/*
 * The WRITE's submit gets -EAGAIN after PUTFH succeeded: a miss with
 * nothing written, the slot carried; the thread rerun writes once and
 * caches its reply once, and a retransmission is answered from the cache.
 */
static void nfsd_rtc_v4_write_eagain(struct kunit *test)
{
	struct rtcs *s = rtcs_io_setup(test);
	unsigned int len = rtcs_write(s, ++s->seq, 0, true, NULL);

	s->t->mode = RTCN_EAGAIN;
	KUNIT_ASSERT_TRUE(test, rtcs_run(s, len, true));
	s->t->mode = RTCN_SYNC;
	KUNIT_EXPECT_EQ(test, s->r->rq_rtc_reason, SVC_RTC_FB_EAGAIN_SUBMIT);
	KUNIT_EXPECT_EQ(test, s->t->calls, 1U);
	KUNIT_EXPECT_NULL(test, memchr_inv(s->t->wdata, 0, RTCN_SIZE));
	KUNIT_EXPECT_PTR_EQ(test, s->rc->v4_slot, s->slot);
	KUNIT_EXPECT_PTR_EQ(test, s->rc->v4_ses, s->ses);
	KUNIT_EXPECT_EQ(test, s->slot->sl_seqid, s->seq);
	KUNIT_EXPECT_NE(test, s->slot->sl_flags & NFSD4_SLOT_INUSE, 0U);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 0U);

	KUNIT_ASSERT_FALSE(test, rtcs_run(s, len, false));
	rtcs_expect_ok(test, s, 4);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	KUNIT_EXPECT_EQ(test, s->t->calls, 2U);
	KUNIT_EXPECT_FALSE(test, s->t->flags & IOCB_NOWAIT);
	rtcs_expect_written(test, s, 0);
	rtcs_expect_free(test, s, s->seq, false);

	KUNIT_EXPECT_FALSE(test, rtcs_run(s, len, false));
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	KUNIT_EXPECT_EQ(test, s->t->calls, 2U);
	rtcs_expect_free(test, s, s->seq, false);
}

/*
 * Zero, one and current stateids: a v4_stateid miss before SEQUENCE, so
 * nothing is read or written and the slot is not claimed.
 */
static void nfsd_rtc_v4_special_stateid(struct kunit *test)
{
	struct rtcs *s = rtcs_io_setup(test);
	stateid_t sids[3] = { };
	unsigned int i, len;

	memset(&sids[1], 0xff, sizeof(sids[1]));
	sids[2].si_generation = 1;
	for (i = 0; i < 2 * ARRAY_SIZE(sids); i++) {
		len = i & 1 ? rtcs_rd(s, s->seq + 1, 0, PAGE_SIZE, &sids[i / 2]) :
			      rtcs_write(s, s->seq + 1, 0, i == 2, &sids[i / 2]);
		KUNIT_ASSERT_TRUE(test, rtcs_run(s, len, true));
		KUNIT_EXPECT_EQ_MSG(test, s->r->rq_rtc_reason,
				    SVC_RTC_FB_V4_STATEID, "case %u", i);
		rtcs_expect_free(test, s, s->seq, true);
	}
	KUNIT_EXPECT_EQ(test, s->t->calls, 0U);
	KUNIT_EXPECT_NULL(test, memchr_inv(s->t->wdata, 0, RTCN_SIZE));
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 0U);
}

/*
 * The written miss WARNs on this (the test's) task, and the two cases below
 * expect it: suppress it, so it prints nothing, and count it.  report_bug()
 * counts a suppressed WARN_ON_ONCE() before its once flag, so each case sees
 * its WARN; the generic WARN_ON_ONCE() (no __WARN_FLAGS, as on UML) spends
 * the flag first, so a site already fired is not seen again.
 */
#ifdef __WARN_FLAGS
#define RTCS_EXPECT_WRITTEN_MISS_WARN(test) \
	KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1)
#else
#define RTCS_EXPECT_WRITTEN_MISS_WARN(test) \
	KUNIT_EXPECT_LE(test, KUNIT_SUPPRESSED_WARNING_COUNT(), 1)
#endif

/*
 * A miss after the WRITE has written (a KUnit seam): no rerun, which would
 * write twice; the WRITE answers SERVERFAULT, the GETATTR does not run,
 * the reply is cached once and the miss is counted (and WARNs once).
 */
static void nfsd_rtc_v4_written_miss(struct kunit *test)
{
	struct rtcs *s = rtcs_io_setup(test);
	struct nfsd4_compoundargs *args = s->r->rq_argp;
	struct nfsd4_compoundres *res = s->r->rq_resp;
	unsigned int len = rtcs_write(s, ++s->seq, 0, true, NULL);

	nfsd4_rtc_kunit_written_misses = 0;
	nfsd4_rtc_kunit_post_write_miss = true;
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_FALSE(test, rtcs_run(s, len, true));
		RTCS_EXPECT_WRITTEN_MISS_WARN(test);
	}
	nfsd4_rtc_kunit_post_write_miss = false;
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_written_misses, 1U);
	KUNIT_EXPECT_EQ(test, res->opcnt, 3U);
	KUNIT_EXPECT_EQ(test, (__force u32)args->ops[2].status,
			(__force u32)nfserr_serverfault);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	KUNIT_EXPECT_EQ(test, s->t->calls, 1U);
	rtcs_expect_written(test, s, 0);
	rtcs_expect_free(test, s, s->seq, false);

	/* The retransmission gets the cached SERVERFAULT, no second write. */
	KUNIT_EXPECT_FALSE(test, rtcs_run(s, len, false));
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	KUNIT_EXPECT_EQ(test, s->t->calls, 1U);
}

/*
 * A miss in the trailing GETATTR's encode after the WRITE has written (a
 * KUnit seam): no rerun; the GETATTR answers SERVERFAULT in place of its
 * attributes, the reply is cached once and the miss counted.
 */
static void nfsd_rtc_v4_written_encode_miss(struct kunit *test)
{
	struct rtcs *s = rtcs_io_setup(test);
	struct nfsd4_compoundargs *args = s->r->rq_argp;
	struct nfsd4_compoundres *res = s->r->rq_resp;
	unsigned int len = rtcs_write(s, ++s->seq, 0, true, NULL);

	nfsd4_rtc_kunit_written_misses = 0;
	nfsd4_rtc_kunit_encode_miss = true;
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_FALSE(test, rtcs_run(s, len, true));
		RTCS_EXPECT_WRITTEN_MISS_WARN(test);
	}
	nfsd4_rtc_kunit_encode_miss = false;
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_written_misses, 1U);
	KUNIT_EXPECT_EQ(test, res->opcnt, 4U);
	KUNIT_EXPECT_EQ(test, (__force u32)args->ops[2].status,
			(__force u32)nfs_ok);
	KUNIT_EXPECT_EQ(test, (__force u32)args->ops[3].status,
			(__force u32)nfserr_serverfault);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	KUNIT_EXPECT_EQ(test, s->t->calls, 1U);
	rtcs_expect_written(test, s, 0);
	rtcs_expect_free(test, s, s->seq, false);

	KUNIT_EXPECT_FALSE(test, rtcs_run(s, len, false));
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	KUNIT_EXPECT_EQ(test, s->t->calls, 1U);
}

/*
 * The session put (nfsd4_sequence_done()'s) takes client_lock only when a
 * count reaches zero, and SEQUENCE looks its session up without it.  A
 * kthread runs the put or the call while the test holds client_lock, so one
 * that wants the lock blocks instead of deadlocking.
 */
struct rtcs_put {
	struct rtcs		*s;
	struct nfsd4_session	*ses;	/* put it; else run the call at s->w */
	unsigned int		len;
	bool			try;	/* the call is an rtc attempt */
	bool			release; /* release s's carry instead */
	struct task_struct	*task;
	struct completion	done;
};

static int rtcs_put_task(void *data)
{
	struct rtcs_put *p = data;

	if (p->ses)
		nfsd4_kunit_put_session(p->ses);
	else if (p->release)
		nfsd4_rtc_carry_release(p->s->r);
	else
		rtcs_run(p->s, p->len, p->try);
	complete(&p->done);
	return 0;
}

/* Bound on every wait in the session-put cases; expiry fails the case. */
#define RTCS_WAIT	(5 * HZ)
#define RTCS_HOLD	(HZ / 10)	/* gen_wrap: how long the reduce must stay blocked */
#define RTCS_NO_KTHREAD	"kthread_create failed"

/* The C1 cases race two CPUs; one CPU skips them. */
static void rtcs_need_smp(struct kunit *test)
{
	if (num_online_cpus() < 2)
		kunit_skip(test, "needs 2 CPUs");
}

/*
 * @fn's kthread, not yet woken, running as part of @test: a KASAN report
 * in it fails the case that made it.
 */
static struct task_struct *rtcs_kthread(struct kunit *test,
					int (*fn)(void *), void *data,
					const char *name)
{
	struct task_struct *task = kthread_create(fn, data, "%s", name);

	if (!IS_ERR(task))
		task->kunit_test = test;
	return task;
}

/* Lockdep reported nothing: its first report turns debug_locks off. */
static void rtcs_expect_lockdep_clean(struct kunit *test)
{
	if (IS_ENABLED(CONFIG_PROVE_LOCKING))
		KUNIT_EXPECT_TRUE(test, debug_locks);
}

/*
 * Make @p's thread, not yet woken, and take client_lock; false (lock not
 * taken) if the thread could not be made.
 */
static bool rtcs_lock_start(struct nfsd_net *nn, struct rtcs_put *p)
{
	init_completion(&p->done);
	p->task = rtcs_kthread(p->s->test, rtcs_put_task, p, "rtcs-put");
	if (IS_ERR(p->task))
		return false;
	spin_lock(&nn->client_lock);
	return true;
}

/*
 * Whether @p's thread finished by @end, spinning with client_lock held:
 * nothing sleeps under the spinlock.
 */
static bool rtcs_lock_wait(struct rtcs_put *p, unsigned long end)
{
	while (!completion_done(&p->done) && time_before(jiffies, end))
		cpu_relax();
	return completion_done(&p->done);
}

/*
 * Whether @p's thread parked at the armed point before it finished.  Spins:
 * the caller may hold client_lock (so each park sample has its end already
 * reached).  A thread that does neither fails the case after RTCS_WAIT.
 */
static bool rtcs_parked(struct rtcs_put *p)
{
	unsigned long end = jiffies + RTCS_WAIT;

	while (!nfsd4_kunit_park_wait(jiffies) && !completion_done(&p->done) &&
	       time_before(jiffies, end))
		cpu_relax();
	return nfsd4_kunit_park_wait(jiffies);
}

/* Drop client_lock and wait for @p's thread. */
static void rtcs_lock_end(struct nfsd_net *nn, struct rtcs_put *p)
{
	spin_unlock(&nn->client_lock);
	wait_for_completion(&p->done);
}

/* Run @p with client_lock held; whether it finished within RTCS_WAIT. */
static bool rtcs_put_locked(struct nfsd_net *nn, struct rtcs_put *p)
{
	bool done;

	if (!rtcs_lock_start(nn, p)) {
		rtcs_put_task(p);
		return false;
	}
	wake_up_process(p->task);
	done = rtcs_lock_wait(p, jiffies + RTCS_WAIT);
	rtcs_lock_end(nn, p);
	return done;
}

/* Status of the last call's first op (its SEQUENCE) */
static __be32 rtcs_status(struct rtcs *s)
{
	return ((struct nfsd4_compoundargs *)s->r->rq_argp)->ops[0].status;
}

static struct nfsd4_session *rtcs_get(struct rtcs *s)
{
	return nfsd4_kunit_get_session(&init_net, &s->sessionid);
}

/* A put that leaves a count above zero needs no client_lock and no renewal. */
static void nfsd_rtc_v4_slot_put_lockless(struct kunit *test)
{
	struct rtcs_put p = {};
	struct rtcs *s;
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct nfs4_client *clp;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	p.s = s;
	p.ses = s->ses;
	clp = s->ses->se_client;
	KUNIT_ASSERT_PTR_EQ(test, rtcs_get(s), s->ses);
	KUNIT_ASSERT_PTR_EQ(test, rtcs_get(s), s->ses);
	KUNIT_EXPECT_EQ(test, atomic_read(&s->ses->se_ref), 3);
	KUNIT_EXPECT_EQ(test, atomic_read(&clp->cl_rpc_users), 2);
	clp->cl_time = TIME64_MAX;

	KUNIT_EXPECT_TRUE(test, rtcs_put_locked(nn, &p));
	KUNIT_EXPECT_EQ(test, atomic_read(&s->ses->se_ref), 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&clp->cl_rpc_users), 1);
	KUNIT_EXPECT_EQ(test, clp->cl_time, TIME64_MAX);

	/* The last op's put takes the lock and renews the client. */
	nfsd4_kunit_put_session(s->ses);
	KUNIT_EXPECT_EQ(test, atomic_read(&s->ses->se_ref), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&clp->cl_rpc_users), 0);
	KUNIT_EXPECT_LE(test, clp->cl_time, ktime_get_boottime_seconds());
	KUNIT_EXPECT_TRUE(test, list_is_last(&clp->cl_lru, &nn->client_lru));
	KUNIT_EXPECT_FALSE(test, s->ses->se_dead);
}

/*
 * A dead session is freed by its last put, once: the destroy counts the
 * SEQUENCE reference of its own compound, and the put that drops the other
 * frees the session's slots.
 */
static void rtcs_destroy_to_last(struct kunit *test, struct rtcs *s)
{
	struct nfsd4_compound_state cs = {};

	KUNIT_ASSERT_PTR_EQ(test, rtcs_get(s), s->ses);
	cs.session = s->ses;
	/* DESTROY_SESSION must be the compound's last op to count its reference */
	((struct nfsd4_compoundres *)s->r->rq_resp)->opcnt =
		((struct nfsd4_compoundargs *)s->r->rq_argp)->opcnt;
	KUNIT_EXPECT_EQ(test, (__force u32)rtcs_destroy(s, &cs),
			(__force u32)nfs_ok);
	s->session_live = false;
	KUNIT_EXPECT_TRUE(test, s->ses->se_dead);
	KUNIT_EXPECT_EQ(test, atomic_read(&s->ses->se_ref), 1);
	KUNIT_EXPECT_PTR_EQ(test, rtcs_get(s), NULL);
}

static void rtcs_destroy_last_put(struct kunit *test, struct rtcs *s)
{
	struct nfs4_client *clp = s->ses->se_client;
	bool slots_live, slots_gone;

	rtcs_destroy_to_last(test, s);
	rcu_read_lock();	/* the free is an RCU free; look at it before it runs */
	slots_live = !xa_empty(&s->ses->se_slots);
	nfsd4_kunit_put_session(s->ses);
	slots_gone = xa_empty(&s->ses->se_slots);
	rcu_read_unlock();
	KUNIT_EXPECT_TRUE(test, slots_live);
	KUNIT_EXPECT_TRUE(test, slots_gone);
	KUNIT_EXPECT_TRUE(test, list_empty(&clp->cl_sessions));
	KUNIT_EXPECT_EQ(test, atomic_read(&clp->cl_rpc_users), 0);
}

static void nfsd_rtc_v4_slot_put_dead(struct kunit *test)
{
	rtcs_destroy_last_put(test, rtcs_setup(test));
}

/* DESTROY_SESSION with another reference held delays, session live. */
static void nfsd_rtc_v4_slot_mark_dead_delay(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct nfsd4_compound_state cs = {};

	KUNIT_ASSERT_PTR_EQ(test, rtcs_get(s), s->ses);
	KUNIT_EXPECT_EQ(test, (__force u32)rtcs_destroy(s, &cs),
			(__force u32)nfserr_jukebox);
	KUNIT_EXPECT_FALSE(test, s->ses->se_dead);
	nfsd4_kunit_put_session(s->ses);
}

#define RTCS_PUT_WORKERS	2

/* SEQUENCE workers on one session id; each counts itself in once */
struct rtcs_seq_w {
	struct rtcs	*s;
	atomic_t	started;
};

/* SEQUENCE's start and done on one session id, until stopped. */
static int rtcs_seq_task(void *data)
{
	struct rtcs_seq_w *x = data;
	struct nfsd4_session *ses;

	atomic_inc(&x->started);
	while (!kthread_should_stop()) {
		ses = rtcs_get(x->s);
		if (ses)
			nfsd4_kunit_put_session(ses);
		cond_resched();
	}
	return 0;
}

/*
 * SEQUENCE loops against DESTROY_SESSION on one session: the destroy
 * retries while a reference is held, then its put frees; no worker ever
 * holds a session that was freed (KASAN is the oracle for that).  The
 * workers are stopped before the test returns.
 */
static void nfsd_rtc_v4_slot_put_race(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct nfsd4_compound_state cs = {};
	struct task_struct *w[RTCS_PUT_WORKERS];
	struct rtcs_seq_w x = { .s = s, .started = ATOMIC_INIT(0) };
	unsigned long end = jiffies + RTCS_WAIT;
	__be32 status;
	unsigned int i;

	for (i = 0; i < RTCS_PUT_WORKERS; i++) {
		w[i] = rtcs_kthread(test, rtcs_seq_task, &x, "rtcs-seq");
		if (IS_ERR(w[i])) {
			while (i--)
				kthread_stop(w[i]);
			KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
		}
	}
	for (i = 0; i < RTCS_PUT_WORKERS; i++)
		wake_up_process(w[i]);
	/* Every worker runs before the destroy starts. */
	while (atomic_read(&x.started) < RTCS_PUT_WORKERS &&
	       time_before(jiffies, end))
		cond_resched();
	KUNIT_EXPECT_EQ(test, atomic_read(&x.started), RTCS_PUT_WORKERS);
	while ((status = rtcs_destroy(s, &cs)) == nfserr_jukebox &&
	       time_before(jiffies, end))
		cond_resched();
	if (status == nfs_ok)
		s->session_live = false;
	for (i = 0; i < RTCS_PUT_WORKERS; i++)
		kthread_stop(w[i]);
	KUNIT_EXPECT_EQ(test, (__force u32)status, (__force u32)nfs_ok);
	KUNIT_EXPECT_PTR_EQ(test, rtcs_get(s), NULL);
}

/*
 * K2: SEQUENCE on an unknown session id answers BADSESSION from its RCU
 * lookup alone, with client_lock held elsewhere.
 */
static void nfsd_rtc_v4_slot_miss_final(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct nfs4_sessionid sid;
	struct rtcs_put p = {};
	struct rtcs *s;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	sid = s->sessionid;
	sid.data[0] = ~sid.data[0];	/* same hash bucket, another client */
	p.s = s;
	p.len = rtcs_read(s, s->seq + 1, &sid);
	KUNIT_EXPECT_TRUE(test, rtcs_put_locked(nn, &p));
	KUNIT_EXPECT_EQ(test, (__force u32)rtcs_status(s),
			(__force u32)nfserr_badsession);
	rtcs_expect_free(test, s, s->seq, false);
}

/*
 * K3: the session table holds one reference.  A SEQUENCE that finds a
 * session whose count already reached zero (its last put racing the lookup)
 * takes no reference: it waits for client_lock and the locked lookup, and
 * the test, holding the lock, sees the count still at zero.  The last put
 * after DESTROY_SESSION frees the session once.
 */
static void nfsd_rtc_v4_slot_table_ref(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs *s = rtcs_setup(test);
	struct rtcs_put p = { .s = s };
	bool slow;
	int seen;

	KUNIT_ASSERT_EQ(test, atomic_read(&s->ses->se_ref), 1);
	KUNIT_ASSERT_PTR_EQ(test, rtcs_get(s), s->ses);
	KUNIT_EXPECT_EQ(test, atomic_read(&s->ses->se_ref), 2);
	nfsd4_kunit_put_session(s->ses);
	KUNIT_EXPECT_EQ(test, atomic_read(&s->ses->se_ref), 1);

	if (num_online_cpus() >= 2) {
		p.len = rtcs_read(s, s->seq + 1, &s->sessionid);
		KUNIT_ASSERT_TRUE(test, rtcs_lock_start(nn, &p));
		atomic_dec(&s->ses->se_ref);
		nfsd4_kunit_park_arm(NFSD4_KUNIT_PARK_SLOW);
		wake_up_process(p.task);
		slow = rtcs_parked(&p);
		seen = atomic_read(&s->ses->se_ref);
		atomic_inc(&s->ses->se_ref);
		nfsd4_kunit_park_release();
		rtcs_lock_end(nn, &p);
		KUNIT_EXPECT_FALSE(test, slow);	/* seqpin: fast path takes no counted ref */
		KUNIT_EXPECT_EQ(test, seen, 0);
		KUNIT_EXPECT_EQ(test, (__force u32)rtcs_status(s),
				(__force u32)nfs_ok);
		s->seq++;
		KUNIT_EXPECT_EQ(test, atomic_read(&s->ses->se_ref), 1);
	}
	rtcs_destroy_last_put(test, s);
}

/*
 * K4: a session marked dead sends SEQUENCE to the locked lookup, which
 * waits for client_lock and answers from the flag it then finds: OK once
 * the mark was rolled back, BADSESSION while it stands.
 */
static void nfsd_rtc_v4_slot_dead_window_slow(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs_put p = {};
	struct rtcs *s;
	bool waited;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	p.s = s;
	p.len = rtcs_read(s, s->seq + 1, &s->sessionid);
	KUNIT_ASSERT_TRUE(test, rtcs_lock_start(nn, &p));
	WRITE_ONCE(s->ses->se_dead, true);
	nfsd4_kunit_park_arm(NFSD4_KUNIT_PARK_SLOW);
	wake_up_process(p.task);
	waited = rtcs_parked(&p);
	WRITE_ONCE(s->ses->se_dead, false);
	nfsd4_kunit_park_release();
	rtcs_lock_end(nn, &p);
	KUNIT_EXPECT_TRUE(test, waited);
	KUNIT_EXPECT_EQ(test, (__force u32)rtcs_status(s), (__force u32)nfs_ok);
	s->seq++;

	WRITE_ONCE(s->ses->se_dead, true);
	KUNIT_EXPECT_FALSE(test, rtcs_run(s, rtcs_read(s, s->seq + 1,
							&s->sessionid), false));
	WRITE_ONCE(s->ses->se_dead, false);
	KUNIT_EXPECT_EQ(test, (__force u32)rtcs_status(s),
			(__force u32)nfserr_badsession);
	rtcs_expect_free(test, s, s->seq, false);
	KUNIT_EXPECT_EQ(test, atomic_read(&s->ses->se_ref), 1);
}

/* The laundromat's pass must reach @clp: it walks client_lru from its head. */
static void rtcs_lru_first(struct kunit *test, struct nfsd_net *nn,
			   struct nfs4_client *clp)
{
	struct nfs4_client *first;

	spin_lock(&nn->client_lock);
	first = list_first_entry_or_null(&nn->client_lru, struct nfs4_client,
					 cl_lru);
	spin_unlock(&nn->client_lock);
	KUNIT_ASSERT_PTR_EQ(test, first, clp);
}

/*
 * K6: mark_client_expired_locked() on a client a SEQUENCE has pinned delays
 * and leaves cl_time and cl_state as they were; with no pin it expires the
 * client (cl_time 0, cl_state NFSD4_HANDOFF) and SEQUENCE answers
 * BADSESSION.
 */
static void nfsd_rtc_v4_slot_expire_delay(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs *s = rtcs_setup(test);
	struct nfs4_client *clp = s->ses->se_client;
	time64_t t;

	KUNIT_ASSERT_PTR_EQ(test, rtcs_get(s), s->ses);
	spin_lock(&nn->client_lock);
	t = clp->cl_time;
	spin_unlock(&nn->client_lock);
	KUNIT_EXPECT_EQ(test, (__force u32)nfsd4_kunit_mark_client_expired(clp),
			(__force u32)nfserr_jukebox);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_time), t);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_ACTIVE);
	nfsd4_kunit_put_session(s->ses);

	KUNIT_EXPECT_EQ(test, (__force u32)nfsd4_kunit_mark_client_expired(clp),
			(__force u32)nfs_ok);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_time), 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_HANDOFF);
	KUNIT_EXPECT_FALSE(test, rtcs_run(s, rtcs_read(s, s->seq + 1,
							&s->sessionid), false));
	KUNIT_EXPECT_EQ(test, (__force u32)rtcs_status(s),
			(__force u32)nfserr_badsession);
	nfsd4_kunit_expire_client(clp);
	s->session_live = false;
	s->client_live = false;
}

/*
 * K7: SEQUENCE revives a COURTESY client and balances the courtesy count;
 * the laundromat's courtesy mark of a client a SEQUENCE has pinned leaves it
 * ACTIVE and the count alone.
 */
static void nfsd_rtc_v4_slot_courtesy(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs *s = rtcs_setup(test);
	struct nfs4_client *clp = s->ses->se_client;
	unsigned int i;
	int courtesy;

	spin_lock(&nn->client_lock);
	courtesy = atomic_read(&nn->nfsd_courtesy_clients);
	clp->cl_state = NFSD4_COURTESY;
	atomic_inc(&nn->nfsd_courtesy_clients);
	spin_unlock(&nn->client_lock);
	KUNIT_EXPECT_FALSE(test, rtcs_run(s, rtcs_read(s, s->seq + 1,
							&s->sessionid), false));
	KUNIT_EXPECT_EQ(test, (__force u32)rtcs_status(s), (__force u32)nfs_ok);
	s->seq++;
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_ACTIVE);
	KUNIT_EXPECT_EQ(test, atomic_read(&nn->nfsd_courtesy_clients),
			courtesy);

	rtcs_lru_first(test, nn, clp);
	KUNIT_ASSERT_PTR_EQ(test, rtcs_get(s), s->ses);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_reap_clients(&init_net,
						      READ_ONCE(clp->cl_time) + 1), 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_ACTIVE);
	KUNIT_EXPECT_EQ(test, atomic_read(&nn->nfsd_courtesy_clients),
			courtesy);
	nfsd4_kunit_put_session(s->ses);

	/* No pin: COURTESY and one more courtesy client; again: no change */
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, nfsd4_kunit_reap_clients(&init_net,
						READ_ONCE(clp->cl_time) + 1), 0U);
		KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_COURTESY);
		KUNIT_EXPECT_EQ(test, atomic_read(&nn->nfsd_courtesy_clients),
				courtesy + 1);
	}
	KUNIT_EXPECT_FALSE(test, rtcs_run(s, rtcs_read(s, s->seq + 1,
							&s->sessionid), false));
	KUNIT_EXPECT_EQ(test, (__force u32)rtcs_status(s), (__force u32)nfs_ok);
	s->seq++;
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_ACTIVE);
	KUNIT_EXPECT_EQ(test, atomic_read(&nn->nfsd_courtesy_clients),
			courtesy);
}

/*
 * K13a: with a SEQUENCE pin, the laundromat's courtesy mark and
 * mark_client_expired_locked() leave the client ACTIVE; NFSD4_HANDOFF reads
 * as ACTIVE to try_to_expire_client().
 */
static void nfsd_rtc_v4_slot_handoff_values(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs *s = rtcs_setup(test);
	struct nfs4_client *clp = s->ses->se_client;

	rtcs_lru_first(test, nn, clp);
	KUNIT_ASSERT_PTR_EQ(test, rtcs_get(s), s->ses);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_reap_clients(&init_net,
					READ_ONCE(clp->cl_time) + 1), 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_ACTIVE);
	KUNIT_EXPECT_EQ(test, (__force u32)nfsd4_kunit_mark_client_expired(clp),
			(__force u32)nfserr_jukebox);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_ACTIVE);
	spin_lock(&nn->client_lock);
	WRITE_ONCE(clp->cl_state, NFSD4_HANDOFF);
	spin_unlock(&nn->client_lock);
	KUNIT_EXPECT_FALSE(test, try_to_expire_client(clp));
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_HANDOFF);
	spin_lock(&nn->client_lock);
	WRITE_ONCE(clp->cl_state, NFSD4_ACTIVE);
	spin_unlock(&nn->client_lock);
	nfsd4_kunit_put_session(s->ses);
}

#define RTCS_HANDOFF_LOOPS	200000

/* What a lockless observer of one client saw */
struct rtcs_watch {
	struct nfs4_client	*clp;
	unsigned long		courtesy, expirable, zero, reads;
};

static int rtcs_watch_task(void *data)
{
	struct rtcs_watch *w = data;
	unsigned int state;

	while (!kthread_should_stop()) {
		state = READ_ONCE(w->clp->cl_state);
		if (state == NFSD4_COURTESY)
			w->courtesy++;
		else if (state == NFSD4_EXPIRABLE)
			w->expirable++;
		if (!READ_ONCE(w->clp->cl_time))
			w->zero++;
		if (!(++w->reads % 1024))
			cond_resched();
	}
	return 0;
}

/*
 * K13b: a lockless observer of a client a SEQUENCE has pinned, its lease
 * old, never sees it COURTESY, EXPIRABLE or with cl_time 0 while the
 * laundromat walk and mark_client_expired_locked() run on it.
 */
static void nfsd_rtc_v4_slot_no_transient(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs_watch w = {};
	unsigned int i, reaped = 0, ok = 0;
	struct task_struct *task;
	struct nfs4_client *clp;
	time64_t cutoff;
	struct rtcs *s;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	clp = s->ses->se_client;
	rtcs_lru_first(test, nn, clp);
	KUNIT_ASSERT_PTR_EQ(test, rtcs_get(s), s->ses);
	w.clp = clp;
	task = rtcs_kthread(test, rtcs_watch_task, &w, "rtcs-watch");
	if (IS_ERR(task)) {
		nfsd4_kunit_put_session(s->ses);
		KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
	}
	cutoff = READ_ONCE(clp->cl_time) + 1;
	wake_up_process(task);
	for (i = 0; i < RTCS_HANDOFF_LOOPS; i++) {
		reaped += nfsd4_kunit_reap_clients(&init_net, cutoff);
		if (nfsd4_kunit_mark_client_expired(clp) == nfserr_jukebox)
			ok++;
		if (!(i % 1024))
			cond_resched();
	}
	kthread_stop(task);
	nfsd4_kunit_put_session(s->ses);
	KUNIT_EXPECT_EQ(test, reaped, 0U);
	KUNIT_EXPECT_EQ(test, ok, RTCS_HANDOFF_LOOPS);
	KUNIT_EXPECT_GT(test, w.reads, 0UL);
	KUNIT_EXPECT_EQ(test, w.courtesy, 0UL);
	KUNIT_EXPECT_EQ(test, w.expirable, 0UL);
	KUNIT_EXPECT_EQ(test, w.zero, 0UL);
}

#define RTCS_RACE_LOOPS		20000
#define RTCS_RACE_TIME		(30 * HZ)
/* The laundromat's pause between passes, so its marks land anywhere */
#define RTCS_RACE_DELAY_US	16

/* A laundromat that also checks one client under client_lock */
struct rtcs_laund {
	struct nfsd_net		*nn;
	struct nfs4_client	*clp;
	struct nfsd4_session	*ses;
	bool			expire;		/* also make COURTESY EXPIRABLE */
	bool			expired;	/* it reaped the client */
	unsigned long		held, bad;
};

static int rtcs_laund_task(void *data)
{
	struct rtcs_laund *l = data;
	unsigned int state;

	while (!kthread_should_stop()) {
		udelay(get_random_u32_below(RTCS_RACE_DELAY_US));
		if (READ_ONCE(l->expired)) {
			cond_resched();
			continue;
		}
		if (READ_ONCE(l->expire))
			try_to_expire_client(l->clp);
		if (nfsd4_kunit_reap_clients(&init_net,
					     ktime_get_boottime_seconds() + 1)) {
			WRITE_ONCE(l->expired, true);
			continue;
		}
		/*
		 * se_ref above the table's 1: a SEQUENCE holds the session,
		 * and its client pin, which the done path drops after it.
		 */
		spin_lock(&l->nn->client_lock);
		if (atomic_read(&l->ses->se_ref) > 1) {
			l->held++;
			state = l->clp->cl_state;
			if (state == NFSD4_COURTESY || state == NFSD4_EXPIRABLE)
				l->bad++;
		}
		spin_unlock(&l->nn->client_lock);
		cond_resched();
	}
	return 0;
}

/*
 * R2: SEQUENCE loops against the laundromat's courtesy marks, then also its
 * expiry (try_to_expire_client() turning COURTESY into EXPIRABLE).  Only OK,
 * then BADSESSION once the client is reaped; a client a SEQUENCE holds is
 * never COURTESY or EXPIRABLE (KASAN is the oracle for the reaped client).
 */
static void nfsd_rtc_v4_slot_laundromat_race(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	unsigned long end = jiffies + RTCS_RACE_TIME;
	struct rtcs_laund l = { .nn = nn };
	struct task_struct *task;
	unsigned int i, ok = 0;
	__be32 status = nfs_ok;
	struct rtcs *s;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	l.ses = s->ses;
	l.clp = s->ses->se_client;
	rtcs_lru_first(test, nn, l.clp);
	task = rtcs_kthread(test, rtcs_laund_task, &l, "rtcs-laund");
	if (IS_ERR(task))
		KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
	wake_up_process(task);
	for (i = 0; i < RTCS_RACE_LOOPS && time_before(jiffies, end); i++) {
		if (i == RTCS_RACE_LOOPS / 2)
			WRITE_ONCE(l.expire, true);
		rtcs_run(s, rtcs_read(s, s->seq + 1, &s->sessionid), false);
		status = rtcs_status(s);
		if (status != nfs_ok)
			break;
		s->seq++;
		ok++;
	}
	while (status != nfs_ok && !READ_ONCE(l.expired) &&
	       time_before(jiffies, end + RTCS_WAIT))
		cond_resched();
	kthread_stop(task);
	if (l.expired) {
		s->session_live = false;
		s->client_live = false;
	}
	kunit_info(test, "R2: %u OK, %lu held checks, expired %d\n", ok,
		   l.held, l.expired);
	KUNIT_EXPECT_GT(test, ok, 0U);
	KUNIT_EXPECT_GT(test, l.held, 0UL);
	KUNIT_EXPECT_EQ(test, l.bad, 0UL);
	if (status != nfs_ok) {
		KUNIT_EXPECT_EQ(test, (__force u32)status,
				(__force u32)nfserr_badsession);
		KUNIT_EXPECT_TRUE(test, l.expired);
	}
}

/*
 * Commit 2 (slots and done path off client_lock): K1, K8-K12, K14.
 *
 * A growth ceiling above the slot count, so the top slot can grow the
 * table: the slot suites run with growth off (ceiling 0) otherwise.
 */
#define RTCS_CEILING	8

static void rtcs_set_ceiling(int ceiling)
{
	WRITE_ONCE(nfsd4_kunit_slot_ceiling, ceiling);
}

/* A deferred put of a case's session pin: an assert abort drops it too */
static void rtcs_pin_put(void *ses)
{
	nfsd4_kunit_put_session(ses);
}

/* A solo SEQUENCE on @slotid at @seqid, highest slot @highest; its length */
static unsigned int rtcs_seq(struct rtcs *s, u32 slotid, u32 seqid,
			     u32 highest, bool cachethis)
{
	__be32 *p = s->w;

	*p++ = 0;				/* tag */
	*p++ = cpu_to_be32(1);			/* minor version */
	*p++ = cpu_to_be32(1);			/* opcnt */
	*p++ = cpu_to_be32(OP_SEQUENCE);
	memcpy(p, &s->sessionid, NFS4_MAX_SESSIONID_LEN);
	p += XDR_QUADLEN(NFS4_MAX_SESSIONID_LEN);
	*p++ = cpu_to_be32(seqid);
	*p++ = cpu_to_be32(slotid);
	*p++ = cpu_to_be32(highest);
	*p++ = cpu_to_be32(cachethis);
	return (p - s->w) * 4;
}

/* Run a solo SEQUENCE (cachethis) on this thread; its status */
static __be32 rtcs_seq_run(struct rtcs *s, u32 slotid, u32 seqid,
			   u32 highest)
{
	KUNIT_EXPECT_FALSE(s->test, rtcs_run(s, rtcs_seq(s, slotid, seqid,
							 highest, true),
					      false));
	return rtcs_status(s);
}

/*
 * Run the call of @len bytes at s->w (an rtc attempt if @try) on a thread
 * while this one holds client_lock; whether it finished within RTCS_WAIT.
 */
static bool rtcs_run_locked(struct rtcs *s, unsigned int len, bool try)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs_put p = { .s = s, .len = len, .try = try };

	return rtcs_put_locked(nn, &p);
}

/* The slot table's entry @i: a slot, or the value entry of a freed one */
static void *rtcs_slot(struct rtcs *s, u32 i)
{
	return xa_load(&s->ses->se_slots, i);
}

#define RTCS_EXPECT_STATUS(test, got, want) \
	KUNIT_EXPECT_EQ(test, (__force u32)(got), (__force u32)(want))

/*
 * K1: a SEQUENCE on a live session runs while client_lock is held: lookup,
 * slot claim and done path take no client_lock.  The test's own reference
 * keeps the done path's client put off its zero transition, which renews
 * the client under client_lock (D2, kept).
 */
static void nfsd_rtc_v4_slot_entry_lockless(struct kunit *test)
{
	struct nfsd4_session *pin;
	struct rtcs *s;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	pin = rtcs_get(s);
	KUNIT_ASSERT_PTR_EQ(test, pin, s->ses);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_pin_put, pin),
			0);
	KUNIT_EXPECT_TRUE(test, rtcs_run_locked(s, rtcs_seq(s, 0, s->seq + 1,
							    0, true), false));
	RTCS_EXPECT_STATUS(test, rtcs_status(s), nfs_ok);
	kunit_release_action(test, rtcs_pin_put, pin);
	rtcs_expect_free(test, s, s->seq + 1, false);
}

/*
 * K8: every slot outcome of the entry path with client_lock held: a new
 * request, its replay, a false retry, a misordered seqid, a retry while in
 * use, an rtc carry and its release, a carry and its rerun.  Then a stale
 * slot bound (as a reader that loaded maxreqs before a shrink) meets the
 * freed slot's value entry: NFS4ERR_BADSLOT.
 */
static void nfsd_rtc_v4_slot_slot_paths(struct kunit *test)
{
	struct nfsd4_session *pin;
	struct rtcs_put rel = {};
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	unsigned int len;
	struct rtcs *s;
	u32 n;

	rtcs_need_smp(test);
	s = rtcs_setup_slots(test, 2);
	pin = rtcs_get(s);
	KUNIT_ASSERT_PTR_EQ(test, pin, s->ses);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_pin_put, pin),
			0);
	n = s->seq + 1;

	nfsd4_rtc_kunit_slot_stores = 0;
	len = rtcs_seq(s, 0, n, 1, true);
	KUNIT_ASSERT_TRUE(test, rtcs_run_locked(s, len, false));
	RTCS_EXPECT_STATUS(test, rtcs_status(s), nfs_ok);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);

	/* Replay: the cached reply, no store */
	KUNIT_ASSERT_TRUE(test, rtcs_run_locked(s, len, false));
	RTCS_EXPECT_STATUS(test, rtcs_status(s), nfs_ok);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);

	/* Same seqid, cachethis differs: not the cached call */
	KUNIT_ASSERT_TRUE(test, rtcs_run_locked(s, rtcs_seq(s, 0, n, 1, false),
						false));
	RTCS_EXPECT_STATUS(test, rtcs_status(s), nfserr_seq_false_retry);

	KUNIT_ASSERT_TRUE(test, rtcs_run_locked(s, rtcs_seq(s, 0, n + 2, 1,
							    true), false));
	RTCS_EXPECT_STATUS(test, rtcs_status(s), nfserr_seq_misordered);

	/* A retransmission while its request still holds the slot */
	s->slot->sl_flags |= NFSD4_SLOT_INUSE;
	KUNIT_ASSERT_TRUE(test, rtcs_run_locked(s, rtcs_seq(s, 0, n, 1, true),
						false));
	RTCS_EXPECT_STATUS(test, rtcs_status(s), nfserr_jukebox);
	s->slot->sl_flags &= ~NFSD4_SLOT_INUSE;
	rtcs_expect_free(test, s, n, false);

	/* An attempt carries its claim; the carry's release restores it. */
	len = rtcs_read(s, n + 1, &s->sessionid);
	KUNIT_ASSERT_TRUE(test, rtcs_run_locked(s, len, true));
	KUNIT_EXPECT_PTR_EQ(test, s->rc->v4_slot, s->slot);
	KUNIT_EXPECT_EQ(test, s->slot->sl_seqid, n + 1);
	KUNIT_EXPECT_NE(test, s->slot->sl_flags & NFSD4_SLOT_INUSE, 0U);
	rel.s = s;
	rel.release = true;
	KUNIT_ASSERT_TRUE(test, rtcs_put_locked(nn, &rel));
	rtcs_expect_free(test, s, n, true);

	/* An attempt carries its claim; the rerun takes it. */
	KUNIT_ASSERT_TRUE(test, rtcs_run_locked(s, len, true));
	KUNIT_EXPECT_PTR_EQ(test, s->rc->v4_slot, s->slot);
	KUNIT_ASSERT_TRUE(test, rtcs_run_locked(s, len, false));
	RTCS_EXPECT_STATUS(test, rtcs_status(s), nfs_ok);
	rtcs_expect_free(test, s, n + 1, false);
	n += 1;

	/* Shrink to one slot: a SEQUENCE sees the new target, the next acks. */
	KUNIT_ASSERT_EQ(test, nfsd4_kunit_reduce_slots(s->ses, 1), 1);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	KUNIT_ASSERT_EQ(test, s->ses->se_fchannel.maxreqs, 1U);
	KUNIT_ASSERT_TRUE(test, xa_is_value(rtcs_slot(s, 1)));

	/* A bound loaded before the shrink: the value entry is BADSLOT. */
	s->ses->se_fchannel.maxreqs = 2;
	KUNIT_EXPECT_TRUE(test, rtcs_run_locked(s, rtcs_seq(s, 1, 1, 1, true),
						false));
	s->ses->se_fchannel.maxreqs = 1;
	RTCS_EXPECT_STATUS(test, rtcs_status(s), nfserr_badslot);
	kunit_release_action(test, rtcs_pin_put, pin);
	rtcs_expect_free(test, s, n, false);
	s->seq = n;
	rtcs_expect_lockdep_clean(test);
}

/*
 * K9: the generation is loaded before the target (P5).  A shrink that runs
 * between the two loads (a static stub on the response) leaves the slot
 * stamped with the old generation and the reply carrying the new target,
 * so the next SEQUENCE on the slot cannot take the reply as acknowledged.
 */
static void nfsd_rtc_v4_slot_gen_order(struct kunit *test)
{
	struct nfsd4_compoundargs *args;
	struct rtcs *s = rtcs_setup_slots(test, 2);
	u16 gen = s->ses->se_slot_gen;

	args = s->r->rq_argp;
	KUNIT_ASSERT_EQ(test, s->ses->se_target_maxslots, 2U);
	nfsd4_kunit_reduce_in_response(test);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, s->seq + 1, 1), nfs_ok);
	s->seq += 1;
	KUNIT_EXPECT_EQ(test, s->ses->se_slot_gen, (u16)(gen + 1));
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 1U);
	KUNIT_EXPECT_EQ(test, s->slot->sl_generation, gen);
	KUNIT_EXPECT_EQ(test, args->ops[0].u.sequence.target_maxslots, 1U);
	/* The next SEQUENCE stamps the new generation and frees nothing yet. */
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++s->seq, 0), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 2U);
	KUNIT_EXPECT_EQ(test, s->slot->sl_generation, (u16)(gen + 1));
}

/*
 * K10: the acknowledgement frees from the top down and stops at a slot in
 * use; the table stays dense, the freed slot answers BADSLOT, and maxreqs
 * is the stop point.  Once the slot is free a later acknowledgement frees
 * the rest.
 */
static void nfsd_rtc_v4_slot_shrink_stop(struct kunit *test)
{
	struct rtcs *s = rtcs_setup_slots(test, 4);
	struct nfsd4_slot *busy = rtcs_slot(s, 2);
	struct nfsd4_slot *one = rtcs_slot(s, 1);
	u32 n = s->seq;

	KUNIT_ASSERT_EQ(test, nfsd4_kunit_reduce_slots(s->ses, 3), 3);
	KUNIT_ASSERT_EQ(test, s->ses->se_target_maxslots, 1U);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 4U);

	busy->sl_flags |= NFSD4_SLOT_INUSE;
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 3U);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 1U);
	KUNIT_EXPECT_TRUE(test, xa_is_value(rtcs_slot(s, 3)));
	KUNIT_EXPECT_PTR_EQ(test, rtcs_slot(s, 2), (void *)busy);
	KUNIT_EXPECT_PTR_EQ(test, rtcs_slot(s, 1), (void *)one);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 3, 1, 0), nfserr_badslot);
	busy->sl_flags &= ~NFSD4_SLOT_INUSE;

	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 1U);
	KUNIT_EXPECT_TRUE(test, xa_is_value(rtcs_slot(s, 2)));
	KUNIT_EXPECT_TRUE(test, xa_is_value(rtcs_slot(s, 1)));
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 1, 1, 0), nfserr_badslot);
	rtcs_expect_free(test, s, n, false);
	s->seq = n;
}

/*
 * K10b-K10f: the slot shrinker's scan decision (nfsd4_session_slots_idle(),
 * then one slot).  Reclaim also calls the shrinker for page cache pressure.
 *
 * K10b: pressure on an idle session takes every slot but slot 0, one per
 * scan, and the client's acknowledgement frees the memory.
 */
static void nfsd_rtc_v4_slot_shrink_idle(struct kunit *test)
{
	struct rtcs *s = rtcs_setup_slots(test, 4);
	u16 gen = s->ses->se_slot_gen;
	u32 n = s->seq, i;

	for (i = 3; i >= 1; i--) {
		KUNIT_ASSERT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 1);
		KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, i);
		KUNIT_EXPECT_EQ(test, s->ses->se_slot_gen, ++gen);
	}
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 0);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 1U);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 4U);

	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 1U);
	for (i = 1; i <= 3; i++)
		KUNIT_EXPECT_TRUE(test, xa_is_value(rtcs_slot(s, i)));
	rtcs_expect_free(test, s, n, false);
	s->seq = n;
}

/* K10c: a session using its top slot keeps its target under any number of scans. */
static void nfsd_rtc_v4_slot_shrink_busy(struct kunit *test)
{
	struct rtcs *s = rtcs_setup_slots(test, 4);
	u16 gen = s->ses->se_slot_gen;
	u32 n = s->seq, i;

	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 3, 1, 3), nfs_ok);
	for (i = 0; i < 100; i++)
		KUNIT_ASSERT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 0);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 4U);
	KUNIT_EXPECT_EQ(test, s->ses->se_slot_gen, gen);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 3), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 4U);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 4U);
	s->seq = n;
}

/* K10d: a partly idle session is lowered to its highest used slot + 1, no further. */
static void nfsd_rtc_v4_slot_shrink_partial(struct kunit *test)
{
	struct rtcs *s = rtcs_setup_slots(test, 4);

	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 1, 1, 1), nfs_ok);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 1);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 1);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 0);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 0);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 2U);
}

/*
 * K10e: use protects a slot for the interval it happened in and the next one.
 * A use in the second interval starts the two again; with no use the session
 * is lowered after two intervals, down to slot 0.
 */
static void nfsd_rtc_v4_slot_shrink_decay(struct kunit *test)
{
	struct rtcs *s = rtcs_setup_slots(test, 4);

	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 3, 1, 3), nfs_ok);
	nfsd4_kunit_age_slot_mark(s->ses);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 0);	/* the interval before */
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 3, 2, 3), nfs_ok);
	nfsd4_kunit_age_slot_mark(s->ses);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 0);	/* used again since */
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 4U);
	nfsd4_kunit_age_slot_mark(s->ses);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 1);	/* two intervals idle */
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 3U);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 1);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 1);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 0);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 1U);
}

/* K10f: the slots a grow just granted are not taken back by the next scan. */
static void nfsd_rtc_v4_slot_shrink_after_grow(struct kunit *test)
{
	struct rtcs *s = rtcs_setup_slots(test, 2);

	rtcs_set_ceiling(RTCS_CEILING);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 1, 1, 1), nfs_ok);
	KUNIT_ASSERT_EQ(test, s->ses->se_fchannel.maxreqs, 3U);
	KUNIT_ASSERT_EQ(test, s->ses->se_target_maxslots, 3U);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 0);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 3U);
	nfsd4_kunit_age_slot_mark(s->ses);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 0);
	nfsd4_kunit_age_slot_mark(s->ses);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_shrink_session(s->ses), 1);	/* never used: idle */
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 2U);
}

/*
 * K11: the slot table changes shape only under client_lock, taken by
 * trylock from inside the slot lock.  With the lock held elsewhere, a
 * SEQUENCE on the top slot below the growth ceiling and one acknowledging
 * a shrink both complete and leave the table as it was; unlocked, the
 * same requests grow and shrink it.
 */
static void nfsd_rtc_v4_slot_shape_trylock(struct kunit *test)
{
	struct nfsd4_session *pin;
	struct rtcs *s;
	u32 n;

	rtcs_need_smp(test);
	s = rtcs_setup_slots(test, 2);
	rtcs_set_ceiling(RTCS_CEILING);
	pin = rtcs_get(s);
	KUNIT_ASSERT_PTR_EQ(test, pin, s->ses);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_pin_put, pin),
			0);
	n = s->seq;

	KUNIT_ASSERT_TRUE(test, rtcs_run_locked(s, rtcs_seq(s, 1, 1, 1, true),
						false));
	RTCS_EXPECT_STATUS(test, rtcs_status(s), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 2U);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 2U);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 1, 2, 1), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 3U);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 3U);

	KUNIT_ASSERT_EQ(test, nfsd4_kunit_reduce_slots(s->ses, 2), 2);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	KUNIT_ASSERT_TRUE(test, rtcs_run_locked(s, rtcs_seq(s, 0, ++n, 0, true),
						false));
	RTCS_EXPECT_STATUS(test, rtcs_status(s), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 3U);
	/* No ceiling: the acknowledging SEQUENCE, now on the top, grows nothing */
	rtcs_set_ceiling(0);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 1U);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 1U);
	kunit_release_action(test, rtcs_pin_put, pin);
	rtcs_expect_free(test, s, n, false);
	s->seq = n;
}

/* Slots a session holds: a retired slot (an xarray value entry) is not one */
static u32 rtcs_slots_held(struct rtcs *s)
{
	unsigned long index;
	void *entry;
	u32 n = 0;

	xa_for_each(&s->ses->se_slots, index, entry)
		if (!xa_is_value(entry))
			n++;
	return n;
}

/*
 * Grow @s on its top slot (each SEQUENCE the slot's first, seqid 1) until
 * the cap stops it, with the service's thread maximum at 4 so the nfsd
 * thread count does not bound the target.
 */
static void rtcs_grow_to_cap(struct kunit *test, struct rtcs *s)
{
	struct svc_serv *serv = s->r->rq_server;
	unsigned int nrthrmax = serv->sv_pools[0].sp_nrthrmax;
	unsigned int maxthreads = serv->sv_maxthreads;
	u32 n = s->seq, top, i;

	serv->sv_pools[0].sp_nrthrmax = 4;
	serv->sv_maxthreads = 4;
	rtcs_set_ceiling(NFSD_MAX_SLOTS_PER_SESSION);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	for (i = 0; i < 100; i++) {
		top = READ_ONCE(s->ses->se_fchannel.maxreqs) - 1;
		if (top)
			RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, top, 1, top),
					   nfs_ok);
		else
			RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0),
					   nfs_ok);
		if (READ_ONCE(s->ses->se_fchannel.maxreqs) == top + 1)
			break;
	}
	rtcs_set_ceiling(0);
	serv->sv_pools[0].sp_nrthrmax = nrthrmax;
	serv->sv_maxthreads = maxthreads;
	s->seq = n;
}

/*
 * S1: a session grows to NFSD_MAX_SLOTS_PER_SESSION, not to the nfsd thread
 * count.
 */
static void nfsd_rtc_v4_slot_grow_to_cap(struct kunit *test)
{
	struct rtcs *s = rtcs_setup_slots(test, 1);

	KUNIT_EXPECT_EQ(test, NFSD_MAX_SLOTS_PER_SESSION, 65536);
	KUNIT_EXPECT_EQ(test, rtcs_slots_held(s), 1U);	/* allocated as granted */
	rtcs_grow_to_cap(test, s);
	KUNIT_EXPECT_EQ(test, READ_ONCE(s->ses->se_fchannel.maxreqs),
			(u32)NFSD_MAX_SLOTS_PER_SESSION);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots,
			(u32)NFSD_MAX_SLOTS_PER_SESSION);
	KUNIT_EXPECT_EQ(test, rtcs_slots_held(s),
			(u32)NFSD_MAX_SLOTS_PER_SESSION);
	rtcs_expect_free(test, s, s->seq, false);
}

/*
 * S2: CREATE_SESSION grants at most NFSD_MAX_SLOTS_PER_SESSION (65536) slots
 * and allocates exactly the slots it grants.  Its allocation loop is
 * __GFP_NORETRY and may stop early under memory pressure, granting fewer:
 * the grant never exceeds the cap and always equals the slots held, and
 * top-slot growth then reaches the cap (at 2048 neither step reaches 65536).
 */
static void nfsd_rtc_v4_slot_create_to_cap(struct kunit *test)
{
	struct rtcs *s = __rtcs_setup(test, false, NFSD_MAX_SLOTS_PER_SESSION + 1);
	u32 granted = s->ses->se_fchannel.maxreqs;

	KUNIT_EXPECT_GE(test, granted, 1U);
	KUNIT_EXPECT_LE(test, granted, 65536U);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, granted);
	KUNIT_EXPECT_EQ(test, rtcs_slots_held(s), granted);
	if (granted < 65536U) {
		kunit_info(test, "CREATE_SESSION granted %u: growing to the cap\n",
			   granted);
		rtcs_grow_to_cap(test, s);
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(s->ses->se_fchannel.maxreqs), 65536U);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 65536U);
	KUNIT_EXPECT_EQ(test, rtcs_slots_held(s), 65536U);
}

/*
 * K14 (r3): an acknowledgement that loaded its target and generation
 * before a grow frees nothing the grow granted: under the trylocked
 * client_lock the free runs only if both are still those it loaded.
 */
static void nfsd_rtc_v4_slot_ack_stale(struct kunit *test)
{
	struct rtcs *s = rtcs_setup_slots(test, 2);
	u32 n = s->seq;
	void *entry;
	u16 gen;

	KUNIT_ASSERT_EQ(test, nfsd4_kunit_reduce_slots(s->ses, 1), 1);
	gen = s->ses->se_slot_gen;
	/* Stamps @gen on slot 0; the ack after it frees slot 1. */
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->slot->sl_generation, gen);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 1U);
	KUNIT_EXPECT_TRUE(test, xa_is_value(rtcs_slot(s, 1)));

	/* A grow on the top slot: same generation, larger target */
	rtcs_set_ceiling(RTCS_CEILING);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	KUNIT_ASSERT_EQ(test, s->ses->se_fchannel.maxreqs, 2U);
	KUNIT_ASSERT_EQ(test, s->ses->se_target_maxslots, 2U);
	KUNIT_ASSERT_EQ(test, s->ses->se_slot_gen, gen);

	/* The stale acknowledgement passes its pre-test, then backs out. */
	nfsd4_kunit_ack_shrink(s->ses, 0, 0, 1, gen);
	KUNIT_EXPECT_EQ(test, s->ses->se_fchannel.maxreqs, 2U);
	KUNIT_EXPECT_EQ(test, s->ses->se_target_maxslots, 2U);
	entry = rtcs_slot(s, 1);
	KUNIT_EXPECT_TRUE(test, entry && !xa_is_value(entry));
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 1, 1, 1), nfs_ok);
	rtcs_expect_free(test, s, n, false);
	s->seq = n;
}

/*
 * K12: the done path stores the reply cache, a cred with principals
 * included (copy_cred() allocates with GFP_KERNEL, so no spinlock may be
 * held: DEBUG_ATOMIC_SLEEP reports one), before it clears INUSE; the
 * replay after it matches that cred and op count and returns the cache.
 */
static void nfsd_rtc_v4_slot_done_cache_order(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	u32 n = s->seq + 1;
	u32 datalen;

	s->r->rq_cred.cr_principal = kstrdup("nfs@rtcs", GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->r->rq_cred.cr_principal);
	nfsd4_rtc_kunit_slot_stores = 0;
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, n, 0), nfs_ok);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	KUNIT_ASSERT_NOT_NULL(test, s->slot->sl_cred.cr_principal);
	KUNIT_EXPECT_STREQ(test, s->slot->sl_cred.cr_principal, "nfs@rtcs");
	KUNIT_EXPECT_EQ(test, s->slot->sl_opcnt, 1U);
	KUNIT_EXPECT_NE(test, s->slot->sl_flags & NFSD4_SLOT_CACHED, 0U);
	KUNIT_EXPECT_NE(test, s->slot->sl_flags & NFSD4_SLOT_INITIALIZED, 0U);
	rtcs_expect_free(test, s, n, false);
	datalen = s->slot->sl_datalen;

	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, n, 0), nfs_ok);
	KUNIT_EXPECT_EQ(test, nfsd4_rtc_kunit_slot_stores, 1U);
	KUNIT_EXPECT_EQ(test, s->slot->sl_datalen, datalen);
	rtcs_expect_free(test, s, n, false);
	s->seq = n;
}

/*
 * Races R1 and R3-R6 (r1 7.3; R2 is laundromat_race), each against a
 * kthread running the other side, fixed budgets: RTCS_RACE_ROUNDS rounds
 * or RTCS_RACE_LOOPS calls, under RTCS_RACE_TIME.  KASAN and lockdep are
 * the lifetime and lock-order oracles; each case states its own.
 */
#define RTCS_RACE_ROUNDS	64
/* OK SEQUENCEs, at most, before a round's adversary starts */
#define RTCS_RACE_START		32

static void rtcs_peer_cleanup(void *data)
{
	struct svc_rqst *r = data;

	r->rq_rtc_priv = NULL;
	r->rq_private = NULL;
}

/* A request of its own on @s's client and session, for another thread */
static struct rtcs *rtcs_peer(struct kunit *test, struct rtcs *s)
{
	struct nfsd_thread_local_info *ntli;
	struct rtcs *p;
	__be32 *w;

	p = kunit_kzalloc(test, sizeof(*p), GFP_KERNEL);
	ntli = kunit_kzalloc(test, sizeof(*ntli), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_NOT_NULL(test, ntli);
	p->rc = kunit_kzalloc(test, sizeof(*p->rc), GFP_KERNEL);
	p->w = kunit_kzalloc(test, RTCV4_WORDS * 4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p->rc);
	KUNIT_ASSERT_NOT_NULL(test, p->w);
	p->test = test;
	p->ses = s->ses;
	p->slot = s->slot;
	p->clientid = s->clientid;
	p->sessionid = s->sessionid;
	p->r = nfsd_kunit_rqst(test);
	p->rc->rqstp = p->r;
	p->r->rq_rtc_priv = p->rc;
	p->r->rq_private = ntli;
	p->r->rq_prot = s->r->rq_prot;
	p->r->rq_cred.cr_uid = s->r->rq_cred.cr_uid;
	p->r->rq_cred.cr_gid = s->r->rq_cred.cr_gid;
	p->r->rq_cred.cr_group_info = get_current_groups();
	p->r->rq_cred.cr_flavor = s->r->rq_cred.cr_flavor;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_free_cred,
							&p->r->rq_cred), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_peer_cleanup,
							p->r), 0);
	/* An empty compound on this thread sets up its reply pages. */
	w = p->w;
	*w++ = 0;				/* tag */
	*w++ = cpu_to_be32(1);			/* minor version */
	*w++ = 0;				/* opcnt */
	KUNIT_ASSERT_FALSE(test, rtcs_run(p, (w - p->w) * 4, false));
	return p;
}

/* A round's other side: it runs @fn once @start SEQUENCEs answered OK. */
struct rtcs_adv {
	struct rtcs		*s;
	struct rtcs		*p;		/* @fn's request */
	__be32			(*fn)(struct rtcs_adv *a);
	struct nfs4_client	*clp;
	u8			verf;
	unsigned int		start;
	unsigned int		ok;
	bool			done;		/* @fn returned @status */
	__be32			status;
	struct completion	exit;
};

/* What the test thread's SEQUENCEs answered, over every round */
struct rtcs_tally {
	unsigned long	ok, delay, badsession, expired, other;
	unsigned long	late_ok;	/* started after @fn returned OK */
	unsigned long	ok_after_bad;	/* OK after a BADSESSION */
	unsigned long	adv_failed;	/* @fn not OK */
	unsigned int	rounds;
	__be32		other_status;	/* the last of @other */
};

static int rtcs_adv_task(void *data)
{
	struct rtcs_adv *a = data;
	unsigned long end = jiffies + RTCS_WAIT;

	while (READ_ONCE(a->ok) < a->start && time_before(jiffies, end))
		cpu_relax();
	udelay(get_random_u32_below(RTCS_RACE_DELAY_US));
	a->status = a->fn(a);
	smp_store_release(&a->done, true);
	complete(&a->exit);
	return 0;
}

/*
 * One round: SEQUENCEs on slot 0 of s's session while the adversary runs,
 * until one that started after it returned OK.
 */
static void rtcs_race_round(struct kunit *test, struct rtcs_adv *a,
			    struct rtcs_tally *t)
{
	struct rtcs *s = a->s;
	struct task_struct *task;
	bool after, bad = false;
	unsigned int i;
	__be32 status;

	a->start = 1 + get_random_u32_below(RTCS_RACE_START);
	a->ok = 0;
	a->done = false;
	init_completion(&a->exit);
	task = rtcs_kthread(test, rtcs_adv_task, a, "rtcs-adv");
	if (IS_ERR(task))
		KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
	wake_up_process(task);
	for (i = 0; i < RTCS_RACE_LOOPS; i++) {
		after = smp_load_acquire(&a->done) && a->status == nfs_ok;
		status = rtcs_seq_run(s, 0, s->seq + 1, 0);
		if (status == nfs_ok) {
			s->seq++;
			WRITE_ONCE(a->ok, a->ok + 1);
			t->ok++;
			t->late_ok += after;
			t->ok_after_bad += bad;
		} else if (status == nfserr_jukebox) {
			t->delay++;
		} else if (status == nfserr_badsession) {
			t->badsession++;
			bad = true;
		} else if (status == nfserr_expired) {
			t->expired++;
			bad = true;
		} else {
			t->other++;
			t->other_status = status;
		}
		if (after)
			break;
	}
	wait_for_completion(&a->exit);
	t->adv_failed += a->status != nfs_ok;
	t->rounds++;
}

/*
 * Rounds of @a until the budget is spent; @next readies each round after
 * the first, and after the last leaves state for the case's cleanup.
 */
static void rtcs_race(struct kunit *test, struct rtcs_adv *a,
		      void (*next)(struct kunit *test, struct rtcs_adv *a),
		      const char *name, bool may_expire)
{
	unsigned long end = jiffies + RTCS_RACE_TIME;
	struct rtcs_tally t = {};

	rtcs_need_smp(test);
	while (t.rounds < RTCS_RACE_ROUNDS && time_before(jiffies, end)) {
		next(test, a);
		rtcs_race_round(test, a, &t);
	}
	next(test, a);
	kunit_info(test,
		   "%s: %u rounds, %lu OK, %lu DELAY, %lu BADSESSION, %lu EXPIRED, %lu other (last %u)\n",
		   name, t.rounds, t.ok, t.delay, t.badsession, t.expired,
		   t.other,
		   be32_to_cpu(t.other_status));
	KUNIT_EXPECT_GT(test, t.ok, 0UL);
	KUNIT_EXPECT_GE(test, t.badsession + t.expired, (unsigned long)t.rounds);
	if (!may_expire)
		KUNIT_EXPECT_EQ(test, t.expired, 0UL);
	KUNIT_EXPECT_EQ(test, t.other, 0UL);
	KUNIT_EXPECT_EQ(test, t.late_ok, 0UL);
	KUNIT_EXPECT_EQ(test, t.ok_after_bad, 0UL);
	KUNIT_EXPECT_EQ(test, t.adv_failed, 0UL);
}

/* DESTROY_SESSION of s's session, retried while a SEQUENCE holds it */
static __be32 rtcs_adv_destroy(struct rtcs_adv *a)
{
	struct nfsd4_compound_state cs = {};
	unsigned long end = jiffies + RTCS_WAIT;
	__be32 status;

	while ((status = rtcs_destroy(a->p, &cs)) == nfserr_jukebox &&
	       time_before(jiffies, end))
		cond_resched();
	return status;
}

static void rtcs_next_session(struct kunit *test, struct rtcs_adv *a)
{
	struct rtcs *s = a->s;

	if (a->done) {
		s->session_live = false;
		KUNIT_ASSERT_EQ(test, (__force u32)rtcs_new_session(s, 1),
				(__force u32)nfs_ok);
	}
	a->p->sessionid = s->sessionid;
}

/*
 * R1: SEQUENCE against DESTROY_SESSION, a new session each round.  Only
 * OK, DELAY and BADSESSION; once BADSESSION, never OK again; no OK for a
 * SEQUENCE that started after the destroy returned OK; the destroy
 * returns OK.
 */
static void nfsd_rtc_v4_slot_destroy_race(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct rtcs_adv a = { .s = s, .fn = rtcs_adv_destroy };

	a.p = rtcs_peer(test, s);
	rtcs_race(test, &a, rtcs_next_session, "R1", false);
}

/* force_expire_client() of the round's client: waits out its users */
static __be32 rtcs_adv_force_expire(struct rtcs_adv *a)
{
	nfsd4_kunit_force_expire_client(a->clp);
	return nfs_ok;
}

static void rtcs_next_client(struct kunit *test, struct rtcs_adv *a)
{
	struct rtcs *s = a->s;
	struct nfsd4_session *ses;

	if (a->done) {
		s->session_live = false;
		s->client_live = false;
		KUNIT_ASSERT_EQ(test, (__force u32)rtcs_new_client(s, 0, 1),
				(__force u32)nfs_ok);
	}
	ses = rtcs_get(s);
	KUNIT_ASSERT_NOT_NULL(test, ses);
	a->clp = ses->se_client;
	nfsd4_kunit_put_session(ses);
}

/*
 * R3: SEQUENCE against force_expire_client(), a new client each round:
 * the oracle of R1; the expiry completes.  NFS4ERR_EXPIRED is also legal
 * here: base nfsd4_sequence() finds the session through
 * nfsd4_get_session_locked() -> get_client_locked(), which returns
 * nfserr_expired for an expired client.  Unchanged base behaviour.
 */
static void nfsd_rtc_v4_slot_force_expire_race(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct rtcs_adv a = { .s = s, .fn = rtcs_adv_force_expire };

	rtcs_race(test, &a, rtcs_next_client, "R3", true);
}

/*
 * EXCHANGE_ID with a new verifier, then CREATE_SESSION: the new client
 * replaces s's (mark_client_expired_locked(), DELAY while it is pinned).
 */
static __be32 rtcs_adv_replace(struct rtcs_adv *a)
{
	unsigned long end = jiffies + RTCS_WAIT;
	__be32 status = rtcs_exchange_id(a->p, a->verf);

	if (status != nfs_ok)
		return status;
	while ((status = rtcs_new_session(a->p, 1)) == nfserr_jukebox &&
	       time_before(jiffies, end))
		cond_resched();
	return status;
}

static void rtcs_next_replace(struct kunit *test, struct rtcs_adv *a)
{
	struct rtcs *s = a->s;

	if (a->done) {
		s->clientid = a->p->clientid;
		s->sessionid = a->p->sessionid;
		s->cs_seq = a->p->cs_seq;
		s->seq = 0;
	}
	a->verf++;
}

/*
 * R4: SEQUENCE against CREATE_SESSION of a client that replaces s's (the
 * old client's sessions unhashed by unhash_client_locked(), then freed by
 * expire_client()); each round's new client is the next round's old one.
 * The oracle of R1; the replacement completes.  DESTROY_CLIENTID refuses
 * a client with sessions (client_has_state()), so a SEQUENCE cannot race
 * its unhash; it runs at the case's cleanup, on the last new client.
 */
static void nfsd_rtc_v4_slot_replace_race(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct rtcs_adv a = { .s = s, .fn = rtcs_adv_replace };

	a.p = rtcs_peer(test, s);
	rtcs_race(test, &a, rtcs_next_replace, "R4", false);
}

/*
 * R5's client: slot 0 (the test thread) acknowledges shrinks, a kthread
 * uses the top granted slot, another shrinks the target, and a rogue one
 * sends on any slot.  @limit is the slots the client may use: a reply
 * raises it to no more than min(sr_highest_slotid, sr_target_highest_slotid)
 * + 1, as nfs41_set_max_slotid_locked() caps the Linux client's table (RFC
 * 8881 2.10.6.1: the requester does not use slots above the target), and
 * an acknowledgement lowers it to the announced target,
 * but only while no request is in flight above that target.  @gen is the
 * client's table generation, as the Linux client keeps it (fs/nfs/
 * nfs4session.c): nfs41_update_target_slotid() applies the target of
 * every reply, and nfs41_set_target_slotid_locked() starts a new
 * generation when that changes it; the reply's highest slot is applied
 * only if its request was sent in the current generation.  Here an
 * acknowledgement starts one too.  A reply to a request sent in an older
 * generation, or that starts one, raises nothing: it may predate a
 * shrink that a call carrying the client's limit retired (RFC 8881
 * 2.10.6.1, "the requester may have active requests in flight reflecting
 * prior values").
 */
#define RTCS_TOP_SLOTS	4

struct rtcs_top {
	struct rtcs	*s, *p, *q;
	spinlock_t	lock;
	u32		limit, target;
	u32		top;		/* slot in flight on @p, 0 if none */
	u32		seq[RTCS_CEILING];
	unsigned long	gen;		/* see above; requests carry it */
	unsigned long	ok, acks, badslot, resync, delay, other, broken;
	unsigned long	shrinks, rogue, stale;
	unsigned long	acks_forced;	/* the ack made after the loop, see R5 */
	bool		park, parked, forcing;
};

/* The server's seqid of @s's slot @i; 0 for a free slot */
static u32 rtcs_slot_seqid(struct rtcs *s, u32 i)
{
	void *e;
	u32 seqid = 0;

	/* The server's sl_seqid: under the slot lock, as nfsd4_sequence() writes it */
	rcu_read_lock();
	e = rtcs_slot(s, i);
	if (e && !xa_is_value(e)) {
		struct nfsd4_slot *slot = e;

		spin_lock(&slot->sl_lock);
		seqid = slot->sl_seqid;
		spin_unlock(&slot->sl_lock);
	}
	rcu_read_unlock();
	return seqid;
}

/* @r's last SEQUENCE, with the reply fields the server filled in */
static struct nfsd4_sequence *rtcs_top_seq(struct rtcs *r)
{
	return &((struct nfsd4_compoundargs *)r->r->rq_argp)->ops[0].u.sequence;
}

/*
 * A reply on @r's request, sent in generation @sent: the target it
 * announced, whatever its generation (a stale reply's target is still
 * the server's word, and a change starts a generation), then its grant
 * if the generation is still @sent.  @stale counts the dropped grants
 * that would have raised the limit.
 */
static void rtcs_top_reply(struct rtcs_top *x, struct rtcs *r,
			   unsigned long sent)
{
	struct nfsd4_sequence *seq = rtcs_top_seq(r);
	u32 limit;

	lockdep_assert_held(&x->lock);
	if (seq->target_maxslots != x->target) {
		x->target = seq->target_maxslots;
		x->gen++;
	}
	limit = min_t(u32, max(x->limit, min(seq->maxslots_response,
					     seq->target_maxslots)),
		      RTCS_CEILING);
	if (x->gen != sent) {
		x->stale += limit > x->limit;
		return;
	}
	x->limit = limit;
}

/* Slot 0's next highest slot: the target, acknowledged when it can be */
static u32 rtcs_top_ack(struct rtcs_top *x)
{
	lockdep_assert_held(&x->lock);
	if (x->target < x->limit && x->top < x->target) {
		x->limit = x->target;
		if (x->forcing)
			x->acks_forced++;
		else
			x->acks++;
		x->gen++;
	}
	return x->limit - 1;
}

/* Slot 0's next call: its highest slot, acknowledging when it can */
static u32 rtcs_top_slot0_send(struct rtcs_top *x, unsigned long *sent)
{
	u32 h;

	spin_lock(&x->lock);
	h = rtcs_top_ack(x);
	*sent = x->gen;
	spin_unlock(&x->lock);
	return h;
}

static __be32 rtcs_top_slot0_run(struct rtcs_top *x, u32 h)
{
	return rtcs_seq_run(x->s, 0, x->s->seq + 1, h);
}

/* Slot 0's reply, to the call sent in generation @sent, read */
static void rtcs_top_slot0_reply(struct rtcs_top *x, __be32 status,
				 unsigned long sent)
{
	spin_lock(&x->lock);
	if (status == nfs_ok) {
		x->s->seq++;
		rtcs_top_reply(x, x->s, sent);
	} else {
		x->other++;
	}
	spin_unlock(&x->lock);
}

/* The top task's next slot, in flight from now; 0 if it has none */
static u32 rtcs_top_send(struct rtcs_top *x, unsigned long *sent)
{
	u32 j;

	spin_lock(&x->lock);
	j = x->limit - 1;
	x->top = j;
	*sent = x->gen;
	spin_unlock(&x->lock);
	return j;
}

static __be32 rtcs_top_run(struct rtcs_top *x, u32 j)
{
	return rtcs_seq_run(x->p, j, x->seq[j] + 1, j);
}

/* The top task's call on @j answered @status, its reply read */
static void rtcs_top_done(struct rtcs_top *x, u32 j, __be32 status,
			  unsigned long sent)
{
	spin_lock(&x->lock);
	x->top = 0;
	if (status == nfs_ok) {
		x->seq[j]++;
		x->ok++;
		rtcs_top_reply(x, x->p, sent);
	} else if (status == nfserr_badslot) {
		x->badslot++;	/* j was granted and never acknowledged */
	} else if (status == nfserr_seq_misordered) {
		/*
		 * The rogue used j, or j is new.  The rogue's replies on j
		 * went unread, and the next call on j acknowledges the
		 * target the last of them announced: a new generation, so
		 * no reply sent before now raises the limit.  One sent
		 * after was built after that reply, so cannot carry an
		 * older target.
		 */
		x->resync++;
		x->seq[j] = rtcs_slot_seqid(x->s, j);
		x->gen++;
	} else if (status == nfserr_jukebox) {
		x->delay++;	/* the rogue holds j */
	} else {
		x->other++;
	}
	spin_unlock(&x->lock);
}

/* One call of the top task, read when it is answered */
static void rtcs_top_call(struct rtcs_top *x)
{
	unsigned long sent;
	u32 j = rtcs_top_send(x, &sent);

	if (j)
		rtcs_top_done(x, j, rtcs_top_run(x, j), sent);
}

static int rtcs_top_task(void *data)
{
	struct rtcs_top *x = data;

	while (!kthread_should_stop()) {
		/* Parked between calls: no send, so no regrow of the target */
		if (READ_ONCE(x->park))
			WRITE_ONCE(x->parked, true);
		else
			rtcs_top_call(x);
		cond_resched();
	}
	return 0;
}

static void rtcs_shrink_once(struct rtcs_top *x)
{
	x->shrinks += nfsd4_kunit_reduce_slots(x->s->ses, 1);
}

static int rtcs_shrink_task(void *data)
{
	struct rtcs_top *x = data;

	while (!kthread_should_stop()) {
		udelay(get_random_u32_below(4 * RTCS_RACE_DELAY_US));
		rtcs_shrink_once(x);
		cond_resched();
	}
	return 0;
}

/* The rogue's call on @j, its next seqid; never an acknowledgement */
static __be32 rtcs_rogue_call(struct rtcs_top *x, u32 j)
{
	return rtcs_seq_run(x->q, j, rtcs_slot_seqid(x->s, j) + 1,
			    RTCS_CEILING - 1);
}

/* Any slot but 0 */
static int rtcs_rogue_task(void *data)
{
	struct rtcs_top *x = data;

	while (!kthread_should_stop()) {
		rtcs_rogue_call(x, 1 + get_random_u32_below(RTCS_CEILING - 1));
		x->rogue++;
		udelay(get_random_u32_below(RTCS_RACE_DELAY_US));
	}
	return 0;
}

/*
 * F1F2 (RFC 8881 2.10.6.1): a SEQUENCE reply's sr_highest_slotid is the
 * table the server holds (maxreqs - 1 on the wire), never the request's
 * sa_highest_slotid echoed back, and its sr_target_highest_slotid is
 * min(se_target_maxslots, maxreqs).  Slot 0 is not the top, so nothing
 * grows the table.
 */
static void nfsd_rtc_v4_slot_reply_highest(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs *s = rtcs_setup_slots(test, 2);
	u32 n = s->seq;

	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	KUNIT_ASSERT_EQ(test, READ_ONCE(s->ses->se_fchannel.maxreqs), 2U);
	KUNIT_EXPECT_EQ(test, rtcs_top_seq(s)->maxslots_response, 2U);
	KUNIT_EXPECT_EQ(test, rtcs_top_seq(s)->target_maxslots, 2U);

	/* sa_highest_slotid above the table: the reply carries the table */
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 7), nfs_ok);
	KUNIT_EXPECT_EQ(test, rtcs_top_seq(s)->maxslots_response, 2U);
	KUNIT_EXPECT_EQ(test, rtcs_top_seq(s)->target_maxslots, 2U);

	/* A target above the table is clamped to the table */
	spin_lock(&nn->client_lock);
	WRITE_ONCE(s->ses->se_target_maxslots, s->ses->se_fchannel.maxreqs + 2);
	spin_unlock(&nn->client_lock);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 7), nfs_ok);
	KUNIT_EXPECT_EQ(test, rtcs_top_seq(s)->maxslots_response, 2U);
	KUNIT_EXPECT_EQ(test, rtcs_top_seq(s)->target_maxslots, 2U);
	spin_lock(&nn->client_lock);
	WRITE_ONCE(s->ses->se_target_maxslots, s->ses->se_fchannel.maxreqs);
	spin_unlock(&nn->client_lock);

	KUNIT_EXPECT_EQ(test, READ_ONCE(s->ses->se_fchannel.maxreqs), 2U);
	rtcs_expect_free(test, s, n, false);
	s->seq = n;
}

/*
 * S2: a non-final stid put wakes close_wq only when a CLOSE sleeps there.
 * @cond is the sleeper's condition (the stid count it waits for).
 */
struct rtcs_close {
	struct completion	done;
	bool			cond;
};

static int rtcs_close_wake_task(void *data)
{
	struct rtcs_close *c = data;

	nfsd4_kunit_close_wq_wake();
	complete(&c->done);
	return 0;
}

static int rtcs_close_wait_task(void *data)
{
	struct rtcs_close *c = data;

	wait_event(*nfsd4_kunit_close_wq(), READ_ONCE(c->cond));
	complete(&c->done);
	return 0;
}

/*
 * No sleeper: the wake returns without close_wq.lock, which the case holds
 * while the waker runs on another CPU (bound there, so it never waits on
 * this one, which the held lock keeps from scheduling).
 */
static void nfsd_rtc_v4_close_wq_no_sleeper(struct kunit *test)
{
	struct wait_queue_head *wq = nfsd4_kunit_close_wq();
	struct rtcs_close c = {};
	struct task_struct *task;
	unsigned int ms;
	bool done;

	rtcs_need_smp(test);
	KUNIT_ASSERT_FALSE(test, waitqueue_active(wq));
	init_completion(&c.done);
	task = rtcs_kthread(test, rtcs_close_wake_task, &c, "rtcs-closewq");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	migrate_disable();
	kthread_bind(task, cpumask_any_but(cpu_online_mask,
					   raw_smp_processor_id()));
	spin_lock_irq(&wq->lock);
	wake_up_process(task);
	for (ms = 0; !(done = completion_done(&c.done)) && ms < 1000; ms++)
		mdelay(1);
	spin_unlock_irq(&wq->lock);
	migrate_enable();
	wait_for_completion(&c.done);
	KUNIT_EXPECT_TRUE(test, done);
}

/* A queued sleeper whose condition now holds is woken */
static void nfsd_rtc_v4_close_wq_sleeper(struct kunit *test)
{
	struct wait_queue_head *wq = nfsd4_kunit_close_wq();
	unsigned long end = jiffies + 10 * HZ;
	struct rtcs_close c = {};
	struct task_struct *task;
	bool woke;

	KUNIT_ASSERT_FALSE(test, waitqueue_active(wq));
	init_completion(&c.done);
	task = rtcs_kthread(test, rtcs_close_wait_task, &c, "rtcs-closewq");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	wake_up_process(task);
	while (!waitqueue_active(wq) && time_before(jiffies, end))
		msleep(1);
	KUNIT_EXPECT_TRUE(test, waitqueue_active(wq));
	WRITE_ONCE(c.cond, true);
	nfsd4_kunit_close_wq_wake();
	woke = wait_for_completion_timeout(&c.done, 10 * HZ);
	KUNIT_EXPECT_TRUE(test, woke);
	if (!woke) {
		wake_up_all(wq);
		wait_for_completion(&c.done);
	}
}

/* R5's client on a new session, growth up to RTCS_CEILING */
static struct rtcs *rtcs_top_init(struct kunit *test, struct rtcs_top *x)
{
	struct rtcs *s = rtcs_setup_slots(test, RTCS_TOP_SLOTS);

	rtcs_set_ceiling(RTCS_CEILING);
	spin_lock_init(&x->lock);
	x->s = s;
	x->p = rtcs_peer(test, s);
	x->q = rtcs_peer(test, s);
	x->limit = x->target = s->ses->se_fchannel.maxreqs;
	return s;
}

/*
 * R5: the top slot against the shrinker and the acknowledgement, with
 * growth (ceiling RTCS_CEILING) and a rogue client thread on
 * slots being freed (KASAN: a slot is used only while it is the table's).
 * No BADSLOT on a slot the client was granted and did not give back (r3
 * item 4), maxreqs >= target under client_lock throughout, slot 0 always
 * OK.  Slot 0 acknowledges only between two top calls, so it runs past
 * RTCS_RACE_LOOPS (still within RTCS_RACE_TIME) until it has acknowledged;
 * if RTCS_RACE_TIME ends first, one ack is forced and counted apart.
 */
static void nfsd_rtc_v4_slot_shrink_race(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	unsigned long end = jiffies + RTCS_RACE_TIME;
	struct task_struct *task[3];
	int (*fn[3])(void *) = { rtcs_top_task, rtcs_shrink_task,
				 rtcs_rogue_task };
	struct rtcs_top x = {};
	unsigned long sent;
	struct rtcs *s;
	unsigned int i, n;
	u32 h;

	rtcs_need_smp(test);
	s = rtcs_top_init(test, &x);
	for (i = 0; i < ARRAY_SIZE(task); i++) {
		task[i] = rtcs_kthread(test, fn[i], &x, "rtcs-r5");
		if (IS_ERR(task[i])) {
			while (i--)
				kthread_stop(task[i]);
			KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
		}
		wake_up_process(task[i]);
	}
	for (i = 0; (i < RTCS_RACE_LOOPS || !x.acks) &&
		    time_before(jiffies, end); i++) {
		h = rtcs_top_slot0_send(&x, &sent);
		rtcs_top_slot0_reply(&x, rtcs_top_slot0_run(&x, h), sent);
		spin_lock(&nn->client_lock);
		x.broken += s->ses->se_fchannel.maxreqs <
			    s->ses->se_target_maxslots;
		spin_unlock(&nn->client_lock);
	}
	n = i;
	/*
	 * No ack landed between a shrink and the top task's regrow within
	 * RTCS_RACE_TIME (a timing miss, under KASAN): park the top task,
	 * shrink through the shrinker thread's path, and make one slot-0
	 * call.  The shrinker and rogue threads still run, and the ack goes
	 * through rtcs_top_ack() as ever.  It is counted apart, so a run with
	 * no natural ack stays visible.
	 */
	if (!x.acks) {
		WRITE_ONCE(x.park, true);
		for (i = 0; i < 10000 && !READ_ONCE(x.parked); i++)
			usleep_range(100, 200);
		KUNIT_EXPECT_TRUE(test, READ_ONCE(x.parked));
		for (i = 0; i < 8 && !x.acks_forced; i++) {
			rtcs_shrink_once(&x);
			spin_lock(&x.lock);
			x.forcing = true;
			spin_unlock(&x.lock);
			h = rtcs_top_slot0_send(&x, &sent);
			rtcs_top_slot0_reply(&x, rtcs_top_slot0_run(&x, h),
					     sent);
			spin_lock(&x.lock);
			x.forcing = false;
			spin_unlock(&x.lock);
		}
		WRITE_ONCE(x.park, false);
	}
	for (i = 0; i < ARRAY_SIZE(task); i++)
		kthread_stop(task[i]);
	kunit_info(test,
		   "R5: %u slot-0 calls, %lu acks, %lu forced acks, %lu top OK, %lu stale, %lu resync, %lu delay, %lu shrinks, %lu rogue\n",
		   n, x.acks, x.acks_forced, x.ok, x.stale, x.resync, x.delay,
		   x.shrinks, x.rogue);
	KUNIT_EXPECT_GT(test, x.ok, 0UL);
	KUNIT_EXPECT_GT(test, x.acks + x.acks_forced, 0UL);
	KUNIT_EXPECT_GT(test, x.shrinks, 0UL);
	KUNIT_EXPECT_EQ(test, x.badslot, 0UL);
	KUNIT_EXPECT_EQ(test, x.other, 0UL);
	KUNIT_EXPECT_EQ(test, x.broken, 0UL);
}

/* Slot 0's next call, acknowledging when it can, and its reply read */
static void rtcs_top_slot0(struct kunit *test, struct rtcs_top *x)
{
	unsigned long sent;
	__be32 status;
	u32 h;

	h = rtcs_top_slot0_send(x, &sent);
	status = rtcs_top_slot0_run(x, h);
	RTCS_EXPECT_STATUS(test, status, nfs_ok);
	rtcs_top_slot0_reply(x, status, sent);
}

/*
 * R5d: R5's window, in order.  The top task's reply on a slot below the
 * new target is built before a shrink and read after slot 0 acknowledged
 * it: slot 0's call with the next seqid after a reply announcing the target
 * lets the server retire the slots above it (RFC 8881 2.10.6.1), so the
 * late reply's grant of the top slot is stale.  The retired slot answers
 * BADSLOT, as it does at 20dc54157c27^, and R5's client must not count it
 * as granted: its highest slot stays the table's.
 */
static void nfsd_rtc_v4_slot_shrink_stale(struct kunit *test)
{
	struct rtcs_top x = {};
	unsigned long sent;
	unsigned int i;
	struct rtcs *s;
	__be32 status;
	u32 top, j;

	s = rtcs_setup_slots(test, RTCS_TOP_SLOTS);
	spin_lock_init(&x.lock);
	x.s = s;
	x.p = rtcs_peer(test, s);
	x.limit = x.target = s->ses->se_fchannel.maxreqs;
	top = x.limit - 1;

	/* The top task's call below the coming target; its reply unread */
	j = top - 1;
	spin_lock(&x.lock);
	sent = x.gen;
	spin_unlock(&x.lock);
	status = rtcs_seq_run(x.p, j, ++x.seq[j], j);
	RTCS_EXPECT_STATUS(test, status, nfs_ok);
	KUNIT_EXPECT_EQ(test, rtcs_top_seq(x.p)->maxslots_response, top + 1);

	KUNIT_ASSERT_EQ(test, nfsd4_kunit_reduce_slots(s->ses, 1), 1);
	/* Slot 0 reads the new target, then acknowledges it */
	for (i = 0; i <= 1; i++)
		rtcs_top_slot0(test, &x);
	KUNIT_EXPECT_EQ(test, x.acks, 1UL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(s->ses->se_fchannel.maxreqs), top);
	KUNIT_EXPECT_TRUE(test, xa_is_value(rtcs_slot(s, top)));

	/* The late reply: it granted the retired slot */
	KUNIT_EXPECT_EQ(test, rtcs_top_seq(x.p)->maxslots_response, top + 1);
	spin_lock(&x.lock);
	rtcs_top_reply(&x, x.p, sent);
	spin_unlock(&x.lock);
	KUNIT_EXPECT_EQ(test, x.stale, 1UL);

	/* Retired and BADSLOT together (RFC 8881 2.10.6.1) */
	status = rtcs_seq_run(x.p, top, x.seq[top] + 1, top);
	RTCS_EXPECT_STATUS(test, status, nfserr_badslot);
	/* The client's highest slot is the table's */
	j = x.limit - 1;
	status = rtcs_seq_run(x.p, j, x.seq[j] + 1, j);
	RTCS_EXPECT_STATUS(test, status, nfs_ok);
}

/*
 * R5e: R5's window with no acknowledgement.  The rogue grows the table
 * past the client's limit; the top task's reply, built at the grown
 * target, grants the new slot; a shrink follows.  Slot 0's reply announces
 * the target the client already holds, so its next call (highest slot
 * below that target) retires the new slot.  The late reply announces the
 * grown target: a new generation, whose grant the client drops, as the
 * Linux client drops a highest_slotid from a reply that changes its target.
 */
static void nfsd_rtc_v4_slot_shrink_regrow(struct kunit *test)
{
	struct rtcs_top x = {};
	unsigned long sent;
	unsigned int i;
	struct rtcs *s;
	__be32 status;
	u32 top, j;

	s = rtcs_top_init(test, &x);
	top = x.limit - 1;

	/* The rogue's call on the table's top slot adds a slot */
	status = rtcs_seq_run(x.q, top, rtcs_slot_seqid(s, top) + 1, top);
	RTCS_EXPECT_STATUS(test, status, nfs_ok);
	KUNIT_ASSERT_EQ(test, READ_ONCE(s->ses->se_fchannel.maxreqs), top + 2);

	/* The top task's call on its top slot; its reply unread */
	spin_lock(&x.lock);
	sent = x.gen;
	spin_unlock(&x.lock);
	x.seq[top] = rtcs_slot_seqid(s, top) + 1;
	status = rtcs_seq_run(x.p, top, x.seq[top], top);
	RTCS_EXPECT_STATUS(test, status, nfs_ok);
	KUNIT_EXPECT_EQ(test, rtcs_top_seq(x.p)->maxslots_response, top + 2);

	KUNIT_ASSERT_EQ(test, nfsd4_kunit_reduce_slots(s->ses, 1), 1);
	/* Slot 0 reads the shrunk target, then its next call retires */
	for (i = 0; i <= 1; i++)
		rtcs_top_slot0(test, &x);
	KUNIT_EXPECT_EQ(test, x.acks, 0UL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(s->ses->se_fchannel.maxreqs), top + 1);
	KUNIT_EXPECT_TRUE(test, xa_is_value(rtcs_slot(s, top + 1)));

	/* The late reply: it granted the retired slot */
	spin_lock(&x.lock);
	rtcs_top_reply(&x, x.p, sent);
	spin_unlock(&x.lock);
	KUNIT_EXPECT_EQ(test, x.stale, 1UL);

	/* Retired and BADSLOT together; the client's highest slot is OK */
	status = rtcs_seq_run(x.p, top + 1, 1, top + 1);
	RTCS_EXPECT_STATUS(test, status, nfserr_badslot);
	j = x.limit - 1;
	status = rtcs_seq_run(x.p, j, x.seq[j] + 1, j);
	RTCS_EXPECT_STATUS(test, status, nfs_ok);
}

/*
 * R5's top task grows the table on its own top slot (the reply carries
 * the target loaded before the growth), then reads the grown target: a
 * new generation, whose grant it drops.
 */
static void rtcs_top_grow(struct kunit *test, struct rtcs_top *x)
{
	u32 grown = x->limit + 1;

	rtcs_top_call(x);
	KUNIT_ASSERT_EQ(test, READ_ONCE(x->s->ses->se_fchannel.maxreqs), grown);
	rtcs_top_call(x);
	KUNIT_ASSERT_EQ(test, x->target, grown);
	KUNIT_ASSERT_EQ(test, x->stale, 1UL);
}

/*
 * R5f: a reply's target counts whatever its generation.  Slot 0's call C
 * is sent before the top task reads the grown target and answered after
 * a shrink: its reply, sent in an older generation, announces the shrunk
 * target, and slot 0's next call D retires the grown slot (RFC 8881
 * 2.10.6.1).  The top task's reply R', granted the grown table before the
 * shrink and read after D was sent, must raise nothing.
 */
static void nfsd_rtc_v4_slot_shrink_late_target(struct kunit *test)
{
	struct rtcs_top x = {};
	unsigned long c, d, r;
	struct rtcs *s;
	__be32 status;
	u32 h, j, top;

	s = rtcs_top_init(test, &x);
	top = x.limit - 1;
	h = rtcs_top_slot0_send(&x, &c);
	rtcs_top_grow(test, &x);
	/* R': its reply unread */
	j = rtcs_top_send(&x, &r);
	status = rtcs_top_run(&x, j);
	KUNIT_EXPECT_EQ(test, rtcs_top_seq(x.p)->maxslots_response, top + 2);
	KUNIT_ASSERT_EQ(test, nfsd4_kunit_reduce_slots(s->ses, 1), 1);
	/* C answered and read: the shrunk target */
	rtcs_top_slot0_reply(&x, rtcs_top_slot0_run(&x, h), c);
	/* D retires the grown slot; its reply unread */
	h = rtcs_top_slot0_send(&x, &d);
	RTCS_EXPECT_STATUS(test, rtcs_top_slot0_run(&x, h), nfs_ok);
	KUNIT_EXPECT_TRUE(test, xa_is_value(rtcs_slot(s, top + 1)));
	/* R' read late, then the top task's next call */
	rtcs_top_done(&x, j, status, r);
	rtcs_top_call(&x);
	KUNIT_EXPECT_EQ(test, x.stale, 2UL);
	KUNIT_EXPECT_EQ(test, x.badslot, 0UL);
	KUNIT_EXPECT_EQ(test, x.other, 0UL);
}

/*
 * R5g: a resync starts a generation.  The rogue grows the table once more
 * and the top task reads that target; slot 0's reply R', granted the
 * table, is read late.  After a shrink the rogue calls twice on the top
 * task's slot: its replies, unread, announce the shrunk target, and the
 * top task's next call there is misordered.  Its call after the resync,
 * D, retires the top slot (RFC 8881 2.10.6.1); R', read after D was sent,
 * must raise nothing.  D's slot stays below the new top slot: a retire by
 * the top slot's own call grows the table again in the same SEQUENCE.
 */
static void nfsd_rtc_v4_slot_shrink_resync(struct kunit *test)
{
	struct rtcs_top x = {};
	unsigned long d, r;
	__be32 status, sd;
	struct rtcs *s;
	unsigned int i;
	u32 h, j, top;

	s = rtcs_top_init(test, &x);
	top = x.limit - 1;
	rtcs_top_grow(test, &x);
	RTCS_EXPECT_STATUS(test, rtcs_rogue_call(&x, top + 1), nfs_ok);
	KUNIT_ASSERT_EQ(test, READ_ONCE(s->ses->se_fchannel.maxreqs), top + 3);
	rtcs_top_call(&x);
	KUNIT_ASSERT_EQ(test, x.target, top + 3);
	/* R': its reply unread */
	h = rtcs_top_slot0_send(&x, &r);
	status = rtcs_top_slot0_run(&x, h);
	KUNIT_EXPECT_EQ(test, rtcs_top_seq(s)->maxslots_response, top + 3);
	KUNIT_ASSERT_EQ(test, nfsd4_kunit_reduce_slots(s->ses, 1), 1);
	for (i = 0; i <= 1; i++)
		RTCS_EXPECT_STATUS(test, rtcs_rogue_call(&x, top), nfs_ok);
	rtcs_top_call(&x);
	KUNIT_EXPECT_EQ(test, x.resync, 1UL);
	/* D retires the top slot; its reply unread */
	j = rtcs_top_send(&x, &d);
	sd = rtcs_top_run(&x, j);
	KUNIT_EXPECT_EQ(test, READ_ONCE(s->ses->se_fchannel.maxreqs), top + 2);
	KUNIT_EXPECT_TRUE(test, xa_is_value(rtcs_slot(s, top + 2)));
	/* R' read late, then D's reply, then the top task's next call */
	rtcs_top_slot0_reply(&x, status, r);
	rtcs_top_done(&x, j, sd, d);
	rtcs_top_call(&x);
	KUNIT_EXPECT_EQ(test, x.stale, 4UL);
	KUNIT_EXPECT_EQ(test, x.badslot, 0UL);
	KUNIT_EXPECT_EQ(test, x.other, 0UL);
}

/* R6's original: the peer runs each round's call when the round opens. */
struct rtcs_retx {
	struct rtcs	*p;
	u32		seqid;
	unsigned int	round;		/* opened by the test thread */
	unsigned int	done;		/* the round the peer answered */
	__be32		status;
};

static int rtcs_retx_task(void *data)
{
	struct rtcs_retx *x = data;
	unsigned int seen = 0, r;

	while (!kthread_should_stop()) {
		r = smp_load_acquire(&x->round);
		if (r == seen) {
			cond_resched();
			continue;
		}
		seen = r;
		x->status = rtcs_seq_run(x->p, 0, x->seqid, 0);
		smp_store_release(&x->done, r);
	}
	return 0;
}

/* The reply @s's last call encoded */
static const void *rtcs_reply(struct rtcs *s)
{
	return s->r->rq_res.head[0].iov_base;
}

/*
 * R6: a request on slot 0 and its retransmission, sent together.  One of
 * them runs; the other waits it out (DELAY, the slot in use) or replays
 * its reply, byte for byte (P6: the done path stores the reply before it
 * clears INUSE).  The slot's seqid moves by one a round.
 */
static void nfsd_rtc_v4_slot_retransmit_race(struct kunit *test)
{
	unsigned long end = jiffies + RTCS_RACE_TIME;
	unsigned long replay = 0, delay = 0, other = 0, differ = 0;
	struct rtcs_retx x = {};
	struct task_struct *task;
	unsigned long wait;
	struct rtcs *s;
	unsigned int i;
	__be32 st;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	x.p = rtcs_peer(test, s);
	task = rtcs_kthread(test, rtcs_retx_task, &x, "rtcs-retx");
	if (IS_ERR(task))
		KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
	wake_up_process(task);
	for (i = 1; i <= RTCS_RACE_LOOPS && time_before(jiffies, end); i++) {
		x.seqid = s->seq + 1;
		smp_store_release(&x.round, i);
		udelay(get_random_u32_below(RTCS_RACE_DELAY_US));
		st = rtcs_seq_run(s, 0, x.seqid, 0);
		wait = jiffies + RTCS_WAIT;
		while (smp_load_acquire(&x.done) != i &&
		       time_before(jiffies, wait))
			cond_resched();
		if (smp_load_acquire(&x.done) != i) {
			other++;
			break;
		}
		s->seq++;
		if (st == nfs_ok && x.status == nfs_ok) {
			replay++;
			differ += s->r->rq_res.len != x.p->r->rq_res.len ||
				  memcmp(rtcs_reply(s), rtcs_reply(x.p),
					 s->r->rq_res.head[0].iov_len);
		} else if ((st == nfs_ok && x.status == nfserr_jukebox) ||
			   (st == nfserr_jukebox && x.status == nfs_ok)) {
			delay++;
		} else {
			other++;
		}
	}
	kthread_stop(task);
	kunit_info(test, "R6: %u rounds, %lu replays, %lu DELAY\n", i - 1,
		   replay, delay);
	KUNIT_EXPECT_GT(test, replay, 0UL);
	KUNIT_EXPECT_EQ(test, other, 0UL);
	KUNIT_EXPECT_EQ(test, differ, 0UL);
	KUNIT_EXPECT_EQ(test, s->slot->sl_seqid, s->seq);
}

/*
 * Deterministic killers (c2): a SEQUENCE on a peer's thread parks at a
 * nfsd4_kunit_park() point while the test changes the state under it.
 */

/* Run @p's call on a thread that parks at @at; whether it parked in time */
static bool rtcs_park(struct kunit *test, struct rtcs_put *p,
		      enum nfsd4_kunit_park_at at)
{
	init_completion(&p->done);
	p->task = rtcs_kthread(test, rtcs_put_task, p, "rtcs-park");
	if (IS_ERR(p->task))
		KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
	nfsd4_kunit_park_arm(at);
	wake_up_process(p->task);
	return nfsd4_kunit_park_wait(jiffies + RTCS_WAIT);
}

/* Resume @p's thread, parked or not, and wait for its call. */
static void rtcs_unpark(struct rtcs_put *p)
{
	nfsd4_kunit_park_release();
	wait_for_completion(&p->done);
}

/* @s's last reply is @p's, sr_status_flags masked as in rtcs_expect_same() */
static void rtcs_expect_reply_of(struct kunit *test, struct rtcs *s,
				 struct rtcs *p)
{
	struct xdr_buf *a = &s->r->rq_res, *b = &p->r->rq_res;
	u8 *x = kunit_kzalloc(test, RTCS_REPLY, GFP_KERNEL);
	u8 *y = kunit_kzalloc(test, RTCS_REPLY, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, x);
	KUNIT_ASSERT_NOT_NULL(test, y);
	KUNIT_ASSERT_EQ(test, a->len, b->len);
	KUNIT_ASSERT_LE(test, a->len, RTCS_REPLY);
	KUNIT_ASSERT_GE(test, a->len, RTCS_SEQ_FLAGS + 4);
	KUNIT_ASSERT_EQ(test, read_bytes_from_xdr_buf(a, 0, x, a->len), 0);
	KUNIT_ASSERT_EQ(test, read_bytes_from_xdr_buf(b, 0, y, b->len), 0);
	memset(x + RTCS_SEQ_FLAGS, 0, 4);
	memset(y + RTCS_SEQ_FLAGS, 0, 4);
	KUNIT_EXPECT_EQ(test, memcmp(x, y, a->len), 0);
}

/*
 * K15 (M11, M12s): a slot freed between a SEQUENCE's lockless load of it
 * and its slot lock is not used: the load is checked again under the lock,
 * and the SEQUENCE answers BADSLOT.  The slot itself must outlive the
 * load's RCU read side: with kfree() for kfree_rcu() (M12s), the parked
 * SEQUENCE locks freed memory and KASAN reports it: the park, not
 * timing, holds the SEQUENCE across the free.
 */
static void nfsd_rtc_v4_slot_lock_recheck(struct kunit *test)
{
	struct rtcs_put p = {};
	struct rtcs *s;
	bool parked, freed;
	u32 n;

	rtcs_need_smp(test);
	s = rtcs_setup_slots(test, 2);
	n = s->seq;
	p.s = rtcs_peer(test, s);
	KUNIT_ASSERT_EQ(test, nfsd4_kunit_reduce_slots(s->ses, 1), 1);
	/* Stamps the new generation on slot 0; the ack after it frees slot 1. */
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	p.len = rtcs_seq(p.s, 1, 1, 1, true);
	parked = rtcs_park(test, &p, NFSD4_KUNIT_PARK_SLOT);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++n, 0), nfs_ok);
	freed = xa_is_value(rtcs_slot(s, 1));
	rtcs_unpark(&p);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_TRUE(test, freed);
	RTCS_EXPECT_STATUS(test, rtcs_status(p.s), nfserr_badslot);
	rtcs_expect_free(test, s, n, false);
	s->seq = n;
}

/*
 * K16 (M12c): a client expired and destroyed while a lockless SEQUENCE
 * holds its pointer, not yet pinned, stays readable to the end of that
 * RCU section (KASAN is the oracle); the SEQUENCE answers BADSESSION.
 */
static void nfsd_rtc_v4_slot_client_rcu(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs_put p = {};
	struct nfs4_client *clp;
	struct rtcs *s;
	__be32 status;
	bool parked;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	clp = s->ses->se_client;
	p.s = rtcs_peer(test, s);
	p.len = rtcs_seq(p.s, 0, s->seq + 1, 0, true);
	/* seqpin: fast path takes no counted ref; HANDOFF sends it to the counted one */
	spin_lock(&nn->client_lock);
	WRITE_ONCE(clp->cl_state, NFSD4_HANDOFF);
	spin_unlock(&nn->client_lock);
	parked = rtcs_park(test, &p, NFSD4_KUNIT_PARK_CLIENT);
	status = nfsd4_kunit_mark_client_expired(clp);
	if (status == nfs_ok) {
		nfsd4_kunit_expire_client(clp);
		s->session_live = false;
		s->client_live = false;
	}
	rtcs_unpark(&p);
	KUNIT_EXPECT_TRUE(test, parked);
	RTCS_EXPECT_STATUS(test, status, nfs_ok);
	RTCS_EXPECT_STATUS(test, rtcs_status(p.s), nfserr_badsession);
}

/*
 * K17 (M16): the done path stores the reply cache before it clears INUSE.
 * A retransmission while the owner is parked before the stores answers
 * DELAY; after them it replays the reply the owner sent.
 */
static void nfsd_rtc_v4_slot_store_order(struct kunit *test)
{
	struct rtcs_put p = {};
	struct rtcs *s;
	__be32 during = nfserr_serverfault;
	bool parked, held;
	u32 n;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	n = s->seq + 1;
	p.s = rtcs_peer(test, s);
	p.len = rtcs_seq(p.s, 0, n, 0, true);
	parked = rtcs_park(test, &p, NFSD4_KUNIT_PARK_STORE);
	/* The cache stores run outside the slot lock, so a retry can't spin. */
	held = spin_is_locked(&s->slot->sl_lock);
	if (!held)
		during = rtcs_seq_run(s, 0, n, 0);
	rtcs_unpark(&p);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_FALSE(test, held);
	RTCS_EXPECT_STATUS(test, during, nfserr_jukebox);
	RTCS_EXPECT_STATUS(test, rtcs_status(p.s), nfs_ok);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, n, 0), nfs_ok);
	rtcs_expect_reply_of(test, s, p.s);
	rtcs_expect_free(test, s, n, false);
	s->seq = n;
}

/*
 * A thread's reduce of @ses by one slot, its laundromat client pass with
 * lease cutoff @cutoff, or its force expiry of @clp
 */
struct rtcs_side {
	struct nfsd4_session	*ses;
	struct nfs4_client	*clp;
	time64_t		cutoff;
	int			ret;
	struct completion	done;
};

static int rtcs_side_task(void *data)
{
	struct rtcs_side *x = data;

	if (x->ses)
		x->ret = nfsd4_kunit_reduce_slots(x->ses, 1);
	else if (x->cutoff)
		x->ret = nfsd4_kunit_reap_clients(&init_net, x->cutoff);
	else
		nfsd4_kunit_force_expire_client(x->clp);
	complete(&x->done);
	return 0;
}

/* Make @x's thread, not yet woken */
static struct task_struct *rtcs_side(struct kunit *test, struct rtcs_side *x)
{
	struct task_struct *task;

	init_completion(&x->done);
	task = rtcs_kthread(test, rtcs_side_task, x, "rtcs-side");
	if (IS_ERR(task))
		KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
	return task;
}

/*
 * K18 (M10a, M10b, M13): at the generation wrap a reduce publishes
 * generation 1, then zeroes each slot's stamp under its slot lock.  With
 * slot 0's lock held, as a SEQUENCE holds it from its generation load to
 * its stamp, the reduce has published 1 and waits, and the stamp stays.
 * The sweep takes a slot lock under client_lock, so the error exit after
 * it (misordered, its client reference the last) shows under lockdep that
 * the client put runs after the slot lock is dropped: a lockdep report
 * fails the case.
 */
static void nfsd_rtc_v4_slot_gen_wrap(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs_side x = {};
	struct task_struct *task;
	unsigned long end, since;
	bool published, waited, seen = false, queued = false;
	struct rtcs *s;
	u16 stamp;

	rtcs_need_smp(test);
	s = rtcs_setup_slots(test, 2);
	spin_lock(&nn->client_lock);
	smp_store_release(&s->ses->se_slot_gen, U16_MAX);
	spin_unlock(&nn->client_lock);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++s->seq, 0), nfs_ok);
	KUNIT_ASSERT_EQ(test, s->slot->sl_generation, U16_MAX);

	x.ses = s->ses;
	task = rtcs_side(test, &x);
	spin_lock(&s->slot->sl_lock);
	wake_up_process(task);
	since = jiffies;
	end = since + RTCS_WAIT;
	/*
	 * Acquire pairs with the reduce's release.  The reduce publishes 1
	 * with client_lock held and cannot pass slot 0's lock, which the
	 * test holds, so generation 1 published, client_lock held and the
	 * reduce not done for RTCS_HOLD means it is at that lock.  A queued
	 * waiter ends the wait early through spin_is_contended(); an x86
	 * guest's test-and-set virt_spin_lock() never sets the queue bits
	 * it reads, while spin_is_locked() reads the lock word on every lock.
	 */
	while (!completion_done(&x.done) && time_before(jiffies, end)) {
		bool in_sweep = smp_load_acquire(&s->ses->se_slot_gen) == 1 &&
				spin_is_locked(&nn->client_lock);

		if (!in_sweep) {
			since = jiffies;	/* RTCS_HOLD counts from here */
		} else if (spin_is_contended(&s->slot->sl_lock) ||
			   time_after(jiffies, since + RTCS_HOLD)) {
			queued = spin_is_contended(&s->slot->sl_lock);
			seen = true;
			break;
		}
		cpu_relax();
	}
	published = smp_load_acquire(&s->ses->se_slot_gen) == 1;
	stamp = s->slot->sl_generation;
	waited = seen && spin_is_locked(&nn->client_lock) &&
		 !completion_done(&x.done);
	kunit_info(test, "K18: waiter %s\n",
		   !seen ? "not seen" : queued ? "queued" : "held");
	spin_unlock(&s->slot->sl_lock);
	wait_for_completion(&x.done);
	KUNIT_EXPECT_TRUE(test, published);
	KUNIT_EXPECT_TRUE(test, waited);
	KUNIT_EXPECT_EQ(test, stamp, U16_MAX);
	KUNIT_EXPECT_EQ(test, x.ret, 1);
	KUNIT_EXPECT_EQ(test, s->slot->sl_generation, 0);

	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, s->seq + 2, 0),
			   nfserr_seq_misordered);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++s->seq, 0), nfs_ok);
	KUNIT_EXPECT_EQ(test, s->slot->sl_generation, 1);
	rtcs_expect_free(test, s, s->seq, false);
	rtcs_expect_lockdep_clean(test);
}

/*
 * K19 (M21f): force_expire_client() marks the client NFSD4_HANDOFF with
 * cl_time 0 before it waits out the client's users.  A SEQUENCE in that
 * wait (the test's pin holds it) backs out of the lockless lookup and
 * answers EXPIRED from the locked one, never OK.
 */
static void nfsd_rtc_v4_slot_force_handoff(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs *s = rtcs_setup(test);
	struct rtcs_side x = { .clp = s->ses->se_client };
	struct task_struct *task;
	unsigned int state;
	unsigned long end;
	__be32 status;

	KUNIT_ASSERT_PTR_EQ(test, rtcs_get(s), s->ses);
	task = rtcs_side(test, &x);
	wake_up_process(task);
	end = jiffies + RTCS_WAIT;
	while (READ_ONCE(x.clp->cl_time) && time_before(jiffies, end))
		cond_resched();
	/* The mark's client_lock section is over. */
	spin_lock(&nn->client_lock);
	state = x.clp->cl_state;
	spin_unlock(&nn->client_lock);
	status = rtcs_seq_run(s, 0, s->seq + 1, 0);
	nfsd4_kunit_put_session(s->ses);
	wait_for_completion(&x.done);
	s->session_live = false;
	s->client_live = false;
	KUNIT_EXPECT_EQ(test, state, NFSD4_HANDOFF);
	RTCS_EXPECT_STATUS(test, status, nfserr_expired);
}

/*
 * K20 (M8): the laundromat stores NFSD4_HANDOFF before it reads
 * cl_rpc_users (P2), so a SEQUENCE that pins the client after that read
 * and before the NFSD4_COURTESY store reads a state other than ACTIVE and
 * backs out of the lockless lookup.  The pass parks between the two,
 * holding client_lock, so the test pins and reads cl_state as
 * nfsd4_sequence() does: a whole SEQUENCE would then wait on client_lock.
 * The pin keeps the client; a session reference replaces it.
 */
static void nfsd_rtc_v4_slot_courtesy_handoff(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs_side x = {};
	struct task_struct *task;
	struct nfs4_client *clp;
	unsigned int state;
	int courtesy;
	struct rtcs *s;
	bool parked;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	clp = s->ses->se_client;
	courtesy = atomic_read(&nn->nfsd_courtesy_clients);
	rtcs_lru_first(test, nn, clp);
	x.cutoff = READ_ONCE(clp->cl_time) + 1;
	task = rtcs_side(test, &x);
	nfsd4_kunit_park_arm(NFSD4_KUNIT_PARK_COURTESY);
	wake_up_process(task);
	parked = nfsd4_kunit_park_wait(jiffies + RTCS_WAIT);
	atomic_inc(&clp->cl_rpc_users);
	state = READ_ONCE(clp->cl_state);
	nfsd4_kunit_park_release();
	wait_for_completion(&x.done);
	KUNIT_ASSERT_PTR_EQ(test, rtcs_get(s), s->ses);
	atomic_dec(&clp->cl_rpc_users);
	nfsd4_kunit_put_session(s->ses);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_EQ(test, state, NFSD4_HANDOFF);
	KUNIT_EXPECT_EQ(test, x.ret, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_ACTIVE);
	KUNIT_EXPECT_EQ(test, atomic_read(&nn->nfsd_courtesy_clients),
			courtesy);
}

static void rtcs_courtesy_put(void *data)
{
	struct nfsd_net *nn = data;

	atomic_add_unless(&nn->nfsd_courtesy_clients, -1, 0);
}

/*
 * One more courtesy client, standing in for the others a server holds:
 * nfsd_courtesy_clients stops at 0, which would hide an under-count.
 * Returns the count with it.
 */
static int rtcs_courtesy_elsewhere(struct kunit *test, struct nfsd_net *nn)
{
	atomic_inc(&nn->nfsd_courtesy_clients);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_courtesy_put,
							nn), 0);
	return atomic_read(&nn->nfsd_courtesy_clients);
}

/* The laundromat's client pass with a cutoff past @clp's lease */
static unsigned int rtcs_reap_past(struct nfs4_client *clp)
{
	return nfsd4_kunit_reap_clients(&init_net, READ_ONCE(clp->cl_time) + 1);
}

/*
 * A new client and session in @s, its previous client gone, which the
 * laundromat makes COURTESY: the count goes to @courtesy + 1.
 */
static struct nfs4_client *rtcs_courtesy_client(struct kunit *test,
						struct nfsd_net *nn,
						struct rtcs *s, int courtesy)
{
	struct nfsd4_session *ses;
	struct nfs4_client *clp;

	s->session_live = false;
	s->client_live = false;
	KUNIT_ASSERT_EQ(test, (__force u32)rtcs_new_client(s, 0, 1),
			(__force u32)nfs_ok);
	ses = rtcs_get(s);
	KUNIT_ASSERT_NOT_NULL(test, ses);
	clp = ses->se_client;
	nfsd4_kunit_put_session(ses);
	rtcs_lru_first(test, nn, clp);
	KUNIT_EXPECT_EQ(test, rtcs_reap_past(clp), 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_COURTESY);
	KUNIT_EXPECT_EQ(test, atomic_read(&nn->nfsd_courtesy_clients),
			courtesy + 1);
	return clp;
}

/*
 * K21: mark_client_expired_locked() leaves an ACTIVE client NFSD4_HANDOFF,
 * which was never counted, so destroying it leaves nfsd_courtesy_clients
 * alone.  A COURTESY client the laundromat expires takes exactly one off.
 */
static void nfsd_rtc_v4_slot_courtesy_count_mark(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs *s = rtcs_setup(test);
	struct nfs4_client *clp = s->ses->se_client;
	int courtesy = rtcs_courtesy_elsewhere(test, nn);

	KUNIT_EXPECT_EQ(test, (__force u32)nfsd4_kunit_mark_client_expired(clp),
			(__force u32)nfs_ok);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_HANDOFF);
	nfsd4_kunit_expire_client(clp);
	KUNIT_EXPECT_EQ(test, atomic_read(&nn->nfsd_courtesy_clients),
			courtesy);

	clp = rtcs_courtesy_client(test, nn, s, courtesy);
	KUNIT_EXPECT_TRUE(test, try_to_expire_client(clp));
	KUNIT_EXPECT_EQ(test, rtcs_reap_past(clp), 1U);
	s->session_live = false;
	s->client_live = false;
	KUNIT_EXPECT_EQ(test, atomic_read(&nn->nfsd_courtesy_clients),
			courtesy);
}

/*
 * K22: force_expire_client() moves an ACTIVE client to NFSD4_HANDOFF (I2),
 * so destroying it leaves nfsd_courtesy_clients alone.  A COURTESY client
 * it expires stays COURTESY and takes exactly one off.
 */
static void nfsd_rtc_v4_slot_courtesy_count_force(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs *s = rtcs_setup(test);
	int courtesy = rtcs_courtesy_elsewhere(test, nn);

	nfsd4_kunit_force_expire_client(s->ses->se_client);
	KUNIT_EXPECT_EQ(test, atomic_read(&nn->nfsd_courtesy_clients),
			courtesy);

	nfsd4_kunit_force_expire_client(rtcs_courtesy_client(test, nn, s,
							     courtesy));
	s->session_live = false;
	s->client_live = false;
	KUNIT_EXPECT_EQ(test, atomic_read(&nn->nfsd_courtesy_clients),
			courtesy);
}

/*
 * C1 site 1: the connection check of SEQUENCE.  A bound connection is
 * decided under RCU, with no cl_lock, no allocation and no transport
 * reference; a connection's first SEQUENCE binds it under cl_lock.  The
 * cases use real transports of the test's service; losing one closes it, as
 * a closing connection does (its xpt_users run, the last reference frees it).
 */
struct rtcs_xp {
	struct svc_xprt	*xprt;		/* NULL once lost */
	struct svc_xprt	*held;		/* a request's reference, taken by the test */
	struct socket	*client;
	struct svc_rqst	*user;		/* its rq_xprt is @home again at cleanup */
	struct svc_xprt	*home;
};

/* Close @x's transport; the conns bound to it are lost. */
static void rtcs_xp_lose(struct rtcs_xp *x)
{
	struct svc_xprt *xprt = x->xprt;

	if (!xprt)
		return;
	x->xprt = NULL;
	/* A new transport is busy; svc_xprt_close() deletes an idle one. */
	clear_bit(XPT_BUSY, &xprt->xpt_flags);
	svc_xprt_close(xprt);
}

static void rtcs_xp_free(void *data)
{
	struct rtcs_xp *x = data;

	if (x->user)
		x->user->rq_xprt = x->home;
	rtcs_xp_lose(x);
	if (x->held)
		svc_xprt_put(x->held);
	x->held = NULL;
	if (x->client)
		sock_release(x->client);
	x->client = NULL;
}

/* A connected transport of the service, as nfsd_kunit_env_init() makes one */
static struct rtcs_xp *rtcs_xp_new(struct kunit *test)
{
	struct nfsd_kunit_env *env = test->priv;
	struct sockaddr_in addr = {};
	struct module *owner;
	struct rtcs_xp *x;
	int ret;

	x = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, x);
	x->home = env->xprt;
	ret = sock_create_kern(&init_net, AF_INET, SOCK_STREAM, IPPROTO_TCP,
			       &x->client);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtcs_xp_free, x),
			0);
	memcpy(&addr, &env->listener->xpt_local, sizeof(addr));
	ret = kernel_connect(x->client, (struct sockaddr_unsized *)&addr,
			     sizeof(addr), 0);
	KUNIT_ASSERT_EQ(test, ret, 0);
	owner = env->listener->xpt_class->xcl_owner;
	__module_get(owner);
	x->xprt = env->listener->xpt_ops->xpo_accept(env->listener);
	if (!x->xprt)
		module_put(owner);
	KUNIT_ASSERT_NOT_NULL(test, x->xprt);
	x->xprt->xpt_cred = get_cred(env->listener->xpt_cred);
	clear_bit(XPT_DATA, &x->xprt->xpt_flags);
	return x;
}

/* @r's calls come in on @x's transport until @x is freed or @x goes home */
static void rtcs_xp_use(struct rtcs_xp *x, struct svc_rqst *r)
{
	x->user = r;
	r->rq_xprt = x->xprt;
}

static void rtcs_xp_home(struct rtcs_xp *x)
{
	x->user->rq_xprt = x->home;
	x->user = NULL;
}

/* rtcs_seq_run() with @s's call on @xprt (NULL: where it is) */
static __be32 rtcs_seq_on(struct rtcs *s, struct svc_xprt *xprt, u32 slotid,
			  u32 seqid, u32 highest)
{
	struct svc_xprt *old = s->r->rq_xprt;
	__be32 status;

	if (xprt)
		s->r->rq_xprt = xprt;
	status = rtcs_seq_run(s, slotid, seqid, highest);
	s->r->rq_xprt = old;
	return status;
}

/* BIND_CONN_TO_SESSION (fore) of @p's session, @p's call on @xprt */
static __be32 rtcs_bind(struct rtcs *p, struct svc_xprt *xprt)
{
	struct nfsd4_compoundargs *args = p->r->rq_argp;
	struct svc_xprt *old = p->r->rq_xprt;
	__be32 *w = p->w;

	*w++ = 0;				/* tag */
	*w++ = cpu_to_be32(1);			/* minor version */
	*w++ = cpu_to_be32(1);			/* opcnt */
	*w++ = cpu_to_be32(OP_BIND_CONN_TO_SESSION);
	memcpy(w, &p->sessionid, NFS4_MAX_SESSIONID_LEN);
	w += XDR_QUADLEN(NFS4_MAX_SESSIONID_LEN);
	*w++ = cpu_to_be32(NFS4_CDFC4_FORE);
	*w++ = 0;				/* not in RDMA mode */
	p->r->rq_xprt = xprt;
	rtcs_run(p, (w - p->w) * 4, false);
	p->r->rq_xprt = old;
	return args->ops[0].status;
}

/* Conns of @s's session on @xprt (NULL: all) */
static unsigned int rtcs_conns(struct rtcs *s, struct svc_xprt *xprt)
{
	struct nfs4_client *clp = s->ses->se_client;
	struct nfsd4_conn *c;
	unsigned int n = 0;

	spin_lock(&clp->cl_lock);
	list_for_each_entry(c, &s->ses->se_conns, cn_persession)
		n += !xprt || c->cn_xprt == xprt;
	spin_unlock(&clp->cl_lock);
	return n;
}

/* Users (conns) registered on @xprt */
static unsigned int rtcs_users(struct svc_xprt *xprt)
{
	struct svc_xpt_user *u;
	unsigned int n = 0;

	spin_lock(&xprt->xpt_lock);
	list_for_each_entry(u, &xprt->xpt_users, list)
		n++;
	spin_unlock(&xprt->xpt_lock);
	return n;
}

/*
 * The call of @len bytes at s->w (an rtc attempt if @try) on a thread
 * while this one holds the client's cl_lock; whether it finished within
 * RTCS_WAIT.
 */
static bool rtcs_run_cl_locked(struct rtcs *s, unsigned int len, bool try)
{
	struct nfs4_client *clp = s->ses->se_client;
	struct rtcs_put p = { .s = s, .len = len, .try = try };
	bool done;

	init_completion(&p.done);
	p.task = rtcs_kthread(s->test, rtcs_put_task, &p, "rtcs-cl");
	if (IS_ERR(p.task))
		KUNIT_FAIL_AND_ABORT(s->test, RTCS_NO_KTHREAD);
	spin_lock(&clp->cl_lock);
	wake_up_process(p.task);
	done = rtcs_lock_wait(&p, jiffies + RTCS_WAIT);
	spin_unlock(&clp->cl_lock);
	wait_for_completion(&p.done);
	return done;
}

/*
 * KC1 (MC1): a SEQUENCE on a bound connection, and an rtc attempt of one,
 * run while cl_lock is held.
 */
static void nfsd_rtc_v4_slot_conn_lockless(struct kunit *test)
{
	struct rtcs *s;
	unsigned int len;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	KUNIT_EXPECT_TRUE(test, rtcs_run_cl_locked(s, rtcs_seq(s, 0, s->seq + 1,
							       0, true),
						   false));
	RTCS_EXPECT_STATUS(test, rtcs_status(s), nfs_ok);
	s->seq++;
	rtcs_expect_free(test, s, s->seq, false);

	len = rtcs_read(s, s->seq + 1, &s->sessionid);
	KUNIT_EXPECT_TRUE(test, rtcs_run_cl_locked(s, len, true));
	/* The attempt got past SEQUENCE and carries the slot; give it back. */
	KUNIT_ASSERT_PTR_EQ(test, s->rc->v4_slot, s->slot);
	nfsd4_rtc_carry_release(s->r);
	rtcs_expect_free(test, s, s->seq, true);
}

/*
 * KC2 (MC2): a SEQUENCE on a bound connection takes no reference on its
 * transport and allocates nothing (a spare conn holds one).
 */
static void nfsd_rtc_v4_slot_conn_no_alloc(struct kunit *test)
{
	struct rtcs_put p = {};
	struct svc_xprt *xprt;
	struct rtcs *s;
	bool parked;
	int rest, held;

	rtcs_need_smp(test);
	s = rtcs_setup_slots(test, 2);
	xprt = s->r->rq_xprt;
	p.s = rtcs_peer(test, s);
	rest = kref_read(&xprt->xpt_ref);
	p.len = rtcs_seq(p.s, 1, 1, 1, true);
	parked = rtcs_park(test, &p, NFSD4_KUNIT_PARK_SLOT);
	held = kref_read(&xprt->xpt_ref);
	rtcs_unpark(&p);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_EQ(test, held, rest);
	RTCS_EXPECT_STATUS(test, rtcs_status(p.s), nfs_ok);
	KUNIT_EXPECT_EQ(test, kref_read(&xprt->xpt_ref), rest);
}

/*
 * KC3 (MC3): the first SEQUENCE on a connection binds it, once; with
 * SP4_MACH_CRED in force it does not, and says so.  The key is the
 * transport: another connection's conn is not this one's.
 */
static void nfsd_rtc_v4_slot_conn_first_binds(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct nfs4_client *clp = s->ses->se_client;
	struct svc_xprt *home = s->r->rq_xprt;
	struct rtcs_xp *z = rtcs_xp_new(test);
	struct rtcs_xp *w = rtcs_xp_new(test);
	unsigned int all;

	KUNIT_EXPECT_EQ(test, rtcs_conns(s, z->xprt), 0U);
	RTCS_EXPECT_STATUS(test, rtcs_seq_on(s, z->xprt, 0, s->seq + 1, 0),
			   nfs_ok);
	s->seq++;
	KUNIT_EXPECT_EQ(test, rtcs_conns(s, z->xprt), 1U);
	KUNIT_EXPECT_EQ(test, rtcs_users(z->xprt), 1U);
	RTCS_EXPECT_STATUS(test, rtcs_seq_on(s, z->xprt, 0, s->seq + 1, 0),
			   nfs_ok);
	s->seq++;
	KUNIT_EXPECT_EQ(test, rtcs_conns(s, z->xprt), 1U);
	KUNIT_EXPECT_EQ(test, rtcs_users(z->xprt), 1U);
	KUNIT_EXPECT_EQ(test, rtcs_conns(s, home), 1U);

	/* An unbound connection under SP4_MACH_CRED: refused, nothing bound */
	all = rtcs_conns(s, NULL);
	clp->cl_mach_cred = true;
	RTCS_EXPECT_STATUS(test, rtcs_seq_on(s, w->xprt, 0, s->seq + 1, 0),
			   nfserr_conn_not_bound_to_session);
	KUNIT_EXPECT_EQ(test, s->slot->sl_seqid, s->seq);
	RTCS_EXPECT_STATUS(test, rtcs_seq_on(s, z->xprt, 0, s->seq + 1, 0),
			   nfs_ok);
	clp->cl_mach_cred = false;
	s->seq++;
	KUNIT_EXPECT_EQ(test, rtcs_conns(s, NULL), all);
	KUNIT_EXPECT_EQ(test, rtcs_conns(s, w->xprt), 0U);
	KUNIT_EXPECT_EQ(test, rtcs_users(w->xprt), 0U);
}

/*
 * KC4 (MC5, MC6, MC7, MC8): the session's conns are B (transport Y, whose
 * last reference is B's) and A (the home transport).  A SEQUENCE on A is
 * parked on B.  Y is lost: B leaves the list with its next pointer intact,
 * and its memory and Y's are not read as freed.  The SEQUENCE goes on to A.
 */
static void nfsd_rtc_v4_slot_conn_lost_reader(struct kunit *test)
{
	struct rtcs_put p = {};
	struct nfsd4_conn *a, *b;
	struct nfs4_client *clp;
	struct rtcs_xp *y, *y2;
	bool parked, linked = false;
	struct rtcs *s;

	rtcs_need_smp(test);
	s = rtcs_setup_slots(test, 2);
	clp = s->ses->se_client;
	y = rtcs_xp_new(test);
	p.s = rtcs_peer(test, s);
	RTCS_EXPECT_STATUS(test, rtcs_seq_on(s, y->xprt, 0, s->seq + 1, 0),
			   nfs_ok);
	s->seq++;
	spin_lock(&clp->cl_lock);
	b = list_first_entry(&s->ses->se_conns, struct nfsd4_conn,
			     cn_persession);
	a = list_next_entry(b, cn_persession);
	spin_unlock(&clp->cl_lock);
	KUNIT_ASSERT_PTR_EQ(test, b->cn_xprt, y->xprt);
	KUNIT_ASSERT_PTR_EQ(test, a->cn_xprt, p.s->r->rq_xprt);

	p.len = rtcs_seq(p.s, 1, 1, 1, true);
	nfsd4_kunit_uncache_conns(s->ses);	/* walk, not a cached hit */
	parked = rtcs_park(test, &p, NFSD4_KUNIT_PARK_CONN);
	rtcs_xp_lose(y);
	if (parked) {
		linked = READ_ONCE(b->cn_persession.next) == &a->cn_persession;
		/* So that a mutant's run ends: the reader follows it. */
		if (!linked)
			WRITE_ONCE(b->cn_persession.next, &a->cn_persession);
	}
	rtcs_unpark(&p);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_TRUE(test, linked);
	RTCS_EXPECT_STATUS(test, rtcs_status(p.s), nfs_ok);
	KUNIT_EXPECT_EQ(test, rtcs_conns(s, NULL), 1U);

	y2 = rtcs_xp_new(test);
	RTCS_EXPECT_STATUS(test, rtcs_seq_on(s, y2->xprt, 0, s->seq + 1, 0),
			   nfs_ok);
	s->seq++;
	KUNIT_EXPECT_EQ(test, rtcs_conns(s, y2->xprt), 1U);
}

/*
 * KC5 (MC7): the SEQUENCE's own connection is lost while it is parked on
 * it: it answers as the check before the loss would (OK), from a conn that
 * is unlinked but not freed.  The next SEQUENCE on that transport (the
 * request's reference keeps it) finds no conn, binds, fails to register on
 * the closed transport and unbinds again.
 */
static void nfsd_rtc_v4_slot_conn_lost_own(struct kunit *test)
{
	struct rtcs_put p = {};
	struct rtcs_xp *x;
	bool parked;
	struct rtcs *s;

	rtcs_need_smp(test);
	s = rtcs_setup_slots(test, 2);
	x = rtcs_xp_new(test);
	p.s = rtcs_peer(test, s);
	RTCS_EXPECT_STATUS(test, rtcs_seq_on(s, x->xprt, 0, s->seq + 1, 0),
			   nfs_ok);
	s->seq++;
	KUNIT_ASSERT_EQ(test, rtcs_conns(s, x->xprt), 1U);
	x->held = x->xprt;
	svc_xprt_get(x->held);
	rtcs_xp_use(x, p.s->r);

	p.len = rtcs_seq(p.s, 1, 1, 1, true);
	nfsd4_kunit_uncache_conns(s->ses);	/* walk, not a cached hit */
	parked = rtcs_park(test, &p, NFSD4_KUNIT_PARK_CONN);
	rtcs_xp_lose(x);
	rtcs_unpark(&p);
	KUNIT_EXPECT_TRUE(test, parked);
	RTCS_EXPECT_STATUS(test, rtcs_status(p.s), nfs_ok);
	KUNIT_EXPECT_EQ(test, rtcs_conns(s, x->held), 0U);
	/* the parked walk read the generation before the loss: no cached hit */
	KUNIT_EXPECT_FALSE(test, nfsd4_kunit_conn_bound(x->held, s->ses));

	RTCS_EXPECT_STATUS(test, rtcs_seq_on(p.s, x->held, 1, 2, 1), nfs_ok);
	KUNIT_EXPECT_EQ(test, rtcs_conns(s, x->held), 0U);
	KUNIT_EXPECT_EQ(test, rtcs_conns(s, NULL), 1U);
	rtcs_xp_home(x);
}

/*
 * KC5c: a transport's cached hit does not outlive its conn.  The check on a
 * bound transport walks and caches, the next one hits from the cache; once
 * the conn is lost the check on that transport misses.
 */
static void nfsd_rtc_v4_slot_conn_cache_lost(struct kunit *test)
{
	struct rtcs_xp *x;
	struct rtcs *s;

	s = rtcs_setup_slots(test, 2);
	x = rtcs_xp_new(test);
	RTCS_EXPECT_STATUS(test, rtcs_seq_on(s, x->xprt, 0, s->seq + 1, 0),
			   nfs_ok);
	s->seq++;
	KUNIT_ASSERT_EQ(test, rtcs_conns(s, x->xprt), 1U);
	x->held = x->xprt;
	svc_xprt_get(x->held);

	KUNIT_EXPECT_TRUE(test, nfsd4_kunit_conn_bound(x->held, s->ses));
	KUNIT_EXPECT_EQ(test, atomic64_read(&x->held->xpt_nfsd4_conn_gen),
			atomic64_read(&s->ses->se_conn_gen));
	KUNIT_EXPECT_TRUE(test, nfsd4_kunit_conn_bound(x->held, s->ses));

	rtcs_xp_lose(x);
	KUNIT_ASSERT_EQ(test, rtcs_conns(s, x->held), 0U);
	KUNIT_EXPECT_FALSE(test, nfsd4_kunit_conn_bound(x->held, s->ses));
}

/*
 * KC6 (MC4): a first SEQUENCE parked in its check on a connection that
 * another SEQUENCE binds meanwhile finds that conn under cl_lock and binds
 * nothing: one conn.
 */
static void nfsd_rtc_v4_slot_conn_bind_race(struct kunit *test)
{
	struct rtcs_put p = {};
	struct rtcs_xp *z;
	bool parked;
	struct rtcs *s;

	rtcs_need_smp(test);
	s = rtcs_setup_slots(test, 2);
	z = rtcs_xp_new(test);
	p.s = rtcs_peer(test, s);
	rtcs_xp_use(z, p.s->r);
	p.len = rtcs_seq(p.s, 1, 1, 1, true);
	parked = rtcs_park(test, &p, NFSD4_KUNIT_PARK_CONN);
	RTCS_EXPECT_STATUS(test, rtcs_seq_on(s, z->xprt, 0, s->seq + 1, 0),
			   nfs_ok);
	s->seq++;
	KUNIT_EXPECT_EQ(test, rtcs_conns(s, z->xprt), 1U);
	rtcs_unpark(&p);
	KUNIT_EXPECT_TRUE(test, parked);
	RTCS_EXPECT_STATUS(test, rtcs_status(p.s), nfs_ok);
	KUNIT_EXPECT_EQ(test, rtcs_conns(s, z->xprt), 1U);
	KUNIT_EXPECT_EQ(test, rtcs_users(z->xprt), 1U);
	rtcs_xp_home(z);
}

/*
 * KC7: the last put of a destroyed session with two conns unregisters both
 * users, queues both conns for kfree_rcu(), and does not warn (no reader
 * exists at the zero transition).
 */
static void nfsd_rtc_v4_slot_conn_session_free(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct svc_xprt *home = s->r->rq_xprt;
	struct rtcs_xp *z = rtcs_xp_new(test);

	RTCS_EXPECT_STATUS(test, rtcs_seq_on(s, z->xprt, 0, s->seq + 1, 0),
			   nfs_ok);
	s->seq++;
	KUNIT_ASSERT_EQ(test, rtcs_conns(s, NULL), 2U);
	KUNIT_EXPECT_EQ(test, rtcs_users(z->xprt), 1U);
	KUNIT_EXPECT_EQ(test, rtcs_users(home), 1U);
	kunit_warning_suppress(test) {
		rtcs_destroy_last_put(test, s);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
	KUNIT_EXPECT_EQ(test, rtcs_users(z->xprt), 0U);
	KUNIT_EXPECT_EQ(test, rtcs_users(home), 0U);
}

/*
 * KC8 (MC9): the teardown mark.  The last put of a destroyed session
 * unlinks a conn with list_del_rcu() and drops cl_lock before it
 * unregisters the conn's user; the user's transport closes in that gap and
 * nfsd4_conn_lost() runs on the conn.  It must see the conn unlinked
 * (nfsd4_conn_unlinked(): list_empty() stays false after list_del_rcu())
 * and do nothing; a conn it took as linked would be unlinked and freed a
 * second time.  The test holds the transport's xpt_lock to hold the put in
 * the gap, then does what call_xpt_users() does.  The unlink in the put
 * (nfsd4_del_conns()) must also replace se_conn_gen: a transport's cached
 * hit would otherwise outlive its conn.
 */
static void nfsd_rtc_v4_slot_conn_del_lost(struct kunit *test)
{
	bool gen_moved = false;
	struct rtcs_put p = {};
	s64 gen;
	struct nfsd4_conn *c = NULL;
	struct svc_xpt_user *u;
	struct nfs4_client *clp;
	struct svc_xprt *zx;
	struct rtcs_xp *z;
	bool gap = false, unlinked = false;
	unsigned long end;
	struct rtcs *s;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	clp = s->ses->se_client;
	z = rtcs_xp_new(test);
	zx = z->xprt;
	RTCS_EXPECT_STATUS(test, rtcs_seq_on(s, zx, 0, s->seq + 1, 0), nfs_ok);
	s->seq++;
	KUNIT_ASSERT_EQ(test, rtcs_users(zx), 1U);
	rtcs_destroy_to_last(test, s);
	gen = atomic64_read(&s->ses->se_conn_gen);

	p.s = s;
	p.ses = s->ses;
	init_completion(&p.done);
	p.task = rtcs_kthread(test, rtcs_put_task, &p, "rtcs-del");
	if (IS_ERR(p.task))
		KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
	spin_lock(&zx->xpt_lock);
	wake_up_process(p.task);
	/* The put (newest conn first: z's) has unlinked the conn and waits here. */
	end = jiffies + RTCS_WAIT;
	while (!(gap = rtcs_conns(s, zx) == 0) && time_before(jiffies, end))
		cpu_relax();
	/* The put holds the session while it waits on xpt_lock. */
	if (gap)
		gen_moved = atomic64_read(&p.ses->se_conn_gen) != gen;
	if (gap && !list_empty(&zx->xpt_users)) {
		u = list_first_entry(&zx->xpt_users, struct svc_xpt_user, list);
		c = container_of(u, struct nfsd4_conn, cn_xpt_user);
		/* seqpin: list_del_rcu() poisons ->prev; gap: off se_conns */
		unlinked = nfsd4_conn_unlinked(c);
		list_del_init(&u->list);
		/* A mutant's callback would oops: only a conn as it must be is lost. */
		if (unlinked)
			u->callback(u);
	}
	spin_unlock(&zx->xpt_lock);
	wait_for_completion(&p.done);
	s->session_live = false;
	KUNIT_EXPECT_TRUE(test, gap);
	KUNIT_EXPECT_TRUE(test, gen_moved);
	KUNIT_EXPECT_NOT_NULL(test, c);
	KUNIT_EXPECT_TRUE(test, unlinked);
	KUNIT_EXPECT_EQ(test, rtcs_users(zx), 0U);
	KUNIT_EXPECT_TRUE(test, list_empty(&clp->cl_sessions));
}

/* One round's other side: @a's own fields, then the round's transport */
struct rtcs_cr {
	struct rtcs_adv		a;
	struct rtcs_xp		*xp;
	struct svc_xprt		*sx;	/* the test thread's transport; NULL: home */
	unsigned int		round;
};

/*
 * Rounds of SEQUENCEs on slot 0 against one step of @a's adversary: it runs
 * once some SEQUENCEs answered OK, and one SEQUENCE starts after it
 * returned.  Every SEQUENCE answers OK: a conn check never fails a
 * connection of a client without SP4_MACH_CRED.  @next readies a round,
 * @end checks the quiescent state after it.
 */
static void rtcs_conn_race(struct kunit *test, struct rtcs_cr *c,
			   void (*next)(struct kunit *test, struct rtcs_cr *c),
			   void (*end)(struct kunit *test, struct rtcs_cr *c),
			   const char *name)
{
	unsigned long limit = jiffies + RTCS_RACE_TIME;
	struct rtcs_adv *a = &c->a;
	unsigned long ok = 0, bad = 0, adv_failed = 0;
	unsigned int rounds = 0, i;
	struct task_struct *task;
	__be32 status, last = nfs_ok;
	bool after;

	rtcs_need_smp(test);
	while (rounds < RTCS_RACE_ROUNDS && time_before(jiffies, limit)) {
		c->round = rounds;
		next(test, c);
		a->start = 1 + get_random_u32_below(RTCS_RACE_START);
		a->ok = 0;
		a->done = false;
		init_completion(&a->exit);
		task = rtcs_kthread(test, rtcs_adv_task, a, "rtcs-cadv");
		if (IS_ERR(task))
			KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
		wake_up_process(task);
		for (i = 0; i < RTCS_RACE_LOOPS; i++) {
			after = smp_load_acquire(&a->done);
			status = rtcs_seq_on(a->s, c->sx, 0, a->s->seq + 1, 0);
			if (status == nfs_ok) {
				a->s->seq++;
				WRITE_ONCE(a->ok, a->ok + 1);
				ok++;
			} else {
				bad++;
				last = status;
			}
			if (after)
				break;
		}
		wait_for_completion(&a->exit);
		adv_failed += a->status != nfs_ok;
		end(test, c);
		rounds++;
	}
	kunit_info(test, "%s: %u rounds, %lu OK, %lu other (last %u)\n", name,
		   rounds, ok, bad, be32_to_cpu(last));
	KUNIT_EXPECT_GT(test, ok, 0UL);
	KUNIT_EXPECT_EQ(test, bad, 0UL);
	KUNIT_EXPECT_EQ(test, adv_failed, 0UL);
	rtcs_expect_lockdep_clean(test);
}

/* RC1a: the adversary binds a second transport with a SEQUENCE, then loses it */
static __be32 rtcs_adv_churn(struct rtcs_adv *a)
{
	struct rtcs_cr *c = container_of(a, struct rtcs_cr, a);
	__be32 status = rtcs_seq_on(a->p, c->xp->xprt, 1, ++a->p->seq, 1);

	rtcs_xp_lose(c->xp);
	return status;
}

static void rtcs_next_churn(struct kunit *test, struct rtcs_cr *c)
{
	c->xp = rtcs_xp_new(test);
}

static void rtcs_end_churn(struct kunit *test, struct rtcs_cr *c)
{
	KUNIT_EXPECT_EQ(test, rtcs_conns(c->a.s, NULL), 1U);
}

static void nfsd_rtc_v4_slot_conn_churn_race(struct kunit *test)
{
	struct rtcs *s = rtcs_setup_slots(test, 2);
	struct rtcs_cr c = { .a = { .s = s, .fn = rtcs_adv_churn } };

	c.a.p = rtcs_peer(test, s);
	rtcs_conn_race(test, &c, rtcs_next_churn, rtcs_end_churn, "RC1a");
}

/* RC1b: the adversary loses the test thread's own transport */
static __be32 rtcs_adv_lose(struct rtcs_adv *a)
{
	struct rtcs_cr *c = container_of(a, struct rtcs_cr, a);

	rtcs_xp_lose(c->xp);
	return nfs_ok;
}

static void rtcs_next_own(struct kunit *test, struct rtcs_cr *c)
{
	c->xp = rtcs_xp_new(test);
	c->sx = c->xp->xprt;
	c->xp->held = c->xp->xprt;
	svc_xprt_get(c->xp->held);
}

static void rtcs_end_own(struct kunit *test, struct rtcs_cr *c)
{
	KUNIT_EXPECT_EQ(test, rtcs_conns(c->a.s, c->sx), 0U);
	KUNIT_EXPECT_EQ(test, rtcs_conns(c->a.s, NULL), 1U);
	svc_xprt_put(c->xp->held);
	c->xp->held = NULL;
	c->sx = NULL;
}

static void nfsd_rtc_v4_slot_conn_own_race(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct rtcs_cr c = { .a = { .s = s, .fn = rtcs_adv_lose } };

	rtcs_conn_race(test, &c, rtcs_next_own, rtcs_end_own, "RC1b");
}

/*
 * RC2: BIND_CONN_TO_SESSION on a second transport (odd rounds) and on the
 * home one, already bound (even rounds).
 */
static __be32 rtcs_adv_bind(struct rtcs_adv *a)
{
	struct rtcs_cr *c = container_of(a, struct rtcs_cr, a);

	return rtcs_bind(a->p, (c->round & 1) ? c->xp->xprt : c->xp->home);
}

static void rtcs_end_bind(struct kunit *test, struct rtcs_cr *c)
{
	KUNIT_EXPECT_EQ(test, rtcs_conns(c->a.s, c->xp->xprt), c->round & 1);
	KUNIT_EXPECT_EQ(test, rtcs_conns(c->a.s, c->xp->home), 1U);
	rtcs_xp_lose(c->xp);
}

static void nfsd_rtc_v4_slot_conn_bind_conn_race(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct rtcs_cr c = { .a = { .s = s, .fn = rtcs_adv_bind } };

	c.a.p = rtcs_peer(test, s);
	rtcs_conn_race(test, &c, rtcs_next_churn, rtcs_end_bind, "RC2");
}

/*
 * RC3: R1 with a second transport bound to the session; the adversary
 * destroys the session, then loses that transport while the SEQUENCEs'
 * last put frees the conns.
 */
static __be32 rtcs_adv_destroy_lose(struct rtcs_adv *a)
{
	struct rtcs_cr *c = container_of(a, struct rtcs_cr, a);
	__be32 status = rtcs_adv_destroy(a);

	rtcs_xp_lose(c->xp);
	return status;
}

static void rtcs_next_conn_session(struct kunit *test, struct rtcs_adv *a)
{
	struct rtcs_cr *c = container_of(a, struct rtcs_cr, a);

	rtcs_next_session(test, a);
	c->xp = rtcs_xp_new(test);
	RTCS_EXPECT_STATUS(test, rtcs_bind(a->p, c->xp->xprt), nfs_ok);
}

static void nfsd_rtc_v4_slot_conn_destroy_race(struct kunit *test)
{
	struct rtcs *s = rtcs_setup(test);
	struct rtcs_cr c = { .a = { .s = s, .fn = rtcs_adv_destroy_lose } };

	c.a.p = rtcs_peer(test, s);
	rtcs_race(test, &c.a, rtcs_next_conn_session, "RC3", false);
}

/*
 * RC5 (smoke): two first SEQUENCEs on one new transport, on two slots, bind
 * it once.  The spin on @go does not reach the window between the peek and
 * the bind; KC6 holds that window and is MC4's killer, this only exercises
 * the two paths together under KASAN and lockdep.
 */
struct rtcs_two {
	struct rtcs	*p;
	struct svc_xprt	*xprt;
	atomic_t	go;
	__be32		status;
	struct completion done;
};

static int rtcs_two_task(void *data)
{
	struct rtcs_two *t = data;

	while (!atomic_read_acquire(&t->go))
		cpu_relax();
	t->status = rtcs_seq_on(t->p, t->xprt, 1, ++t->p->seq, 1);
	complete(&t->done);
	return 0;
}

static void nfsd_rtc_v4_slot_conn_first_race(struct kunit *test)
{
	unsigned long limit = jiffies + RTCS_RACE_TIME;
	struct rtcs *s;
	struct rtcs *p;
	unsigned int rounds = 0;

	rtcs_need_smp(test);
	s = rtcs_setup_slots(test, 2);
	p = rtcs_peer(test, s);
	while (rounds < RTCS_RACE_ROUNDS && time_before(jiffies, limit)) {
		struct rtcs_xp *z = rtcs_xp_new(test);
		struct rtcs_two t = { .p = p, .xprt = z->xprt };
		struct task_struct *task;

		init_completion(&t.done);
		task = rtcs_kthread(test, rtcs_two_task, &t, "rtcs-two");
		if (IS_ERR(task))
			KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
		wake_up_process(task);
		atomic_set_release(&t.go, 1);
		RTCS_EXPECT_STATUS(test, rtcs_seq_on(s, z->xprt, 0, s->seq + 1,
						     1), nfs_ok);
		s->seq++;
		wait_for_completion(&t.done);
		RTCS_EXPECT_STATUS(test, t.status, nfs_ok);
		KUNIT_EXPECT_EQ(test, rtcs_conns(s, z->xprt), 1U);
		KUNIT_EXPECT_EQ(test, rtcs_users(z->xprt), 1U);
		rtcs_xp_lose(z);
		rounds++;
	}
	kunit_info(test, "RC5: %u rounds\n", rounds);
	KUNIT_EXPECT_GT(test, rounds, 0U);
	rtcs_expect_lockdep_clean(test);
}

/*
 * Site 2 (S2): find_stateid_by_type() looks a stid up under RCU and pins it
 * with refcount_inc_not_zero(); only a miss takes cl_lock.  A kthread runs
 * the lookup so the case can hold cl_lock or free the stid under it.
 */
struct rtcs_stid {
	struct nfs4_client	*clp;
	stateid_t		st;
	unsigned short		typemask;	/* 0: SC_TYPE_OPEN */
	unsigned short		ok_states;
	struct nfs4_stid	*found;
	struct task_struct	*task;
	struct completion	done;
};

static int rtcs_stid_task(void *data)
{
	struct rtcs_stid *f = data;

	f->found = nfsd4_kunit_find_stid(f->clp, &f->st,
					 f->typemask ?: SC_TYPE_OPEN,
					 f->ok_states);
	complete(&f->done);
	return 0;
}

/* @f's lookup of @s, on a thread not yet woken */
static void rtcs_stid_start(struct kunit *test, struct rtcs_stid *f,
			    struct nfs4_client *clp, struct nfs4_stid *s)
{
	f->clp = clp;
	f->st = s->sc_stateid;
	init_completion(&f->done);
	f->task = rtcs_kthread(test, rtcs_stid_task, f, "rtcs-stid");
	if (IS_ERR(f->task))
		KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
}

/* S2-1: a live open stid is found and pinned while the case holds cl_lock */
static void nfsd_rtc_v4_stid_hit(struct kunit *test)
{
	struct rtcs_stid f = {};
	struct nfs4_client *clp;
	struct nfs4_stid *s;
	unsigned long end;
	bool done;

	rtcs_need_smp(test);
	clp = rtcs_setup(test)->ses->se_client;
	s = nfsd4_kunit_new_typed_stid(clp, SC_TYPE_OPEN);
	KUNIT_ASSERT_NOT_NULL(test, s);
	rtcs_stid_start(test, &f, clp, s);
	spin_lock(&clp->cl_lock);
	wake_up_process(f.task);
	end = jiffies + RTCS_WAIT;
	while (!completion_done(&f.done) && time_before(jiffies, end))
		cpu_relax();
	done = completion_done(&f.done);
	spin_unlock(&clp->cl_lock);
	wait_for_completion(&f.done);
	KUNIT_EXPECT_TRUE(test, done);
	KUNIT_EXPECT_PTR_EQ(test, f.found, s);
	KUNIT_EXPECT_EQ(test, refcount_read(&s->sc_count), 2);
	if (f.found)
		nfs4_put_stid(f.found);
	nfs4_put_stid(s);
	rtcs_expect_lockdep_clean(test);
}

/*
 * S2-2: an unknown id, a wrong type, an untyped stid and a status outside
 * ok_states are misses on both paths, and leave the count as it was.
 */
static void nfsd_rtc_v4_stid_miss(struct kunit *test)
{
	struct nfs4_client *clp = rtcs_setup(test)->ses->se_client;
	struct nfs4_stid *s = nfsd4_kunit_new_typed_stid(clp, SC_TYPE_OPEN);
	struct nfs4_stid *got;
	stateid_t t;

	KUNIT_ASSERT_NOT_NULL(test, s);
	t = s->sc_stateid;
	KUNIT_EXPECT_NULL(test, nfsd4_kunit_find_stid(clp, &t, SC_TYPE_LOCK, 0));

	spin_lock(&clp->cl_lock);
	WRITE_ONCE(s->sc_status, s->sc_status | SC_STATUS_CLOSED);
	spin_unlock(&clp->cl_lock);
	KUNIT_EXPECT_NULL(test, nfsd4_kunit_find_stid(clp, &t, SC_TYPE_OPEN, 0));
	got = nfsd4_kunit_find_stid(clp, &t, SC_TYPE_OPEN, SC_STATUS_CLOSED);
	KUNIT_EXPECT_PTR_EQ(test, got, s);
	if (got)
		nfs4_put_stid(got);
	spin_lock(&clp->cl_lock);
	WRITE_ONCE(s->sc_status, s->sc_status & ~SC_STATUS_CLOSED);
	/* As nfs4_alloc_stid() publishes it, before its type is set */
	WRITE_ONCE(s->sc_type, 0);
	spin_unlock(&clp->cl_lock);
	KUNIT_EXPECT_NULL(test, nfsd4_kunit_find_stid(clp, &t, SC_TYPE_OPEN, 0));
	spin_lock(&clp->cl_lock);
	smp_store_release(&s->sc_type, SC_TYPE_OPEN);
	spin_unlock(&clp->cl_lock);

	t.si_opaque.so_id = U32_MAX;
	KUNIT_EXPECT_NULL(test, nfsd4_kunit_find_stid(clp, &t, SC_TYPE_OPEN, 0));
	KUNIT_EXPECT_EQ(test, refcount_read(&s->sc_count), 1);
	nfs4_put_stid(s);
}

/*
 * S2-3: a lookup that has the stid from the idr but no reference yet, while
 * the last put removes and frees it, misses; the memory it still reads is
 * kept for its RCU section (KASAN is the oracle).
 */
static void nfsd_rtc_v4_stid_freed(struct kunit *test)
{
	struct rtcs_stid f = {};
	struct nfs4_client *clp;
	struct nfs4_stid *s;
	bool parked;

	rtcs_need_smp(test);
	clp = rtcs_setup(test)->ses->se_client;
	s = nfsd4_kunit_new_typed_stid(clp, SC_TYPE_OPEN);
	KUNIT_ASSERT_NOT_NULL(test, s);
	rtcs_stid_start(test, &f, clp, s);
	nfsd4_kunit_park_arm(NFSD4_KUNIT_PARK_STID);
	wake_up_process(f.task);
	parked = nfsd4_kunit_park_wait(jiffies + RTCS_WAIT);
	nfs4_put_stid(s);
	nfsd4_kunit_park_release();
	wait_for_completion(&f.done);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_NULL(test, f.found);
	rtcs_expect_lockdep_clean(test);
}

/* Start @f's lookup of @s (f->typemask, f->ok_states), parked at @at */
static bool rtcs_stid_park(struct kunit *test, struct rtcs_stid *f,
			   struct nfs4_client *clp, struct nfs4_stid *s,
			   enum nfsd4_kunit_park_at at)
{
	rtcs_stid_start(test, f, clp, s);
	nfsd4_kunit_park_arm(at);
	wake_up_process(f->task);
	return nfsd4_kunit_park_wait(jiffies + RTCS_WAIT);
}

#define RTCS_STID_REUSE	64

/*
 * S2-4: as S2-3, then the slab hands out new stids of @type before the
 * lookup resumes: none is at the parked pointer (its memory is held for
 * the lookup's RCU section), the lookup misses, and their counts are
 * untouched.  Run for open, deleg and copy stids, one per stid slab but
 * the layout slab; a copy stid is never pinned, yet its memory is read.
 */
static void rtcs_stid_reused(struct kunit *test, struct nfs4_client *clp,
			     unsigned short type)
{
	struct rtcs_stid f = { .typemask = type };
	struct nfs4_stid *s, *n[RTCS_STID_REUSE];
	bool parked, reused = false;
	int i, made;

	s = nfsd4_kunit_new_typed_stid(clp, type);
	KUNIT_ASSERT_NOT_NULL(test, s);
	parked = rtcs_stid_park(test, &f, clp, s, NFSD4_KUNIT_PARK_STID);
	nfs4_put_stid(s);
	for (made = 0; made < RTCS_STID_REUSE; made++) {
		n[made] = nfsd4_kunit_new_typed_stid(clp, type);
		if (!n[made])
			break;
		reused |= n[made] == s;
	}
	nfsd4_kunit_park_release();
	wait_for_completion(&f.done);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_EQ(test, made, RTCS_STID_REUSE);
	KUNIT_EXPECT_FALSE_MSG(test, reused, "type %#x", type);
	KUNIT_EXPECT_NULL(test, f.found);
	for (i = 0; i < made; i++) {
		KUNIT_EXPECT_EQ(test, refcount_read(&n[i]->sc_count), 1);
		nfs4_put_stid(n[i]);
	}
	if (f.found)
		nfs4_put_stid(f.found);
}

static void nfsd_rtc_v4_stid_reused(struct kunit *test)
{
	struct nfs4_client *clp;

	rtcs_need_smp(test);
	clp = rtcs_setup(test)->ses->se_client;
	rtcs_stid_reused(test, clp, SC_TYPE_OPEN);
	rtcs_stid_reused(test, clp, SC_TYPE_DELEG);
	rtcs_stid_reused(test, clp, SC_TYPE_COPY);
	rtcs_expect_lockdep_clean(test);
}

/*
 * S2-5: @status is set on a stid of @type between the lookup's pre-check
 * and its increment: the lookup returns what the locked lookup returns
 * (NULL, as ok_states is 0) and the count is back where it was.
 */
static void rtcs_stid_flip(struct kunit *test, struct nfs4_client *clp,
			   unsigned short type, unsigned short status)
{
	struct rtcs_stid f = { .typemask = type };
	struct nfs4_stid *s, *got;
	bool parked;

	s = nfsd4_kunit_new_typed_stid(clp, type);
	KUNIT_ASSERT_NOT_NULL(test, s);
	parked = rtcs_stid_park(test, &f, clp, s, NFSD4_KUNIT_PARK_STID);
	spin_lock(&clp->cl_lock);
	WRITE_ONCE(s->sc_status, s->sc_status | status);
	spin_unlock(&clp->cl_lock);
	nfsd4_kunit_park_release();
	wait_for_completion(&f.done);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_NULL_MSG(test, f.found, "status %#x", status);
	KUNIT_EXPECT_EQ(test, refcount_read(&s->sc_count), f.found ? 2 : 1);
	if (f.found)
		nfs4_put_stid(f.found);
	got = nfsd4_kunit_find_stid(clp, &f.st, type, status);
	KUNIT_EXPECT_PTR_EQ(test, got, s);
	if (got)
		nfs4_put_stid(got);
	spin_lock(&clp->cl_lock);
	WRITE_ONCE(s->sc_status, s->sc_status & ~status);	/* no cl_admin_revoked count to drop */
	spin_unlock(&clp->cl_lock);
	nfs4_put_stid(s);
}

static void nfsd_rtc_v4_stid_status_flip(struct kunit *test)
{
	struct nfs4_client *clp;

	rtcs_need_smp(test);
	clp = rtcs_setup(test)->ses->se_client;
	rtcs_stid_flip(test, clp, SC_TYPE_OPEN, SC_STATUS_CLOSED);
	/* revoke_delegation(), as the laundromat's revoke sets it */
	rtcs_stid_flip(test, clp, SC_TYPE_DELEG, SC_STATUS_REVOKED);
	rtcs_stid_flip(test, clp, SC_TYPE_DELEG, SC_STATUS_ADMIN_REVOKED);
	rtcs_expect_lockdep_clean(test);
}

struct rtcs_close40 {
	struct nfs4_stid	*s;
	struct completion	done;
};

static int rtcs_close_task(void *data)
{
	struct rtcs_close40 *c = data;

	nfsd4_kunit_close40(c->s);
	complete(&c->done);
	return 0;
}

/*
 * S2-6: a lookup holds its pin on the open stid, not yet rechecked, while
 * a v4.0 CLOSE reaches move_to_close_lru(): the closer waits until the
 * lookup sees SC_STATUS_CLOSED and drops the pin, then puts sc_file once.
 */
static void nfsd_rtc_v4_stid_close40(struct kunit *test)
{
	struct rtcs_stid f = { .typemask = SC_TYPE_OPEN };
	struct rtcs_close40 c = {};
	struct task_struct *task;
	struct nfs4_client *clp;
	struct nfs4_file *fp;
	unsigned int ref, ref_blocked;
	bool parked, blocked, done;
	struct rtcs *s;

	rtcs_need_smp(test);
	s = rtcs_io_setup(test);
	clp = s->ses->se_client;
	/* The reference nfs4_preprocess_seqid_op() gives nfsd4_close() */
	c.s = nfsd4_kunit_find_stid(clp, &s->sid, SC_TYPE_OPEN, 0);
	KUNIT_ASSERT_NOT_NULL(test, c.s);
	fp = c.s->sc_file;
	if (!fp)
		nfs4_put_stid(c.s);
	KUNIT_ASSERT_NOT_NULL(test, fp);
	get_nfs4_file(fp);
	ref = refcount_read(&fp->fi_ref);
	init_completion(&c.done);
	task = rtcs_kthread(test, rtcs_close_task, &c, "rtcs-close");
	if (IS_ERR(task)) {
		put_nfs4_file(fp);
		nfs4_put_stid(c.s);
		KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
	}
	parked = rtcs_stid_park(test, &f, clp, c.s, NFSD4_KUNIT_PARK_STID_REF);
	wake_up_process(task);
	blocked = !wait_for_completion_timeout(&c.done, HZ / 2);
	ref_blocked = refcount_read(&fp->fi_ref);
	nfsd4_kunit_park_release();
	wait_for_completion(&f.done);
	done = wait_for_completion_timeout(&c.done, RTCS_WAIT);
	if (!done) {
		/* An undo that did not wake it: let the closer finish */
		nfsd4_kunit_close_wq_wake();
		wait_for_completion(&c.done);
	}
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_TRUE(test, blocked);
	KUNIT_EXPECT_EQ(test, ref_blocked, ref);
	KUNIT_EXPECT_TRUE_MSG(test, done, "closer not woken by the undo");
	KUNIT_EXPECT_NULL(test, f.found);
	if (f.found)
		nfs4_put_stid(f.found);
	/* oo_last_closed_stid holds it; destroying the client frees it */
	KUNIT_EXPECT_NULL(test, READ_ONCE(c.s->sc_file));
	KUNIT_EXPECT_EQ(test, refcount_read(&fp->fi_ref), ref - 1);
	put_nfs4_file(fp);
	kunit_remove_action(test, rtcs_io_close, s);
	rtcs_expect_lockdep_clean(test);
}

/*
 * S2-7: every other reference is dropped while the lookup holds its pin
 * and its recheck will fail: the lookup's undo is the final put, which
 * empties the idr slot and frees the stid once.
 */
static void nfsd_rtc_v4_stid_last_holder(struct kunit *test)
{
	struct rtcs_stid f = { .typemask = SC_TYPE_OPEN };
	struct nfs4_client *clp;
	struct nfs4_stid *s;
	int frees, held;
	bool parked;
	void *slot;
	u32 id;

	rtcs_need_smp(test);
	clp = rtcs_setup(test)->ses->se_client;
	s = nfsd4_kunit_new_typed_stid(clp, SC_TYPE_OPEN);
	KUNIT_ASSERT_NOT_NULL(test, s);
	id = s->sc_stateid.si_opaque.so_id;
	frees = atomic_read(&nfsd4_kunit_stid_frees);
	parked = rtcs_stid_park(test, &f, clp, s, NFSD4_KUNIT_PARK_STID_REF);
	spin_lock(&clp->cl_lock);
	WRITE_ONCE(s->sc_status, s->sc_status | SC_STATUS_CLOSED);
	spin_unlock(&clp->cl_lock);
	nfs4_put_stid(s);
	held = atomic_read(&nfsd4_kunit_stid_frees) - frees;
	nfsd4_kunit_park_release();
	wait_for_completion(&f.done);
	spin_lock(&clp->cl_lock);
	slot = idr_find(&clp->cl_stateids, id);
	spin_unlock(&clp->cl_lock);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_EQ(test, held, 0);
	KUNIT_EXPECT_NULL(test, f.found);
	KUNIT_EXPECT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, atomic_read(&nfsd4_kunit_stid_frees) - frees, 1);
	rtcs_expect_lockdep_clean(test);
}

/*
 * S2-8/S2-9: a lookup thread spins over the ids around the newest open
 * stid while the case runs OPEN, LOCK, LOCKU, FREE_STATEID and CLOSE (v4.1)
 * on a churn owner; every stid it pins has its file and owner set.
 */
struct rtcs_churn {
	struct nfs4_client	*clp;
	unsigned short		ok_states;
	u32			id;		/* the newest open's so_id */
	bool			stop;
	unsigned long		hits;
	unsigned long		bad;
	struct completion	done;
};

static int rtcs_churn_task(void *data)
{
	struct rtcs_churn *c = data;
	struct nfs4_ol_stateid *stp;
	struct nfs4_stid *s;
	stateid_t t = {};
	u32 id;

	t.si_opaque.so_clid = c->clp->cl_clientid;
	while (!READ_ONCE(c->stop)) {
		for (id = READ_ONCE(c->id); id < READ_ONCE(c->id) + 6; id++) {
			t.si_opaque.so_id = id;
			s = nfsd4_kunit_find_stid(c->clp, &t,
						  SC_TYPE_OPEN | SC_TYPE_LOCK,
						  c->ok_states);
			if (!s)
				continue;
			stp = openlockstateid(s);
			c->hits++;
			if (!READ_ONCE(s->sc_file) ||
			    !READ_ONCE(stp->st_stateowner))
				c->bad++;
			nfs4_put_stid(s);
		}
		cond_resched();
	}
	complete(&c->done);
	return 0;
}

static __be32 *rtcs_put_sid41(__be32 *p, const stateid_t *sid)
{
	*p++ = 0;			/* generation 0: the current one */
	return xdr_encode_opaque_fixed(p, &sid->si_opaque,
				       sizeof(sid->si_opaque));
}

/* SEQUENCE, PUTFH and the one op from @p to @end; status of that op */
static __be32 rtcs_churn_op(struct rtcs *s, __be32 *end)
{
	struct nfsd4_compoundargs *args = s->r->rq_argp;

	s->plen = 0;
	s->tail_len = 0;
	if (rtcs_run(s, (end - s->w) * 4, false))
		return nfserr_serverfault;
	return args->ops[2].status;
}

/* No assert: the lookup thread runs on @c, on this stack, until stopped */
static bool rtcs_churn_failed(struct kunit *test, __be32 st, const char *op,
			      unsigned int i)
{
	if (st == nfs_ok)
		return false;
	KUNIT_FAIL(test, "%s %u: status %u", op, i, be32_to_cpu(st));
	return true;
}

#define RTCS_CHURN_LOOPS	2000
#define RTCS_CHURN_TIME		(20 * HZ)

static void rtcs_churn(struct kunit *test, unsigned short ok_states)
{
	struct rtcs_churn c = { .ok_states = ok_states };
	struct task_struct *task;
	stateid_t open, lock;
	unsigned long end;
	struct rtcs *s;
	unsigned int i;
	__be32 *p;

	rtcs_need_smp(test);
	s = rtcs_io_setup(test);
	clear_bit(RQ_RTC_TRY, &s->r->rq_flags);
	s->t->mode = RTCN_SYNC;
	c.clp = s->ses->se_client;
	c.id = s->sid.si_opaque.so_id;
	init_completion(&c.done);
	task = rtcs_kthread(test, rtcs_churn_task, &c, "rtcs-churn");
	if (IS_ERR(task))
		KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
	wake_up_process(task);
	end = jiffies + RTCS_CHURN_TIME;
	for (i = 0; i < RTCS_CHURN_LOOPS && time_before(jiffies, end); i++) {
		struct nfsd4_compoundargs *args = s->r->rq_argp;
		__be32 st;

		p = rtcs_seq_putfh(s, ++s->seq, 3);
		*p++ = cpu_to_be32(OP_OPEN);
		*p++ = 0;
		*p++ = cpu_to_be32(NFS4_SHARE_ACCESS_BOTH |
				   NFS4_SHARE_WANT_NO_DELEG);
		*p++ = 0;
		p = xdr_encode_opaque_fixed(p, &s->clientid,
					    sizeof(s->clientid));
		p = xdr_encode_opaque(p, "rtc-v4-churn", 12);
		*p++ = cpu_to_be32(NFS4_OPEN_NOCREATE);
		*p++ = cpu_to_be32(NFS4_OPEN_CLAIM_FH);
		st = rtcs_churn_op(s, p);
		if (rtcs_churn_failed(test, st, "OPEN", i))
			break;
		open = args->ops[2].u.open.op_stateid;
		WRITE_ONCE(c.id, open.si_opaque.so_id);

		p = rtcs_seq_putfh(s, ++s->seq, 3);
		*p++ = cpu_to_be32(OP_LOCK);
		*p++ = cpu_to_be32(NFS4_WRITE_LT);
		*p++ = 0;			/* reclaim */
		p = xdr_encode_hyper(p, 0);
		p = xdr_encode_hyper(p, 4096);
		*p++ = cpu_to_be32(1);		/* new lock owner */
		*p++ = 0;			/* open seqid */
		p = rtcs_put_sid41(p, &open);
		*p++ = 0;			/* lock seqid */
		p = xdr_encode_opaque_fixed(p, &s->clientid,
					    sizeof(s->clientid));
		p = xdr_encode_opaque(p, "rtc-v4-locker", 13);
		st = rtcs_churn_op(s, p);
		if (rtcs_churn_failed(test, st, "LOCK", i))
			break;
		lock = args->ops[2].u.lock.lk_resp_stateid;

		p = rtcs_seq_putfh(s, ++s->seq, 3);
		*p++ = cpu_to_be32(OP_LOCKU);
		*p++ = cpu_to_be32(NFS4_WRITE_LT);
		*p++ = 0;			/* seqid */
		p = rtcs_put_sid41(p, &lock);
		p = xdr_encode_hyper(p, 0);
		p = xdr_encode_hyper(p, 4096);
		st = rtcs_churn_op(s, p);
		if (rtcs_churn_failed(test, st, "LOCKU", i))
			break;

		p = rtcs_seq_putfh(s, ++s->seq, 3);
		*p++ = cpu_to_be32(OP_FREE_STATEID);
		p = rtcs_put_sid41(p, &lock);
		st = rtcs_churn_op(s, p);
		if (rtcs_churn_failed(test, st, "FREE_STATEID", i))
			break;

		p = rtcs_seq_putfh(s, ++s->seq, 3);
		*p++ = cpu_to_be32(OP_CLOSE);
		*p++ = 0;
		p = rtcs_put_sid41(p, &open);
		st = rtcs_churn_op(s, p);
		if (rtcs_churn_failed(test, st, "CLOSE", i))
			break;
	}
	WRITE_ONCE(c.stop, true);
	wait_for_completion(&c.done);
	kunit_info(test, "%u rounds, %lu pins", i, c.hits);
	KUNIT_EXPECT_GT(test, i, 0U);
	KUNIT_EXPECT_GT(test, c.hits, 0UL);
	KUNIT_EXPECT_EQ(test, c.bad, 0UL);
	rtcs_expect_lockdep_clean(test);
}

/* S2-8: a pinned open or lock stid is fully built (sc_type stored last) */
static void nfsd_rtc_v4_stid_init_race(struct kunit *test)
{
	rtcs_churn(test, 0);
}

/*
 * S2-9: the same churn with closed stids pinnable too, so lookups overlap
 * FREE_STATEID and CLOSE; KASAN, lockdep and PROVE_RCU are the oracles.
 * An OPEN here grants no delegation (no callback channel) and no export
 * here hands out layouts, so DELEGRETURN and LAYOUTRETURN are S2-9a and
 * S2-9b, which run each op's stid steps on a stid made for the case.
 */
static void nfsd_rtc_v4_stid_op_race(struct kunit *test)
{
	rtcs_churn(test, SC_STATUS_CLOSED);
}

/*
 * S2-8d: the OPEN or LOCK that is building a stid parks with it in the idr
 * and sc_type still 0, under cl_lock and fi_lock.  The RCU lookup of its id
 * (no cl_lock, which the parked thread holds) misses; once released the
 * stid is found with sc_file and st_stateowner set.
 */
struct rtcs_s8d {
	struct nfs4_client	*clp;
	struct nfs4_stid	*found;
	bool			parked;
	struct completion	done;
};

static int rtcs_s8d_task(void *data)
{
	struct rtcs_s8d *d = data;
	stateid_t t;

	d->parked = nfsd4_kunit_park_wait(jiffies + RTCS_WAIT);
	if (d->parked) {
		t = nfsd4_kunit_parked_stateid();
		d->found = nfsd4_kunit_find_stid_rcu(d->clp, &t,
						     SC_TYPE_OPEN | SC_TYPE_LOCK,
						     0);
	}
	nfsd4_kunit_park_release();
	complete(&d->done);
	return 0;
}

/* The op built at @p run with its init parked; @sid is the stid it made */
static void rtcs_s8d_op(struct kunit *test, struct rtcs *s, __be32 *p,
			bool lock, stateid_t *sid)
{
	struct nfsd4_compoundargs *args = s->r->rq_argp;
	const char *op = lock ? "LOCK" : "OPEN";
	struct rtcs_s8d d = { .clp = s->ses->se_client };
	struct task_struct *task;
	struct nfs4_stid *got;
	__be32 st;

	init_completion(&d.done);
	task = rtcs_kthread(test, rtcs_s8d_task, &d, "rtcs-s8d");
	if (IS_ERR(task))
		KUNIT_FAIL_AND_ABORT(test, RTCS_NO_KTHREAD);
	nfsd4_kunit_park_arm(NFSD4_KUNIT_PARK_INIT);
	wake_up_process(task);
	st = rtcs_churn_op(s, p);
	wait_for_completion(&d.done);
	nfsd4_kunit_park_release();
	KUNIT_EXPECT_TRUE_MSG(test, d.parked, "%s", op);
	KUNIT_EXPECT_NULL_MSG(test, d.found, "%s: unbuilt stid pinned", op);
	if (d.found)
		nfs4_put_stid(d.found);
	KUNIT_ASSERT_EQ_MSG(test, be32_to_cpu(st), 0U, "%s", op);
	*sid = lock ? args->ops[2].u.lock.lk_resp_stateid :
		      args->ops[2].u.open.op_stateid;
	got = nfsd4_kunit_find_stid(d.clp, sid, SC_TYPE_OPEN | SC_TYPE_LOCK, 0);
	KUNIT_ASSERT_NOT_NULL_MSG(test, got, "%s", op);
	KUNIT_EXPECT_NOT_NULL_MSG(test, READ_ONCE(got->sc_file), "%s", op);
	KUNIT_EXPECT_NOT_NULL_MSG(test,
				  READ_ONCE(openlockstateid(got)->st_stateowner),
				  "%s", op);
	nfs4_put_stid(got);
}

static void nfsd_rtc_v4_stid_init_park(struct kunit *test)
{
	stateid_t open, lock;
	struct rtcs *s;
	__be32 *p;

	rtcs_need_smp(test);
	s = rtcs_io_setup(test);
	clear_bit(RQ_RTC_TRY, &s->r->rq_flags);
	s->t->mode = RTCN_SYNC;

	p = rtcs_seq_putfh(s, ++s->seq, 3);
	*p++ = cpu_to_be32(OP_OPEN);
	*p++ = 0;
	*p++ = cpu_to_be32(NFS4_SHARE_ACCESS_BOTH | NFS4_SHARE_WANT_NO_DELEG);
	*p++ = 0;
	p = xdr_encode_opaque_fixed(p, &s->clientid, sizeof(s->clientid));
	p = xdr_encode_opaque(p, "rtc-v4-park", 11);
	*p++ = cpu_to_be32(NFS4_OPEN_NOCREATE);
	*p++ = cpu_to_be32(NFS4_OPEN_CLAIM_FH);
	rtcs_s8d_op(test, s, p, false, &open);

	p = rtcs_seq_putfh(s, ++s->seq, 3);
	*p++ = cpu_to_be32(OP_LOCK);
	*p++ = cpu_to_be32(NFS4_WRITE_LT);
	*p++ = 0;			/* reclaim */
	p = xdr_encode_hyper(p, 0);
	p = xdr_encode_hyper(p, 4096);
	*p++ = cpu_to_be32(1);		/* new lock owner */
	*p++ = 0;			/* open seqid */
	p = rtcs_put_sid41(p, &open);
	*p++ = 0;			/* lock seqid */
	p = xdr_encode_opaque_fixed(p, &s->clientid, sizeof(s->clientid));
	p = xdr_encode_opaque(p, "rtc-v4-parker", 13);
	rtcs_s8d_op(test, s, p, true, &lock);

	p = rtcs_seq_putfh(s, ++s->seq, 3);
	*p++ = cpu_to_be32(OP_CLOSE);
	*p++ = 0;
	p = rtcs_put_sid41(p, &open);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rtcs_churn_op(s, p)), 0U);
	rtcs_expect_lockdep_clean(test);
}

#define RTCS_STID_MANY	16

/*
 * S2-10: lookups pin and put stids of a client the case holds; then every
 * stid is put (their frees queued behind a grace period) and the client is
 * expired and destroyed at once.
 */
static void nfsd_rtc_v4_stid_client_destroy(struct kunit *test)
{
	struct nfs4_stid *n[RTCS_STID_MANY], *got;
	struct nfs4_client *clp;
	struct rtcs *s;
	int i;

	s = rtcs_setup(test);
	clp = s->ses->se_client;
	KUNIT_ASSERT_PTR_EQ(test, rtcs_get(s), s->ses);
	for (i = 0; i < RTCS_STID_MANY; i++) {
		n[i] = nfsd4_kunit_new_typed_stid(clp, i & 1 ? SC_TYPE_DELEG :
							      SC_TYPE_OPEN);
		KUNIT_ASSERT_NOT_NULL(test, n[i]);
	}
	for (i = 0; i < RTCS_STID_MANY; i++) {
		got = nfsd4_kunit_find_stid(clp, &n[i]->sc_stateid,
					    n[i]->sc_type, 0);
		KUNIT_EXPECT_PTR_EQ(test, got, n[i]);
		if (got)
			nfs4_put_stid(got);
		nfs4_put_stid(n[i]);
	}
	nfsd4_kunit_put_session(s->ses);
	KUNIT_EXPECT_EQ(test, (__force u32)nfsd4_kunit_mark_client_expired(clp),
			(__force u32)nfs_ok);
	nfsd4_kunit_expire_client(clp);
	s->session_live = false;
	s->client_live = false;
	rtcs_expect_lockdep_clean(test);
}

/*
 * The open stid of an io fixture, held: a layout stid is made on its file.
 * Put it when done.
 */
static struct nfs4_stid *rtcs_layout_parent(struct kunit *test,
					    struct nfs4_client **clpp)
{
	struct nfs4_stid *o;
	struct rtcs *r;

	if (!IS_ENABLED(CONFIG_NFSD_PNFS))
		kunit_skip(test, "needs CONFIG_NFSD_PNFS");
	rtcs_need_smp(test);
	r = rtcs_io_setup(test);
	*clpp = r->ses->se_client;
	o = nfsd4_kunit_find_stid(*clpp, &r->sid, SC_TYPE_OPEN, 0);
	KUNIT_ASSERT_NOT_NULL(test, o);
	if (!o->sc_file) {
		nfs4_put_stid(o);
		KUNIT_FAIL_AND_ABORT(test, "open stid has no file");
	}
	return o;
}

/* A layout stid on @o's file; @o is put if there is none */
static struct nfs4_stid *rtcs_layout_stid(struct kunit *test,
					  struct nfs4_client *clp,
					  struct nfs4_stid *o)
{
	struct nfs4_stid *s = nfsd4_kunit_new_layout_stid(clp, o->sc_file);

	if (!s) {
		nfs4_put_stid(o);
		KUNIT_FAIL_AND_ABORT(test, "no layout stid");
	}
	return s;
}

/*
 * S2-4 for the layout slab: a lookup parked with the layout stid from the
 * idr, the last put frees it (nfsd4_free_layout_stateid, kfree_rcu), and
 * new layout stids are made before the lookup resumes: none reuses the
 * parked memory, the lookup misses (KASAN is the oracle).
 */
static void nfsd_rtc_v4_stid_layout_reused(struct kunit *test)
{
	struct rtcs_stid f = { .typemask = SC_TYPE_LAYOUT };
	struct nfs4_stid *s, *o, *n[RTCS_STID_REUSE];
	struct nfs4_client *clp;
	bool parked, reused = false;
	int i, made;

	o = rtcs_layout_parent(test, &clp);
	s = rtcs_layout_stid(test, clp, o);
	parked = rtcs_stid_park(test, &f, clp, s, NFSD4_KUNIT_PARK_STID);
	nfs4_put_stid(s);
	for (made = 0; made < RTCS_STID_REUSE; made++) {
		n[made] = nfsd4_kunit_new_layout_stid(clp, o->sc_file);
		if (!n[made])
			break;
		reused |= n[made] == s;
	}
	nfsd4_kunit_park_release();
	wait_for_completion(&f.done);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_EQ(test, made, RTCS_STID_REUSE);
	KUNIT_EXPECT_FALSE_MSG(test, reused, "layout stid reused while parked");
	KUNIT_EXPECT_NULL(test, f.found);
	if (f.found)
		nfs4_put_stid(f.found);
	for (i = 0; i < made; i++) {
		KUNIT_EXPECT_EQ(test, refcount_read(&n[i]->sc_count), 1);
		nfs4_put_stid(n[i]);
	}
	nfs4_put_stid(o);
	rtcs_expect_lockdep_clean(test);
}

static void *rtcs_stid_slot(struct nfs4_client *clp, u32 id)
{
	void *slot;

	spin_lock(&clp->cl_lock);
	slot = idr_find(&clp->cl_stateids, id);
	spin_unlock(&clp->cl_lock);
	return slot;
}

/*
 * S2-9a/S2-9b: a return op runs to completion while a lookup holds its pin
 * on the stid, not yet rechecked.  @ret is what the op does once its own
 * lookup returned the stid: it closes it and drops the op's reference and
 * the stid's own.  The op does not wait on the lookup's reference; the
 * lookup misses and its undo is the final put: the idr slot (emptied by
 * the final put just before sc_free) is held until then.
 */
static void rtcs_stid_return(struct kunit *test, struct nfs4_client *clp,
			     struct nfs4_stid *s,
			     void (*ret)(struct nfs4_stid *s))
{
	struct rtcs_stid f = { .typemask = s->sc_type };
	u32 id = s->sc_stateid.si_opaque.so_id;
	struct nfs4_stid *op;
	unsigned int refs;
	bool parked, done;
	void *held;

	op = nfsd4_kunit_find_stid(clp, &s->sc_stateid, s->sc_type, 0);
	if (op != s) {
		if (op)
			nfs4_put_stid(op);
		nfs4_put_stid(s);
		KUNIT_FAIL_AND_ABORT(test, "the op's lookup missed");
	}
	parked = rtcs_stid_park(test, &f, clp, s, NFSD4_KUNIT_PARK_STID_REF);
	ret(op);
	held = rtcs_stid_slot(clp, id);
	refs = held == s ? refcount_read(&s->sc_count) : 0;
	nfsd4_kunit_park_release();
	done = wait_for_completion_timeout(&f.done, RTCS_WAIT);
	if (!done)
		wait_for_completion(&f.done);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_PTR_EQ(test, held, s);
	KUNIT_EXPECT_EQ(test, refs, 1);
	KUNIT_EXPECT_TRUE(test, done);
	KUNIT_EXPECT_NULL(test, f.found);
	if (f.found)
		nfs4_put_stid(f.found);
	KUNIT_EXPECT_NULL(test, rtcs_stid_slot(clp, id));
}

/*
 * nfsd4_delegreturn() after its lookup, as destroy_delegation() does it to
 * a hashed delegation's stid: closed under deleg_lock, the hash reference
 * put (destroy_unhashed_deleg()), then the op's.
 */
static void rtcs_delegreturn(struct nfs4_stid *s)
{
	struct nfsd_net *nn = net_generic(s->sc_client->net, nfsd_net_id);

	spin_lock(&nn->deleg_lock);
	WRITE_ONCE(s->sc_status, s->sc_status | SC_STATUS_CLOSED);
	spin_unlock(&nn->deleg_lock);
	nfs4_put_stid(s);
	nfs4_put_stid(s);
}

/* S2-9a: DELEGRETURN against a pinned lookup */
static void nfsd_rtc_v4_stid_delegreturn(struct kunit *test)
{
	struct nfs4_client *clp;
	struct nfs4_stid *s;

	rtcs_need_smp(test);
	clp = rtcs_setup(test)->ses->se_client;
	s = nfsd4_kunit_new_typed_stid(clp, SC_TYPE_DELEG);
	KUNIT_ASSERT_NOT_NULL(test, s);
	rtcs_stid_return(test, clp, s, rtcs_delegreturn);
	rtcs_expect_lockdep_clean(test);
}

/*
 * nfsd4_return_file_layouts() after its lookup, returning the last layout:
 * closed under ls_lock, the op's put, then the layout's
 * (nfsd4_free_layouts()).
 */
static void rtcs_layoutreturn(struct nfs4_stid *s)
{
	struct nfs4_layout_stateid *ls = layoutstateid(s);

	spin_lock(&ls->ls_lock);
	WRITE_ONCE(s->sc_status, s->sc_status | SC_STATUS_CLOSED);
	spin_unlock(&ls->ls_lock);
	nfs4_put_stid(s);
	nfs4_put_stid(s);
}

/* S2-9b: LAYOUTRETURN against a pinned lookup */
static void nfsd_rtc_v4_stid_layoutreturn(struct kunit *test)
{
	struct nfs4_client *clp;
	struct nfs4_stid *o;

	o = rtcs_layout_parent(test, &clp);
	rtcs_stid_return(test, clp, rtcs_layout_stid(test, clp, o),
			 rtcs_layoutreturn);
	nfs4_put_stid(o);
	rtcs_expect_lockdep_clean(test);
}

#define RTCS_FENCE_DELAY	(3600 * HZ)	/* queued, never run: cancelled */

/*
 * S2-11: a layout stid with its fence work queued, holding a reference as
 * nfsd4_layout_lm_breaker_timedout() takes it, and a lookup parked with its
 * pin, not yet rechecked.  nfsd4_stop_layout_fence() cancels the work and
 * drops the work's reference without waiting on the lookup's; the lookup
 * then returns the stid, and the final put frees it with the work idle.
 */
static void nfsd_rtc_v4_stid_layout_fence(struct kunit *test)
{
	struct rtcs_stid f = { .typemask = SC_TYPE_LAYOUT };
	unsigned int refs_queued, refs_stopped, refs;
	bool parked, queued, pending, inflight, stopped;
	struct nfs4_layout_stateid *ls;
	struct nfs4_client *clp;
	struct nfs4_stid *o, *s;
	u32 id;

	o = rtcs_layout_parent(test, &clp);
	s = rtcs_layout_stid(test, clp, o);
	ls = layoutstateid(s);
	id = s->sc_stateid.si_opaque.so_id;
	spin_lock(&ls->ls_lock);
	queued = refcount_inc_not_zero(&s->sc_count);
	ls->ls_fence_inflight = queued;
	if (queued)
		mod_delayed_work(system_dfl_wq, &ls->ls_fence_work,
				 RTCS_FENCE_DELAY);
	spin_unlock(&ls->ls_lock);
	parked = rtcs_stid_park(test, &f, clp, s, NFSD4_KUNIT_PARK_STID_REF);
	refs_queued = refcount_read(&s->sc_count);
	nfsd4_stop_layout_fence(ls);
	spin_lock(&ls->ls_lock);
	pending = delayed_work_pending(&ls->ls_fence_work);
	inflight = ls->ls_fence_inflight;
	stopped = ls->ls_fence_stopped;
	spin_unlock(&ls->ls_lock);
	refs_stopped = refcount_read(&s->sc_count);
	nfsd4_kunit_park_release();
	wait_for_completion(&f.done);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, refs_queued, 3);	/* own, work, lookup */
	KUNIT_EXPECT_FALSE(test, pending);
	KUNIT_EXPECT_FALSE(test, inflight);
	KUNIT_EXPECT_TRUE(test, stopped);	/* no work is queued again */
	KUNIT_EXPECT_EQ(test, refs_stopped, 2);	/* own, lookup */
	KUNIT_EXPECT_PTR_EQ(test, f.found, s);
	if (f.found)
		nfs4_put_stid(f.found);
	refs = refcount_read(&s->sc_count);
	KUNIT_EXPECT_EQ(test, refs, 1);
	if (refs == 1) {
		nfs4_put_stid(s);
		KUNIT_EXPECT_NULL(test, rtcs_stid_slot(clp, id));
	}
	nfs4_put_stid(o);
	rtcs_expect_lockdep_clean(test);
}

/*
 * seqpin: the in-use slot pins its session and client (arch-nfsd-seqref
 * section 4).  A fast-path SEQUENCE takes neither se_ref nor cl_rpc_users.
 */

/* Resume the parked SEQUENCE from a timer: both CPUs may be spinning */
static void rtcs_release_timer(struct timer_list *unused)
{
	nfsd4_kunit_park_release();
}

/*
 * seqpin 1: a slot-pinned SEQUENCE past its liveness read holds no count;
 * mark_client_expired_locked() finds it by the slot scan, answers DELAY and
 * leaves the client ACTIVE.  Parked between its INUSE store and its
 * liveness read, the SEQUENCE holds sl_lock, so an expiry that stored
 * NFSD4_HANDOFF first waits in its scan; the SEQUENCE then reads the
 * handoff and backs out.  Never both: expired and pinned.
 */
static void nfsd_rtc_v4_slot_pin_expire(struct kunit *test)
{
	struct rtcs_put p = {};
	struct timer_list rel;
	struct nfs4_client *clp;
	__be32 status;
	struct rtcs *s;
	bool parked;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	clp = s->ses->se_client;
	p.s = rtcs_peer(test, s);

	/* Past the read: only the slot pins the client */
	p.len = rtcs_seq(p.s, 0, ++s->seq, 0, true);
	parked = rtcs_park(test, &p, NFSD4_KUNIT_PARK_STORE);
	KUNIT_EXPECT_TRUE(test, parked);
	/* seqpin: fast path takes no counted ref */
	KUNIT_EXPECT_EQ(test, atomic_read(&s->ses->se_ref), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&clp->cl_rpc_users), 0);
	RTCS_EXPECT_STATUS(test, nfsd4_kunit_mark_client_expired(clp),
			   nfserr_jukebox);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_ACTIVE);
	rtcs_unpark(&p);
	RTCS_EXPECT_STATUS(test, rtcs_status(p.s), nfs_ok);

	/* Between the INUSE store and the read */
	p.len = rtcs_seq(p.s, 0, s->seq + 1, 0, true);
	parked = rtcs_park(test, &p, NFSD4_KUNIT_PARK_PIN);
	KUNIT_EXPECT_TRUE(test, parked);
	/*
	 * The expiry stores NFSD4_HANDOFF and then waits in its scan for the
	 * sl_lock the SEQUENCE holds; the timer resumes the SEQUENCE then.
	 */
	timer_setup_on_stack(&rel, rtcs_release_timer, 0);
	mod_timer(&rel, jiffies + RTCS_HOLD);
	status = nfsd4_kunit_mark_client_expired(clp);
	timer_delete_sync(&rel);
	timer_destroy_on_stack(&rel);
	rtcs_unpark(&p);
	if (status == nfs_ok) {
		/* The SEQUENCE read the handoff and backed out */
		RTCS_EXPECT_STATUS(test, rtcs_status(p.s), nfserr_badsession);
		KUNIT_EXPECT_EQ(test, s->slot->sl_seqid, s->seq);
		nfsd4_kunit_expire_client(clp);
		s->session_live = false;
		s->client_live = false;
	} else {
		/* The scan read the count of the backed-out SEQUENCE */
		RTCS_EXPECT_STATUS(test, status, nfserr_jukebox);
		KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_ACTIVE);
		RTCS_EXPECT_STATUS(test, rtcs_status(p.s), nfs_ok);
		s->seq++;
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&clp->cl_rpc_users), 0);
}

/*
 * seqpin 2: a SEQUENCE that finds NFSD4_HANDOFF with no pin puts its slot
 * back as it was (seqid, generation, flags) and takes the counted path; the
 * seqid advances once.
 */
static void nfsd_rtc_v4_slot_pin_handoff(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct rtcs_put p = {};
	struct nfs4_client *clp;
	struct nfsd4_slot *slot;
	struct rtcs *s;
	u32 seqid, flags;
	u16 gen;
	bool parked;

	rtcs_need_smp(test);
	s = rtcs_setup(test);
	clp = s->ses->se_client;
	slot = s->slot;
	p.s = rtcs_peer(test, s);
	seqid = slot->sl_seqid;
	gen = slot->sl_generation;
	flags = slot->sl_flags;
	spin_lock(&nn->client_lock);
	WRITE_ONCE(clp->cl_state, NFSD4_HANDOFF);
	spin_unlock(&nn->client_lock);

	p.len = rtcs_seq(p.s, 0, s->seq + 1, 0, true);
	parked = rtcs_park(test, &p, NFSD4_KUNIT_PARK_SLOW);
	KUNIT_EXPECT_TRUE(test, parked);
	spin_lock(&slot->sl_lock);
	KUNIT_EXPECT_EQ(test, slot->sl_seqid, seqid);
	KUNIT_EXPECT_EQ(test, slot->sl_generation, gen);
	KUNIT_EXPECT_EQ(test, (u32)slot->sl_flags, flags);
	spin_unlock(&slot->sl_lock);
	rtcs_unpark(&p);
	RTCS_EXPECT_STATUS(test, rtcs_status(p.s), nfs_ok);
	KUNIT_EXPECT_EQ(test, slot->sl_seqid, seqid + 1);
	s->seq++;
	KUNIT_EXPECT_EQ(test, atomic_read(&s->ses->se_ref), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&clp->cl_rpc_users), 0);
	spin_lock(&nn->client_lock);
	WRITE_ONCE(clp->cl_state, NFSD4_ACTIVE);
	spin_unlock(&nn->client_lock);
}

/* SEQUENCE on @slotid at @seqid, then DESTROY_SESSION of its session */
static unsigned int rtcs_seq_destroy(struct rtcs *s, u32 slotid, u32 seqid)
{
	__be32 *p = s->w + rtcs_seq(s, slotid, seqid, 0, true) / 4;

	s->w[2] = cpu_to_be32(2);		/* opcnt */
	*p++ = cpu_to_be32(OP_DESTROY_SESSION);
	memcpy(p, &s->sessionid, NFS4_MAX_SESSIONID_LEN);
	p += XDR_QUADLEN(NFS4_MAX_SESSIONID_LEN);
	return (p - s->w) * 4;
}

static __be32 rtcs_op_status(struct rtcs *s, int i)
{
	return ((struct nfsd4_compoundargs *)s->r->rq_argp)->ops[i].status;
}

/*
 * seqpin 3: a slot-pinned SEQUENCE + DESTROY_SESSION of its own session
 * (last op) succeeds and frees nothing before its sequence_done (KASAN and
 * the session free's WARN are the oracles).  With another compound pinning
 * another slot of the session, the destroy answers DELAY.
 */
static void nfsd_rtc_v4_slot_pin_destroy(struct kunit *test)
{
	struct rtcs_put p = {};
	struct nfs4_client *clp;
	struct rtcs *s;
	bool parked;
	u32 n;

	rtcs_need_smp(test);
	s = rtcs_setup_slots(test, 2);
	clp = s->ses->se_client;
	n = s->seq;
	p.s = rtcs_peer(test, s);
	p.len = rtcs_seq(p.s, 1, 1, 1, true);
	parked = rtcs_park(test, &p, NFSD4_KUNIT_PARK_STORE);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_FALSE(test, rtcs_run(s, rtcs_seq_destroy(s, 0, ++n),
					  false));
	RTCS_EXPECT_STATUS(test, rtcs_op_status(s, 0), nfs_ok);
	RTCS_EXPECT_STATUS(test, rtcs_op_status(s, 1), nfserr_jukebox);
	rtcs_unpark(&p);
	RTCS_EXPECT_STATUS(test, rtcs_status(p.s), nfs_ok);
	KUNIT_EXPECT_PTR_EQ(test, rtcs_get(s), s->ses);
	nfsd4_kunit_put_session(s->ses);

	KUNIT_EXPECT_FALSE(test, rtcs_run(s, rtcs_seq_destroy(s, 0, ++n),
					  false));
	RTCS_EXPECT_STATUS(test, rtcs_op_status(s, 0), nfs_ok);
	RTCS_EXPECT_STATUS(test, rtcs_op_status(s, 1), nfs_ok);
	s->session_live = false;
	KUNIT_EXPECT_PTR_EQ(test, rtcs_get(s), NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&clp->cl_rpc_users), 0);
}

/*
 * seqpin 4: slot-pinned compounds renew cl_seq_time, not cl_time; the
 * laundromat renews the client from it, past one lease of cl_time.  Idle
 * past the lease, the client goes COURTESY.
 */
static void nfsd_rtc_v4_slot_pin_lease(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct nfs4_client *clp;
	struct rtcs *s;
	time64_t now, seq;
	int courtesy;

	s = rtcs_setup(test);
	clp = s->ses->se_client;
	now = ktime_get_boottime_seconds();
	spin_lock(&nn->client_lock);
	clp->cl_time = now - 2 * nn->nfsd4_lease;
	courtesy = atomic_read(&nn->nfsd_courtesy_clients);
	spin_unlock(&nn->client_lock);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++s->seq, 0), nfs_ok);
	seq = READ_ONCE(clp->cl_seq_time);
	KUNIT_EXPECT_GE(test, seq, now);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_time),
			now - 2 * nn->nfsd4_lease);

	rtcs_lru_first(test, nn, clp);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_reap_clients(&init_net, seq), 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_ACTIVE);
	KUNIT_EXPECT_GE(test, READ_ONCE(clp->cl_time), seq);

	/* Idle past the lease */
	rtcs_lru_first(test, nn, clp);
	KUNIT_EXPECT_EQ(test, nfsd4_kunit_reap_clients(&init_net,
			READ_ONCE(clp->cl_time) + nn->nfsd4_lease + 1), 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_COURTESY);
	KUNIT_EXPECT_EQ(test, atomic_read(&nn->nfsd_courtesy_clients),
			courtesy + 1);
	RTCS_EXPECT_STATUS(test, rtcs_seq_run(s, 0, ++s->seq, 0), nfs_ok);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_state), NFSD4_ACTIVE);
	KUNIT_EXPECT_EQ(test, atomic_read(&nn->nfsd_courtesy_clients),
			courtesy);
}

static struct kunit_case nfsd_rtc_v4_slot_cases[] = {
	KUNIT_CASE(nfsd_rtc_v4_slot_carry),
	KUNIT_CASE(nfsd_rtc_v4_slot_release),
	KUNIT_CASE(nfsd_rtc_v4_slot_rerun_seq_error),
	KUNIT_CASE(nfsd_rtc_v4_slot_seq_error),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_unbound),
	KUNIT_CASE(nfsd_rtc_v4_decode_nowait),
	KUNIT_CASE(nfsd_rtc_v4_write_hit),
	KUNIT_CASE(nfsd_rtc_v4_read_hit),
	KUNIT_CASE(nfsd_rtc_v4_read_plus_hit),
	KUNIT_CASE(nfsd_rtc_v4_write_eagain),
	KUNIT_CASE(nfsd_rtc_v4_special_stateid),
	KUNIT_CASE(nfsd_rtc_v4_written_miss),
	KUNIT_CASE(nfsd_rtc_v4_written_encode_miss),
	KUNIT_CASE(nfsd_rtc_v4_slot_put_lockless),
	KUNIT_CASE(nfsd_rtc_v4_slot_put_dead),
	KUNIT_CASE(nfsd_rtc_v4_slot_mark_dead_delay),
	KUNIT_CASE(nfsd_rtc_v4_slot_put_race),
	KUNIT_CASE(nfsd_rtc_v4_slot_miss_final),
	KUNIT_CASE(nfsd_rtc_v4_slot_table_ref),
	KUNIT_CASE(nfsd_rtc_v4_slot_dead_window_slow),
	KUNIT_CASE(nfsd_rtc_v4_slot_expire_delay),
	KUNIT_CASE(nfsd_rtc_v4_slot_courtesy),
	KUNIT_CASE(nfsd_rtc_v4_slot_handoff_values),
	KUNIT_CASE(nfsd_rtc_v4_slot_no_transient),
	KUNIT_CASE(nfsd_rtc_v4_slot_laundromat_race),
	KUNIT_CASE(nfsd_rtc_v4_slot_entry_lockless),
	KUNIT_CASE(nfsd_rtc_v4_slot_slot_paths),
	KUNIT_CASE(nfsd_rtc_v4_slot_gen_order),
	KUNIT_CASE(nfsd_rtc_v4_slot_shrink_stop),
	KUNIT_CASE(nfsd_rtc_v4_slot_shrink_idle),
	KUNIT_CASE(nfsd_rtc_v4_slot_shrink_busy),
	KUNIT_CASE(nfsd_rtc_v4_slot_shrink_partial),
	KUNIT_CASE(nfsd_rtc_v4_slot_shrink_decay),
	KUNIT_CASE(nfsd_rtc_v4_slot_shrink_after_grow),
	KUNIT_CASE(nfsd_rtc_v4_slot_shape_trylock),
	KUNIT_CASE(nfsd_rtc_v4_slot_grow_to_cap),
	KUNIT_CASE(nfsd_rtc_v4_slot_create_to_cap),
	KUNIT_CASE(nfsd_rtc_v4_slot_done_cache_order),
	KUNIT_CASE(nfsd_rtc_v4_slot_ack_stale),
	KUNIT_CASE(nfsd_rtc_v4_slot_destroy_race),
	KUNIT_CASE(nfsd_rtc_v4_slot_force_expire_race),
	KUNIT_CASE(nfsd_rtc_v4_slot_replace_race),
	KUNIT_CASE(nfsd_rtc_v4_slot_reply_highest),
	KUNIT_CASE(nfsd_rtc_v4_close_wq_no_sleeper),
	KUNIT_CASE(nfsd_rtc_v4_close_wq_sleeper),
	KUNIT_CASE(nfsd_rtc_v4_slot_shrink_race),
	KUNIT_CASE(nfsd_rtc_v4_slot_shrink_stale),
	KUNIT_CASE(nfsd_rtc_v4_slot_shrink_regrow),
	KUNIT_CASE(nfsd_rtc_v4_slot_shrink_late_target),
	KUNIT_CASE(nfsd_rtc_v4_slot_shrink_resync),
	KUNIT_CASE(nfsd_rtc_v4_slot_retransmit_race),
	KUNIT_CASE(nfsd_rtc_v4_slot_lock_recheck),
	KUNIT_CASE(nfsd_rtc_v4_slot_client_rcu),
	KUNIT_CASE(nfsd_rtc_v4_slot_store_order),
	KUNIT_CASE(nfsd_rtc_v4_slot_gen_wrap),
	KUNIT_CASE(nfsd_rtc_v4_slot_force_handoff),
	KUNIT_CASE(nfsd_rtc_v4_slot_courtesy_handoff),
	KUNIT_CASE(nfsd_rtc_v4_slot_courtesy_count_mark),
	KUNIT_CASE(nfsd_rtc_v4_slot_courtesy_count_force),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_lockless),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_no_alloc),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_first_binds),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_lost_reader),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_lost_own),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_cache_lost),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_bind_race),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_session_free),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_del_lost),
	KUNIT_CASE(nfsd_rtc_v4_slot_pin_expire),
	KUNIT_CASE(nfsd_rtc_v4_slot_pin_handoff),
	KUNIT_CASE(nfsd_rtc_v4_slot_pin_destroy),
	KUNIT_CASE(nfsd_rtc_v4_slot_pin_lease),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_churn_race),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_own_race),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_bind_conn_race),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_destroy_race),
	KUNIT_CASE(nfsd_rtc_v4_slot_conn_first_race),
	KUNIT_CASE(nfsd_rtc_v4_stid_hit),
	KUNIT_CASE(nfsd_rtc_v4_stid_miss),
	KUNIT_CASE(nfsd_rtc_v4_stid_freed),
	KUNIT_CASE(nfsd_rtc_v4_stid_reused),
	KUNIT_CASE(nfsd_rtc_v4_stid_status_flip),
	KUNIT_CASE(nfsd_rtc_v4_stid_close40),
	KUNIT_CASE(nfsd_rtc_v4_stid_last_holder),
	KUNIT_CASE(nfsd_rtc_v4_stid_init_race),
	KUNIT_CASE(nfsd_rtc_v4_stid_op_race),
	KUNIT_CASE(nfsd_rtc_v4_stid_init_park),
	KUNIT_CASE(nfsd_rtc_v4_stid_client_destroy),
	KUNIT_CASE(nfsd_rtc_v4_stid_layout_reused),
	KUNIT_CASE(nfsd_rtc_v4_stid_delegreturn),
	KUNIT_CASE(nfsd_rtc_v4_stid_layoutreturn),
	KUNIT_CASE(nfsd_rtc_v4_stid_layout_fence),
	{}
};

/*
 * nfsd marks a client expired by cl_time == 0 and stamps cl_time with
 * ktime_get_boottime_seconds(): a client created in the first second after
 * boot looks expired.  A fast UML boot reaches this suite that early.  The
 * first boottime second is at most one second away; fail after two.
 */
static int rtcs_suite_init(struct kunit_suite *suite)
{
	unsigned long end = jiffies + 2 * HZ;

	while (!ktime_get_boottime_seconds()) {
		if (time_after(jiffies, end))
			return -ETIMEDOUT;
		msleep(10);
	}
	return 0;
}

/* Each case starts with growth off; one that grows sets RTCS_CEILING */
static int rtcs_case_init(struct kunit *test)
{
	rtcs_set_ceiling(0);
	return 0;
}

static struct kunit_suite nfsd_rtc_v4_slot_suite = {
	.name		= "sunrpc-nfsd-rtc-v4-slot",
	.suite_init	= rtcs_suite_init,
	.suite_exit	= rtcv4_suite_exit,
	.init		= rtcs_case_init,
	.test_cases	= nfsd_rtc_v4_slot_cases,
};

unsigned int nfsd4_rtc_kunit_slot_stores;
bool nfsd4_rtc_kunit_post_write_miss;
bool nfsd4_rtc_kunit_encode_miss;
unsigned int nfsd4_rtc_kunit_written_misses;

/*
 * Thread sizing: the range nfsd_nrthreads_range() gives
 * svc_set_num_threads() for a write of @count.
 */
static void nfsd_threads_expect(struct kunit *test, int n, int count,
				unsigned int min_threads,
				unsigned int nrpools, unsigned int nrmin,
				unsigned int nrmax)
{
	unsigned int lo = ~0U, hi = ~0U;

	KUNIT_ASSERT_TRUE(test, nfsd_nrthreads_range(n, count, min_threads,
						     nrpools, &lo, &hi));
	KUNIT_EXPECT_EQ(test, lo, nrmin);
	KUNIT_EXPECT_EQ(test, hi, nrmax);
}

/*
 * nfs-utils' unset default, 16, on 192 pools: 1 to 4 threads per pool,
 * 192 to 768 in all; the total stays within NFSD_MAXSERVS (8192).
 */
static void nfsd_threads_low_count(struct kunit *test)
{
	nfsd_threads_expect(test, 1, 16, 0, 192, 192, 768);
	nfsd_threads_expect(test, 1, 191, 0, 192, 192, 768);
	nfsd_threads_expect(test, 1, 16, 0, 4096, 4096, 8192);
}

/* A count of at least one per pool (the recipe's 768) runs fixed. */
static void nfsd_threads_count_fixed(struct kunit *test)
{
	nfsd_threads_expect(test, 1, 768, 0, 192, 0, 768);
	nfsd_threads_expect(test, 1, 192, 0, 192, 0, 192);
}

/* 0 stops the service. */
static void nfsd_threads_zero_stops(struct kunit *test)
{
	nfsd_threads_expect(test, 1, 0, 0, 192, 0, 0);
}

/* At most 16 pools: the default 16 stays fixed at 16. */
static void nfsd_threads_small_host(struct kunit *test)
{
	nfsd_threads_expect(test, 1, 16, 0, 8, 0, 16);
	nfsd_threads_expect(test, 1, 16, 0, 16, 0, 16);
	nfsd_threads_expect(test, 1, 16, 0, 1, 0, 16);
}

/* A min-threads setting is used as given, with the count as written. */
static void nfsd_threads_min_set(struct kunit *test)
{
	nfsd_threads_expect(test, 1, 16, 4, 192, 4, 16);
	nfsd_threads_expect(test, 1, 768, 192, 192, 192, 768);
}

/* A per-pool vector is the caller's to apply pool by pool. */
static void nfsd_threads_vector(struct kunit *test)
{
	unsigned int lo = ~0U, hi = ~0U;

	KUNIT_EXPECT_FALSE(test, nfsd_nrthreads_range(192, 4, 0, 192,
						      &lo, &hi));
	KUNIT_EXPECT_FALSE(test, nfsd_nrthreads_range(2, 1, 0, 192,
						      &lo, &hi));
	KUNIT_EXPECT_EQ(test, lo, ~0U);
	KUNIT_EXPECT_EQ(test, hi, ~0U);
}

/*
 * Idle-loop step: a head that loses nn->nfsd_mutex retries after
 * NFSD_IDLE_RETRY, every other outcome waits NFSD_IDLE_TIMEO.  No
 * kthreads or timers: the test stands in for the other exit by holding
 * nn->nfsd_mutex itself.
 */
static void nfsd_idle_fixture(struct kunit *test, struct svc_pool **pool,
			      struct svc_rqst **rqstp, unsigned int nr,
			      unsigned int nrmin, unsigned int nrmax)
{
	*pool = kunit_kzalloc(test, sizeof(**pool), GFP_KERNEL);
	*rqstp = kunit_kzalloc(test, sizeof(**rqstp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, *pool);
	KUNIT_ASSERT_NOT_NULL(test, *rqstp);
	(*rqstp)->rq_pool = *pool;
	(*pool)->sp_nrthreads = nr;
	(*pool)->sp_nrthrmin = nrmin;
	(*pool)->sp_nrthrmax = nrmax;
}

static void nfsd_threads_idle_retry(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct svc_pool *pool;
	struct svc_rqst *rqstp;
	bool have = false;

	nfsd_idle_fixture(test, &pool, &rqstp, 2, 1, 4);
	mutex_lock(&nn->nfsd_mutex);
	KUNIT_EXPECT_EQ(test, nfsd_dynthread_step(rqstp, &init_net, -ETIMEDOUT,
						  &have), (long)NFSD_IDLE_RETRY);
	mutex_unlock(&nn->nfsd_mutex);
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_VICTIM, &rqstp->rq_flags));
	KUNIT_EXPECT_FALSE(test, have);
}

static void nfsd_threads_idle_exit(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct svc_pool *pool;
	struct svc_rqst *rqstp;
	bool have = false;

	nfsd_idle_fixture(test, &pool, &rqstp, 2, 1, 4);
	KUNIT_EXPECT_EQ(test, nfsd_dynthread_step(rqstp, &init_net, -ETIMEDOUT,
						  &have), (long)NFSD_IDLE_TIMEO);
	KUNIT_EXPECT_TRUE(test, test_bit(RQ_VICTIM, &rqstp->rq_flags));
	KUNIT_EXPECT_TRUE(test, have);
	if (have) {
		KUNIT_EXPECT_TRUE(test, mutex_is_locked(&nn->nfsd_mutex));
		mutex_unlock(&nn->nfsd_mutex);
	}

	/* A winner at min unlocks and does not retry */
	nfsd_idle_fixture(test, &pool, &rqstp, 1, 1, 4);
	have = false;
	KUNIT_EXPECT_EQ(test, nfsd_dynthread_step(rqstp, &init_net, -ETIMEDOUT,
						  &have), (long)NFSD_IDLE_TIMEO);
	KUNIT_EXPECT_FALSE(test, test_bit(RQ_VICTIM, &rqstp->rq_flags));
	KUNIT_EXPECT_FALSE(test, have);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&nn->nfsd_mutex));
}

static void nfsd_threads_idle_work(struct kunit *test)
{
	struct nfsd_net *nn = net_generic(&init_net, nfsd_net_id);
	struct svc_pool *pool;
	struct svc_rqst *rqstp;
	bool have = false;

	nfsd_idle_fixture(test, &pool, &rqstp, 2, 1, 4);
	KUNIT_EXPECT_EQ(test, nfsd_dynthread_step(rqstp, &init_net, 0, &have),
			(long)NFSD_IDLE_TIMEO);
	mutex_lock(&nn->nfsd_mutex);
	KUNIT_EXPECT_EQ(test, nfsd_dynthread_step(rqstp, &init_net, 0, &have),
			(long)NFSD_IDLE_TIMEO);
	mutex_unlock(&nn->nfsd_mutex);

	/* -EBUSY at the ceiling */
	nfsd_idle_fixture(test, &pool, &rqstp, 4, 1, 4);
	set_bit(SP_TASK_STARTING, &pool->sp_flags);
	KUNIT_EXPECT_EQ(test, nfsd_dynthread_step(rqstp, &init_net, -EBUSY,
						  &have), (long)NFSD_IDLE_TIMEO);
	KUNIT_EXPECT_FALSE(test, test_bit(SP_TASK_STARTING, &pool->sp_flags));

	/* -EBUSY below the ceiling, spawn trylock lost: no retry (N2) */
	nfsd_idle_fixture(test, &pool, &rqstp, 2, 1, 4);
	set_bit(SP_TASK_STARTING, &pool->sp_flags);
	mutex_lock(&nn->nfsd_mutex);
	KUNIT_EXPECT_EQ(test, nfsd_dynthread_step(rqstp, &init_net, -EBUSY,
						  &have), (long)NFSD_IDLE_TIMEO);
	mutex_unlock(&nn->nfsd_mutex);
	KUNIT_EXPECT_FALSE(test, test_bit(SP_TASK_STARTING, &pool->sp_flags));
	KUNIT_EXPECT_EQ(test, pool->sp_nrthreads, 2U);
	KUNIT_EXPECT_FALSE(test, have);
}

static struct kunit_case nfsd_threads_cases[] = {
	KUNIT_CASE(nfsd_threads_low_count),
	KUNIT_CASE(nfsd_threads_count_fixed),
	KUNIT_CASE(nfsd_threads_zero_stops),
	KUNIT_CASE(nfsd_threads_small_host),
	KUNIT_CASE(nfsd_threads_min_set),
	KUNIT_CASE(nfsd_threads_vector),
	KUNIT_CASE(nfsd_threads_idle_retry),
	KUNIT_CASE(nfsd_threads_idle_exit),
	KUNIT_CASE(nfsd_threads_idle_work),
	{}
};

static struct kunit_suite nfsd_threads_suite = {
	.name		= "sunrpc-nfsd-threads",
	.test_cases	= nfsd_threads_cases,
};

kunit_test_suites(&nfsd_rtc_suite, &nfsd_rtc_lru_suite, &nfsd_rtc_v4_suite,
		  &nfsd_rtc_v4_slot_suite, &nfsd_threads_suite);

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
