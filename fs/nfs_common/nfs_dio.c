// SPDX-License-Identifier: GPL-2.0
/*
 * Direct I/O helpers shared by NFSD and the NFS client's LOCALIO path.
 *
 * Both hand a write they received as a page vector to a local file system.
 * Where the file system advertises direct I/O alignment, the aligned middle
 * of a misaligned write goes to the device as O_DIRECT and only the
 * misaligned start and end are buffered.  Those buffered pages may be marked
 * DONTCACHE so they are dropped once written back; with
 * IOCB_DONTCACHE_DELAYED, which the callers set, the page cache briefly keeps
 * a page that such a write only partially writes, until a subsequent write
 * fully writes it.
 * This is that split, once, for both callers.
 */
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <linux/backing-dev.h>
#include <linux/bvec.h>
#include <linux/uio.h>
#include <linux/nfs_dio.h>

static void
nfs_dio_seg_init(struct nfs_dio_seg *seg, unsigned int direction,
		 struct bio_vec *bvec, unsigned int nvecs, unsigned long total,
		 size_t start, size_t len, int iocb_flags)
{
	iov_iter_bvec(&seg->iter, direction, bvec, nvecs, total);
	if (start)
		iov_iter_advance(&seg->iter, start);
	iov_iter_truncate(&seg->iter, len);
	seg->flags = iocb_flags;
}

/*
 * Is every bio_vec of @iter aligned to @mem_align in memory, both where it
 * starts and in how much of it the iterator covers, and the iterator's total
 * length to @len_align?  A vector built from a copied RPC receive buffer or
 * from a pinned O_DIRECT user buffer is contiguous after its first entry, so
 * only its ends can be misaligned; a vector of loaned receive pages is not,
 * each fragment may start and end anywhere in its page, so every one is
 * checked (the iov_iter_alignment() test).
 */
static bool
nfs_dio_iter_aligned(const struct iov_iter *iter, u32 mem_align, u32 len_align)
{
	const struct bio_vec *bvec = iter->bvec;
	size_t skip = iter->iov_offset;
	size_t size = iter->count;

	if (size & (len_align - 1))
		return false;
	do {
		size_t len = bvec->bv_len - skip;

		if (len > size)
			len = size;
		if (((unsigned long)(bvec->bv_offset + skip) | len) &
		    (mem_align - 1))
			return false;
		bvec++;
		size -= len;
		skip = 0;
	} while (size);

	return true;
}

/**
 * nfs_dio_split - split a write into direct and buffered segments
 * @file: the file being written
 * @policy: the alignments and the caller's choices
 * @direction: ITER_SOURCE for a write, ITER_DEST for a read
 * @bvec: the payload
 * @nvecs: entries in @bvec
 * @pos: file offset of the first byte
 * @total: bytes in the payload
 * @iocb_flags: the kiocb's flags, inherited by every segment
 * @split: the result
 *
 * The aligned middle of the payload is one direct segment; a misaligned
 * start and end are buffered.  Whenever direct I/O cannot be used at all,
 * the whole payload is one buffered segment, which carries IOCB_DONTCACHE
 * when the policy asks for it and the file system supports it, so its pages
 * are dropped once written back, and is an ordinary cached I/O otherwise.
 *
 * The direct middle of a write invalidates the page cache over its range,
 * so it must not share a folio with a buffered segment.  An end that is
 * already an @offset_align multiple needs no buffered segment.  A misaligned
 * end is cut at a multiple of the larger of @offset_align and the smallest
 * folio the mapping allows.
 *
 * A direct read invalidates nothing, so a read is cut at @offset_align
 * multiples, and no segment is DONTCACHE.
 */
