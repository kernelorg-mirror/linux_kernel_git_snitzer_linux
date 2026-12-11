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
 * @seg_mask is the device's segment boundary minus one, as
 * nfs_dio_seg_mask() derives it from the policy.  Its 0 means the device
 * has no boundary, the opposite of a policy seg_boundary of 0: an unknown
 * boundary has already been mapped to PAGE_SIZE - 1.
 *
 * A vector built from a copied RPC receive buffer or from a pinned O_DIRECT
 * user buffer is contiguous after its first entry, so only its ends can be
 * misaligned.  A vector of loaned receive pages is not one contiguous
 * page-tiled run: a fragment may end mid-page, or its successor may start at
 * a non-zero page offset.  Two properties must hold before such an iterator
 * may be issued as direct I/O:
 *
 * - every fragment's offset and length must satisfy the device's memory
 *   alignment (the iov_iter_alignment() contract vs stx_dio_mem_align);
 * - every interior discontinuity must land on an @offset_align multiple.
 *   A joint is a discontinuity iff the previous fragment's end or the next
 *   fragment's start is not a multiple of the device's segment boundary,
 *   the same test __bvec_gap_to_prev() applies.  A queue with a boundary
 *   splits there, and bio_split_io_at() rounds the split down to its split
 *   alignment, so a discontinuity must land on an @offset_align multiple.
 *   That assumes @offset_align is at least the device's split alignment:
 *   the logical block size, or zone_write_granularity for writes to a
 *   zoned device where it is larger, a case this does not cover.  With no
 *   boundary, gaps never force splits, so the rule is skipped.  That relies
 *   on @mem_align being at least the queue's dma_alignment + 1, the
 *   stx_dio_mem_align contract, because bio_split_io_at() still rejects any
 *   bvec whose offset or length breaks dma_alignment.  It also relies on
 *   the reporting queue's limits covering every queue the bvecs reach: a
 *   stacking driver that passes them on unchanged must carry the lower
 *   queue's virt_boundary_mask up (dm and md stack it, loop copies it from
 *   its backing file in direct I/O mode), or "no boundary" is only true of
 *   the top queue.  An unknown boundary is taken to be PAGE_SIZE.
 *
 * One walk checks both: the alignment test must visit every fragment
 * anyway, so the discontinuity test rides the same pass on data already in
 * hand instead of a second O(nvecs) traversal, and the first violation of
 * either property returns early.  A contiguous page-tiled payload has no
 * interior discontinuities (unless the boundary exceeds PAGE_SIZE) and is
 * admitted on memory alignment alone.  The iterator's total length must
 * also be an @offset_align multiple.
 *
 * Returns NFS_DIO_DIRECT if the iterator may be issued as direct I/O, else
 * which of the two properties it breaks, for the caller's tracepoint.
 */
static enum nfs_dio_disposition
nfs_dio_iter_aligned_and_splittable(const struct iov_iter *iter,
				    u32 mem_align, u32 offset_align, u32 seg_mask)
{
	const struct bio_vec *bvec = iter->bvec;
	size_t skip = iter->iov_offset;
	size_t left = iter->count;
	loff_t pos = 0;

	if (left & (offset_align - 1))
		return NFS_DIO_MEM_MISALIGNED;
	while (left) {
		unsigned int off = bvec->bv_offset + skip;
		size_t len = min_t(size_t, bvec->bv_len - skip, left);

		if ((off | len) & (mem_align - 1))
			return NFS_DIO_MEM_MISALIGNED;
		pos += len;
		left -= len;
		if (left &&
		    (((off + len) | (bvec + 1)->bv_offset) & seg_mask) &&
		    (pos & (offset_align - 1)))
			return NFS_DIO_GAP_MISALIGNED;
		bvec++;
		skip = 0;
	}

	return NFS_DIO_DIRECT;
}

static u32 nfs_dio_seg_mask(const struct nfs_dio_policy *policy)
{
	u32 boundary = nfs_dio_joint_boundary(policy->seg_boundary);

	return boundary ? boundary - 1 : 0;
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
	unsigned long cut, align;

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
	align = offset_align;
	if (direction == ITER_SOURCE) {
		cut = max_t(unsigned long, offset_align,
			    mapping_min_folio_nrbytes(file->f_mapping));
		/* A direct write that covers part of a block zeroes the rest. */
		align = max_t(unsigned long, offset_align,
			      i_blocksize(file_inode(file)));
	}
	/* round_up(pos, cut) can wrap at OFFSET_MAX, so take a distance. */
	prefix_end = pos;
	if (!IS_ALIGNED(pos, align))
		prefix_end += min_t(loff_t, cut - (pos & (cut - 1)), total);
	middle_end = orig_end;
	if (!IS_ALIGNED(orig_end, align))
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
	 * If the memory is not aligned -- or the block stack could be forced
	 * to split the payload at a segment-boundary discontinuity that is not
	 * logical-block aligned -- direct I/O is impossible for the middle,
	 * so issue the entire payload as a single buffered segment: splitting
	 * would only turn one buffered I/O into three.
	 */
	mem_offset = split->segs[nsegs].iter.bvec->bv_offset +
		     split->segs[nsegs].iter.iov_offset;
	disposition = nfs_dio_iter_aligned_and_splittable(
				&split->segs[nsegs].iter, mem_align,
				offset_align, nfs_dio_seg_mask(policy));
	if (disposition != NFS_DIO_DIRECT)
		goto no_dio;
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
