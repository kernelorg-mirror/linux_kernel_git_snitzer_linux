/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Direct I/O helpers shared by NFSD and the NFS client's LOCALIO path:
 * splitting a misaligned write into direct and buffered segments.
 */
#ifndef _LINUX_NFS_DIO_H
#define _LINUX_NFS_DIO_H

#include <linux/limits.h>
#include <linux/log2.h>
#include <linux/types.h>
#include <linux/fs.h>
#include <linux/uio.h>
#include <asm/page.h>

struct bio_vec;
struct file;

/* How a write was split; callers report these in their tracepoints. */
enum nfs_dio_disposition {
	NFS_DIO_DIRECT,		/* aligned middle uses direct I/O */
	NFS_DIO_MEM_MISALIGNED,	/* payload memory misaligned: one segment */
	NFS_DIO_NO_ALIGNMENT,	/* fs advertises no alignment: one segment */
	NFS_DIO_TOO_SMALL,	/* len < max(offset_align, mem_align): one segment */
	NFS_DIO_NO_MIDDLE,	/* no or tiny aligned middle: one segment */
	NFS_DIO_GAP_MISALIGNED,	/* misplaced interior gap: one segment */
};

/* device takes discontiguous memory segments anywhere */
#define NFS_DIO_SEG_BOUNDARY_NONE	U32_MAX

/* What the caller knows about the file, and wants from the split. */
struct nfs_dio_policy {
	u32		mem_align;	/* alignment the device needs of payload memory */
	u32		offset_align;	/* alignment it needs of file offsets and lengths */
	/*
	 * Where the device lets payload memory be discontiguous: 0 if not
	 * known (a page-sized boundary is assumed), NFS_DIO_SEG_BOUNDARY_NONE
	 * if anywhere, else the power of two every gap between memory
	 * segments must fall on.
	 */
	u32		seg_boundary;
	/*
	 * Do not split for a direct middle smaller than this many bytes:
	 * three I/Os for a write that small cost more than one buffered one.
	 * Bytes, not pages, so the gate does not grow with the page size.
	 */
	unsigned int	min_middle_bytes;
	/*
	 * Buffered segments carry IOCB_DONTCACHE, when the file system
	 * supports it; with IOCB_DONTCACHE_DELAYED the page cache briefly
	 * keeps the page each shares with the other writes that cover the rest
	 * of it, until a subsequent write fully writes it.
	 * Otherwise they are ordinary cached writes and their pages stay
	 * until reclaim.
	 */
	bool		dontcache;
};

/*
 * Translate a statx-style report (@reported: STATX_DIO_SEG_BOUNDARY was in
 * the result mask; @boundary: dio_seg_boundary) into the policy encoding,
 * so every producer maps an unreported or unusable value to the
 * page-sized default the same way.
 */
static inline u32 nfs_dio_seg_boundary(bool reported, u32 boundary)
{
	if (!reported)
		return 0;
	if (!boundary)
		return NFS_DIO_SEG_BOUNDARY_NONE;
	return is_power_of_2(boundary) ? boundary : 0;
}

/*
 * The boundary interior memory joints are held to for a policy
 * @seg_boundary: 0 if none (NFS_DIO_SEG_BOUNDARY_NONE), else the reported
 * boundary, or PAGE_SIZE when it is not known.  The split and the callers'
 * tracepoints both use this, so a trace shows what the split enforces.
 */
static inline u32 nfs_dio_joint_boundary(u32 seg_boundary)
{
	if (seg_boundary == NFS_DIO_SEG_BOUNDARY_NONE)
		return 0;
	return seg_boundary ?: PAGE_SIZE;
}

/* The mask of nfs_dio_joint_boundary(@seg_boundary): 0 if gaps are free. */
static inline u32 nfs_dio_joint_mask(u32 seg_boundary)
{
	u32 boundary = nfs_dio_joint_boundary(seg_boundary);

	return boundary ? boundary - 1 : 0;
}

/*
 * The two per-fragment tests of the direct I/O split, shared with the
 * receive path that predicts the split before the file (and so its
 * policy) is known: does a fragment at page offset @off, @len bytes long,
 * meet @mem_align; and is the joint between a fragment ending at page
 * offset @end and the next starting at @next a memory gap under
 * @seg_mask (nfs_dio_joint_mask())?
 */
static inline bool nfs_dio_frag_mem_aligned(u32 off, size_t len, u32 mem_align)
{
	return !((off | len) & (mem_align - 1));
}

static inline bool nfs_dio_joint_gap(u32 end, u32 next, u32 seg_mask)
{
	return (end | next) & seg_mask;
}

#define NFS_DIO_MAX_SEGS	3