void nfs_dio_split(struct file *file, const struct nfs_dio_policy *policy,
		   unsigned int direction, struct bio_vec *bvec,
		   unsigned int nvecs, loff_t pos, unsigned long total,
		   int iocb_flags, struct nfs_dio_split *split)
{
	u32 offset_align = policy->offset_align;
	u32 mem_align = policy->mem_align;
	loff_t prefix_end, orig_end, middle_end;
	size_t prefix = 0, middle = 0, suffix = 0;
	unsigned int dontcache_flags = 0;
	unsigned int buffered_flags = 0;
	unsigned int edge_flags;
	u32 mem_offset = nvecs ? bvec->bv_offset : 0;
	enum nfs_dio_disposition disposition;
	unsigned int nsegs = 0;
	unsigned long cut;

	if (direction == ITER_SOURCE &&
	    file->f_op->fop_flags & FOP_DONTCACHE)
		dontcache_flags = IOCB_DONTCACHE;
	/* Buffered segments follow the policy; the direct middle does not. */
	if (policy->dontcache)
		buffered_flags = dontcache_flags;
	/*
	 * A misaligned end of a write needs no serialisation beyond the folio
	 * lock: a file system may write it under a shared inode lock where it
	 * can, e.g. where it fits in one folio (IOCB_NOSERIAL).
	 */
	edge_flags = buffered_flags;
	if (direction == ITER_SOURCE)
		edge_flags |= IOCB_NOSERIAL;

	/*
	 * If the file system doesn't advertise any alignment requirements,
	 * don't try to issue direct I/O at all.
	 */
	if (unlikely(!mem_align || !offset_align)) {
		disposition = NFS_DIO_NO_ALIGNMENT;
		goto no_dio;
	}

	/*
	 * If the I/O is smaller than the larger of the memory and logical
	 * offset alignment, no part of it can be direct I/O.
	 */
	if (unlikely(total < max(offset_align, mem_align))) {
		disposition = NFS_DIO_TOO_SMALL;
		goto no_dio;
	}

	orig_end = pos + total;

	/*
	 * The direct middle invalidates the page cache over its range. A
	 * middle that starts or stops inside the folio of a buffered end
	 * drops that folio, and the neighboring WRITE reads the folio back.
	 * A direct read invalidates nothing and is cut at the offset
	 * alignment.
	 */
	cut = offset_align;
	if (direction == ITER_SOURCE)
		cut = max_t(unsigned long, offset_align,
			    mapping_min_folio_nrbytes(file->f_mapping));
	/* round_up(pos, cut) can wrap at OFFSET_MAX, so take a distance. */
	prefix_end = pos;
	if (!IS_ALIGNED(pos, offset_align))
		prefix_end += min_t(loff_t, cut - (pos & (cut - 1)), total);
	middle_end = orig_end;
	if (!IS_ALIGNED(orig_end, offset_align))
		middle_end = max(round_down(orig_end, cut), prefix_end);

	prefix = prefix_end - pos;
	middle = middle_end - prefix_end;
	suffix = orig_end - middle_end;

	/*
	 * If there is no aligned middle section, or the aligned part is too
	 * small to be worth the split, issue a single buffered I/O instead of
	 * splitting up the write.
	 */
	if (!middle ||
	    ((prefix || suffix) &&
	     middle < policy->min_middle_bytes)) {
		disposition = NFS_DIO_NO_MIDDLE;
		goto no_dio;
	}

	/*
	 * The prefix and suffix are buffered I/O by definition.  Each shares
	 * its page with the other writes that cover the rest of it; with
	 * IOCB_DONTCACHE_DELAYED the page cache briefly keeps a DONTCACHE one,
	 * until a subsequent write fully writes it.  Without DONTCACHE both are
	 * plain cached I/Os: the pages stay until reclaim.
	 */
	if (prefix) {
		nfs_dio_seg_init(&split->segs[nsegs], direction, bvec, nvecs,
				 total, 0, prefix, iocb_flags);
		split->segs[nsegs++].flags |= edge_flags;
	}

	nfs_dio_seg_init(&split->segs[nsegs], direction, bvec, nvecs, total,
			 prefix, middle, iocb_flags);

	/*
	 * If the memory is not aligned, direct I/O is impossible for the
	 * middle, so issue the entire payload as a single buffered segment:
	 * splitting would only turn one buffered I/O into three.
	 */
	mem_offset = split->segs[nsegs].iter.bvec->bv_offset +
		     split->segs[nsegs].iter.iov_offset;
	if (!nfs_dio_iter_aligned(&split->segs[nsegs].iter, mem_align,
				  offset_align)) {
		disposition = NFS_DIO_MEM_MISALIGNED;
		goto no_dio;
	}
	/*
	 * IOCB_DONTCACHE matters only if the file system falls back to
	 * buffered I/O (-ENOTBLK).
	 */
	split->segs[nsegs++].flags |= IOCB_DIRECT | dontcache_flags;
	disposition = NFS_DIO_DIRECT;

	if (suffix) {
		nfs_dio_seg_init(&split->segs[nsegs], direction, bvec, nvecs,
				 total, prefix + middle, suffix, iocb_flags);
		split->segs[nsegs++].flags |= edge_flags;
	}
	goto out;

no_dio:
	/*
	 * No direct I/O possible: pack into a single buffered segment.  Where
	 * it does not start or end on a page boundary, its first and last
	 * pages are shared with other writes like a prefix or suffix.
	 */
	nfs_dio_seg_init(&split->segs[0], direction, bvec, nvecs, total, 0,
			 total, iocb_flags);
	split->segs[0].flags |= buffered_flags;
	nsegs = 1;
out:
	split->nsegs = nsegs;
	split->disposition = disposition;
	split->dontcache = !!buffered_flags;
	split->prefix = prefix;
	split->middle = middle;
	split->suffix = suffix;
	split->mem_offset = mem_offset;
}
EXPORT_SYMBOL_GPL(nfs_dio_split);

MODULE_DESCRIPTION("Direct I/O helpers shared by NFSD and NFS LOCALIO");
MODULE_LICENSE("GPL");
