/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Direct I/O helpers shared by NFSD and the NFS client's LOCALIO path:
 * splitting a misaligned write into direct and buffered segments.
 */
#ifndef _LINUX_NFS_DIO_H
#define _LINUX_NFS_DIO_H

#include <linux/types.h>
#include <linux/fs.h>
#include <linux/uio.h>

struct bio_vec;
struct file;

/* How a write was split; callers report these in their tracepoints. */
enum nfs_dio_disposition {
	NFS_DIO_DIRECT,		/* aligned middle uses direct I/O */
	NFS_DIO_MEM_MISALIGNED,	/* payload memory misaligned: one segment */
	NFS_DIO_NO_ALIGNMENT,	/* fs advertises no alignment: one segment */
	NFS_DIO_TOO_SMALL,	/* len < max(offset_align, mem_align): one segment */
	NFS_DIO_NO_MIDDLE,	/* no or tiny aligned middle: one segment */
};

/* What the caller knows about the file, and wants from the split. */
struct nfs_dio_policy {
	u32		mem_align;	/* alignment the device needs of payload memory */
	u32		offset_align;	/* alignment it needs of file offsets and lengths */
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