struct nfs_dio_seg {
	struct iov_iter	iter;
	int		flags;		/* IOCB_* flags for this segment */
};

struct nfs_dio_split {
	struct nfs_dio_seg	segs[NFS_DIO_MAX_SEGS];
	unsigned int		nsegs;
	enum nfs_dio_disposition	disposition;
	/* the buffered segments carry IOCB_DONTCACHE */
	bool			dontcache;
	/* the three candidate segments' byte counts, for tracing */
	size_t			prefix, middle, suffix;
	/*
	 * Where the middle starts in its page, which is what the memory
	 * alignment test checks, or where the payload starts if the middle
	 * was not placed; for tracing.
	 */
	u32			mem_offset;
};

/**
 * nfs_dio_sync_flags - the stability flags to persist a split write with once
 * @split: how the write was split
 * @iocb_flags: the write's kiocb flags
 *
 * A synchronous write that was split is persisted once, after all of its
 * segments, rather than by each one: the caller strips the returned flags
 * from every segment, marks each DONTCACHE one IOCB_DONTCACHE_NOKICK
 * through nfs_dio_dontcache_flags() since its own sync writes the buffered
 * DONTCACHE segments back, and syncs the bytes written afterwards.  An
 * unsplit write keeps its flags: its one segment, direct or
 * buffered, is persisted exactly once by the write itself, and a direct one
 * can still complete a DATA_SYNC overwrite with FUA writes.
 *
 * Return: IOCB_DSYNC and IOCB_SYNC as set in @iocb_flags for a split write,
 * 0 for an unsplit one.
 */
static inline int nfs_dio_sync_flags(const struct nfs_dio_split *split,
				     int iocb_flags)
{
	if (split->nsegs == 1)
		return 0;
	return iocb_flags & (IOCB_DSYNC | IOCB_SYNC);
}

/*
 * A direct write that starts or stops inside a page may share that page
 * with a buffered write: nfs_dio_split() leaves an end that is already an
 * offset_align multiple where it is, and the write on the other side of it
 * is buffered there whenever it has no direct middle.  Such a direct write
 * must complete before its ->write_iter() returns.  A file system keeps
 * buffered writes out for the length of a synchronous direct write, the
 * invalidation of the page cache after it included; it drops that
 * exclusion when it queues an asynchronous one, and a page another write
 * dirties before the I/O completes cannot be invalidated: the direct write
 * succeeds and the file's next fsync reports -EIO.
 *
 * True if a direct write of @len bytes at @pos must not be issued for
 * asynchronous completion.  Where offset_align is a page-size multiple it
 * never is.
 */
static inline bool nfs_dio_write_shares_page(loff_t pos, size_t len)
{
	return ((pos | (pos + len)) & ~PAGE_MASK) != 0;
}

/*
 * A direct write that ends beyond EOF must also complete before its
 * ->write_iter() returns.  Its completion moves i_size, and nothing that
 * completion takes is held by a buffered write that also extends EOF: that
 * write reads i_size and stores its own end without a lock in common with
 * the completion.  A file system keeps buffered writes out for the length
 * of a synchronous direct write, so only an asynchronous one can complete
 * in between, and i_size then moves backward.  The next write past the
 * stale EOF zeroes the direct write's blocks.  A direct write within EOF
 * does not move i_size when it completes.
 *
 * True if a direct write of @len bytes at @pos into @file must not be
 * issued for asynchronous completion because it ends beyond EOF.
 */
static inline bool nfs_dio_write_extends_eof(struct file *file, loff_t pos,
					     size_t len)
{
	return pos + len > i_size_read(file_inode(file));
}

void nfs_dio_split(struct file *file, const struct nfs_dio_policy *policy,
		   unsigned int direction, struct bio_vec *bvec,
		   unsigned int nvecs, loff_t pos, unsigned long total,
		   int iocb_flags, struct nfs_dio_split *split);

/**
 * nfs_dio_dontcache_flags - complete the DONTCACHE flags of a write
 * @iocb_flags: the kiocb flags of the write or of one of its segments
 * @nokick: the caller makes the bytes written stable itself afterwards
 *
 * Return: @iocb_flags with IOCB_DONTCACHE_DELAYED, and IOCB_DONTCACHE_NOKICK
 * if @nokick, added if it carries IOCB_DONTCACHE; else @iocb_flags.
 */
static inline int nfs_dio_dontcache_flags(int iocb_flags, bool nokick)
{
	if (!(iocb_flags & IOCB_DONTCACHE))
		return iocb_flags;
	iocb_flags |= IOCB_DONTCACHE_DELAYED;
	if (nokick)
		iocb_flags |= IOCB_DONTCACHE_NOKICK;
	return iocb_flags;
}

#endif /* _LINUX_NFS_DIO_H */
