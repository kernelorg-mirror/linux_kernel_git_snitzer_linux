// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the optimized LOCALIO completion CPU choice.
 *
 * A read or write completion is queued to a CPU of the completing CPU's
 * node that is online and a workqueue and domain housekeeping CPU.  The
 * completing CPU is usually the submitter's, so it is taken only when it
 * is the node's only such CPU.
 *
 * Also the classification of the data copies a LOCALIO O_DIRECT I/O
 * makes, from how nfs_dio_split() splits it.
 */
#include <kunit/test.h>
#include <kunit/test-bug.h>
#include <linux/cpumask.h>
#include <linux/bvec.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/module.h>
#include <linux/nfs_dio.h>
#include <linux/nfs_fs.h>
#include <linux/nfs_page.h>
#include <linux/shmem_fs.h>
#include <linux/sunrpc/addr.h>
#include <linux/sunrpc/clnt.h>
#include <linux/sunrpc/svc.h>
#include <linux/uio.h>
#include <net/net_namespace.h>

#include "internal.h"
#include "nfs.h"
#include "localio_cpu.h"
#if IS_REACHABLE(CONFIG_NFS_V4)
#include <linux/sunrpc/sched.h>
#include "nfs4_fs.h"
#include "nfs4session.h"
#include <linux/completion.h>
#include <linux/debug_locks.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/lcm.h>
#include <linux/prandom.h>
#include <linux/random.h>
#include <linux/sched/debug.h>
#include <linux/sched/signal.h>
#endif

struct localio_cpu_masks {
	struct cpumask *node;
	struct cpumask *online;
	struct cpumask *hk_wq;
	struct cpumask *hk_domain;
};

static struct cpumask *localio_cpu_mask(struct kunit *test, unsigned int nr)
{
	struct cpumask *mask = kunit_kzalloc(test, cpumask_size(), GFP_KERNEL);
	unsigned int cpu;

	KUNIT_ASSERT_NOT_NULL(test, mask);
	for (cpu = 0; cpu < nr; cpu++)
		cpumask_set_cpu(cpu, mask);
	return mask;
}

/* A four-CPU node, every CPU eligible. */
static void localio_cpu_init(struct kunit *test, struct localio_cpu_masks *m)
{
	if (nr_cpu_ids < 4)
		kunit_skip(test, "needs four possible CPUs");
	m->node = localio_cpu_mask(test, 4);
	m->online = localio_cpu_mask(test, 4);
	m->hk_wq = localio_cpu_mask(test, 4);
	m->hk_domain = localio_cpu_mask(test, 4);
}

static unsigned int localio_cpu_pick(struct localio_cpu_masks *m,
				     unsigned int origin)
{
	return nfs_local_completion_cpu(origin, m->node, m->online, m->hk_wq,
					m->hk_domain);
}

/* The next CPU of the node, not the submitter's. */
static void localio_cpu_next_test(struct kunit *test)
{
	struct localio_cpu_masks m;

	localio_cpu_init(test, &m);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 0), 1);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 2), 3);
}

/* The scan wraps to the start of the node. */
static void localio_cpu_wrap_test(struct kunit *test)
{
	struct localio_cpu_masks m;

	localio_cpu_init(test, &m);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 3), 0);
	cpumask_clear_cpu(0, m.node);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 3), 1);
}

/* An offline or non-housekeeping CPU is skipped. */
static void localio_cpu_ineligible_test(struct kunit *test)
{
	struct localio_cpu_masks m;

	localio_cpu_init(test, &m);
	cpumask_clear_cpu(1, m.online);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 0), 2);
	cpumask_clear_cpu(2, m.hk_wq);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 0), 3);
	cpumask_clear_cpu(3, m.hk_domain);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 0), 0);
}

/* A CPU outside the node is never chosen. */
static void localio_cpu_node_test(struct kunit *test)
{
	struct localio_cpu_masks m;

	localio_cpu_init(test, &m);
	cpumask_clear(m.node);
	cpumask_set_cpu(1, m.node);
	cpumask_set_cpu(3, m.node);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 1), 3);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 3), 1);
}

/* A node whose only eligible CPU is the origin keeps the origin. */
static void localio_cpu_origin_only_test(struct kunit *test)
{
	struct localio_cpu_masks m;

	localio_cpu_init(test, &m);
	cpumask_clear(m.node);
	cpumask_set_cpu(2, m.node);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 2), 2);

	localio_cpu_init(test, &m);
	cpumask_clear_cpu(0, m.hk_wq);
	cpumask_clear_cpu(1, m.online);
	cpumask_clear_cpu(3, m.hk_domain);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 2), 2);
}

/* With no eligible CPU the caller falls back to nfsiod. */
static void localio_cpu_none_test(struct kunit *test)
{
	struct localio_cpu_masks m;

	localio_cpu_init(test, &m);
	cpumask_clear(m.hk_wq);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 1), nr_cpu_ids);
	cpumask_setall(m.hk_wq);
	cpumask_clear(m.node);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, 1), nr_cpu_ids);
}

/* The last CPU id wraps the start to CPU 0. */
static void localio_cpu_last_id_test(struct kunit *test)
{
	struct localio_cpu_masks m;
	unsigned int last;

	localio_cpu_init(test, &m);
	last = nr_cpu_ids - 1;
	cpumask_set_cpu(last, m.node);
	cpumask_set_cpu(last, m.online);
	cpumask_set_cpu(last, m.hk_wq);
	cpumask_set_cpu(last, m.hk_domain);
	KUNIT_EXPECT_EQ(test, localio_cpu_pick(&m, last), 0);
}

static struct kunit_case localio_cpu_test_cases[] = {
	KUNIT_CASE(localio_cpu_next_test),
	KUNIT_CASE(localio_cpu_wrap_test),
	KUNIT_CASE(localio_cpu_ineligible_test),
	KUNIT_CASE(localio_cpu_node_test),
	KUNIT_CASE(localio_cpu_origin_only_test),
	KUNIT_CASE(localio_cpu_none_test),
	KUNIT_CASE(localio_cpu_last_id_test),
	{}
};

static struct kunit_suite localio_cpu_test_suite = {
	.name = "nfs-localio-completion-cpu",
	.test_cases = localio_cpu_test_cases,
};

/*
 * The stable_how of a LOCALIO write and the sync it gets: DATA_SYNC (O_DSYNC,
 * also an O_DIRECT write promoted by the DSYNC policy) is IOCB_DSYNC alone and
 * its once-after-segments sync an fdatasync; FILE_SYNC (O_SYNC) is
 * IOCB_DSYNC|IOCB_SYNC and a full fsync; UNSTABLE gets neither flag.
 */
static void localio_stable_data_sync_test(struct kunit *test)
{
	int flags = nfs_local_stable_iocb_flags(NFS_DATA_SYNC);

	KUNIT_EXPECT_EQ(test, flags, IOCB_DSYNC);
	KUNIT_EXPECT_TRUE(test, nfs_local_stable_datasync(flags));
}

static void localio_stable_file_sync_test(struct kunit *test)
{
	int flags = nfs_local_stable_iocb_flags(NFS_FILE_SYNC);

	KUNIT_EXPECT_EQ(test, flags, IOCB_DSYNC | IOCB_SYNC);
	KUNIT_EXPECT_FALSE(test, nfs_local_stable_datasync(flags));
}

static void localio_stable_unstable_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, nfs_local_stable_iocb_flags(NFS_UNSTABLE), 0);
	/* Only an O_DIRECT write under the DSYNC policy is promoted. */
	KUNIT_EXPECT_EQ(test, nfs_local_write_stable(NFS_UNSTABLE, true),
			NFS_DATA_SYNC);
	KUNIT_EXPECT_EQ(test, nfs_local_write_stable(NFS_UNSTABLE, false),
			NFS_UNSTABLE);
	KUNIT_EXPECT_EQ(test, nfs_local_write_stable(NFS_DATA_SYNC, true),
			NFS_DATA_SYNC);
	KUNIT_EXPECT_EQ(test, nfs_local_write_stable(NFS_FILE_SYNC, true),
			NFS_FILE_SYNC);
	KUNIT_EXPECT_EQ(test,
			nfs_local_stable_iocb_flags(nfs_local_write_stable(NFS_UNSTABLE, true)),
			IOCB_DSYNC);
}

static struct kunit_case localio_stable_test_cases[] = {
	KUNIT_CASE(localio_stable_data_sync_test),
	KUNIT_CASE(localio_stable_file_sync_test),
	KUNIT_CASE(localio_stable_unstable_test),
	{}
};

static struct kunit_suite localio_stable_test_suite = {
	.name = "nfs-localio-write-stable",
	.test_cases = localio_stable_test_cases,
};

/*
 * Copy classification.  Each case splits a payload with nfs_dio_split(),
 * as nfs_local_iters_init() does, and accounts every segment as fully
 * transferred, the way nfs_local_count_seg() does at its completion.
 * Offsets and lengths scale with PAGE_SIZE, since a write's buffered ends
 * are cut on page boundaries.
 */
struct localio_copy_case {
	unsigned int	rw;		/* ITER_SOURCE or ITER_DEST */
	u32		mem_align;
	u32		offset_align;
	u32		seg_boundary;
	unsigned int	min_middle_bytes;
	bool		stable_writes;
	loff_t		pos;
	unsigned int	bv_offset;
	size_t		len;
};

/* What a fully transferred I/O adds to the counters. */
struct localio_copy_count {
	size_t		direct;
	size_t		copied[NFS_LOCAL_COPY_NR];
	unsigned int	nsegs;
};

static void localio_copy_fput(void *data)
{
	fput(data);
}

/*
 * A real file, so that nfs_dio_split() finds the mapping it reads for a
 * write's cut: an unnamed shmem file, which does no DONTCACHE and whose
 * smallest folio is a page.
 */
static struct file *localio_copy_file(struct kunit *test)
{
	struct file *file;

	file = shmem_kernel_file_setup("localio_cpu_kunit", 0, EMPTY_VMA_FLAGS);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, localio_copy_fput, file),
			0);
	if (mapping_min_folio_nrbytes(file->f_mapping) != PAGE_SIZE)
		kunit_skip(test, "smallest folio is not a page");
	return file;
}

static void localio_copy_split(struct kunit *test,
			       const struct localio_copy_case *c,
			       struct bio_vec *bvec, unsigned int nvecs,
			       struct localio_copy_count *count)
{
	struct nfs_dio_policy policy = {
		.mem_align = c->mem_align,
		.offset_align = c->offset_align,
		.seg_boundary = c->seg_boundary,
		.min_middle_bytes = c->min_middle_bytes,
	};
	struct file *file = localio_copy_file(test);
	struct nfs_dio_split split;
	size_t len = 0;
	unsigned int i;

	nfs_dio_split(file, &policy, c->rw, bvec, nvecs, c->pos, c->len, 0,
		      &split);
	memset(count, 0, sizeof(*count));
	count->nsegs = split.nsegs;
	for (i = 0; i < split.nsegs; i++) {
		const struct nfs_dio_seg *seg = &split.segs[i];
		size_t bytes = iov_iter_count(&seg->iter);
		enum nfs_local_copy_cause cause;

		cause = nfs_local_seg_copy_cause(&split, seg, c->stable_writes);
		if (cause == NFS_LOCAL_COPY_NONE)
			count->direct += bytes;
		else
			count->copied[cause] += bytes;
		len += bytes;
	}
	KUNIT_EXPECT_EQ(test, len, c->len);
}

static void localio_copy_one(struct kunit *test,
			     const struct localio_copy_case *c,
			     struct localio_copy_count *count)
{
	struct bio_vec bvec;

	bvec_set_page(&bvec, NULL, c->len, c->bv_offset);
	localio_copy_split(test, c, &bvec, 1, count);
}

/* Expect @c to copy @copied bytes for @cause and send the rest direct. */
static void localio_copy_expect(struct kunit *test,
				const struct localio_copy_case *c,
				enum nfs_local_copy_cause cause, size_t copied,
				unsigned int nsegs)
{
	struct localio_copy_count count;
	unsigned int i;

	localio_copy_one(test, c, &count);
	KUNIT_EXPECT_EQ(test, count.nsegs, nsegs);
	KUNIT_EXPECT_EQ(test, count.direct, c->len - copied);
	for (i = NFS_LOCAL_COPY_NONE + 1; i < NFS_LOCAL_COPY_NR; i++)
		KUNIT_EXPECT_EQ_MSG(test, count.copied[i],
				    i == cause ? copied : 0, "cause %u", i);
}

#define LOCALIO_COPY_CASE(dir)						\
	.rw = (dir), .mem_align = 4, .offset_align = PAGE_SIZE,		\
	.seg_boundary = NFS_DIO_SEG_BOUNDARY_NONE

/* An aligned direct write or read copies nothing. */
static void localio_copy_direct_test(struct kunit *test)
{
	struct localio_copy_case c = {
		LOCALIO_COPY_CASE(ITER_SOURCE),
		.pos = PAGE_SIZE, .len = 4 * PAGE_SIZE,
	};

	localio_copy_expect(test, &c, NFS_LOCAL_COPY_NONE, 0, 1);
	c.rw = ITER_DEST;
	localio_copy_expect(test, &c, NFS_LOCAL_COPY_NONE, 0, 1);
}

/* A direct segment the backing fs bounces is copied. */
static void localio_copy_stable_writes_test(struct kunit *test)
{
	struct localio_copy_case c = {
		LOCALIO_COPY_CASE(ITER_SOURCE),
		.stable_writes = true,
		.pos = 0, .len = 4 * PAGE_SIZE,
	};
	struct localio_copy_count count;

	localio_copy_expect(test, &c, NFS_LOCAL_COPY_STABLE_WRITES,
			    4 * PAGE_SIZE, 1);

	/* Its buffered tails keep their own cause. */
	c.pos = 1000;
	c.len = 3 * PAGE_SIZE;
	localio_copy_one(test, &c, &count);
	KUNIT_EXPECT_EQ(test, count.direct, 0);
	KUNIT_EXPECT_EQ(test, count.copied[NFS_LOCAL_COPY_MERGE_TAIL],
			PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, count.copied[NFS_LOCAL_COPY_STABLE_WRITES],
			2 * PAGE_SIZE);

	/* A buffered I/O is not a stable_writes copy. */
	c.pos = 0;
	c.len = 100;
	localio_copy_expect(test, &c, NFS_LOCAL_COPY_SMALL, 100, 1);
}

/* A direct split copies its buffered prefix and suffix. */
static void localio_copy_merge_tail_test(struct kunit *test)
{
	struct localio_copy_case c = {
		LOCALIO_COPY_CASE(ITER_SOURCE),
		.pos = 1000, .len = 3 * PAGE_SIZE,
	};

	/* prefix PAGE_SIZE - 1000, middle 2 pages, suffix 1000 */
	localio_copy_expect(test, &c, NFS_LOCAL_COPY_MERGE_TAIL, PAGE_SIZE, 3);

	/* prefix only */
	c.len = 3 * PAGE_SIZE - 1000;
	localio_copy_expect(test, &c, NFS_LOCAL_COPY_MERGE_TAIL,
			    PAGE_SIZE - 1000, 2);

	/* suffix only */
	c.pos = 0;
	c.len = 2 * PAGE_SIZE + 1000;
	localio_copy_expect(test, &c, NFS_LOCAL_COPY_MERGE_TAIL, 1000, 2);
}

/* A write shorter than the alignment is all buffered. */
static void localio_copy_small_test(struct kunit *test)
{
	struct localio_copy_case c = {
		LOCALIO_COPY_CASE(ITER_SOURCE),
		.pos = 0, .len = 100,
	};

	localio_copy_expect(test, &c, NFS_LOCAL_COPY_SMALL, 100, 1);
}

/* No advertised alignment: all buffered. */
static void localio_copy_no_alignment_test(struct kunit *test)
{
	struct localio_copy_case c = {
		LOCALIO_COPY_CASE(ITER_SOURCE),
		.pos = 0, .len = 4 * PAGE_SIZE,
	};

	c.mem_align = 0;

	localio_copy_expect(test, &c, NFS_LOCAL_COPY_NO_ALIGNMENT,
			    4 * PAGE_SIZE, 1);
}

/* No aligned middle, or one below min_middle_bytes: all buffered. */
static void localio_copy_no_middle_test(struct kunit *test)
{
	struct localio_copy_case c = {
		LOCALIO_COPY_CASE(ITER_SOURCE),
		.pos = 1000, .len = PAGE_SIZE,
	};

	localio_copy_expect(test, &c, NFS_LOCAL_COPY_NO_MIDDLE, PAGE_SIZE, 1);

	/* a two-page middle, under a four-page minimum */
	c.len = 3 * PAGE_SIZE;
	c.min_middle_bytes = 4 * PAGE_SIZE;
	localio_copy_expect(test, &c, NFS_LOCAL_COPY_NO_MIDDLE,
			    3 * PAGE_SIZE, 1);
}

/* Misaligned payload memory: all buffered. */
static void localio_copy_mem_misaligned_test(struct kunit *test)
{
	struct localio_copy_case c = {
		LOCALIO_COPY_CASE(ITER_SOURCE),
		.pos = 0, .bv_offset = 1, .len = 2 * PAGE_SIZE,
	};

	c.mem_align = 512;

	localio_copy_expect(test, &c, NFS_LOCAL_COPY_MEM_MISALIGNED,
			    2 * PAGE_SIZE, 1);
}

/*
 * A fragment gap off the device's segment boundary (a PRP-only device)
 * that is not logical-block aligned: all buffered.
 */
static void localio_copy_prp_gap_test(struct kunit *test)
{
	struct localio_copy_case c = {
		LOCALIO_COPY_CASE(ITER_SOURCE),
		.pos = 0, .len = 2 * PAGE_SIZE,
	};
	struct localio_copy_count count;
	struct bio_vec bvec[2];

	c.seg_boundary = PAGE_SIZE;
	bvec_set_page(&bvec[0], NULL, PAGE_SIZE / 2, 0);
	bvec_set_page(&bvec[1], NULL, PAGE_SIZE + PAGE_SIZE / 2, 0);
	localio_copy_split(test, &c, bvec, 2, &count);
	KUNIT_EXPECT_EQ(test, count.direct, 0);
	KUNIT_EXPECT_EQ(test, count.copied[NFS_LOCAL_COPY_PRP_GAP],
			2 * PAGE_SIZE);

	/* The same gap is fine on a device that takes gaps anywhere. */
	c.seg_boundary = NFS_DIO_SEG_BOUNDARY_NONE;
	localio_copy_split(test, &c, bvec, 2, &count);
	KUNIT_EXPECT_EQ(test, count.direct, 2 * PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, count.copied[NFS_LOCAL_COPY_PRP_GAP], 0);
}

/* Reads are classified the same way. */
static void localio_copy_read_test(struct kunit *test)
{
	struct localio_copy_case c = {
		LOCALIO_COPY_CASE(ITER_DEST),
		.pos = 1000, .len = 3 * PAGE_SIZE,
	};

	localio_copy_expect(test, &c, NFS_LOCAL_COPY_MERGE_TAIL, PAGE_SIZE, 3);

	c.pos = 0;
	c.len = 100;
	localio_copy_expect(test, &c, NFS_LOCAL_COPY_SMALL, 100, 1);

	c.len = 2 * PAGE_SIZE;
	c.bv_offset = 1;
	c.mem_align = 512;
	localio_copy_expect(test, &c, NFS_LOCAL_COPY_MEM_MISALIGNED,
			    2 * PAGE_SIZE, 1);
}

/*
 * A read's misaligned suffix is cut at the offset alignment, a write's on
 * a page boundary, so a read copies less of the same tail.
 */
static void localio_copy_read_suffix_test(struct kunit *test)
{
	struct localio_copy_case c = {
		LOCALIO_COPY_CASE(ITER_DEST),
		.pos = 0, .len = 2 * PAGE_SIZE + 700,
	};

	c.offset_align = 512;

	localio_copy_expect(test, &c, NFS_LOCAL_COPY_MERGE_TAIL, 700 - 512, 2);
	c.rw = ITER_SOURCE;
	localio_copy_expect(test, &c, NFS_LOCAL_COPY_MERGE_TAIL, 700, 2);
}

/*
 * Fragmented kernel bvecs.  A direct write of loaned receive pages reaches
 * LOCALIO as one header whose requests do not tile their pages; each case
 * builds those requests, describes them with nfs_local_bvec_from_reqs() as
 * nfs_local_iters_init() does, and splits the result.  Page and half-page
 * extents are written in PAGE_SIZE; the 512-byte alignment and the short
 * sub-page offsets and lengths stay fixed, so each joint keeps its meaning
 * on 4, 16 and 64 KiB pages.
 */
#define HALF_PAGE	(PAGE_SIZE / 2)

struct localio_frag {
	unsigned int	page;		/* which fake page */
	unsigned int	offset;
	unsigned int	len;
};

static unsigned int localio_frags_bvec(struct kunit *test,
				       const struct localio_frag *frags,
				       unsigned int nfrags, size_t skip,
				       size_t *len, struct bio_vec *bvec)
{
	struct page *pages = kunit_kcalloc(test, 8, sizeof(*pages),
					   GFP_KERNEL);
	struct nfs_page *reqs = kunit_kcalloc(test, nfrags, sizeof(*reqs),
					      GFP_KERNEL);
	LIST_HEAD(head);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, pages);
	KUNIT_ASSERT_NOT_NULL(test, reqs);
	for (i = 0; i < nfrags; i++) {
		reqs[i].wb_page = &pages[frags[i].page];
		reqs[i].wb_pgbase = frags[i].offset;
		reqs[i].wb_bytes = frags[i].len;
		list_add_tail(&reqs[i].wb_list, &head);
	}
	return nfs_local_bvec_from_reqs(bvec, nfrags, &head, skip, len);
}

/* Split @frags under @c and expect @copied bytes for @cause. */
static void localio_frags_expect(struct kunit *test,
				 struct localio_copy_case *c,
				 const struct localio_frag *frags,
				 unsigned int nfrags,
				 enum nfs_local_copy_cause cause,
				 size_t copied, unsigned int nsegs)
{
	struct bio_vec bvec[8];
	struct localio_copy_count count;
	size_t len = SIZE_MAX;
	unsigned int nvecs, i;

	KUNIT_ASSERT_LE(test, nfrags, ARRAY_SIZE(bvec));
	nvecs = localio_frags_bvec(test, frags, nfrags, 0, &len, bvec);
	c->len = len;
	localio_copy_split(test, c, bvec, nvecs, &count);
	KUNIT_EXPECT_EQ(test, count.nsegs, nsegs);
	KUNIT_EXPECT_EQ(test, count.direct, c->len - copied);
	for (i = NFS_LOCAL_COPY_NONE + 1; i < NFS_LOCAL_COPY_NR; i++)
		KUNIT_EXPECT_EQ_MSG(test, count.copied[i],
				    i == cause ? copied : 0, "cause %u", i);
}

#define LOCALIO_FRAG_CASE						\
	.rw = ITER_SOURCE, .mem_align = 4, .offset_align = 512

/*
 * Sub-page fragments whose ends and joints meet the policy go direct as one
 * segment and copy nothing.  An unknown segment boundary is taken to be a
 * page, so every mid-page joint must fall on a 512-byte file offset.  The
 * write ends on a block of the shmem file (a page).
 */
static void localio_frag_direct_test(struct kunit *test)
{
	static const struct localio_frag frags[] = {
		{ 0, 0, HALF_PAGE }, { 1, 0, HALF_PAGE },
		{ 2, 512, PAGE_SIZE - 512 }, { 3, 0, 512 },
	};
	struct localio_copy_case c = {
		LOCALIO_FRAG_CASE, .pos = 2 * PAGE_SIZE,
	};
	struct bio_vec bvec[4];
	size_t len = SIZE_MAX;

	KUNIT_EXPECT_EQ(test, localio_frags_bvec(test, frags, 4, 0, &len, bvec),
			4);
	KUNIT_EXPECT_EQ(test, len, 2 * PAGE_SIZE);
	localio_frags_expect(test, &c, frags, 4, NFS_LOCAL_COPY_NONE, 0, 1);

	/* A device that takes gaps anywhere admits them too. */
	c.seg_boundary = NFS_DIO_SEG_BOUNDARY_NONE;
	localio_frags_expect(test, &c, frags, 4, NFS_LOCAL_COPY_NONE, 0, 1);
}

/*
 * The same fragments with an end that is a 512-byte multiple but inside a
 * block: a direct write that covers part of a block is not a plain direct
 * write, so the end is buffered from the last folio boundary.
 */
static void localio_frag_end_in_block_test(struct kunit *test)
{
	static const struct localio_frag frags[] = {
		{ 0, 0, HALF_PAGE }, { 1, 0, HALF_PAGE },
		{ 2, 512, PAGE_SIZE - 512 }, { 3, 0, 1024 },
	};
	struct localio_copy_case c = {
		LOCALIO_FRAG_CASE, .pos = 2 * PAGE_SIZE,
	};

	localio_frags_expect(test, &c, frags, 4, NFS_LOCAL_COPY_MERGE_TAIL,
			     512, 2);
	c.seg_boundary = NFS_DIO_SEG_BOUNDARY_NONE;
	localio_frags_expect(test, &c, frags, 4, NFS_LOCAL_COPY_MERGE_TAIL,
			     512, 2);
}

/* Adjacent requests in one page are one fragment, not a false joint. */
static void localio_frag_merge_test(struct kunit *test)
{
	static const struct localio_frag frags[] = {
		{ 0, 0, 1000 }, { 0, 1000, PAGE_SIZE - 1000 },
		{ 1, 0, PAGE_SIZE },
	};
	struct localio_copy_case c = { LOCALIO_FRAG_CASE, .pos = 0 };
	struct bio_vec bvec[3];
	size_t len = SIZE_MAX;

	c.offset_align = PAGE_SIZE;

	KUNIT_EXPECT_EQ(test, localio_frags_bvec(test, frags, 3, 0, &len, bvec),
			2);
	KUNIT_EXPECT_EQ(test, bvec[0].bv_len, PAGE_SIZE);
	localio_frags_expect(test, &c, frags, 3, NFS_LOCAL_COPY_NONE, 0, 1);
}

/* A fragment off the memory alignment makes the whole write a counted copy. */
static void localio_frag_mem_misaligned_test(struct kunit *test)
{
	static const struct localio_frag frags[] = {
		{ 0, 0, HALF_PAGE }, { 1, 2, HALF_PAGE },
		{ 2, 0, PAGE_SIZE },
	};
	struct localio_copy_case c = { LOCALIO_FRAG_CASE, .pos = 0 };

	localio_frags_expect(test, &c, frags, 3,
			     NFS_LOCAL_COPY_MEM_MISALIGNED, 2 * PAGE_SIZE, 1);
}

/*
 * A mid-page joint off the offset alignment would let the block layer split
 * the write off a logical block, so the write is a counted copy; with no
 * segment boundary the same fragments go direct.
 */
static void localio_frag_gap_test(struct kunit *test)
{
	static const struct localio_frag frags[] = {
		{ 0, 0, 1500 }, { 1, 0, PAGE_SIZE }, { 2, 0, PAGE_SIZE - 1500 },
	};
	struct localio_copy_case c = { LOCALIO_FRAG_CASE, .pos = 0 };

	localio_frags_expect(test, &c, frags, 3, NFS_LOCAL_COPY_PRP_GAP,
			     2 * PAGE_SIZE, 1);
	c.seg_boundary = NFS_DIO_SEG_BOUNDARY_NONE;
	localio_frags_expect(test, &c, frags, 3, NFS_LOCAL_COPY_NONE, 0, 1);
}

/*
 * A misaligned file range over fragments: the page-aligned middle goes
 * direct and only the buffered ends are copied, whatever the fragments
 * outside the middle look like.
 */
static void localio_frag_mixed_test(struct kunit *test)
{
	static const struct localio_frag frags[] = {
		{ 0, 1000, PAGE_SIZE - 1000 }, { 1, 0, PAGE_SIZE },
		{ 2, 0, PAGE_SIZE }, { 3, 0, 1000 },
	};
	static const struct localio_frag bad_middle[] = {
		{ 0, 1000, PAGE_SIZE - 1000 }, { 1, 0, 2000 },
		{ 2, 0, PAGE_SIZE - 1904 }, { 3, 0, PAGE_SIZE - 96 },
		{ 4, 0, 1000 },
	};
	struct localio_copy_case c = { LOCALIO_FRAG_CASE, .pos = 1000 };

	/* prefix PAGE_SIZE - 1000, middle 2 pages, suffix 1000 */
	localio_frags_expect(test, &c, frags, 4, NFS_LOCAL_COPY_MERGE_TAIL,
			     PAGE_SIZE, 3);

	/* A gap inside the middle makes the whole write one counted copy. */
	localio_frags_expect(test, &c, bad_middle, 5, NFS_LOCAL_COPY_PRP_GAP,
			     3 * PAGE_SIZE, 1);
}

/* A restarted write describes only what is left of its fragments. */
static void localio_frag_restart_test(struct kunit *test)
{
	static const struct localio_frag frags[] = {
		{ 0, 0, HALF_PAGE }, { 1, 0, HALF_PAGE },
		{ 2, 0, PAGE_SIZE / 4 }, { 3, 512, 512 },
	};
	struct bio_vec bvec[4];
	size_t len = PAGE_SIZE / 4;

	/* Resume a quarter page into the second fragment. */
	KUNIT_EXPECT_EQ(test, localio_frags_bvec(test, frags, 4,
						 3 * PAGE_SIZE / 4, &len,
						 bvec), 1);
	KUNIT_EXPECT_EQ(test, len, PAGE_SIZE / 4);
	KUNIT_EXPECT_EQ(test, bvec[0].bv_offset, PAGE_SIZE / 4);
	KUNIT_EXPECT_EQ(test, bvec[0].bv_len, PAGE_SIZE / 4);

	/* Resume 404 bytes into the third. */
	len = SIZE_MAX;
	KUNIT_EXPECT_EQ(test, localio_frags_bvec(test, frags, 4,
						 PAGE_SIZE + 404, &len,
						 bvec), 2);
	KUNIT_EXPECT_EQ(test, len, PAGE_SIZE / 4 - 404 + 512);
	KUNIT_EXPECT_EQ(test, bvec[0].bv_offset, 404);
	KUNIT_EXPECT_EQ(test, bvec[1].bv_offset, 512);
}

/* A request of a direct write: @len bytes at file offset @pos. */
struct localio_req {
	unsigned int	page;		/* which fake page */
	unsigned int	offset;
	unsigned int	len;
	loff_t		pos;
};

static struct nfs_page *localio_reqs(struct kunit *test,
				     const struct localio_req *r,
				     unsigned int n, struct list_head *head)
{
	struct page *pages = kunit_kcalloc(test, 8, sizeof(*pages),
					   GFP_KERNEL);
	struct nfs_page *reqs = kunit_kcalloc(test, n, sizeof(*reqs),
					      GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, pages);
	KUNIT_ASSERT_NOT_NULL(test, reqs);
	for (i = 0; i < n; i++) {
		reqs[i].wb_page = &pages[r[i].page];
		reqs[i].wb_pgbase = r[i].offset;
		reqs[i].wb_bytes = r[i].len;
		reqs[i].wb_index = r[i].pos >> PAGE_SHIFT;
		reqs[i].wb_offset = r[i].pos & ~PAGE_MASK;
		list_add_tail(&reqs[i].wb_list, head);
	}
	return reqs;
}

static size_t localio_list_bytes(const struct list_head *head)
{
	const struct nfs_page *req;
	size_t bytes = 0;

	list_for_each_entry(req, head, wb_list)
		bytes += req->wb_bytes;
	return bytes;
}

/*
 * The RPC fallback issues a fragmented list run by run: each run must carry
 * exactly its own requests, in order, and its own bytes, and the rest must
 * keep every later request.
 */
static void localio_pgio_cut_run_test(struct kunit *test)
{
	static const struct localio_req r[] = {
		/* ends mid-page */
		{ 0, 0, HALF_PAGE, 0 },
		/* starts a page */
		{ 1, 0, PAGE_SIZE, HALF_PAGE },
		/* contiguous with the last */
		{ 2, 0, PAGE_SIZE, HALF_PAGE + PAGE_SIZE },
		/* starts mid-page */
		{ 3, 512, 512, HALF_PAGE + 2 * PAGE_SIZE },
		/* follows it in the page */
		{ 3, 1024, 1536, HALF_PAGE + 2 * PAGE_SIZE + 512 },
	};
	static const unsigned int runs[][2] = { { 0, 1 }, { 1, 3 }, { 3, 5 } };
	static const size_t bytes[] = { HALF_PAGE, 2 * PAGE_SIZE, 2048 };
	struct nfs_page *reqs;
	LIST_HEAD(list);
	unsigned int i, k;

	reqs = localio_reqs(test, r, ARRAY_SIZE(r), &list);
	for (k = 0; k < ARRAY_SIZE(runs); k++) {
		LIST_HEAD(rest);
		struct nfs_page *req;

		KUNIT_ASSERT_FALSE(test, list_empty(&list));
		KUNIT_EXPECT_EQ(test, nfs_pgio_cut_run(&list, &rest), bytes[k]);
		KUNIT_EXPECT_EQ(test, localio_list_bytes(&list), bytes[k]);
		i = runs[k][0];
		list_for_each_entry(req, &list, wb_list)
			KUNIT_EXPECT_PTR_EQ(test, req, &reqs[i++]);
		KUNIT_EXPECT_EQ(test, i, runs[k][1]);
		list_for_each_entry(req, &rest, wb_list)
			KUNIT_EXPECT_PTR_EQ(test, req, &reqs[i++]);
		KUNIT_EXPECT_EQ(test, i, ARRAY_SIZE(r));
		INIT_LIST_HEAD(&list);
		list_splice_init(&rest, &list);
	}
	KUNIT_EXPECT_TRUE(test, list_empty(&list));
}

/* Only page-based requests adjacent in the file join; the count is capped. */
static void localio_frag_join_gate_test(struct kunit *test)
{
	static const struct localio_req r[] = {
		{ 0, 0, HALF_PAGE, 0 },
		/* adjacent, other page */
		{ 1, 0, PAGE_SIZE, HALF_PAGE },
		/* hole in the file */
		{ 2, 512, 512, 2 * PAGE_SIZE },
	};
	struct nfs_page *reqs;
	LIST_HEAD(list);

	reqs = localio_reqs(test, r, ARRAY_SIZE(r), &list);
	KUNIT_EXPECT_FALSE(test, nfs_page_is_contiguous(&reqs[0], &reqs[1]));
	KUNIT_EXPECT_TRUE(test, nfs_page_frag_adjacent(&reqs[0], &reqs[1]));
	KUNIT_EXPECT_FALSE(test, nfs_page_frag_adjacent(&reqs[1], &reqs[2]));
	set_bit(PG_FOLIO, &reqs[1].wb_flags);
	KUNIT_EXPECT_FALSE(test, nfs_page_frag_adjacent(&reqs[0], &reqs[1]));
	clear_bit(PG_FOLIO, &reqs[1].wb_flags);

	KUNIT_EXPECT_TRUE(test, nfs_pgio_frag_may_add(false, UINT_MAX));
	KUNIT_EXPECT_TRUE(test, nfs_pgio_frag_may_add(true, 0));
	KUNIT_EXPECT_TRUE(test, nfs_pgio_frag_may_add(true,
					NFS_PGIO_FRAG_MAX_REQS - 1));
	KUNIT_EXPECT_FALSE(test, nfs_pgio_frag_may_add(true,
					NFS_PGIO_FRAG_MAX_REQS));
	/* The page array this allows is no larger than an ordinary one's. */
	KUNIT_EXPECT_LE(test, NFS_PGIO_FRAG_MAX_REQS * sizeof(struct page *),
			PAGE_SIZE);
}

/*
 * The whole request is admitted or refused before pg_test sees it, so a full
 * fragmented header refuses even a request contiguous with its last one.
 */
static void localio_frag_admit_test(struct kunit *test)
{
	static const struct localio_req r[] = {
		{ 0, 0, HALF_PAGE, 0 },
		/* contiguous */
		{ 0, HALF_PAGE, HALF_PAGE, HALF_PAGE },
		/* adjacent fragment */
		{ 1, 512, 512, PAGE_SIZE },
		/* hole in the file */
		{ 2, 0, 512, 2 * PAGE_SIZE },
	};
	const unsigned int max = NFS_PGIO_FRAG_MAX_REQS;
	struct nfs_page *reqs;
	LIST_HEAD(list);
	bool frag;

	reqs = localio_reqs(test, r, ARRAY_SIZE(r), &list);

	frag = false;
	KUNIT_EXPECT_TRUE(test, nfs_pgio_frag_admit(&reqs[0], &reqs[1], false,
						    false, UINT_MAX, &frag));
	KUNIT_EXPECT_FALSE(test, frag);
	KUNIT_EXPECT_TRUE(test, nfs_pgio_frag_admit(&reqs[0], &reqs[1], true,
						    true, max - 1, &frag));
	KUNIT_EXPECT_FALSE(test, nfs_pgio_frag_admit(&reqs[0], &reqs[1], true,
						     true, max, &frag));
	KUNIT_EXPECT_FALSE(test, frag);

	KUNIT_EXPECT_FALSE(test, nfs_pgio_frag_admit(&reqs[1], &reqs[2], false,
						     false, 0, &frag));
	KUNIT_EXPECT_FALSE(test, frag);
	KUNIT_EXPECT_TRUE(test, nfs_pgio_frag_admit(&reqs[1], &reqs[2], true,
						    false, max - 1, &frag));
	KUNIT_EXPECT_TRUE(test, frag);
	frag = false;
	KUNIT_EXPECT_FALSE(test, nfs_pgio_frag_admit(&reqs[1], &reqs[2], true,
						     false, max, &frag));
	frag = false;
	KUNIT_EXPECT_FALSE(test, nfs_pgio_frag_admit(&reqs[2], &reqs[3], true,
						     false, 0, &frag));
	KUNIT_EXPECT_FALSE(test, frag);
}

/* A restarted write's skip comes from the header, past its first request. */
static void localio_frag_skip_test(struct kunit *test)
{
	static const struct localio_req r[] = {
		{ 0, 0, HALF_PAGE, 2 * PAGE_SIZE },
		{ 1, 0, HALF_PAGE, 2 * PAGE_SIZE + HALF_PAGE },
		{ 2, 0, PAGE_SIZE / 4, 3 * PAGE_SIZE },
	};
	const size_t total = PAGE_SIZE + PAGE_SIZE / 4;
	const size_t done = HALF_PAGE + 452;	/* a short write's bytes */
	struct nfs_pgio_header *hdr = kunit_kzalloc(test, sizeof(*hdr),
						    GFP_KERNEL);
	struct bio_vec bvec[3];
	struct nfs_page *reqs;
	size_t len;

	KUNIT_ASSERT_NOT_NULL(test, hdr);
	INIT_LIST_HEAD(&hdr->pages);
	reqs = localio_reqs(test, r, ARRAY_SIZE(r), &hdr->pages);
	hdr->req = &reqs[0];
	hdr->args.offset = 2 * PAGE_SIZE;
	KUNIT_EXPECT_EQ(test, nfs_local_frag_skip(hdr), 0);

	hdr->args.offset = 2 * PAGE_SIZE + done;
	hdr->args.count = total - done;
	KUNIT_EXPECT_EQ(test, nfs_local_frag_skip(hdr), done);
	len = hdr->args.count;
	KUNIT_EXPECT_EQ(test, nfs_local_bvec_from_reqs(bvec, 3, &hdr->pages,
						nfs_local_frag_skip(hdr),
						&len), 2);
	KUNIT_EXPECT_EQ(test, len, hdr->args.count);
	KUNIT_EXPECT_PTR_EQ(test, bvec[0].bv_page, reqs[1].wb_page);
	KUNIT_EXPECT_EQ(test, bvec[0].bv_offset, 452);
	KUNIT_EXPECT_EQ(test, bvec[0].bv_len, HALF_PAGE - 452);
	KUNIT_EXPECT_EQ(test, bvec[1].bv_len, PAGE_SIZE / 4);
}

#undef HALF_PAGE

static struct kunit_case localio_copy_test_cases[] = {
	KUNIT_CASE(localio_copy_direct_test),
	KUNIT_CASE(localio_copy_stable_writes_test),
	KUNIT_CASE(localio_copy_merge_tail_test),
	KUNIT_CASE(localio_copy_small_test),
	KUNIT_CASE(localio_copy_no_alignment_test),
	KUNIT_CASE(localio_copy_no_middle_test),
	KUNIT_CASE(localio_copy_mem_misaligned_test),
	KUNIT_CASE(localio_copy_prp_gap_test),
	KUNIT_CASE(localio_copy_read_test),
	KUNIT_CASE(localio_copy_read_suffix_test),
	KUNIT_CASE(localio_frag_direct_test),
	KUNIT_CASE(localio_frag_end_in_block_test),
	KUNIT_CASE(localio_frag_merge_test),
	KUNIT_CASE(localio_frag_mem_misaligned_test),
	KUNIT_CASE(localio_frag_gap_test),
	KUNIT_CASE(localio_frag_mixed_test),
	KUNIT_CASE(localio_frag_restart_test),
	KUNIT_CASE(localio_pgio_cut_run_test),
	KUNIT_CASE(localio_frag_join_gate_test),
	KUNIT_CASE(localio_frag_admit_test),
	KUNIT_CASE(localio_frag_skip_test),
	{}
};

static struct kunit_suite localio_copy_test_suite = {
	.name = "nfs-localio-copies",
	.test_cases = localio_copy_test_cases,
};

/*
 * Transport growth of an nfs_client created without nconnect= (client.c).
 * The client's rpc_clnt points at a loopback TCP port nobody listens on and
 * never sends: a transport's XPRT_CONNECTED bit and sending queue length
 * stand in for a connection and tasks waiting to send, and the transport
 * count is read from the switch.
 */
#define NFS_GROW_TEST_PORT	9	/* discard */

static const struct nfs_rpc_ops nfs_grow_test_ops = {
	.version = 3,
};

static struct nfs_subversion nfs_grow_test_mod = {
	.owner = THIS_MODULE,
	.rpc_ops = &nfs_grow_test_ops,
};

/* The v4 twin of nfs_grow_test_ops (F1); discover_trunking counts case 12. */
static unsigned int nfs_grow_disc_calls;

static int nfs_grow_disc_stub(struct nfs_server *server, struct nfs_fh *fh)
{
	nfs_grow_disc_calls++;
	return -EIO;
}

static const struct nfs_rpc_ops nfs_grow_test_ops4 = {
	.version = 4,
	.discover_trunking = nfs_grow_disc_stub,
};

static struct nfs_subversion nfs_grow_test_mod4 = {
	.owner = THIS_MODULE,
	.rpc_ops = &nfs_grow_test_ops4,
};

static const struct rpc_procinfo nfs_grow_test_procs[1];
static unsigned int nfs_grow_test_counts[ARRAY_SIZE(nfs_grow_test_procs)];

static const struct rpc_version nfs_grow_test_version = {
	.number = 3,
	.nrprocs = ARRAY_SIZE(nfs_grow_test_procs),
	.procs = nfs_grow_test_procs,
	.counts = nfs_grow_test_counts,
};

static const struct rpc_version nfs_grow_test_version4 = {
	.number = 4,
	.nrprocs = ARRAY_SIZE(nfs_grow_test_procs),
	.procs = nfs_grow_test_procs,
	.counts = nfs_grow_test_counts,
};

static const struct rpc_version *nfs_grow_test_versions[] = {
	[3] = &nfs_grow_test_version,
	[4] = &nfs_grow_test_version4,
};

static const struct rpc_program nfs_grow_test_program;
static struct rpc_stat nfs_grow_test_stats = {
	.program = &nfs_grow_test_program,
};

static const struct rpc_program nfs_grow_test_program = {
	.name = "kunit-grow",
	.number = 0x20000998,
	.nrvers = ARRAY_SIZE(nfs_grow_test_versions),
	.version = nfs_grow_test_versions,
	.stats = &nfs_grow_test_stats,
};

/*
 * An NFSv3 TCP nfs_client, created as a mount with @nconnect would be, whose
 * rpc_clnt starts on @nxprts transports.
 */
static struct nfs_client *nfs_grow_client_v(struct kunit *test,
					    unsigned int nconnect,
					    unsigned int nxprts,
					    unsigned int version,
					    unsigned int minor)
{
	struct sockaddr_storage addr = { };
	struct sockaddr_in *sin = (struct sockaddr_in *)&addr;
	struct nfs_client_initdata cl_init = {
		.hostname = "kunit-grow",
		.addr = &addr,
		.addrlen = sizeof(*sin),
		.nfs_mod = version == 4 ? &nfs_grow_test_mod4 : &nfs_grow_test_mod,
		.minorversion = minor,
		.proto = XPRT_TRANSPORT_TCP,
		.nconnect = nconnect,
		.net = &init_net,
		.xprtsec = { .policy = RPC_XPRTSEC_NONE },
	};
	struct rpc_create_args args = {
		.net = &init_net,
		.protocol = XPRT_TRANSPORT_TCP,
		.nconnect = nxprts,
		.address = (struct sockaddr *)&addr,
		.addrsize = sizeof(*sin),
		.servername = "kunit-grow",
		.program = &nfs_grow_test_program,
		.version = version,
		.authflavor = RPC_AUTH_NULL,
		.cred = current_cred(),
		.flags = RPC_CLNT_CREATE_NOPING | RPC_CLNT_CREATE_NONPRIVPORT,
	};
	struct nfs_client *clp;
	struct rpc_clnt *clnt;

	sin->sin_family = AF_INET;
	sin->sin_port = htons(NFS_GROW_TEST_PORT);
	sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	clp = nfs_alloc_client(&cl_init);
	KUNIT_ASSERT_FALSE(test, IS_ERR(clp));
	clnt = rpc_create(&args);
	if (IS_ERR(clnt))
		nfs_free_client(clp);
	KUNIT_ASSERT_FALSE(test, IS_ERR(clnt));
	clp->cl_rpcclient = clnt;
	return clp;
}

static struct nfs_client *nfs_grow_client(struct kunit *test,
					  unsigned int nconnect,
					  unsigned int nxprts)
{
	return nfs_grow_client_v(test, nconnect, nxprts, 3, 0);
}

static unsigned int nfs_grow_nxprts(struct rpc_clnt *clnt)
{
	unsigned int n;

	rcu_read_lock();
	n = READ_ONCE(rcu_dereference(clnt->cl_xpi.xpi_xpswitch)->xps_nxprts);
	rcu_read_unlock();
	return n;
}

struct nfs_grow_state {
	unsigned int	i;
	unsigned int	connected;
	unsigned int	waiting;
};

static int nfs_grow_set_xprt(struct rpc_clnt *clnt, struct rpc_xprt *xprt,
			     void *data)
{
	struct nfs_grow_state *st = data;

	if (st->i < st->connected)
		set_bit(XPRT_CONNECTED, &xprt->state);
	else
		clear_bit(XPRT_CONNECTED, &xprt->state);
	WRITE_ONCE(xprt->sending.qlen, st->i < st->waiting);
	st->i++;
	return 0;
}

/*
 * Mark @clnt's first @connected transports connected and give its first
 * @waiting a task waiting to send; (0, 0) restores every transport before
 * it is freed.
 */
static void nfs_grow_set(struct rpc_clnt *clnt, unsigned int connected,
			 unsigned int waiting)
{
	struct nfs_grow_state st = {
		.connected = connected,
		.waiting = waiting,
	};

	rpc_clnt_iterate_for_each_xprt(clnt, nfs_grow_set_xprt, &st);
}

/*
 * Run @clp's armed growth work for @periods periods; false if not armed.
 * Armed is tested first: flush_delayed_work() also returns false when the
 * worker it queued preempts this task and finishes the run before it looks.
 * Within NFS_GROW_PERIOD only the flush runs the work.
 */
static bool nfs_grow_run(struct nfs_client *clp, unsigned int periods)
{
	while (periods--) {
		if (!delayed_work_pending(&clp->cl_grow_work))
			return false;
		flush_delayed_work(&clp->cl_grow_work);
	}
	return true;
}

/* A client created with nconnect=1 keeps one transport. */
static void nfs_grow_nconnect_one_test(struct kunit *test)
{
	struct nfs_client *one = nfs_grow_client(test, 1, 1);
	struct nfs_client *dflt = nfs_grow_client(test, 0, 1);

	nfs_grow_set(one->cl_rpcclient, 1, 1);
	nfs_grow_set(dflt->cl_rpcclient, 1, 1);
	nfs_client_start_grow(one);
	nfs_client_start_grow(dflt);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&one->cl_grow_work));
	flush_delayed_work(&one->cl_grow_work);
	/* The control: two periods double a client created without nconnect= */
	KUNIT_EXPECT_TRUE(test, nfs_grow_run(dflt, 2));
	KUNIT_EXPECT_EQ(test, nfs_grow_nxprts(one->cl_rpcclient), 1);
	KUNIT_EXPECT_EQ(test, nfs_grow_nxprts(dflt->cl_rpcclient), 2);
	nfs_grow_set(one->cl_rpcclient, 0, 0);
	nfs_grow_set(dflt->cl_rpcclient, 0, 0);
	nfs_free_client(one);
	nfs_free_client(dflt);
}

/*
 * A load from one CPU after a growth step: its transport is connected and
 * waiting, the three added ones were never routed a task and are idle and
 * unconnected.  That does not grow the client, nor do tasks waiting on two
 * of four connected transports (a load from two CPUs); waiting on three of
 * four does, in the second period running.
 */
static void nfs_grow_few_busy_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client(test, 0, 4);
	struct rpc_clnt *clnt = clp->cl_rpcclient;

	KUNIT_ASSERT_EQ(test, nfs_grow_nxprts(clnt), 4);
	nfs_grow_set(clnt, 1, 1);
	nfs_client_start_grow(clp);
	KUNIT_EXPECT_TRUE(test, nfs_grow_run(clp, 3));
	KUNIT_EXPECT_EQ(test, nfs_grow_nxprts(clnt), 4);
	nfs_grow_set(clnt, 4, 2);
	KUNIT_EXPECT_TRUE(test, nfs_grow_run(clp, 3));
	KUNIT_EXPECT_EQ(test, nfs_grow_nxprts(clnt), 4);
	nfs_grow_set(clnt, 4, 3);
	KUNIT_EXPECT_TRUE(test, nfs_grow_run(clp, 1));
	KUNIT_EXPECT_EQ(test, nfs_grow_nxprts(clnt), 4);
	KUNIT_EXPECT_TRUE(test, nfs_grow_run(clp, 1));
	KUNIT_EXPECT_EQ(test, nfs_grow_nxprts(clnt), 8);
	nfs_grow_set(clnt, 0, 0);
	nfs_free_client(clp);
}

static int nfs_grow_write_space_xprt(struct rpc_clnt *clnt,
				     struct rpc_xprt *xprt, void *data)
{
	if (*(bool *)data)
		set_bit(XPRT_WRITE_SPACE, &xprt->state);
	else
		clear_bit(XPRT_WRITE_SPACE, &xprt->state);
	return 0;
}

/*
 * Tasks queued behind a connect or reconnect backoff (an unreachable
 * server) do not grow the client, nor do tasks queued behind a send that
 * waits for socket write space; once the transport is connected and has
 * write space they do.
 */
static void nfs_grow_disconnected_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client(test, 0, 1);
	struct rpc_clnt *clnt = clp->cl_rpcclient;
	bool write_space = true;

	nfs_grow_set(clnt, 0, 1);
	nfs_client_start_grow(clp);
	KUNIT_EXPECT_TRUE(test, nfs_grow_run(clp, 3));
	KUNIT_EXPECT_EQ(test, nfs_grow_nxprts(clnt), 1);
	nfs_grow_set(clnt, 1, 1);
	rpc_clnt_iterate_for_each_xprt(clnt, nfs_grow_write_space_xprt,
				       &write_space);
	KUNIT_EXPECT_TRUE(test, nfs_grow_run(clp, 3));
	KUNIT_EXPECT_EQ(test, nfs_grow_nxprts(clnt), 1);
	write_space = false;
	rpc_clnt_iterate_for_each_xprt(clnt, nfs_grow_write_space_xprt,
				       &write_space);
	KUNIT_EXPECT_TRUE(test, nfs_grow_run(clp, 2));
	KUNIT_EXPECT_EQ(test, nfs_grow_nxprts(clnt), 2);
	nfs_grow_set(clnt, 0, 0);
	nfs_free_client(clp);
}

/*
 * The client is freed (umount) while its growth work runs: no transport is
 * added after nfs_free_client() returns.  The test keeps the rpc_clnt to
 * count its transports.
 */
static void nfs_grow_free_while_adding(struct kunit *test, unsigned int version,
				       unsigned int minor)
{
	struct nfs_client *clp = nfs_grow_client_v(test, 0, 1, version, minor);
	struct rpc_clnt *clnt = clp->cl_rpcclient;
	unsigned int n;

	refcount_inc(&clnt->cl_count);
	nfs_grow_set(clnt, 1, 1);
	clp->cl_grow_ready = true;	/* the next run adds transports */
	nfs_client_start_grow(clp);
	KUNIT_EXPECT_TRUE(test, mod_delayed_work(system_percpu_wq,
						 &clp->cl_grow_work, 0));
	nfs_free_client(clp);
	n = nfs_grow_nxprts(clnt);
	msleep(2500);	/* more than two growth periods */
	KUNIT_EXPECT_EQ(test, nfs_grow_nxprts(clnt), n);
	nfs_grow_set(clnt, 0, 0);
	rpc_release_client(clnt);
}

static void nfs_grow_free_while_adding_test(struct kunit *test)
{
	nfs_grow_free_while_adding(test, 3, 0);
}

/* The v4.1 row: fails when the guard's version test is NFSv3 only. */
static void nfs_grow_free_while_adding_v41_test(struct kunit *test)
{
	nfs_grow_free_while_adding(test, 4, 1);
}

/* Transports to 127.0.0.@last (port ignored). */
struct nfs_grow_cnt {
	struct sockaddr_in	sin;
	unsigned int		n;
};

static int nfs_grow_cnt_one(struct rpc_clnt *clnt, struct rpc_xprt *xprt, void *data)
{
	struct nfs_grow_cnt *c = data;

	if (rpc_cmp_addr((struct sockaddr *)&c->sin, (struct sockaddr *)&xprt->addr))
		c->n++;
	return 0;
}

static unsigned int nfs_grow_at(struct rpc_clnt *clnt, unsigned int last)
{
	struct nfs_grow_cnt c = { };

	c.sin.sin_family = AF_INET;
	c.sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK + last - 1);
	rpc_clnt_iterate_for_each_xprt(clnt, nfs_grow_cnt_one, &c);
	return c.n;
}

/* Add a transport to 127.0.0.@last, @port, without a connection. */
static void nfs_grow_add_at(struct rpc_clnt *clnt, unsigned int last, unsigned short port)
{
	struct sockaddr_in sin = {
		.sin_family = AF_INET,
		.sin_port = htons(port),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK + last - 1),
	};
	struct xprt_create args = {
		.ident = XPRT_TRANSPORT_TCP, .net = &init_net,
		.dstaddr = (struct sockaddr *)&sin, .addrlen = sizeof(sin),
		.servername = "kunit-grow-b",
	};

	rpc_clnt_add_xprt(clnt, &args, NULL, NULL);
}

/* 12: the discovery gate. */
static void nfs_grow_discover_gate_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client_v(test, 0, 1, 4, 1);
	struct nfs_server *server = kunit_kzalloc(test, sizeof(*server), GFP_KERNEL);
	struct nfs_fh fh = { };

	KUNIT_ASSERT_NOT_NULL(test, server);
	server->nfs_client = clp;
	nfs_grow_disc_calls = 0;
	server->caps = NFS_CAP_FS_LOCATIONS;
	server->flags = NFS_MOUNT_TRUNK_DISCOVERY;
	nfs_server_discover_trunking(server, &fh);
	KUNIT_EXPECT_EQ(test, nfs_grow_disc_calls, 1);
	server->caps = 0;
	nfs_server_discover_trunking(server, &fh);
	KUNIT_EXPECT_EQ_MSG(test, nfs_grow_disc_calls, 1, "no caps");
	server->caps = NFS_CAP_FS_LOCATIONS;
	server->flags = 0;
	nfs_server_discover_trunking(server, &fh);
	KUNIT_EXPECT_EQ_MSG(test, nfs_grow_disc_calls, 1, "no flag");
	nfs_free_client(clp);
}

/* 13: option parse through nfs_fs_type. */
static void nfs_grow_trunkdiscovery_parse_test(struct kunit *test)
{
	struct fs_context *fc = fs_context_for_mount(&nfs_fs_type, 0);
	struct nfs_fs_context *ctx;

	KUNIT_ASSERT_FALSE(test, IS_ERR(fc));
	ctx = nfs_fc2context(fc);
	KUNIT_EXPECT_EQ_MSG(test, ctx->flags & NFS_MOUNT_TRUNK_DISCOVERY,
			    NFS_MOUNT_TRUNK_DISCOVERY, "fresh TRUNK_DISCOVERY");
	KUNIT_EXPECT_EQ_MSG(test, ctx->flags & NFS_MOUNT_TRUNK_DISCOVERY_DEFAULT,
			    NFS_MOUNT_TRUNK_DISCOVERY_DEFAULT, "fresh DEFAULT");
	KUNIT_EXPECT_EQ(test, vfs_parse_fs_string(fc, "trunkdiscovery", NULL), 0);
	KUNIT_EXPECT_NE_MSG(test, ctx->flags & NFS_MOUNT_TRUNK_DISCOVERY, 0, "trunkdiscovery");
	KUNIT_EXPECT_EQ_MSG(test, ctx->flags & NFS_MOUNT_TRUNK_DISCOVERY_DEFAULT, 0,
			    "trunkdiscovery clears DEFAULT");
	KUNIT_EXPECT_EQ(test, vfs_parse_fs_string(fc, "notrunkdiscovery", NULL), 0);
	KUNIT_EXPECT_EQ_MSG(test, ctx->flags & (NFS_MOUNT_TRUNK_DISCOVERY |
						NFS_MOUNT_TRUNK_DISCOVERY_DEFAULT), 0,
			    "notrunkdiscovery");
	put_fs_context(fc);
}

/* 14: growth armed for v4.1. */
static void nfs_grow_v41_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client_v(test, 0, 1, 4, 1);
	struct nfs_client *one = nfs_grow_client_v(test, 1, 1, 4, 1);
	struct nfs_client *ds = nfs_grow_client(test, 0, 1);

	nfs_grow_set(clp->cl_rpcclient, 1, 1);
	nfs_client_start_grow(clp);
	nfs_client_start_grow(one);
	set_bit(NFS_CS_DS, &ds->cl_flags);
	nfs_client_start_grow(ds);
	KUNIT_EXPECT_FALSE_MSG(test, delayed_work_pending(&one->cl_grow_work), "nconnect=1");
	KUNIT_EXPECT_FALSE_MSG(test, delayed_work_pending(&ds->cl_grow_work), "v3 DS");
	KUNIT_EXPECT_TRUE_MSG(test, nfs_grow_run(clp, 2), "v4.1 armed");
	KUNIT_EXPECT_EQ(test, nfs_grow_nxprts(clp->cl_rpcclient), 2);
	nfs_grow_set(clp->cl_rpcclient, 0, 0);
	nfs_free_client(clp);
	nfs_free_client(one);
	nfs_free_client(ds);
}

#if IS_REACHABLE(CONFIG_NFS_V4)
/* 15: v4.0 never arms. */
static void nfs_grow_v40_test(struct kunit *test)
{
	struct nfs_client *v40 = nfs_grow_client_v(test, 0, 1, 4, 0);
	struct nfs_client *v41 = nfs_grow_client_v(test, 0, 1, 4, 1);

	nfs4_client_arm_grow(v40);
	nfs4_client_arm_grow(v41);
	KUNIT_EXPECT_FALSE_MSG(test, delayed_work_pending(&v40->cl_grow_work), "v4.0");
	KUNIT_EXPECT_TRUE_MSG(test, delayed_work_pending(&v41->cl_grow_work), "v4.1");
	nfs_free_client(v40);
	nfs_free_client(v41);
}
#endif

#if IS_REACHABLE(CONFIG_NFS_V4)
struct nfs_grow_pend {
	unsigned int	i;
	unsigned int	n;
};

static int nfs_grow_pend_xprt(struct rpc_clnt *clnt, struct rpc_xprt *xprt,
			      void *data)
{
	struct nfs_grow_pend *p = data;

	WRITE_ONCE(xprt->pending.qlen, p->i++ < p->n);
	return 0;
}

/* Give @clnt's first @n transports a reply outstanding, the rest none. */
static void nfs_grow_pending(struct rpc_clnt *clnt, unsigned int n)
{
	struct nfs_grow_pend p = { .n = n };

	rpc_clnt_iterate_for_each_xprt(clnt, nfs_grow_pend_xprt, &p);
}

static struct nfs4_session *nfs_grow_session(struct nfs_client *clp)
{
	struct nfs4_session *s = kzalloc(sizeof(*s), GFP_KERNEL);

	if (s && nfs4_setup_slot_table(&s->fc_slot_table, 1, "grow test slots")) {
		/* setup does not undo its stripe allocation on a late failure */
		nfs4_shutdown_slot_table(&s->fc_slot_table);
		kfree(s);
		s = NULL;
	}
	if (s)
		clp->cl_session = s;
	return s;
}

/* A client with @s attached, restored for nfs_free_client() */
static void nfs_grow_v41_done(struct nfs_client *clp)
{
	struct nfs4_session *s = clp->cl_session;

	nfs_grow_pending(clp->cl_rpcclient, 0);
	nfs_grow_set(clp->cl_rpcclient, 0, 0);
	clp->cl_session = NULL;
	if (s) {
		nfs4_shutdown_slot_table(&s->fc_slot_table);
		kfree(s);
	}
	nfs_free_client(clp);
}

/* Run @periods periods: armed, and @nxprts transports afterwards. */
static void nfs_grow_expect(struct kunit *test, struct nfs_client *clp,
			    unsigned int periods, unsigned int nxprts,
			    const char *what)
{
	KUNIT_EXPECT_TRUE_MSG(test, nfs_grow_run(clp, periods), "%s: not armed", what);
	KUNIT_EXPECT_EQ_MSG(test, nfs_grow_nxprts(clp->cl_rpcclient), nxprts, "%s", what);
}

static void nfs_grow_waiters(struct nfs4_session *s, unsigned short n)
{
	WRITE_ONCE(s->fc_slot_table.waiters, n ? BIT(NFS4_SLOT_WS_CPU0) : 0);
}

/*
 * 14b: a v4.1 client whose slot table has waiters grows with no task waiting
 * to send while its transport has a reply outstanding.  It does not with no
 * slot waiter, while the table drains, or with no reply outstanding.
 * Without the fix the last step never grows.
 */
static void nfs_grow_v41_slot_wait_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client_v(test, 0, 1, 4, 1);
	struct nfs4_session *s = nfs_grow_session(clp);
	struct rpc_clnt *clnt = clp->cl_rpcclient;
	struct nfs4_slot_table *tbl;

	KUNIT_ASSERT_NOT_NULL(test, s);
	tbl = &s->fc_slot_table;
	nfs_grow_set(clnt, 1, 0);		/* connected, no sender */
	nfs_grow_pending(clnt, 1);
	nfs_client_start_grow(clp);
	nfs_grow_expect(test, clp, 3, 1, "no slot waiter");
	nfs_grow_waiters(s, 1);
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	nfs_grow_expect(test, clp, 3, 1, "draining");
	clear_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	nfs_grow_pending(clnt, 0);
	nfs_grow_expect(test, clp, 3, 1, "no reply outstanding");
	nfs_grow_pending(clnt, 1);
	nfs_grow_expect(test, clp, 2, 2, "slot waiters + pending");
	nfs_grow_v41_done(clp);
}

/*
 * 14c: three connected transports, slot waiters throughout.  One busy and two
 * idle (no reply outstanding): the idle ones are not waiting, no growth.  Two
 * busy and one idle: 2 of 3 wait, it grows, so the idle one is counted in the
 * denominator only.  Without the fix the second step never grows.
 */
static void nfs_grow_v41_idle_xprt_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client_v(test, 0, 3, 4, 1);
	struct nfs4_session *s = nfs_grow_session(clp);
	struct rpc_clnt *clnt = clp->cl_rpcclient;

	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_EQ(test, nfs_grow_nxprts(clnt), 3);
	nfs_grow_set(clnt, 3, 0);
	nfs_grow_waiters(s, 1);
	nfs_grow_pending(clnt, 1);
	nfs_client_start_grow(clp);
	nfs_grow_expect(test, clp, 4, 3, "one busy, two idle");
	nfs_grow_pending(clnt, 2);
	nfs_grow_expect(test, clp, 2, 6, "two busy, one idle");
	nfs_grow_v41_done(clp);
}

/*
 * 14d: a disconnected transport with a reply outstanding is not waiting.  Of
 * two transports, one connected and busy, one disconnected with pending.qlen
 * set: 1 of 2, no growth; connected, 2 of 2, it grows.  Without the fix the
 * second step never grows.
 */
static void nfs_grow_v41_disconnected_pending_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client_v(test, 0, 2, 4, 1);
	struct nfs4_session *s = nfs_grow_session(clp);
	struct rpc_clnt *clnt = clp->cl_rpcclient;

	KUNIT_ASSERT_NOT_NULL(test, s);
	nfs_grow_set(clnt, 1, 0);
	nfs_grow_waiters(s, 1);
	nfs_grow_pending(clnt, 2);
	nfs_client_start_grow(clp);
	nfs_grow_expect(test, clp, 4, 2, "disconnected with pending");
	nfs_grow_set(clnt, 2, 0);
	nfs_grow_expect(test, clp, 2, 4, "connected");
	nfs_grow_v41_done(clp);
}

/*
 * 14e: v3 and v4.0 clients (cl_session NULL) keep the landed rule: a reply
 * outstanding does not count, a task queued to send does.  The v4.1 control
 * in the same state grows, so the case fails without the fix.
 */
static void nfs_grow_no_session_test(struct kunit *test)
{
	struct nfs_client *c[] = {
		nfs_grow_client(test, 0, 1),		/* v3 */
		nfs_grow_client_v(test, 0, 1, 4, 0),	/* v4.0, armed directly */
	};
	struct nfs_client *v41 = nfs_grow_client_v(test, 0, 1, 4, 1);
	struct nfs4_session *s = nfs_grow_session(v41);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, s);
	nfs_grow_waiters(s, 1);
	for (i = 0; i < ARRAY_SIZE(c); i++) {
		KUNIT_EXPECT_NULL(test, c[i]->cl_session);
		nfs_grow_set(c[i]->cl_rpcclient, 1, 0);
		nfs_grow_pending(c[i]->cl_rpcclient, 1);
		nfs_client_start_grow(c[i]);
		nfs_grow_expect(test, c[i], 3, 1, "pending alone");
	}
	nfs_grow_set(v41->cl_rpcclient, 1, 0);
	nfs_grow_pending(v41->cl_rpcclient, 1);
	nfs_client_start_grow(v41);
	nfs_grow_expect(test, v41, 2, 2, "v4.1 control");
	for (i = 0; i < ARRAY_SIZE(c); i++) {
		nfs_grow_set(c[i]->cl_rpcclient, 1, 1);	/* a queued sender */
		nfs_grow_expect(test, c[i], 2, 2, "queued sender");
		nfs_grow_pending(c[i]->cl_rpcclient, 0);
		nfs_grow_set(c[i]->cl_rpcclient, 0, 0);
		nfs_free_client(c[i]);
	}
	nfs_grow_v41_done(v41);
}

/*
 * 14f: after the table drains, counting restarts: a period counted before the
 * drain does not carry over.  Waiters + pending arm the first period, the
 * drain period clears it, and the first period after the drain only arms.
 * Without the fix the first period never arms.
 */
static void nfs_grow_v41_drain_restart_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client_v(test, 0, 1, 4, 1);
	struct nfs4_session *s = nfs_grow_session(clp);
	struct rpc_clnt *clnt = clp->cl_rpcclient;
	struct nfs4_slot_table *tbl;

	KUNIT_ASSERT_NOT_NULL(test, s);
	tbl = &s->fc_slot_table;
	nfs_grow_set(clnt, 1, 0);
	nfs_grow_pending(clnt, 1);
	nfs_grow_waiters(s, 1);
	nfs_client_start_grow(clp);
	nfs_grow_expect(test, clp, 1, 1, "period 1 arms");
	KUNIT_EXPECT_TRUE_MSG(test, clp->cl_grow_ready, "armed");
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	nfs_grow_expect(test, clp, 1, 1, "drain period");
	KUNIT_EXPECT_FALSE_MSG(test, clp->cl_grow_ready, "drain clears");
	clear_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	nfs_grow_expect(test, clp, 1, 1, "first period after drain only arms");
	nfs_grow_expect(test, clp, 1, 2, "second period grows");
	nfs_grow_v41_done(clp);
}
#endif

#if IS_BUILTIN(CONFIG_NFS_V4)
/*
 * 14g: nfs4_free_client() with the grow work pending.  mvops.shutdown_client
 * stands for nfs41_shutdown_client(): it frees the session, as
 * nfs4_destroy_session() does.  The work must be gone by then.  Without the
 * cancel in nfs4_shutdown_client() the work is pending (or running) at that
 * point and the check fails.  The stand-in clears cl_session before kfree(),
 * so a late work would read NULL, not freed memory: the guard is the
 * work_busy() == 0 assertion, not a KASAN report.
 */
static void nfs_grow_test_shutdown(struct nfs_client *clp)
{
	struct kunit *test = kunit_get_current_test();
	struct nfs4_session *s = clp->cl_session;

	KUNIT_EXPECT_EQ_MSG(test, work_busy(&clp->cl_grow_work.work), 0U,
			    "grow work still pending or running at session destroy");
	clp->cl_session = NULL;
	nfs4_shutdown_slot_table(&s->fc_slot_table);
	kfree(s);
	msleep(30);	/* the armed work runs here if nothing cancelled it */
}

static const struct nfs4_minor_version_ops nfs_grow_test_mvops = {
	.shutdown_client = nfs_grow_test_shutdown,
};

static void nfs_grow_free_session_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client_v(test, 0, 1, 4, 1);
	struct nfs4_session *s = nfs_grow_session(clp);

	KUNIT_ASSERT_NOT_NULL(test, s);
	/* What nfs4_alloc_client() sets up and nfs4_shutdown_client() tears down */
	spin_lock_init(&clp->cl_lock);
	INIT_LIST_HEAD(&clp->cl_deviceid_deletes);
	rpc_init_wait_queue(&clp->cl_rpcwaitq, "grow test");
	clp->cl_mvops = &nfs_grow_test_mvops;
	nfs_grow_waiters(s, 1);
	nfs_grow_pending(clp->cl_rpcclient, 1);
	nfs_grow_set(clp->cl_rpcclient, 1, 0);
	clp->cl_grow_ready = true;	/* the next run adds transports */
	nfs_client_start_grow(clp);
	KUNIT_EXPECT_TRUE(test, mod_delayed_work(system_percpu_wq,
						 &clp->cl_grow_work,
						 msecs_to_jiffies(10)));
	/* Restore the stand-in transport state before the free, as the other cases do */
	nfs_grow_pending(clp->cl_rpcclient, 0);
	nfs_grow_set(clp->cl_rpcclient, 0, 0);
	nfs4_free_client(clp);
}
#endif

struct nfs_grow_name {
	const char	*name;
	unsigned int	n;
};

static int nfs_grow_name_one(struct rpc_clnt *clnt, struct rpc_xprt *xprt, void *data)
{
	struct nfs_grow_name *c = data;

	if (xprt->servername && !strcmp(xprt->servername, c->name))
		c->n++;
	return 0;
}

/* Transports whose servername is @name. */
static unsigned int nfs_grow_named(struct rpc_clnt *clnt, const char *name)
{
	struct nfs_grow_name c = { .name = name };

	rpc_clnt_iterate_for_each_xprt(clnt, nfs_grow_name_one, &c);
	return c.n;
}

/* 16: the spread goes to the address holding fewest transports. */
static void nfs_grow_fewest_first_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client(test, 0, 4);
	struct rpc_clnt *clnt = clp->cl_rpcclient;

	nfs_grow_add_at(clnt, 2, NFS_GROW_TEST_PORT);
	KUNIT_ASSERT_EQ(test, nfs_grow_nxprts(clnt), 5);
	nfs_grow_set(clnt, 5, 5);
	clp->cl_grow_ready = true;
	nfs_client_start_grow(clp);
	KUNIT_EXPECT_TRUE(test, nfs_grow_run(clp, 1));
	/* 5 adds: B 1 to 4, then the tie to the primary, then B: 5 and 5 */
	KUNIT_EXPECT_EQ_MSG(test, nfs_grow_at(clnt, 1), 5, "primary holds");
	KUNIT_EXPECT_EQ_MSG(test, nfs_grow_at(clnt, 2), 5, "B holds");
	nfs_grow_set(clnt, 0, 0);
	nfs_free_client(clp);
}

/* 17: v3 shape: cl_addr port 0, a bound and an unbound transport are one primary. */
static void nfs_grow_primary_addr_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client(test, 0, 1);
	struct rpc_clnt *clnt = clp->cl_rpcclient;

	rpc_set_port((struct sockaddr *)&clp->cl_addr, 0);
	nfs_grow_add_at(clnt, 1, 0);
	nfs_grow_add_at(clnt, 2, NFS_GROW_TEST_PORT);
	KUNIT_ASSERT_EQ(test, nfs_grow_nxprts(clnt), 3);
	nfs_grow_set(clnt, 3, 3);
	clp->cl_grow_ready = true;
	nfs_client_start_grow(clp);
	KUNIT_EXPECT_TRUE(test, nfs_grow_run(clp, 1));
	/* Primary 2 (one entry), B 1; 3 adds: B, the tie to the primary, B */
	KUNIT_EXPECT_EQ_MSG(test, nfs_grow_at(clnt, 1), 3, "primary holds");
	KUNIT_EXPECT_EQ_MSG(test, nfs_grow_at(clnt, 2), 3, "B holds");
	/* cl_hostname: the original and the one add to cl_addr */
	KUNIT_EXPECT_EQ_MSG(test, nfs_grow_named(clnt, clp->cl_hostname), 2,
			    "adds to cl_addr use cl_hostname");
	nfs_grow_set(clnt, 0, 0);
	nfs_free_client(clp);
}

/*
 * 5 (grow half): a tally full at NFS_MAX_TRANSPORTS addresses.  The 17th
 * address (127.0.0.17) gets no adds and the tally stays inside its array.
 */
static void nfs_grow_tally_full_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client(test, 0, 1);
	struct rpc_clnt *clnt = clp->cl_rpcclient;
	struct sockaddr_in sin = {
		.sin_family = AF_INET,
		.sin_port = htons(NFS_GROW_TEST_PORT),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK + NFS_MAX_TRANSPORTS + 1),
	};
	unsigned int i;

	for (i = 2; i <= NFS_MAX_TRANSPORTS + 1; i++)
		nfs_grow_add_at(clnt, i, NFS_GROW_TEST_PORT);
	KUNIT_ASSERT_EQ(test, nfs_grow_nxprts(clnt), NFS_MAX_TRANSPORTS + 1);
	nfs_grow_set(clnt, NFS_MAX_TRANSPORTS + 1, NFS_MAX_TRANSPORTS + 1);
	clp->cl_grow_ready = true;
	nfs_client_start_grow(clp);
	KUNIT_EXPECT_TRUE(test, nfs_grow_run(clp, 1));
	/* 17 adds: one each to the 16 tallied addresses, then the tie to the primary */
	KUNIT_EXPECT_EQ(test, nfs_grow_nxprts(clnt), 2 * (NFS_MAX_TRANSPORTS + 1));
	KUNIT_EXPECT_EQ_MSG(test, nfs_grow_at(clnt, 1), 3, "primary");
	for (i = 2; i < NFS_MAX_TRANSPORTS + 1; i++)
		KUNIT_EXPECT_EQ_MSG(test, nfs_grow_at(clnt, i), 2, "tallied address");
	KUNIT_EXPECT_EQ_MSG(test, nfs_grow_at(clnt, NFS_MAX_TRANSPORTS + 1), 1,
			    "the 17th address gets no adds");
	/* a full tally refuses a new address */
	clp->cl_max_connect = NFS_MAX_TRANSPORTS;
	KUNIT_EXPECT_EQ(test, nfs_client_trunk_room(clp, (struct sockaddr *)&sin), -ENOSPC);
	nfs_grow_set(clnt, 0, 0);
	nfs_free_client(clp);
}

#if IS_ENABLED(CONFIG_SUNRPC_BACKCHANNEL)
/*
 * The transport that carries an NFSv4.1+ backchannel (xprt->bc_serv, set by
 * nfs_callback_up() on cl_xprt) is never idle-closed: its idle timer
 * callback, xprt_init_autodisconnect(), returns before it touches the
 * transport.  A transport without a backchannel keeps the idle close.  The
 * test holds XPRT_LOCKED, so the callback never queues xprt_autoclose(); a
 * callback that got past the backchannel test refreshes last_used first,
 * and that is what the two cases read.
 */
static void nfs_bc_xprt_no_idle_close_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client(test, 0, 1);
	struct svc_serv *serv = kunit_kzalloc(test, sizeof(*serv), GFP_KERNEL);
	struct rpc_xprt *xprt;
	unsigned long stale;

	KUNIT_ASSERT_NOT_NULL(test, serv);
	rcu_read_lock();
	xprt = xprt_get(rcu_dereference(clp->cl_rpcclient->cl_xprt));
	rcu_read_unlock();
	KUNIT_ASSERT_NOT_NULL(test, xprt);
	KUNIT_ASSERT_NULL(test, xprt->bc_serv);
	KUNIT_ASSERT_NE(test, xprt->idle_timeout, 0UL);
	KUNIT_ASSERT_TRUE(test, xprt->timer.function != NULL);
	KUNIT_ASSERT_FALSE(test, test_and_set_bit(XPRT_LOCKED, &xprt->state));

	/* backchannel transport: the callback returns at once */
	stale = jiffies - HZ;
	xprt->last_used = stale;
	WRITE_ONCE(xprt->bc_serv, serv);
	xprt->timer.function(&xprt->timer);
	KUNIT_EXPECT_EQ_MSG(test, xprt->last_used, stale,
			    "backchannel transport went on to the idle close");

	/* fore-channel transport: the idle close goes ahead */
	xprt->last_used = stale;
	WRITE_ONCE(xprt->bc_serv, NULL);
	xprt->timer.function(&xprt->timer);
	KUNIT_EXPECT_NE_MSG(test, xprt->last_used, stale,
			    "fore-channel transport skipped the idle close");

	clear_bit_unlock(XPRT_LOCKED, &xprt->state);
	xprt_put(xprt);
	nfs_free_client(clp);
}
#endif

static struct kunit_case nfs_grow_test_cases[] = {
	KUNIT_CASE(nfs_grow_nconnect_one_test),
	KUNIT_CASE(nfs_grow_few_busy_test),
	KUNIT_CASE(nfs_grow_disconnected_test),
	KUNIT_CASE_SLOW(nfs_grow_free_while_adding_test),
	KUNIT_CASE_SLOW(nfs_grow_free_while_adding_v41_test),
	KUNIT_CASE(nfs_grow_tally_full_test),
	KUNIT_CASE(nfs_grow_discover_gate_test),
	KUNIT_CASE(nfs_grow_trunkdiscovery_parse_test),
	KUNIT_CASE(nfs_grow_v41_test),
#if IS_REACHABLE(CONFIG_NFS_V4)
	KUNIT_CASE(nfs_grow_v40_test),
#endif
#if IS_REACHABLE(CONFIG_NFS_V4)
	KUNIT_CASE(nfs_grow_v41_slot_wait_test),
	KUNIT_CASE(nfs_grow_v41_idle_xprt_test),
	KUNIT_CASE(nfs_grow_v41_disconnected_pending_test),
	KUNIT_CASE(nfs_grow_no_session_test),
	KUNIT_CASE(nfs_grow_v41_drain_restart_test),
#endif
#if IS_BUILTIN(CONFIG_NFS_V4)
	KUNIT_CASE(nfs_grow_free_session_test),
#endif
	KUNIT_CASE(nfs_grow_fewest_first_test),
	KUNIT_CASE(nfs_grow_primary_addr_test),
#if IS_ENABLED(CONFIG_SUNRPC_BACKCHANNEL)
	KUNIT_CASE(nfs_bc_xprt_no_idle_close_test),
#endif
	{}
};

static struct kunit_suite nfs_grow_test_suite = {
	.name = "nfs-client-grow",
	.test_cases = nfs_grow_test_cases,
};

#if IS_REACHABLE(CONFIG_NFS_V4)
/*
 * The NFSv4.1 session slot table: which SEQUENCE replies may skip
 * slot_tbl_lock, and how a waiting request is parked on a stripe and handed a
 * slot.  Tasks are synthetic synchronous rpc_tasks, so a wake only flips
 * runstate bits and nothing runs.
 */
struct slot_test_task {
	struct rpc_task task;
	struct nfs4_sequence_args args;
	struct nfs4_sequence_res res;
};

/* Table sizes: not a power of two, a full word, and more than one word. */
static const unsigned int slot_test_sizes[] = {
	5, BITS_PER_LONG, BITS_PER_LONG + 37,
};
#define SLOT_TEST_SMALL		4U	/* default table: limit SLOT_TEST_SMALL - 1 */
#define SLOT_TEST_LOCKDEP_ITERS	1000	/* K17: repetitions of each event */
#define SLOT_TEST_WAIT		(10 * HZ)	/* bound on every wait for another thread */
#define SLOT_TEST_K4A_HOLD	(HZ / 10)	/* K4a: how long the drain must stay blocked */
#define SLOT_TEST_K4B_THREADS	4U		/* K4b: claiming kthreads */
#define SLOT_TEST_K4B_CLAIMS	2000U		/* K4b: claim+put pairs per kthread */

static struct slot_test_task *slot_test_task(struct kunit *test, pid_t owner,
					     bool privileged)
{
	struct slot_test_task *st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, st);
	st->task.tk_owner = owner;
	st->task.tk_priority = RPC_PRIORITY_NORMAL - RPC_PRIORITY_LOW;
	st->task.tk_msg.rpc_argp = &st->args;
	st->task.tk_msg.rpc_resp = &st->res;
	st->args.sa_privileged = privileged;
	set_bit(RPC_TASK_ACTIVE, &st->task.tk_runstate);
	return st;
}

/* Park @st as a request that found no slot; the table must be full or draining. */
static void slot_test_park(struct kunit *test, struct nfs4_slot_table *tbl,
			   struct slot_test_task *st)
{
	KUNIT_ASSERT_TRUE(test, nfs4_slot_sleep(tbl, &st->task, &st->args, &(bool){ true }));
	KUNIT_ASSERT_TRUE(test, RPC_IS_QUEUED(&st->task));
}

static struct nfs4_slot_table *slot_test_table(struct kunit *test,
					       unsigned int slots)
{
	struct nfs4_slot_table *tbl = kunit_kzalloc(test, sizeof(*tbl), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, tbl);
	KUNIT_ASSERT_EQ(test, nfs4_setup_slot_table(tbl, slots, "slot-test"), 0);
	return tbl;
}

/* A table of a session whose client is inert: no state manager is ever started. */
static struct nfs4_session *slot_test_session(struct kunit *test,
					      unsigned int slots)
{
	struct nfs4_session *ses = kunit_kzalloc(test, sizeof(*ses), GFP_KERNEL);
	struct nfs_client *clp = kunit_kzalloc(test, sizeof(*clp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ses);
	KUNIT_ASSERT_NOT_NULL(test, clp);
	clp->cl_cons_state = -1;	/* nfs4_schedule_state_manager() returns at once */
	ses->clp = clp;
	ses->fc_attrs.max_reqs = slots;
	KUNIT_ASSERT_EQ(test, nfs4_setup_slot_table(&ses->fc_slot_table, slots,
						    "slot-test"), 0);
	ses->fc_slot_table.session = ses;
	return ses;
}

/*
 * A put without the serve's waiters read (the old nfs4_slot_kunit_free): clear
 * the bit, drop this CPU's inuse and the home stripe's drift. The drift is not
 * flushed here (advisory), so tb_count is untouched.
 */
static bool slot_test_pk_live;	/* mirrors nfs4_slot_pk_key: set by slot_pk_key_on */

static void slot_test_free(struct nfs4_slot_table *tbl, u32 id)
{
	struct nfs4_slot *slot = &tbl->chunk[id / BITS_PER_LONG][id % BITS_PER_LONG];
	u8 home = READ_ONCE(slot->home);

	preempt_disable();
	WARN_ON_ONCE(!test_and_clear_bit(id, tbl->used_slots));
	smp_mb__after_atomic();
	this_cpu_dec(tbl->pc->inuse);
	if (home < tbl->nws)
		atomic_dec(&tbl->ws[home].tb_drift);
	if (READ_ONCE(slot_test_pk_live))	/* the put's pk dec (nfs4_slot_pk_put) */
		atomic_dec(&tbl->pk.inuse);
	preempt_enable();
}

static void slot_test_put_table(struct nfs4_slot_table *tbl)
{
	nfs4_slot_tbl_wake_all(tbl);
	nfs4_shutdown_slot_table(tbl);
}

/*
 * Test exit for a case that sets nfs4_slot_kunit_hook and runs one worker: runs even after
 * an aborting assert. It clears the hook, opens the gate the worker may be parked on, and
 * joins the worker before the table is put, so no worker outlives the table.
 */
struct slot_test_exit {
	struct nfs4_slot_table *tbl;
	struct completion *gate;
	struct task_struct *worker;
};

static void slot_test_unhook_put(void *data)
{
	struct slot_test_exit *ex = data;

	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	if (ex->worker) {
		complete_all(ex->gate);
		kthread_stop(ex->worker);
		put_task_struct(ex->worker);
	}
	slot_test_put_table(ex->tbl);
}

static struct slot_test_exit *slot_test_put_on_exit(struct kunit *test, struct nfs4_slot_table *tbl,
						    struct completion *gate)
{
	struct slot_test_exit *ex = kunit_kzalloc(test, sizeof(*ex), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ex);
	ex->tbl = tbl;
	ex->gate = gate;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, slot_test_unhook_put, ex), 0);
	return ex;
}

/* Start the case's one worker; the exit action joins it. */
static void slot_test_start_worker(struct kunit *test, struct slot_test_exit *ex,
				   int (*fn)(void *), const char *name)
{
	struct task_struct *t = kthread_create(fn, ex->tbl, "%s", name);

	KUNIT_ASSERT_FALSE(test, IS_ERR(t));
	get_task_struct(t);
	ex->worker = t;
	wake_up_process(t);
}

static struct nfs4_slot *slot_test_claim(struct kunit *test,
					 struct nfs4_slot_table *tbl)
{
	struct nfs4_slot *slot = nfs4_slot_claim(tbl, true);	/* FULL: any free id <= bound */

	KUNIT_ASSERT_NOT_NULL(test, slot);
	return slot;
}

static void slot_test_reply(struct nfs4_slot_table *tbl, struct nfs4_slot *slot,
			    u32 target, u32 highest)
{
	struct nfs4_sequence_res res = {
		.sr_target_highest_slotid = target,
		.sr_highest_slotid = highest,
	};

	nfs41_update_target_slotid(tbl, slot, &res);
}

/*
 * Move the limit to @n: the target at once (a lower is made, then a raise
 * needs the server limit too), then a reply on the current generation.
 *
 * The reply's slot is a stand-in the caller owns, not in the table:
 * nfs41_update_target_slotid() reads only slot->generation, and a table slot
 * that is not claimed here may be claimed (and its generation written) by a
 * concurrent claimer.
 */
static void slot_test_set_limit(struct nfs4_slot_table *tbl, u32 n)
{
	struct nfs4_slot reply_slot = {};

	nfs41_set_target_slotid(tbl, n);
	reply_slot.generation = READ_ONCE(tbl->generation);
	slot_test_reply(tbl, &reply_slot, n, n);
}

/* The encoder's sa_highest_slotid: the last set bit (the sender's own is set). */
static void slot_test_check_encoder(struct kunit *test, struct nfs4_slot_table *tbl,
				    u32 slot_nr, u32 highest_limit)
{
	u32 enc = nfs4_slot_last_used(tbl);

	KUNIT_EXPECT_GE(test, enc, slot_nr);
	KUNIT_EXPECT_LE(test, enc, highest_limit);
}

/* A task that ends without sending: the path a signalled or abandoned request takes. */
static void slot_test_exit(struct slot_test_task *st)
{
	nfs41_sequence_done(&st->task, &st->res);
}

/*
 * The predicate's clauses, one case each.  Each case reaches a state where
 * every other clause says "no change", so only the clause under test can
 * send the reply to the locked path.
 */
static void slot_noop_reply_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_SMALL);
	struct slot_test_task *st = slot_test_task(test, 1, false);
	u32 i;

	/* A full table and a waiter: a locked reply path would change nothing visible. */
	for (i = 0; i < SLOT_TEST_SMALL; i++)
		slot_test_claim(test, tbl);
	slot_test_park(test, tbl, st);
	/* Slot 0 is held by the claims above; single-threaded case. */
	slot_test_reply(tbl, &tbl->chunk[0][0], SLOT_TEST_SMALL - 1,
			SLOT_TEST_SMALL - 1);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&st->task));
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, SLOT_TEST_SMALL - 1);
	slot_test_put_table(tbl);
}

static void slot_target_clause_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 8);
	struct nfs4_slot *slot = slot_test_claim(test, tbl);

	/* target 8 > highest 7: max_slotid stays min(8, 7) == 7. */
	slot_test_reply(tbl, slot, 8, 7);
	KUNIT_EXPECT_EQ(test, tbl->target_highest_slotid, 8U);
	KUNIT_EXPECT_EQ(test, tbl->d_target_highest_slotid, 1);
	slot_test_put_table(tbl);
}

static void slot_d_clause_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 8);
	struct nfs4_slot *slot = slot_test_claim(test, tbl);

	slot_test_reply(tbl, slot, 5, 7);	/* d -2, d2 -2 */
	slot_test_reply(tbl, slot, 3, 7);	/* same step: d -2, d2 0 */
	KUNIT_ASSERT_EQ(test, tbl->d_target_highest_slotid, -2);
	KUNIT_ASSERT_EQ(test, tbl->d2_target_highest_slotid, 0);
	KUNIT_ASSERT_EQ(test, tbl->max_slotid, 3U);

	slot_test_reply(tbl, slot, 3, 7);
	KUNIT_EXPECT_EQ(test, tbl->d_target_highest_slotid, 0);
	KUNIT_EXPECT_EQ(test, tbl->d2_target_highest_slotid, 1);
	slot_test_put_table(tbl);
}

/* Also the d2 clause: step 4 has d == 0, d2 != 0 and all else unchanged. */
static void slot_outlier_then_repeats_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 8);
	struct nfs4_slot *slot = slot_test_claim(test, tbl);

	/* Accepted drop from 7 to 5: d = -2, d2 = -2. */
	slot_test_reply(tbl, slot, 5, 7);
	KUNIT_EXPECT_EQ(test, tbl->target_highest_slotid, 5U);
	KUNIT_EXPECT_EQ(test, tbl->d_target_highest_slotid, -2);
	KUNIT_EXPECT_EQ(test, tbl->d2_target_highest_slotid, -2);

	/* Opposite sign on both derivatives: an outlier, target stays. */
	slot_test_reply(tbl, slot, 6, 7);
	KUNIT_EXPECT_EQ(test, tbl->target_highest_slotid, 5U);
	KUNIT_EXPECT_EQ(test, tbl->d_target_highest_slotid, 1);
	KUNIT_EXPECT_EQ(test, tbl->d2_target_highest_slotid, 2);

	/* Target unchanged, but d != 0: must not skip. */
	slot_test_reply(tbl, slot, 5, 7);
	KUNIT_EXPECT_EQ(test, tbl->d_target_highest_slotid, 0);
	KUNIT_EXPECT_EQ(test, tbl->d2_target_highest_slotid, -1);

	/* d == 0 but d2 != 0: must not skip either. */
	slot_test_reply(tbl, slot, 5, 7);
	KUNIT_EXPECT_EQ(test, tbl->d_target_highest_slotid, 0);
	KUNIT_EXPECT_EQ(test, tbl->d2_target_highest_slotid, 0);
	slot_test_put_table(tbl);
}

static void slot_server_clause_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 4);
	struct nfs4_slot *slot = slot_test_claim(test, tbl);

	/* Settle at target 1, server 3, max_slotid 1, d == d2 == 0. */
	slot_test_reply(tbl, slot, 1, 3);
	slot_test_reply(tbl, slot, 1, 3);
	slot_test_reply(tbl, slot, 1, 3);
	KUNIT_ASSERT_EQ(test, tbl->d_target_highest_slotid, 0);
	KUNIT_ASSERT_EQ(test, tbl->d2_target_highest_slotid, 0);
	KUNIT_ASSERT_EQ(test, tbl->max_slotid, 1U);
	KUNIT_ASSERT_EQ(test, tbl->server_highest_slotid, 3U);

	/* highest 2 keeps max_slotid at min(1, 2): only the server differs. */
	slot->generation = tbl->generation;
	slot_test_reply(tbl, slot, 1, 2);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid, 2U);
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, 1U);
	slot_test_put_table(tbl);
}

/*
 * No sequence of replies reaches d == d2 == 0 with max_slotid out of step
 * (see slot_low_outlier_repairs_max_test), so this case writes the field
 * directly to exercise the clause.
 */
static void slot_max_clause_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 4);
	struct nfs4_slot *slot = slot_test_claim(test, tbl);

	tbl->max_slotid = 1;
	slot_test_reply(tbl, slot, 3, 3);
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, 3U);
	slot_test_put_table(tbl);
}

/*
 * A rejected outlier below the target pulls max_slotid down to the raw reply
 * value.  It leaves d and d2 non-zero, so the next steady reply locks and
 * repairs it.  Guards a contract: no single clause removal fails this case,
 * since either of the d and d2 clauses alone still sends that reply to the
 * lock.
 */
static void slot_low_outlier_repairs_max_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 8);
	struct nfs4_slot *slot = slot_test_claim(test, tbl);

	slot_test_reply(tbl, slot, 5, 7);	/* target 5 */
	slot_test_reply(tbl, slot, 5, 7);
	slot_test_reply(tbl, slot, 5, 7);	/* d == d2 == 0 */
	slot_test_reply(tbl, slot, 7, 7);	/* target 7, d 1, d2 1 */
	KUNIT_ASSERT_EQ(test, tbl->target_highest_slotid, 7U);
	KUNIT_ASSERT_EQ(test, tbl->max_slotid, 7U);

	slot_test_reply(tbl, slot, 3, 7);	/* outlier: d -3, d2 -3 */
	KUNIT_ASSERT_EQ(test, tbl->target_highest_slotid, 7U);
	KUNIT_ASSERT_EQ(test, tbl->max_slotid, 3U);
	KUNIT_ASSERT_NE(test, tbl->d_target_highest_slotid, 0);
	KUNIT_ASSERT_NE(test, tbl->d2_target_highest_slotid, 0);

	slot_test_reply(tbl, slot, 7, 7);
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, 7U);
	slot_test_put_table(tbl);
}

/* Guards a contract: growth takes the locked path whatever the predicate says. */
static void slot_grow_under_use_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_SMALL);
	struct slot_test_task *st = slot_test_task(test, 1, false);
	struct nfs4_slot *slot = slot_test_claim(test, tbl);
	u32 i;

	for (i = 1; i < SLOT_TEST_SMALL; i++)
		slot_test_claim(test, tbl);
	slot_test_park(test, tbl, st);

	/* The target moves; this slot's generation is now stale. */
	slot_test_reply(tbl, slot, 7, 7);
	KUNIT_EXPECT_EQ(test, tbl->target_highest_slotid, 7U);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid, SLOT_TEST_SMALL - 1);
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, SLOT_TEST_SMALL - 1);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&st->task));

	/* A reply on a current slot raises the limit and serves the waiter. */
	slot->generation = tbl->generation;
	slot_test_reply(tbl, slot, 7, 7);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid, 7U);
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, 7U);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&st->task));
	KUNIT_ASSERT_NOT_NULL(test, st->res.sr_slot);
	KUNIT_EXPECT_EQ(test, st->res.sr_slot->slot_nr, SLOT_TEST_SMALL);
	slot_test_put_table(tbl);
}

/* Guards a contract: a shrink differs in both server and max_slotid. */
static void slot_shrink_under_use_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_SMALL);
	struct nfs4_slot *slot[SLOT_TEST_SMALL];
	u32 i;

	for (i = 0; i < SLOT_TEST_SMALL; i++)
		slot[i] = slot_test_claim(test, tbl);

	/* Slots above the new limit are in use, so the limit must wait. */
	slot_test_reply(tbl, slot[0], 3, 1);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid, 3U);
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, 1U);	/* the lowered limit holds, retire aborted */

	nfs4_slot_put(tbl, 3);
	nfs4_slot_put(tbl, 2);
	slot_test_reply(tbl, slot[0], 3, 1);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid, 1U);
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, 1U);
	slot_test_put_table(tbl);
}

/* K1: lowest-free order. */
static void slot_k01_lowest_free_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl;
	u32 n, i, lo, hi;
	size_t s;

	for (s = 0; s < ARRAY_SIZE(slot_test_sizes); s++) {
		n = slot_test_sizes[s];
		tbl = slot_test_table(test, n);
		for (i = 0; i < n; i++)
			KUNIT_ASSERT_EQ(test, slot_test_claim(test, tbl)->slot_nr, i);
		KUNIT_ASSERT_NULL(test, nfs4_slot_claim(tbl, false));

		/* tl7: freed slots come back from the free lists, in no set order. */
		hi = n / 2;
		lo = n / 4;
		nfs4_slot_put(tbl, hi);
		nfs4_slot_put(tbl, lo);
		i = slot_test_claim(test, tbl)->slot_nr;
		KUNIT_EXPECT_TRUE(test, i == lo || i == hi);
		KUNIT_EXPECT_EQ(test, slot_test_claim(test, tbl)->slot_nr, i == lo ? hi : lo);
		KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
		slot_test_put_table(tbl);
	}

	/* Across a lower and a raise. */
	tbl = slot_test_table(test, 8);
	for (i = 0; i < 8; i++)
		slot_test_claim(test, tbl);
	slot_test_set_limit(tbl, 3);		/* 4..7 held: the retire aborts, the limit holds */
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, 3U);
	for (i = 0; i < 8; i++)
		nfs4_slot_put(tbl, i);
	/* tl7: ids 0..3 come back in any order; 4..7 are parked until the raise re-lists them. */
	for (i = 0, lo = 0; i < 4; i++)
		lo |= BIT(slot_test_claim(test, tbl)->slot_nr);
	KUNIT_EXPECT_EQ(test, lo, 0xfU);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
	slot_test_set_limit(tbl, 11);
	for (i = 4, lo = 0; i < 12; i++)
		lo |= BIT(slot_test_claim(test, tbl)->slot_nr);
	KUNIT_EXPECT_EQ(test, lo, 0xff0U);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
	slot_test_put_table(tbl);
}

/* K3 (single-thread form): the encoder value stays within [slot, highest limit ever set]. */
static void slot_k03_highest_slotid_bounds_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_SMALL);
	struct slot_test_task *st = slot_test_task(test, 1, false);
	u32 hi = SLOT_TEST_SMALL - 1;
	u32 i;

	/* Serve claims: the waiter's slot is set before it runs. */
	for (i = 0; i < SLOT_TEST_SMALL; i++)
		slot_test_claim(test, tbl);
	slot_test_check_encoder(test, tbl, hi, hi);
	slot_test_park(test, tbl, st);
	nfs4_slot_put(tbl, 2);
	KUNIT_ASSERT_NOT_NULL(test, st->res.sr_slot);
	KUNIT_EXPECT_EQ(test, st->res.sr_slot->slot_nr, 2U);
	slot_test_check_encoder(test, tbl, 2, hi);

	/* Retire: slots above the lowered limit stay held (abort); nothing sets a bit. */
	slot_test_set_limit(tbl, 1);
	slot_test_check_encoder(test, tbl, 2, hi);
	nfs4_slot_put(tbl, 3);
	slot_test_check_encoder(test, tbl, 2, hi);
	nfs4_slot_put(tbl, 2);
	slot_test_set_limit(tbl, 1);		/* retire completes: no bit above the limit */
	slot_test_check_encoder(test, tbl, 1, 1);

	/* Stale claim: a claim made under the lowering period is under the lock and in range. */
	nfs4_slot_put(tbl, 0);
	spin_lock(&tbl->slot_tbl_lock);
	nfs4_slot_lower_begin(tbl);
	spin_unlock(&tbl->slot_tbl_lock);
	KUNIT_EXPECT_EQ(test, slot_test_claim(test, tbl)->slot_nr, 0U);
	slot_test_check_encoder(test, tbl, 1, 1);
	spin_lock(&tbl->slot_tbl_lock);
	nfs4_slot_lower_end(tbl);
	spin_unlock(&tbl->slot_tbl_lock);

	/* A raise lifts the bound. */
	slot_test_set_limit(tbl, 5);
	hi = 5;
	for (i = 0; i < 4; i++)
		slot_test_claim(test, tbl);	/* 2..5 */
	slot_test_check_encoder(test, tbl, 5, hi);
	slot_test_put_table(tbl);
}

/* K4c: no bit above the limit after a drain and a reset to a smaller table. */
static void slot_k04c_no_bit_after_reset_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, 8);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	unsigned long got = 0;
	u32 i;

	for (i = 0; i < 8; i++)
		slot_test_claim(test, tbl);
	for (i = 0; i < 8; i++)
		nfs4_slot_put(tbl, i);
	KUNIT_ASSERT_EQ(test, nfs4_slot_tbl_drain(tbl, true), 0);
	ses->fc_attrs.max_reqs = SLOT_TEST_SMALL;
	KUNIT_ASSERT_EQ(test, nfs4_setup_session_slot_tables(ses), 0);
	nfs4_slot_tbl_end_drain(tbl);

	KUNIT_EXPECT_EQ(test, tbl->max_slotid, SLOT_TEST_SMALL - 1);
	for (i = 0; i < SLOT_TEST_SMALL; i++)		/* tl7 M1: the kept stacks, any order */
		got |= BIT(slot_test_claim(test, tbl)->slot_nr);
	KUNIT_EXPECT_EQ(test, got, BIT(SLOT_TEST_SMALL) - 1);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
	KUNIT_EXPECT_EQ(test, find_next_bit(tbl->used_slots, NFS4_MAX_SLOT_TABLE,
					    SLOT_TEST_SMALL),
			(unsigned long)NFS4_MAX_SLOT_TABLE);
	slot_test_put_table(tbl);
}

struct slot_ask_knob {
	unsigned short v;
};

static void slot_ask_restore(void *data)
{
	WRITE_ONCE(max_session_slots, ((struct slot_ask_knob *)data)->v);
}

/* Set max_session_slots (0644) for this case; the case's end restores it. */
static void slot_ask_set(struct kunit *test, unsigned short v)
{
	struct slot_ask_knob *k = kunit_kzalloc(test, sizeof(*k), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, k);
	k->v = READ_ONCE(max_session_slots);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, slot_ask_restore, k), 0);
	WRITE_ONCE(max_session_slots, v);
}

/* A drained reset of the session's tables: CREATE_SESSION's reply, max_reqs granted. */
static void slot_ask_create_session(struct kunit *test, struct nfs4_session *ses)
{
	KUNIT_ASSERT_EQ(test, nfs4_slot_tbl_drain(&ses->fc_slot_table, true), 0);
	KUNIT_ASSERT_EQ(test, nfs4_setup_session_slot_tables(ses), 0);
	nfs4_slot_tbl_end_drain(&ses->fc_slot_table);
}

/*
 * The ask bounds the fore channel, however far the server grows: nfsd grows a
 * session's table by a fifth each time the client uses its top slot. With
 * max_session_slots 128, a 1024-slot grant and a reply raising the target and
 * highest slotid to 1023 leave max_slotid, and the claim bound, at 127: 128
 * claims take 0..127 and the next finds nothing. The ask is read live: 512
 * raises the limit to 511 at the next reply, 100 lowers it to 99, and 1 to 0
 * (one slot: no floor above the ask). The back channel has no ask. The
 * target-path sites, each alone: slot_ask_target_cap.
 * Mutation: drop the ask from the reset (nfs4_reset_slot_table) -> max_slotid
 * 1023 after CREATE_SESSION -> red.
 */
static void slot_ask_caps_grant_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, 1024);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	unsigned long got[2] = {};
	u32 i;

	slot_ask_set(test, 128);
	slot_ask_create_session(test, ses);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), 127U);
	slot_test_set_limit(tbl, 1023);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->server_highest_slotid), 1023U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), 127U);
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), 127U);
	for (i = 0; i < 128; i++) {
		u32 nr = slot_test_claim(test, tbl)->slot_nr;

		KUNIT_ASSERT_LT(test, nr, 128U);
		__set_bit(nr, got);
	}
	KUNIT_EXPECT_TRUE(test, bitmap_full(got, 128));
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
	for (i = 0; i < 128; i++)
		nfs4_slot_put(tbl, i);

	slot_ask_set(test, 512);
	slot_test_set_limit(tbl, 1023);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), 511U);
	slot_ask_set(test, 100);
	slot_test_set_limit(tbl, 1023);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), 99U);
	slot_ask_set(test, 1);
	slot_test_set_limit(tbl, 1023);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), 0U);
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), 0U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ses->bc_slot_table.ask_live));
	slot_test_put_table(tbl);
}

/*
 * Each target-path site applies the ask by itself. max_session_slots 128, a
 * 1024-slot grant (target and highest slotid 1023): (a) replies alone (no
 * CB_RECALL_SLOT), the target kept at 1023, lower the highest slotid to 100
 * (max_slotid 100) and raise it back to 1023: max_slotid stops at 127
 * (nfs41_update_target_slotid); (b) then CB_RECALL_SLOT alone to 1023, the
 * server limit already 1023, leaves it at 127 (nfs41_set_target_slotid).
 * Mutation: drop the ask from either site's nfs41_set_max_slotid_locked bound
 * -> that step raises max_slotid to 1023 -> red.
 */
static void slot_ask_target_cap_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, 1024);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	struct nfs4_slot reply_slot = {};

	slot_ask_set(test, 128);
	slot_ask_create_session(test, ses);
	KUNIT_ASSERT_EQ(test, READ_ONCE(tbl->max_slotid), 127U);
	reply_slot.generation = READ_ONCE(tbl->generation);
	slot_test_reply(tbl, &reply_slot, 1023, 100);
	KUNIT_ASSERT_EQ(test, READ_ONCE(tbl->max_slotid), 100U);
	reply_slot.generation = READ_ONCE(tbl->generation);
	slot_test_reply(tbl, &reply_slot, 1023, 1023);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->server_highest_slotid), 1023U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), 127U);
	nfs41_set_target_slotid(tbl, 1023);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->target_highest_slotid), 1023U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), 127U);
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), 127U);
	slot_test_put_table(tbl);
}

/*
 * The default ask: max_session_slots NFS4_DEF_SLOT_TABLE_SIZE (16384). A
 * 32768-slot grant, then a reply at the ceiling NFS4_SLOT_TOP_FIXED, leave
 * max_slotid and the bound at 16383; top (the ceiling at init) is above it.
 */
static void slot_ask_default_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, 32768);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;

	slot_ask_set(test, NFS4_DEF_SLOT_TABLE_SIZE);
	slot_ask_create_session(test, ses);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), NFS4_DEF_SLOT_TABLE_SIZE - 1);
	slot_test_set_limit(tbl, NFS4_SLOT_TOP_FIXED);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), NFS4_DEF_SLOT_TABLE_SIZE - 1);
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), NFS4_DEF_SLOT_TABLE_SIZE - 1);
	slot_test_put_table(tbl);
}

struct slot_test_drainer {
	struct nfs4_slot_table *tbl;
	bool quiesce;
	struct completion done;
};

static int slot_test_drain_thread(void *data)
{
	struct slot_test_drainer *d = data;

	nfs4_slot_tbl_drain(d->tbl, d->quiesce);
	complete(&d->done);
	return 0;
}

/* Start a drain in a kthread and wait until it sleeps on slot_waitq. */
static void slot_test_start_drain(struct kunit *test, struct slot_test_drainer *d,
				  struct nfs4_slot_table *tbl, bool quiesce)
{
	unsigned long end = jiffies + SLOT_TEST_WAIT;

	d->tbl = tbl;
	d->quiesce = quiesce;
	init_completion(&d->done);
	KUNIT_ASSERT_FALSE(test, IS_ERR(kthread_run(slot_test_drain_thread, d,
						    "slot-test-drain")));
	while (!waitqueue_active(&tbl->slot_waitq)) {
		KUNIT_ASSERT_TRUE(test, time_before(jiffies, end));
		msleep(1);
	}
}

static void slot_test_finish_drain(struct kunit *test, struct slot_test_drainer *d)
{
	KUNIT_EXPECT_GT(test, wait_for_completion_timeout(&d->done, SLOT_TEST_WAIT), 0UL);
	nfs4_slot_tbl_end_drain(d->tbl);
}

/* K5: a drain sleeping on a held slot is woken by the last clear, however it is made. */
static void slot_k05_sleeping_drain_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, SLOT_TEST_SMALL);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	struct slot_test_drainer d;
	struct slot_test_task *st = slot_test_task(test, 1, false);
	struct slot_test_task *priv = slot_test_task(test, 2, true);
	struct nfs4_slot *slot;

	/* A normal put. */
	slot = slot_test_claim(test, tbl);
	slot_test_start_drain(test, &d, tbl, true);
	nfs4_slot_put(tbl, slot->slot_nr);
	slot_test_finish_drain(test, &d);

	/* A release through the sequence path (the slot goes back through nfs41_release_slot). */
	st->res.sr_slot = slot_test_claim(test, tbl);
	slot_test_start_drain(test, &d, tbl, true);
	slot_test_exit(st);
	slot_test_finish_drain(test, &d);

	/* A privileged release: the claim is made under DRAINING, by the lock. */
	slot = slot_test_claim(test, tbl);
	slot_test_start_drain(test, &d, tbl, true);
	priv->res.sr_slot = nfs4_slot_claim_locked(tbl);
	KUNIT_ASSERT_NOT_NULL(test, priv->res.sr_slot);
	nfs4_slot_put(tbl, slot->slot_nr);
	KUNIT_EXPECT_EQ(test, wait_for_completion_timeout(&d.done, 1), 0UL);	/* still held */
	slot_test_exit(priv);
	slot_test_finish_drain(test, &d);

	/* A back-channel release: that drain does not wait out lock-free claimers. */
	spin_lock(&tbl->slot_tbl_lock);
	slot = nfs4_slot_claim_id_locked(tbl, 1);
	spin_unlock(&tbl->slot_tbl_lock);
	KUNIT_ASSERT_NOT_NULL(test, slot);
	slot_test_start_drain(test, &d, tbl, false);
	nfs4_slot_put(tbl, slot->slot_nr);
	slot_test_finish_drain(test, &d);
	slot_test_put_table(tbl);
}

/* K6: no hand-off above a lowered limit; the waiter is served by a lower slot. */
static void slot_k06_no_handoff_above_limit_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_SMALL);
	struct slot_test_task *st = slot_test_task(test, 1, false);
	u32 i;

	for (i = 0; i < SLOT_TEST_SMALL; i++)
		slot_test_claim(test, tbl);
	slot_test_park(test, tbl, st);
	nfs41_set_target_slotid(tbl, 1);

	nfs4_slot_put(tbl, 3);			/* above the limit: put, not handed off */
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&st->task));
	KUNIT_EXPECT_NULL(test, st->res.sr_slot);
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, 3));

	nfs4_slot_put(tbl, 0);
	KUNIT_ASSERT_NOT_NULL(test, st->res.sr_slot);
	KUNIT_EXPECT_EQ(test, st->res.sr_slot->slot_nr, 0U);
	slot_test_put_table(tbl);
}

/* K7: retire restarts the sequence ids above the limit; an abort holds the limit. */
static void slot_k07_retire_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 8);
	u32 high = BITS_PER_LONG + 6, i, seq_init;

	/* The value a grown slot gets is the retire value. */
	slot_test_set_limit(tbl, high);
	seq_init = tbl->chunk[1][6].seq_nr;
	for (i = 0; i <= high; i++)
		tbl->chunk[i / BITS_PER_LONG][i % BITS_PER_LONG].seq_nr = seq_init + 5 + i;

	/* Nothing above H = 3 held: the ids above it restart. */
	slot_test_set_limit(tbl, 3);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid, 3U);
	for (i = 0; i <= high; i++)
		KUNIT_EXPECT_EQ(test,
			tbl->chunk[i / BITS_PER_LONG][i % BITS_PER_LONG].seq_nr,
			i > 3 ? seq_init : seq_init + 5 + i);
	slot_test_set_limit(tbl, high);
	KUNIT_EXPECT_EQ(test, tbl->chunk[0][5].seq_nr, seq_init);

	/* A slot above H held: the retire aborts, the limit stays <= H. */
	for (i = 0; i <= 6; i++)
		slot_test_claim(test, tbl);
	for (i = 0; i <= 6; i++)
		tbl->chunk[0][i].seq_nr = seq_init + 5 + i;
	slot_test_set_limit(tbl, 3);
	KUNIT_EXPECT_LE(test, tbl->max_slotid, 3U);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid, high);
	KUNIT_EXPECT_EQ(test, tbl->chunk[0][5].seq_nr, seq_init + 10);

	/* A later reply carrying H completes it once the held slots are put. */
	for (i = 4; i <= 6; i++)
		nfs4_slot_put(tbl, i);
	/* The reply must carry the current generation: the stand-in does. */
	slot_test_set_limit(tbl, 3);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid, 3U);
	KUNIT_EXPECT_EQ(test, tbl->chunk[0][5].seq_nr, seq_init);
	slot_test_put_table(tbl);
}

/* K8: CB_RECALL_SLOT notify: the release that empties the table above the target notifies. */
static void slot_k08_recall_notify_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, SLOT_TEST_SMALL);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	struct slot_test_task *st[SLOT_TEST_SMALL];
	unsigned long *state = &ses->clp->cl_state;
	u32 i, round;

	for (round = 0; round < 2; round++) {
		memset(st, 0, sizeof(st));
		for (i = 0; i < SLOT_TEST_SMALL; i++) {	/* tl7: ids in any order, st[] by id */
			struct slot_test_task *t = slot_test_task(test, 1, false);

			t->res.sr_slot = slot_test_claim(test, tbl);
			KUNIT_ASSERT_LT(test, t->res.sr_slot->slot_nr, (u32)SLOT_TEST_SMALL);
			KUNIT_ASSERT_NULL(test, st[t->res.sr_slot->slot_nr]);	/* distinct */
			st[t->res.sr_slot->slot_nr] = t;
		}
		nfs41_set_target_slotid(tbl, 1);
		clear_bit(NFS4CLNT_CHECK_LEASE, state);
		/* round 0: the last release is slot 3 (above the target); round 1: slot 0 */
		for (i = 0; i < SLOT_TEST_SMALL - 1; i++) {
			u32 id = round ? SLOT_TEST_SMALL - 1 - i : i;

			slot_test_exit(st[id]);
			KUNIT_EXPECT_FALSE(test, test_bit(NFS4CLNT_CHECK_LEASE, state));
		}
		slot_test_exit(st[round ? 0 : SLOT_TEST_SMALL - 1]);
		KUNIT_EXPECT_EQ(test, test_bit(NFS4CLNT_CHECK_LEASE, state), !round);
		nfs41_set_target_slotid(tbl, SLOT_TEST_SMALL - 1);
		slot_test_set_limit(tbl, SLOT_TEST_SMALL - 1);
	}
	slot_test_put_table(tbl);
}

/* K9: a privileged claim and serve succeed while DRAINING; the others park on the drain queue. */
static void slot_k09_privileged_during_drain_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 3);
	struct slot_test_task *normal = slot_test_task(test, 1, false);
	struct slot_test_task *priv = slot_test_task(test, 2, true);
	struct nfs4_slot *p1, *p2;

	slot_test_claim(test, tbl);			/* slot 0 */
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
	p1 = nfs4_slot_claim_locked(tbl);
	p2 = nfs4_slot_claim_locked(tbl);
	KUNIT_ASSERT_NOT_NULL(test, p1);
	KUNIT_ASSERT_NOT_NULL(test, p2);
	KUNIT_EXPECT_EQ(test, p1->slot_nr, 1U);
	KUNIT_EXPECT_EQ(test, p2->slot_nr, 2U);

	slot_test_park(test, tbl, normal);
	KUNIT_EXPECT_EQ(test, tbl->drain_ws.q.qlen, 1U);
	slot_test_park(test, tbl, priv);

	nfs4_slot_put(tbl, 0);				/* the privileged waiter is served */
	KUNIT_ASSERT_NOT_NULL(test, priv->res.sr_slot);
	KUNIT_EXPECT_EQ(test, priv->res.sr_slot->slot_nr, 0U);
	nfs4_slot_put(tbl, 1);				/* the non-privileged one is not */
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&normal->task));
	KUNIT_EXPECT_NULL(test, normal->res.sr_slot);

	nfs4_slot_tbl_end_drain(tbl);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&normal->task));
	KUNIT_EXPECT_NULL(test, normal->res.sr_slot);	/* it retries its claim */
	KUNIT_EXPECT_NOT_NULL(test, nfs4_slot_claim(tbl, false));
	slot_test_put_table(tbl);
}

/* K10: lost-wake halves, as the two orders a put and a sleeper can meet in. */
static void slot_k10_lost_wake_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct slot_test_task *b = slot_test_task(test, 1, false);

	/*
	 * The sleeper found the table full; the put runs before it publishes.
	 * tl10: the park sees the supply and hands it to the stripe head, itself.
	 */
	slot_test_claim(test, tbl);
	KUNIT_ASSERT_NULL(test, nfs4_slot_claim(tbl, false));
	nfs4_slot_put(tbl, 0);
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &a->task, &a->args, &(bool){ true }));
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&a->task));
	KUNIT_EXPECT_EQ(test, tbl->waiters, 0UL);
	KUNIT_ASSERT_NOT_NULL(test, a->res.sr_slot);
	KUNIT_EXPECT_EQ(test, a->res.sr_slot->slot_nr, 0U);

	/* The sleeper queued first; the put serves it. */
	slot_test_park(test, tbl, b);
	nfs4_slot_put(tbl, 0);
	KUNIT_ASSERT_NOT_NULL(test, b->res.sr_slot);
	KUNIT_EXPECT_EQ(test, b->res.sr_slot->slot_nr, 0U);
	KUNIT_EXPECT_EQ(test, tbl->waiters, 0UL);
	slot_test_put_table(tbl);
}

/* K11: the wake carries the slot; a waiter that exits unsent passes it on. */
static void slot_k11_wake_carries_slot_test(struct kunit *test)
{
	bool signalled;

	for (signalled = false; ; signalled = true) {
		struct nfs4_slot_table *tbl = slot_test_table(test, 1);
		struct slot_test_task *w[2] = { slot_test_task(test, 1, false),
						slot_test_task(test, 2, false) };
		struct slot_test_task *first, *second;

		slot_test_claim(test, tbl);			/* limit 0, slot 0 held */
		slot_test_park(test, tbl, w[0]);
		slot_test_park(test, tbl, w[1]);
		slot_test_set_limit(tbl, 1);			/* the raise serves one waiter */
		first = w[0]->res.sr_slot ? w[0] : w[1];
		second = first == w[0] ? w[1] : w[0];
		KUNIT_ASSERT_NOT_NULL(test, first->res.sr_slot);
		KUNIT_EXPECT_EQ(test, first->res.sr_slot->slot_nr, 1U);
		KUNIT_EXPECT_NULL(test, second->res.sr_slot);
		if (signalled)
			rpc_signal_task(&first->task);
		slot_test_exit(first);				/* exits without sending */
		KUNIT_ASSERT_NOT_NULL(test, second->res.sr_slot);
		KUNIT_EXPECT_EQ(test, second->res.sr_slot->slot_nr, 1U);
		KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&second->task));
		slot_test_put_table(tbl);
		if (signalled)
			break;
	}
}

/* K21 hook: count the publish and the assign that run with their stripe's queue lock held. */
static atomic_t slot_test_qlock_held;

static void slot_test_qlock_hook(struct nfs4_slot_table *tbl, unsigned int point,
				 const void *arg)
{
	const struct rpc_task *task = arg;
	struct rpc_wait_queue *q;

	if (point == NFS4_SLOT_HOOK_PUBLISH)	/* not yet queued: this CPU's stripe, as nfs4_slot_sleep picks it */
		q = &tbl->ws[NFS4_SLOT_WS_CPU0 + raw_smp_processor_id() %
			     (tbl->nws - NFS4_SLOT_WS_CPU0)].q;
	else if (point == NFS4_SLOT_HOOK_ASSIGN || point == NFS4_SLOT_HOOK_PARK_ADDED)
		q = READ_ONCE(task->tk_waitqueue);
	else
		return;
	if (spin_is_locked(&q->lock))
		atomic_inc(&slot_test_qlock_held);
}

/*
 * K21: the stripe lock is the stripe queue's own lock. On the fixed table (no
 * grow room) a park is lock-free: it pushes onto ws->in and publishes with no
 * ws->q.lock take (PARK_ADDED runs unlocked), so qlen, which counts the FIFO
 * only, stays 0 until a locked entry absorbs ws->in. The put hands the slot
 * over under ws->q.lock alone (absorb + assign: the one take): the slot stays
 * set throughout, and the stripe's waiters bit clears with the queue.
 */
static void slot_k21_stripe_queue_lock_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *st = slot_test_task(test, 1, false);
	struct rpc_wait_queue *q;

	slot_test_claim(test, tbl);
	atomic_set(&slot_test_qlock_held, 0);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_test_qlock_hook);
	slot_test_park(test, tbl, st);
	q = READ_ONCE(st->task.tk_waitqueue);
	KUNIT_EXPECT_EQ(test, q->qlen, 0U);			/* on ws->in, not yet absorbed */
	KUNIT_EXPECT_FALSE(test, llist_empty(&container_of(q, struct nfs4_slot_ws, q)->in));
	KUNIT_EXPECT_NE(test, READ_ONCE(tbl->waiters) & ~NFS4_SLOT_WS_PRIV_MASK, 0UL);
	nfs4_slot_put(tbl, 0);
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);

	KUNIT_EXPECT_EQ(test, atomic_read(&slot_test_qlock_held), 1);	/* assign only; park unlocked */
	KUNIT_EXPECT_TRUE(test, llist_empty(&container_of(q, struct nfs4_slot_ws, q)->in));
	KUNIT_EXPECT_FALSE(test, spin_is_locked(&q->lock));
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&st->task));
	KUNIT_EXPECT_EQ(test, q->qlen, 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_ASSERT_NOT_NULL(test, st->res.sr_slot);
	KUNIT_EXPECT_EQ(test, st->res.sr_slot->slot_nr, 0U);
	KUNIT_EXPECT_TRUE(test, nfs4_test_locked_slot(tbl, 0));	/* handed over, never freed */
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
	nfs4_slot_put(tbl, 0);
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, 0));
	slot_test_put_table(tbl);
}

/*
 * RXB (rxbatch): nfs4_slot_offer_many() hands a receive pass's completed slots
 * to waiters, one stripe lock take for all it serves. Each waiter owns its
 * slot when it leaves the queue, in park order, and the slots no waiter takes
 * are left to the caller in slots[0..ret).
 */
static void slot_rxb_offer_many_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 3);
	struct slot_test_task *w[2];
	struct nfs4_slot *s[3];
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(w); i++)
		w[i] = slot_test_task(test, i + 1, false);
	for (i = 0; i < ARRAY_SIZE(s); i++)
		s[i] = slot_test_claim(test, tbl);
	migrate_disable();				/* one stripe: FIFO is per stripe */
	for (i = 0; i < ARRAY_SIZE(w); i++)
		slot_test_park(test, tbl, w[i]);
	migrate_enable();

	/* three slots, two waiters: both served in order, one slot left over */
	KUNIT_ASSERT_EQ(test, nfs4_slot_offer_many(tbl, s, ARRAY_SIZE(s), NULL), 1U);
	for (i = 0; i < ARRAY_SIZE(w); i++) {
		KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&w[i]->task));
		KUNIT_EXPECT_PTR_EQ(test, w[i]->res.sr_slot, s[ARRAY_SIZE(s) - 1 - i]);
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	for (i = 0; i < ARRAY_SIZE(s); i++)
		KUNIT_EXPECT_TRUE(test, nfs4_test_locked_slot(tbl, i));	/* handed over, never freed */
	nfs4_slot_put(tbl, s[0]->slot_nr);			/* the caller gives back the rest */
	nfs4_slot_put(tbl, s[1]->slot_nr);
	nfs4_slot_put(tbl, s[2]->slot_nr);
	for (i = 0; i < ARRAY_SIZE(s); i++)
		KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, i));

	/* no waiter: nothing is taken */
	for (i = 0; i < ARRAY_SIZE(s); i++)
		s[i] = slot_test_claim(test, tbl);
	KUNIT_EXPECT_EQ(test, nfs4_slot_offer_many(tbl, s, ARRAY_SIZE(s), NULL), 3U);
	for (i = 0; i < ARRAY_SIZE(s); i++)
		nfs4_slot_put(tbl, s[i]->slot_nr);
	slot_test_put_table(tbl);
}

static const struct rpc_call_ops slot_rxb_nosleep_ops = { .rpc_leg_nosleep = true };
static const struct rpc_call_ops slot_rxb_sleep_ops;

/* A task whose reply leg holds @slot, running in @xprt's receive pass. */
static struct slot_test_task *slot_rxb_task(struct kunit *test, struct rpc_xprt *xprt,
					    struct nfs4_slot *slot,
					    const struct rpc_call_ops *ops)
{
	struct slot_test_task *st = slot_test_task(test, 1, false);

	st->task.tk_xprt = xprt;
	st->task.tk_ops = ops;
	st->task.tk_flags = RPC_TASK_ASYNC;
	atomic_set(&st->task.tk_count, 1);	/* the pass's own reference only */
	st->res.sr_slot = slot;
	return st;
}

/*
 * B-1: nfs4_slot_offer_many() with a pass batch gives the first b->own_max
 * eligible woken starts (no-sleep, async, INLINE_OK, not a swapper) to b->own
 * in wake order and chains the rest to rpciod.  K18 sees every start, own
 * included, before any is queued.  An own task is never queued: it keeps the
 * test's extra reference, while each queued one runs its (empty) leg on
 * rpciod and drops it.
 */
#define SLOT_OWN_N	9U
static const struct rpc_task *slot_own_seen[SLOT_OWN_N];
static unsigned int slot_own_nseen;

static void slot_own_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point == NFS4_SLOT_HOOK_BEFORE_FINISH && slot_own_nseen < SLOT_OWN_N)
		slot_own_seen[slot_own_nseen++] = arg;
}

/* A parked async waiter of @ops and extra @flags; tk_count 2 so an rpciod leg frees nothing */
static struct slot_test_task *slot_own_waiter(struct kunit *test, struct nfs4_slot_table *tbl,
					      const struct rpc_call_ops *ops,
					      unsigned short flags)
{
	struct slot_test_task *st = slot_test_task(test, 1, false);

	st->task.tk_ops = ops;
	st->task.tk_flags = RPC_TASK_ASYNC | flags;
	atomic_set(&st->task.tk_count, 2);
	slot_test_park(test, tbl, st);
	return st;
}

/* Offer the @n claimed slots @s to the @n parked waiters @w with own_max @m; check own */
static void slot_own_offer(struct kunit *test, struct nfs4_slot_table *tbl,
			   struct nfs4_slot **s, struct slot_test_task **w, unsigned int n,
			   unsigned int m, unsigned int want_nown, struct rpc_leg_batch *b)
{
	unsigned int i, j;
	bool own;

	b->own_max = m;
	b->nown = 99;
	slot_own_nseen = 0;
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_own_hook);
	KUNIT_EXPECT_EQ(test, nfs4_slot_offer_many(tbl, s, n, b), 0U);
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_EQ(test, slot_own_nseen, n);	/* K18 saw every start, own too */
	KUNIT_ASSERT_EQ(test, b->nown, want_nown);
	for (i = 0; i < n; i++) {
		own = false;
		for (j = 0; j < b->nown; j++)
			own |= b->own[j] == &w[i]->task;
		KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&w[i]->task));
		KUNIT_ASSERT_NOT_NULL(test, w[i]->res.sr_slot);
		if (own) {	/* never queued: holds its count, no work */
			KUNIT_EXPECT_FALSE(test, work_pending(&w[i]->task.u.tk_work));
			KUNIT_EXPECT_EQ(test, atomic_read(&w[i]->task.tk_count), 2);
		} else {	/* queued to rpciod: its leg ran and dropped one count */
			unsigned long end = jiffies + SLOT_TEST_WAIT;

			while (atomic_read(&w[i]->task.tk_count) != 1 && time_before(jiffies, end))
				usleep_range(1000, 2000);
			KUNIT_EXPECT_EQ(test, atomic_read(&w[i]->task.tk_count), 1);
		}
	}
	for (i = 0; i < n; i++)
		nfs4_slot_put(tbl, w[i]->res.sr_slot->slot_nr);
}

/* m = 0/1/4/8: nown = min(m, eligible); own[] are the first m starts K18 saw, in order */
static void slot_rxb_own_bound_test(struct kunit *test)
{
	static const unsigned int ms[] = { 0, 1, 4, 8 };
	struct rpc_leg_batch *b = kunit_kzalloc(test, sizeof(*b), GFP_KERNEL);
	struct slot_test_task *w[SLOT_OWN_N];
	struct nfs4_slot *s[SLOT_OWN_N];
	struct nfs4_slot_table *tbl;
	unsigned int k, i;

	KUNIT_ASSERT_NOT_NULL(test, b);
	for (k = 0; k < ARRAY_SIZE(ms); k++) {
		tbl = slot_test_table(test, SLOT_OWN_N);
		for (i = 0; i < SLOT_OWN_N; i++)	/* full: waiters park */
			s[i] = slot_test_claim(test, tbl);
		migrate_disable();			/* one stripe: FIFO is per stripe */
		for (i = 0; i < SLOT_OWN_N; i++)
			w[i] = slot_own_waiter(test, tbl, &slot_rxb_nosleep_ops, RPC_TASK_INLINE_OK);
		migrate_enable();
		slot_own_offer(test, tbl, s, w, SLOT_OWN_N, ms[k], ms[k], b);
		for (i = 0; i < b->nown; i++)
			KUNIT_EXPECT_PTR_EQ_MSG(test, b->own[i], slot_own_seen[i], "m %u own %u", ms[k], i);
		slot_test_put_table(tbl);
	}
}

/*
 * Ineligible starts ahead in the stripe (swapper, leg that may sleep, no
 * INLINE_OK) are passed over, not counted: the next eligible one is own.
 */
static void slot_rxb_own_skip_test(struct kunit *test)
{
	struct rpc_leg_batch *b = kunit_kzalloc(test, sizeof(*b), GFP_KERNEL);
	struct nfs4_slot_table *tbl = slot_test_table(test, 5);
	struct slot_test_task *w[5];
	struct nfs4_slot *s[5];
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, b);
	for (i = 0; i < ARRAY_SIZE(s); i++)	/* full: waiters park */
		s[i] = slot_test_claim(test, tbl);
	migrate_disable();
	w[0] = slot_own_waiter(test, tbl, &slot_rxb_nosleep_ops,
			       RPC_TASK_INLINE_OK | RPC_TASK_SWAPPER);
	w[1] = slot_own_waiter(test, tbl, &slot_rxb_sleep_ops, RPC_TASK_INLINE_OK);
	w[2] = slot_own_waiter(test, tbl, &slot_rxb_nosleep_ops, 0);
	w[3] = slot_own_waiter(test, tbl, &slot_rxb_nosleep_ops, RPC_TASK_INLINE_OK);
	w[4] = slot_own_waiter(test, tbl, &slot_rxb_nosleep_ops, RPC_TASK_INLINE_OK);
	migrate_enable();
	slot_own_offer(test, tbl, s, w, 5, 1, 1, b);
	KUNIT_EXPECT_PTR_EQ(test, b->own[0], &w[3]->task);
	slot_test_put_table(tbl);
}

/*
 * RXB7: rpc_leg_batch_get() hands the batch to the pass's thread, for a no-sleep
 * leg whose only holder is the pass; a batched task's count is untouched (no
 * atomic added), @cur names it, and a task with another holder releases at once.
 */
static void slot_rxb_batch_gate_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, 3);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	struct rpc_xprt *xprt = kunit_kzalloc(test, sizeof(*xprt), GFP_KERNEL);
	struct rpc_leg_batch *b;
	struct slot_test_task *ns, *sl, *sh;
	struct nfs4_slot *s0, *s1;

	KUNIT_ASSERT_NOT_NULL(test, xprt);
	b = &xprt->leg_batch;
	s0 = slot_test_claim(test, tbl);
	s1 = slot_test_claim(test, tbl);
	ns = slot_rxb_task(test, xprt, s0, &slot_rxb_nosleep_ops);
	sl = slot_rxb_task(test, xprt, NULL, &slot_rxb_sleep_ops);
	sh = slot_rxb_task(test, xprt, s1, &slot_rxb_nosleep_ops);

	KUNIT_EXPECT_NULL(test, rpc_leg_batch_get(&ns->task));		/* no pass running */
	WRITE_ONCE(b->owner, (struct task_struct *)xprt);		/* another thread's pass */
	KUNIT_EXPECT_NULL(test, rpc_leg_batch_get(&ns->task));
	WRITE_ONCE(b->owner, current);
	KUNIT_EXPECT_NULL(test, rpc_leg_batch_get(&sl->task));		/* may sleep */
	atomic_set(&sh->task.tk_count, 2);				/* another holder */
	KUNIT_EXPECT_NULL(test, rpc_leg_batch_get(&sh->task));
	ns->task.tk_xprt = NULL;
	KUNIT_EXPECT_NULL(test, rpc_leg_batch_get(&ns->task));
	ns->task.tk_xprt = xprt;
	KUNIT_EXPECT_PTR_EQ(test, rpc_leg_batch_get(&ns->task), b);

	nfs41_sequence_done(&ns->task, &ns->res);			/* batched */
	KUNIT_EXPECT_EQ(test, b->n, 1U);
	KUNIT_EXPECT_PTR_EQ(test, b->cur, &ns->task);
	KUNIT_EXPECT_EQ(test, atomic_read(&ns->task.tk_count), 1);	/* no reference taken */
	KUNIT_EXPECT_TRUE(test, nfs4_test_locked_slot(tbl, s0->slot_nr));

	nfs41_sequence_done(&sh->task, &sh->res);			/* released at once */
	KUNIT_EXPECT_EQ(test, b->n, 1U);
	KUNIT_EXPECT_NULL(test, sh->res.sr_slot);
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, s1->slot_nr));

	rpc_leg_batch_flush(b);
	KUNIT_EXPECT_EQ(test, b->n, 0U);
	KUNIT_EXPECT_NULL(test, b->cur);
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, s0->slot_nr));
	WRITE_ONCE(b->owner, NULL);
	slot_test_put_table(tbl);
}

/*
 * RXB7: other tables and a leg that may sleep are released at once; the batch
 * holds at most RPC_LEG_BATCH_MAX slots, the next completion is released at once;
 * the flush serves the parked waiter and puts the rest back.
 */
static void slot_rxb_release_batch_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, RPC_LEG_BATCH_MAX + 1);
	struct nfs4_session *ses2 = slot_test_session(test, 1);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	struct nfs4_slot_table *tbl2 = &ses2->fc_slot_table;
	struct rpc_xprt *xprt = kunit_kzalloc(test, sizeof(*xprt), GFP_KERNEL);
	struct rpc_leg_batch *b;
	struct slot_test_task *w = slot_test_task(test, 9, false);
	struct slot_test_task *t[RPC_LEG_BATCH_MAX + 1], *other;
	struct nfs4_slot *s[RPC_LEG_BATCH_MAX + 1], *o;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, xprt);
	b = &xprt->leg_batch;
	for (i = 0; i < ARRAY_SIZE(s); i++) {
		s[i] = slot_test_claim(test, tbl);
		t[i] = slot_rxb_task(test, xprt, s[i], &slot_rxb_nosleep_ops);
	}
	o = slot_test_claim(test, tbl2);
	other = slot_rxb_task(test, xprt, o, &slot_rxb_nosleep_ops);
	slot_test_park(test, tbl, w);
	WRITE_ONCE(b->owner, current);

	for (i = 0; i < RPC_LEG_BATCH_MAX; i++)
		nfs41_sequence_done(&t[i]->task, &t[i]->res);
	KUNIT_EXPECT_EQ(test, b->n, (unsigned int)RPC_LEG_BATCH_MAX);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&w->task));

	/* another table's slot: at once */
	nfs41_sequence_done(&other->task, &other->res);
	KUNIT_EXPECT_EQ(test, b->n, (unsigned int)RPC_LEG_BATCH_MAX);
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl2, o->slot_nr));

	/* the batch is full: the next completion goes to the waiter now, not batched */
	nfs41_sequence_done(&t[RPC_LEG_BATCH_MAX]->task, &t[RPC_LEG_BATCH_MAX]->res);
	KUNIT_EXPECT_EQ(test, b->n, (unsigned int)RPC_LEG_BATCH_MAX);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&w->task));
	KUNIT_EXPECT_PTR_EQ(test, w->res.sr_slot, s[RPC_LEG_BATCH_MAX]);

	/* nobody waits now: the flush puts all eight back */
	rpc_leg_batch_flush(b);
	for (i = 0; i < RPC_LEG_BATCH_MAX; i++)
		KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, s[i]->slot_nr));
	nfs4_slot_put(tbl, s[RPC_LEG_BATCH_MAX]->slot_nr);
	WRITE_ONCE(b->owner, NULL);
	slot_test_put_table(tbl);
	slot_test_put_table(tbl2);
}

/* RXB7: the flush hands a waiter the batch's last slot and puts the others. */
static void slot_rxb_flush_serves_waiter_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, 3);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	struct rpc_xprt *xprt = kunit_kzalloc(test, sizeof(*xprt), GFP_KERNEL);
	struct slot_test_task *w = slot_test_task(test, 9, false);
	struct slot_test_task *t[3];
	struct nfs4_slot *s[3];
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, xprt);
	for (i = 0; i < 3; i++) {
		s[i] = slot_test_claim(test, tbl);
		t[i] = slot_rxb_task(test, xprt, s[i], &slot_rxb_nosleep_ops);
	}
	slot_test_park(test, tbl, w);
	WRITE_ONCE(xprt->leg_batch.owner, current);
	for (i = 0; i < 3; i++)
		nfs41_sequence_done(&t[i]->task, &t[i]->res);
	KUNIT_EXPECT_EQ(test, xprt->leg_batch.n, 3U);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&w->task));
	rpc_leg_batch_flush(&xprt->leg_batch);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&w->task));
	KUNIT_EXPECT_PTR_EQ(test, w->res.sr_slot, s[2]);	/* the tail slot, as offer_many takes it */
	KUNIT_EXPECT_TRUE(test, nfs4_test_locked_slot(tbl, 2));
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, 0));
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, 1));
	nfs4_slot_put(tbl, 2);
	WRITE_ONCE(xprt->leg_batch.owner, NULL);
	slot_test_put_table(tbl);
}

/* RXB7: a draining table refuses the non-privileged waiter; every slot goes back. */
static void slot_rxb_flush_draining_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, 2);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	struct rpc_xprt *xprt = kunit_kzalloc(test, sizeof(*xprt), GFP_KERNEL);
	struct slot_test_task *w = slot_test_task(test, 1, false);
	struct slot_test_task *t[2];
	struct nfs4_slot *s[2];
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, xprt);
	for (i = 0; i < 2; i++) {
		s[i] = slot_test_claim(test, tbl);
		t[i] = slot_rxb_task(test, xprt, s[i], &slot_rxb_nosleep_ops);
	}
	slot_test_park(test, tbl, w);
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	WRITE_ONCE(xprt->leg_batch.owner, current);
	for (i = 0; i < 2; i++)
		nfs41_sequence_done(&t[i]->task, &t[i]->res);
	rpc_leg_batch_flush(&xprt->leg_batch);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&w->task));
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, 0));
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, 1));
	WRITE_ONCE(xprt->leg_batch.owner, NULL);
	clear_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	slot_test_put_table(tbl);
}

/*
 * RXB7 leave-the-pass rule: __rpc_execute() run by the pass (hold) hands the batch
 * over right after the action that batched a task if that task restarts, queues
 * or gains a holder, and not otherwise. The actions below batch @slot_rxb_slot, then
 * act; slot_rxb_served records whether the parked waiter had the slot when the
 * next step ran.
 */
static struct slot_test_task *slot_rxb_cur, *slot_rxb_waiter;
static struct rpc_wait_queue *slot_rxb_q;
static bool slot_rxb_served;

static void slot_rxb_act_next(struct rpc_task *task)
{
	slot_rxb_served = !RPC_IS_QUEUED(&slot_rxb_waiter->task);
	task->tk_action = NULL;
}

static void slot_rxb_act_done(struct rpc_task *task)
{
	nfs41_sequence_done(task, &slot_rxb_cur->res);
	task->tk_action = NULL;
}

static void slot_rxb_act_restart(struct rpc_task *task)
{
	nfs41_sequence_done(task, &slot_rxb_cur->res);
	task->tk_action = slot_rxb_act_next;
}

static void slot_rxb_act_sleep(struct rpc_task *task)
{
	nfs41_sequence_done(task, &slot_rxb_cur->res);
	rpc_sleep_on(slot_rxb_q, task, NULL);
}

static void slot_rxb_act_holder(struct rpc_task *task)
{
	nfs41_sequence_done(task, &slot_rxb_cur->res);
	atomic_inc(&task->tk_count);	/* a holder appears */
	task->tk_action = NULL;
}

static void slot_rxb_leave_case(struct kunit *test, void (*act)(struct rpc_task *),
				bool want_flush, bool want_queued)
{
	struct nfs4_session *ses = slot_test_session(test, 1);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	struct rpc_xprt *xprt = kunit_kzalloc(test, sizeof(*xprt), GFP_KERNEL);
	struct rpc_leg_batch *b;
	struct rpc_wait_queue q;
	struct nfs4_slot *s0;
	bool held;

	KUNIT_ASSERT_NOT_NULL(test, xprt);
	kref_init(&xprt->kref);
	kref_get(&xprt->kref);		/* the task's release drops one, never the last */
	b = &xprt->leg_batch;
	s0 = slot_test_claim(test, tbl);
	slot_rxb_cur = slot_rxb_task(test, xprt, s0, &slot_rxb_nosleep_ops);
	slot_rxb_waiter = slot_test_task(test, 9, false);
	slot_test_park(test, tbl, slot_rxb_waiter);
	rpc_init_wait_queue(&q, "rxb7");
	slot_rxb_q = &q;
	slot_rxb_served = false;
	slot_rxb_cur->task.tk_action = act;
	WRITE_ONCE(b->owner, current);

	held = rpc_execute_deferred(&slot_rxb_cur->task, true);
	if (want_queued) {
		KUNIT_EXPECT_FALSE(test, held);
		KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&slot_rxb_cur->task));
	}
	KUNIT_EXPECT_EQ(test, b->n, want_flush ? 0U : 1U);
	KUNIT_EXPECT_EQ(test, RPC_IS_QUEUED(&slot_rxb_waiter->task), !want_flush);
	if (want_flush)
		KUNIT_EXPECT_PTR_EQ(test, slot_rxb_waiter->res.sr_slot, s0);
	if (act == slot_rxb_act_restart)
		KUNIT_EXPECT_TRUE(test, slot_rxb_served);	/* served before the next action ran */
	if (act == slot_rxb_act_done)
		KUNIT_EXPECT_TRUE(test, held);			/* the pass frees it */
	if (want_queued) {
		slot_rxb_cur->task.tk_flags = 0;		/* only so the wake needs no workqueue */
		rpc_wake_up_queued_task(&q, &slot_rxb_cur->task);
	}
	rpc_leg_batch_flush(b);					/* the pass-end flush */
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&slot_rxb_waiter->task));
	nfs4_slot_put(tbl, 0);
	WRITE_ONCE(b->owner, NULL);
	rpc_destroy_wait_queue(&q);
	slot_test_put_table(tbl);
}

static void slot_rxb_leave_pass_test(struct kunit *test)
{
	slot_rxb_leave_case(test, slot_rxb_act_done, false, false);	/* plain completion: stays batched */
	slot_rxb_leave_case(test, slot_rxb_act_restart, true, false);	/* restarts */
	slot_rxb_leave_case(test, slot_rxb_act_sleep, true, true);	/* queues */
	slot_rxb_leave_case(test, slot_rxb_act_holder, true, false);	/* gains a holder */
}

/*
 * K12 hook: remove the only waiter of @victim once, after the put's push and
 * before its hand-off takes the stripe lock (c2: the pull and its CLAIM_SET
 * run under that lock, where a leave would self-deadlock).
 */
static struct slot_test_task *slot_test_victim;

static void slot_test_leave_hook(struct nfs4_slot_table *tbl, unsigned int point,
				 const void *arg)
{
	struct slot_test_task *st = xchg(&slot_test_victim, NULL);

	if (st && point == NFS4_SLOT_HOOK_AFTER_ELIGIBLE)
		rpc_wake_up_queued_task(READ_ONCE(st->task.tk_waitqueue), &st->task);
	else if (st)
		WRITE_ONCE(slot_test_victim, st);
}

/* K12: the serve loop's claim is refused because the waiter left; no bit leaks. */
static void slot_k12_refused_offer_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *gone = slot_test_task(test, 1, false);
	struct slot_test_task *later = slot_test_task(test, 2, false);

	slot_test_claim(test, tbl);
	slot_test_park(test, tbl, gone);
	WRITE_ONCE(slot_test_victim, gone);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_test_leave_hook);
	nfs4_slot_put(tbl, 0);
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);

	KUNIT_ASSERT_NULL(test, READ_ONCE(slot_test_victim));	/* the hook ran */
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&gone->task));
	KUNIT_EXPECT_NULL(test, gone->res.sr_slot);
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, 0));
	KUNIT_EXPECT_EQ(test, tbl->waiters, 0UL);

	slot_test_claim(test, tbl);
	slot_test_park(test, tbl, later);
	nfs4_slot_put(tbl, 0);
	KUNIT_ASSERT_NOT_NULL(test, later->res.sr_slot);
	KUNIT_EXPECT_EQ(test, later->res.sr_slot->slot_nr, 0U);
	slot_test_put_table(tbl);
}

/* Swap @tbl's stripes for @nws, whatever the runner's CPU count. */
static void slot_test_set_stripes(struct kunit *test, struct nfs4_slot_table *tbl, u32 nws)
{
	u32 i;

	for (i = 0; i < tbl->nws; i++)
		rpc_destroy_wait_queue(&tbl->ws[i].q);
	kfree(tbl->ws);
	tbl->ws = NULL;
	KUNIT_ASSERT_EQ(test, nfs4_slot_ws_init(tbl, nws), 0);
	KUNIT_ASSERT_EQ(test, tbl->nws, nws);
}

/* The maximum stripe count, as the table init would set on a big machine. */
static void slot_test_max_stripes(struct kunit *test, struct nfs4_slot_table *tbl)
{
	slot_test_set_stripes(test, tbl, NFS4_SLOT_NWS_MAX);
}

/* K17: lockdep and atomic-sleep at the maximum stripe count. */
static void slot_k17_lockdep_max_stripes_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_SMALL);
	u32 i;

	slot_test_max_stripes(test, tbl);
	for (i = 0; i < SLOT_TEST_LOCKDEP_ITERS; i++) {
		nfs41_set_target_slotid(tbl, 1);			/* a lower */
		nfs41_set_target_slotid(tbl, SLOT_TEST_SMALL - 1);	/* a raise: all stripes held */
		KUNIT_ASSERT_EQ(test, nfs4_slot_tbl_drain(tbl, true), 0);
		nfs4_slot_tbl_end_drain(tbl);				/* an end of drain: all stripes held */
	}
	KUNIT_EXPECT_TRUE(test, debug_locks);
	slot_test_put_table(tbl);
}

/* K19: the back channel claims the slot the server named. */
static void slot_k19_bc_claim_named_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_SMALL);
	struct nfs4_slot *slot;
	const u32 named = 2;

	spin_lock(&tbl->slot_tbl_lock);
	slot = nfs4_slot_claim_id_locked(tbl, named);
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, named);
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, 0));
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, 1));
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim_id_locked(tbl, named));
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim_id_locked(tbl, SLOT_TEST_SMALL));
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, SLOT_TEST_SMALL));
	spin_unlock(&tbl->slot_tbl_lock);

	nfs4_slot_put(tbl, named);
	spin_lock(&tbl->slot_tbl_lock);
	KUNIT_EXPECT_NOT_NULL(test, nfs4_slot_claim_id_locked(tbl, named));
	spin_unlock(&tbl->slot_tbl_lock);
	slot_test_put_table(tbl);
}

/*
 * K2: concurrent lowest-free (P-low), strict, with the ghost oracle (design r5
 * 9.2/9.5; model-p2f-r6.c).  Claimers hold and release, some leave without
 * sending; a limit changer raises and lowers; a drain cycler runs drains, some
 * interrupted; a monitor checks, with every lock held, that no waiter is queued
 * beside a clear in-range bit.  The oracle runs in the NFS4_SLOT_KUNIT_HOOK points.
 */
#define SLOT_TEST_K2_SLOTS	5U		/* table size; the limit moves in 0..SLOTS-1 */
#define SLOT_TEST_K2_MAX_SLOTS	128U		/* the widest K2 table (K2W) */
#define SLOT_TEST_K2W_CLAIMERS	64U		/* K2W: claimers on the 128-slot table */
#define SLOT_TEST_K2W_LOW	(SLOT_TEST_K2W_CLAIMERS / 4)	/* K2W: every other limit is below this */
#define SLOT_TEST_K2W_QUIET_MS	20U		/* K2W: no drain for this long after each end of drain */
#define SLOT_TEST_K2_CLAIMERS	7U		/* claimer 0 is privileged */
#define SLOT_TEST_K2_CHANGERS	1U		/* limit changers */
#define SLOT_TEST_K2_OTHERS	3U		/* + drainer, monitor, H sampler */
#define SLOT_TEST_K2_THREADS	(SLOT_TEST_K2_CLAIMERS + SLOT_TEST_K2_CHANGERS + SLOT_TEST_K2_OTHERS)
#define SLOT_TEST_K2_RUN	(5 * HZ)	/* run time */
#define SLOT_TEST_K2_YIELDS	64U		/* longest hold or pause, in cond_resched() calls */
#define SLOT_TEST_K2_LEAVE_ONE_IN	8	/* a task leaves without sending */
#define SLOT_TEST_K2_MIN_MON	50	/* monitor checks the run must reach */
#define SLOT_TEST_K2_MON_PERIOD_US	1000	/* between monitor checks: lets drains finish */
#define SLOT_TEST_K2_MIN_DRAINS	10	/* drain cycles the run must reach */
/* r6 (m-4): non-vacuity only; kasan runs have shown 16-621 hand-offs, so no count floor kills */
#define SLOT_TEST_K2_MIN_HANDOFFS	1
/* nfs4-slot-table-stress: the K2 shape at full width (design r4 9.4: at least 64 threads) */
#define SLOT_TEST_STRESS_CLAIMERS	64U
#define SLOT_TEST_STRESS_CHANGERS	4U	/* lowers sleep side by side in the lower path */
#define SLOT_TEST_STRESS_THREADS	(SLOT_TEST_STRESS_CLAIMERS + SLOT_TEST_STRESS_CHANGERS + \
					 SLOT_TEST_K2_OTHERS)

static_assert(SLOT_TEST_K2_SLOTS <= SLOT_TEST_K2_MAX_SLOTS);
static_assert(SLOT_TEST_K2_MAX_SLOTS <= NFS4_MAX_SLOT_TABLE);
static_assert(SLOT_TEST_K2_THREADS <= SLOT_TEST_STRESS_THREADS);
static_assert(SLOT_TEST_K2W_CLAIMERS + 1 + SLOT_TEST_K2_OTHERS <= SLOT_TEST_STRESS_THREADS);
static_assert(SLOT_TEST_K2W_LOW >= 1 && SLOT_TEST_K2W_LOW < SLOT_TEST_K2W_CLAIMERS - 1);

struct slot_k2_snap {
	unsigned long gen[SLOT_TEST_K2_MAX_SLOTS];	/* per-slot take count */
	DECLARE_BITMAP(freew, SLOT_TEST_K2_MAX_SLOTS);	/* the clear bits */
};

struct slot_k2_thread {
	struct task_struct *tsk;
	struct slot_test_task *st;		/* claimers: the waiting task */
	struct slot_k2_snap scan;		/* this thread's selection snapshot */
	struct slot_k2_snap pub;		/* the waiter's snapshot at publish */
	unsigned long ev0;			/* events at publish */
	long ends0;				/* K11: ends of drain finished at publish */
	long in_lower;				/* lower-path entries of the current call */
	long lbeg0;				/* limit oracle: limit calls begun at the arm */
	bool quiet0;				/* limit oracle: none in progress at the arm */
	u8 armed;				/* limit oracle: 0, SLOT_K2_ARM_CLAIM or SLOT_K2_ARM_HAND */
	struct completion done;
	bool priv;
	bool defer;				/* privileged: this request waits out a drain */
	bool hold;				/* K2W: keeps each slot until a waiter is queued */
};

static struct slot_k2 {
	struct nfs4_slot_table *tbl;
	u32 nslots, nclaimers, nthreads, started;
	bool wide;					/* K2W: low limits and quiet windows */
	struct slot_k2_thread th[SLOT_TEST_STRESS_THREADS];
	atomic_t owner[SLOT_TEST_K2_MAX_SLOTS];		/* holder's index + 1: one owner per slot */
	unsigned long drain_t0;				/* K5: a drain began then (0: none) */
	atomic_long_t gen[SLOT_TEST_K2_MAX_SLOTS];	/* take count, winner-written */
	atomic_long_t pend[SLOT_TEST_K2_MAX_SLOTS];	/* set, setter not yet decided */
	atomic_long_t suspect[SLOT_TEST_K2_MAX_SLOTS];	/* skipped over while pending (its take count) */
	atomic_long_t oseq[SLOT_TEST_K2_MAX_SLOTS];	/* H: odd from own to release */
	atomic_long_t events;				/* raises and ends of drain started */
	atomic_long_t pending;				/* threads inside a production and its serve */
	bool gate;					/* the monitor wants quiet: no production may begin */
	atomic_long_t n_select, n_ho_checked, n_ho_crossed, n_ho_skipped, n_servebit_skip;
	atomic_long_t n_claim, n_sleep, n_leave, n_limit, n_drain, n_drain_intr, n_mon, n_mon_skip;
	atomic_long_t n_own, n_wake, n_raise, n_lower, in_lower, peak_lower, ends_begun, ends_done;
	atomic_long_t n_fail, n_hsample, n_held;
	wait_queue_head_t hold_wq;			/* K2W holders: a claimer queued */
	bool hold;					/* K2W: drains wait for a hold to a waiter */
	atomic_long_t lbeg, lend;			/* the changers' limit calls begun, and returned */
	bool stop;
} slot_k2;

#define SLOT_K2_ARM_CLAIM	1	/* armed at K20: one lock-free claim */
#define SLOT_K2_ARM_HAND	2	/* armed at HAND_LOCKED: the pulls until HAND_UNLOCK */

/* The first violation stops the run: the case fails with the component named. */
static void slot_k2_fail(const char *what, int id, int low)
{
	if (atomic_long_inc_return(&slot_k2.n_fail) == 1) {
		pr_err("slot-k2 oracle: %s: slot %d, lower slot %d\n", what, id, low);
		WRITE_ONCE(slot_k2.stop, true);
	}
}

static struct slot_k2_thread *slot_k2_find(void)
{
	u32 i;

	for (i = 0; i < slot_k2.nthreads; i++)
		if (READ_ONCE(slot_k2.th[i].tsk) == current)
			return &slot_k2.th[i];
	return NULL;
}

static struct slot_k2_thread *slot_k2_self(void)
{
	struct slot_k2_thread *me = slot_k2_find();

	if (!me)
		slot_k2_fail("hook from an unregistered thread", -1, -1);
	return me;
}

/*
 * The limit oracle against B26 (nfs4_slot_take). A lower's max_slotid store
 * is plain and may land after a claim's B26 read (a claim that began after
 * the lower's grace period began is not waited for): a bit above a
 * just-lowered limit is legal and is cleared at its release. So a claim
 * holding id > max_slotid at CLAIM_SET is a violation only if no lower's
 * store can have landed after its B26 read. Every max_slotid store of a K2
 * run is made inside a changer's limit call, bracketed by lbeg/lend.
 *
 * The window opens before B26 in program order: at K20 (a lock-free claim)
 * or at HAND_LOCKED (a hand-off's pulls). Quiet at the open: every call
 * begun had returned (lend read first, then lbeg). At CLAIM_SET the limit is
 * read, then lbeg: a lower store that this read sees and B26 did not is in a
 * call begun after the open, so lbeg moved. An earlier open only narrows
 * the check. Unarmed: a claim under slot_tbl_lock (R-priv, the held serve),
 * which every max_slotid store also holds, so the limit cannot move between
 * B26 and CLAIM_SET.
 * Mutation: delete the B26 recheck block in nfs4_slot_take -> a claim whose
 * bound read preceded a lower's store, with that lower returned before K20,
 * keeps an id above max_slotid -> red.
 */
static void slot_k2_arm(struct slot_k2_thread *me, u8 how)
{
	long e = atomic_long_read(&slot_k2.lend);

	smp_rmb();
	me->lbeg0 = atomic_long_read(&slot_k2.lbeg);
	me->quiet0 = me->lbeg0 == e;
	me->armed = how;
	smp_rmb();				/* before the product's B26 read */
}

static void slot_k2_limit_check(struct nfs4_slot_table *tbl, struct slot_k2_thread *me, u32 id)
{
	u32 max = READ_ONCE(tbl->max_slotid);
	bool quiet = true;

	smp_rmb();				/* the limit, then lbeg */
	if (me && me->armed) {
		quiet = me->quiet0 && atomic_long_read(&slot_k2.lbeg) == me->lbeg0;
		if (me->armed == SLOT_K2_ARM_CLAIM)
			me->armed = 0;
	}
	if (id > max && quiet)
		slot_k2_fail("a claim set a bit above the limit", id, -1);
}

static struct slot_k2_thread *slot_k2_waiter(const struct rpc_task *task)
{
	u32 i;

	for (i = 0; i < slot_k2.nclaimers; i++)
		if (&slot_k2.th[i].st->task == task)
			return &slot_k2.th[i];
	slot_k2_fail("hook for an unknown task", -1, -1);
	return NULL;
}

/* Per slot the take count, then the bits. */
static void slot_k2_snap_take(struct nfs4_slot_table *tbl, struct slot_k2_snap *sn)
{
	u32 l;

	for (l = 0; l < slot_k2.nslots; l++)
		sn->gen[l] = atomic_long_read(&slot_k2.gen[l]);
	smp_mb();
	for (l = 0; l < slot_k2.nslots; l++)
		__assign_bit(l, sn->freew, !test_bit(l, tbl->used_slots));
}

/* Selecting @s is wrong if a lower slot was clear in @sn, is clear now and was not taken in between. */
static void slot_k2_plow_check(struct nfs4_slot_table *tbl, u32 s,
			       const struct slot_k2_snap *sn, const char *what)
{
	/*
	 * No-scan claim: the lowest-first pick is retired; a claim pops a listed id
	 * and a hand-off passes the freed id, neither lowest-first. The selection
	 * is still counted, and the above-limit and H checks stay at the call sites.
	 */
	atomic_long_inc(&slot_k2.n_select);
}

/* Mark every lower in-range bit that is set by a setter that has not decided to use it. */
static void slot_k2_ghost_scan(struct nfs4_slot_table *tbl, u32 s)
{
	u32 max = READ_ONCE(tbl->max_slotid), l;

	for (l = 0; l < s && l <= max; l++) {
		long g = atomic_long_read(&slot_k2.gen[l]);

		if (atomic_long_read(&slot_k2.pend[l]) && test_bit(l, tbl->used_slots) &&
		    atomic_long_read(&slot_k2.gen[l]) == g)
			atomic_long_set(&slot_k2.suspect[l], g);
	}
}

/* The setter keeps the bit, or gives it up (a serve claim that found no waiter: the r1 serve bit, counted). */
static void slot_k2_resolve(u32 id, bool gave_up)
{
	if (gave_up && atomic_long_read(&slot_k2.suspect[id]) == atomic_long_read(&slot_k2.gen[id]))
		atomic_long_inc(&slot_k2.n_servebit_skip);
	atomic_long_set(&slot_k2.suspect[id], 0);
	atomic_long_set(&slot_k2.pend[id], 0);
}

static void slot_k2_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	struct slot_k2_thread *me, *w;
	u32 id;

	switch (point) {
	case NFS4_SLOT_HOOK_CLAIM_SCAN:
		me = slot_k2_self();
		if (me) {
			slot_k2_snap_take(tbl, &me->scan);
		}
		break;
	case NFS4_SLOT_HOOK_CLAIM_RECHECK:
		me = slot_k2_self();
		if (me && me->armed != SLOT_K2_ARM_HAND)	/* a hand window opened earlier */
			slot_k2_arm(me, SLOT_K2_ARM_CLAIM);
		break;
	case NFS4_SLOT_HOOK_HAND_LOCKED:
		me = slot_k2_find();
		if (me)
			slot_k2_arm(me, SLOT_K2_ARM_HAND);
		break;
	case NFS4_SLOT_HOOK_HAND_UNLOCK:
		me = slot_k2_find();
		if (me && me->armed == SLOT_K2_ARM_HAND)
			me->armed = 0;
		break;
	case NFS4_SLOT_HOOK_CLAIM_SET:
		id = ((const struct nfs4_slot *)arg)->slot_nr;
		me = slot_k2_self();
		slot_k2_limit_check(tbl, me, id);
		atomic_long_inc(&slot_k2.gen[id]);
		atomic_long_set(&slot_k2.pend[id], 1);
		if (me) {
			slot_k2_plow_check(tbl, id, &me->scan, "P-low: a claim selected above a lower clear slot");
			slot_k2_ghost_scan(tbl, id);
		}
		break;
	case NFS4_SLOT_HOOK_PUBLISH:
		w = slot_k2_waiter(arg);
		if (w) {
			w->ev0 = atomic_long_read(&slot_k2.events);
			w->ends0 = atomic_long_read(&slot_k2.ends_done);
			slot_k2_snap_take(tbl, &w->pub);
		}
		break;
	case NFS4_SLOT_HOOK_AFTER_LOWER_BEGIN:
		me = slot_k2_self();
		if (me) {
			long v = atomic_long_inc_return(&slot_k2.in_lower), p;

			me->in_lower++;
			atomic_long_inc(&slot_k2.n_lower);
			do {
				p = atomic_long_read(&slot_k2.peak_lower);
			} while (v > p && atomic_long_cmpxchg(&slot_k2.peak_lower, p, v) != p);
		}
		break;
	case NFS4_SLOT_HOOK_ASSIGN:
		w = slot_k2_waiter(arg);
		if (!w)
			break;
		id = w->st->args.sa_slot->slot_nr;
		if (atomic_long_read(&slot_k2.events) != w->ev0)
			atomic_long_inc(&slot_k2.n_ho_crossed);
		atomic_long_inc(&slot_k2.n_ho_checked);
		if (!test_bit(id, tbl->used_slots))
			slot_k2_fail("H: a hand-off with the slot's bit clear", id, -1);
		if (nfs4_slot_last_used(tbl) < id)
			slot_k2_fail("H: the encoder value below a handed-off slot", id, -1);
		slot_k2_plow_check(tbl, id, &w->pub, "P-low: a hand-off selected above a lower clear slot");
		slot_k2_ghost_scan(tbl, id);
		slot_k2_resolve(id, false);
		break;
	case NFS4_SLOT_HOOK_SERVE_REFUSED:
		slot_k2_resolve(((const struct nfs4_slot *)arg)->slot_nr, true);
		break;
	}
}

static void slot_k2_pause(void)
{
	u32 n = get_random_u32_below(SLOT_TEST_K2_YIELDS);

	while (n--)
		cond_resched();
}

/*
 * One step of a wait for another thread.  The functional shape spins for race density; the
 * stress population (more pollers than CPUs) sleeps a tick, or a woken thread placed behind
 * the pollers waits for the next preemption, past SLOT_TEST_WAIT.
 */
static void slot_k2_poll(void)
{
	if (slot_k2.nthreads > SLOT_TEST_K2_THREADS)
		schedule_timeout_uninterruptible(1);
	else
		cond_resched();
}

/*
 * A change that clears a bit, raises the limit or ends a drain, with its serve.  It begins only
 * between operations and parks while the monitor holds the gate, so the monitor gets quiet points.
 */
static void slot_k2_prod_begin(void)
{
	for (;;) {
		atomic_long_inc(&slot_k2.pending);
		smp_mb__after_atomic();
		if (!READ_ONCE(slot_k2.gate) || READ_ONCE(slot_k2.stop))
			return;
		atomic_long_dec(&slot_k2.pending);
		while (READ_ONCE(slot_k2.gate) && !READ_ONCE(slot_k2.stop))
			slot_k2_poll();
	}
}

static void slot_k2_prod_end(void)
{
	atomic_long_dec(&slot_k2.pending);
}

/* The thread's lower-path calls have returned: they no longer sleep in the lower path. */
static void slot_k2_lower_done(struct slot_k2_thread *th)
{
	atomic_long_sub(th->in_lower, &slot_k2.in_lower);
	th->in_lower = 0;
}

/* K2/K3: the slot has one owner, and the encoder value is within [slot, table maximum]. */
static void slot_k2_own(struct slot_k2_thread *th, struct nfs4_slot *slot)
{
	u32 enc = nfs4_slot_last_used(slot_k2.tbl);	/* the encoder's own marked read */
	u32 id = slot->slot_nr;

	if (atomic_cmpxchg(&slot_k2.owner[id], 0, th - slot_k2.th + 1))
		slot_k2_fail("K2: a slot owned twice", id, -1);
	atomic_long_inc(&slot_k2.oseq[id]);		/* odd: owned, the bit is set */
	if (enc < id || enc >= slot_k2.nslots)
		slot_k2_fail("K3: the encoder value is out of bounds", id, (int)enc);
	atomic_long_inc(&slot_k2.n_own);
}

/* K5: a drain that completed left no slot to a non-privileged holder. */
static void slot_k2_drained_check(void)
{
	u32 l;

	for (l = 0; l < slot_k2.nslots; l++) {
		int o = atomic_read(&slot_k2.owner[l]);

		if (o && !slot_k2.th[o - 1].priv)
			slot_k2_fail("K5: a drain completed while a non-privileged request held a slot", l, -1);
	}
}

/*
 * A drain needs every bit clear, the privileged one too: every other privileged request waits
 * (bounded) for the drain in progress, so that drains complete however many threads compete.
 */
static void slot_k2_wait_drain(void)
{
	unsigned long end = jiffies + SLOT_TEST_WAIT;

	while (READ_ONCE(slot_k2.drain_t0) && !READ_ONCE(slot_k2.stop) && time_before(jiffies, end))
		slot_k2_poll();
}

static void slot_k2_wait_dequeued(struct slot_k2_thread *th)
{
	struct rpc_task *task = &th->st->task;

	while (RPC_IS_QUEUED(task)) {
		struct rpc_wait_queue *q = READ_ONCE(task->tk_waitqueue);

		if (READ_ONCE(slot_k2.stop) && q)
			rpc_wake_up_queued_task(q, task);
		slot_k2_poll();
	}
	smp_rmb();
}

static void slot_k2_release(struct slot_k2_thread *th, struct nfs4_slot *slot)
{
	atomic_set(&slot_k2.owner[slot->slot_nr], 0);
	atomic_long_inc(&slot_k2.oseq[slot->slot_nr]);	/* even: before the release can clear */
	smp_mb__after_atomic();
	slot_k2_prod_begin();
	slot_test_exit(th->st);
	slot_k2_prod_end();
	slot_k2_lower_done(th);
}

/* True while a claimer is queued for a slot (a sleeper on the table). */
static bool slot_k2_waiter_queued(void)
{
	u32 i;

	for (i = 0; i < slot_k2.nclaimers; i++)
		if (RPC_IS_QUEUED(&slot_k2.th[i].st->task))
			return true;
	return false;
}

/*
 * K2W: a holder keeps its slot until a claimer is queued while the slot is within the
 * limit, so its release finds a waiter and every run hands off.  It sleeps on hold_wq,
 * woken when a claimer queues, and looks at least once a tick.  A drain needs every
 * slot back, so the holder releases at once.  Bounded: no waiter queued within
 * SLOT_TEST_WAIT fails the run; a waiter seen above the limit releases at the bound.
 */
static bool slot_k2_hold(struct nfs4_slot *slot)
{
	struct nfs4_slot_table *tbl = slot_k2.tbl;
	unsigned long end = jiffies + SLOT_TEST_WAIT;
	bool seen = false;

	while (!READ_ONCE(slot_k2.stop) && !nfs4_slot_tbl_draining(tbl)) {
		if (slot_k2_waiter_queued()) {
			seen = true;
			if (slot->slot_nr <= READ_ONCE(tbl->max_slotid))
				return true;
		}
		if (time_after(jiffies, end)) {
			if (!seen)
				slot_k2_fail("K2W: a holder saw no waiter queued within SLOT_TEST_WAIT",
					     slot->slot_nr, -1);
			return false;
		}
		wait_event_timeout(slot_k2.hold_wq, slot_k2_waiter_queued(), 1);
	}
	return false;
}

static int slot_k2_claimer_thread(void *data)
{
	struct slot_k2_thread *th = data;
	struct nfs4_slot_table *tbl = slot_k2.tbl;

	WRITE_ONCE(th->tsk, current);
	while (!READ_ONCE(slot_k2.stop)) {
		struct nfs4_slot *slot = NULL;

		if (th->priv) {
			slot_k2_pause();	/* idle gaps: a drain can see every slot free */
			th->defer = !th->defer;
			if (th->defer)
				slot_k2_wait_drain();
		}
		th->st->res.sr_slot = NULL;
		while (!slot && !READ_ONCE(slot_k2.stop)) {
			/*
			 * A get is a producer: between its take and its bit set (nfs4_slot_take,
			 * K16) an id is clear but owned, and a get can own a stripe's hand turn
			 * (park, P3 hand, re-check). The monitor's quiet point must wait for it.
			 */
			slot_k2_prod_begin();
			slot = nfs4_slot_get(tbl, &th->st->task, &th->st->args);	/* as nfs4_setup_sequence */
			slot_k2_prod_end();
			if (slot) {
				slot_k2_resolve(slot->slot_nr, false);	/* the claim keeps its bit */
				th->st->args.sa_slot = slot;
				th->st->res.sr_slot = slot;
				atomic_long_inc(&slot_k2.n_claim);
				break;
			}
			atomic_long_inc(&slot_k2.n_sleep);
			if (wq_has_sleeper(&slot_k2.hold_wq))
				wake_up(&slot_k2.hold_wq);	/* K2W holders: a waiter is queued */
			slot_k2_wait_dequeued(th);
			slot = th->st->res.sr_slot;	/* NULL: woken by an end of drain, or by the stop */
			atomic_long_inc(&slot_k2.n_wake);
			if (!slot && !READ_ONCE(slot_k2.stop) &&
			    atomic_long_read(&slot_k2.ends_begun) <= th->ends0)
				slot_k2_fail("K11: a wake carried no slot, and no end of drain ran", -1, -1);
		}
		if (!slot)
			break;
		slot_k2_own(th, slot);
		if (get_random_u32_below(SLOT_TEST_K2_LEAVE_ONE_IN))
			slot_k2_pause();			/* the request is in flight */
		else
			atomic_long_inc(&slot_k2.n_leave);	/* leaves without sending */
		if (th->hold && slot_k2_hold(slot)) {
			slot_k2_release(th, slot);
			atomic_long_inc(&slot_k2.n_held);	/* released to a waiter: a drain may start */
			continue;
		}
		slot_k2_release(th, slot);
	}
	complete(&th->done);
	return 0;
}

static int slot_k2_changer_thread(void *data)
{
	struct slot_k2_thread *th = data;
	bool low = false;

	WRITE_ONCE(th->tsk, current);
	while (!READ_ONCE(slot_k2.stop)) {
		u32 n;

		/* K2W: every other limit leaves most claimers over it, so they park */
		low = slot_k2.wide && !low;
		n = get_random_u32_below(low ? SLOT_TEST_K2W_LOW : slot_k2.nslots);

		if (n > READ_ONCE(slot_k2.tbl->max_slotid))
			atomic_long_inc(&slot_k2.n_raise);
		atomic_long_inc(&slot_k2.events);
		slot_k2_prod_begin();
		atomic_long_inc(&slot_k2.lbeg);		/* the limit oracle's bracket */
		smp_mb__after_atomic();
		slot_test_set_limit(slot_k2.tbl, n);
		smp_mb__before_atomic();
		atomic_long_inc(&slot_k2.lend);
		slot_k2_prod_end();
		slot_k2_lower_done(th);
		atomic_long_inc(&slot_k2.n_limit);
		slot_k2_pause();
	}
	complete(&th->done);
	return 0;
}

/*
 * A drain sees a pending signal only if it must wait (K21), so a signalled drain holds a slot of
 * its own: privileged, so that DRAINING does not stop the claim.  The caller is inside a drain that
 * has completed, so only claimer 0 competes (it defers to a drain in progress and pauses between
 * claims) and no waiter is handed the bit.  NULL: the run is stopping.
 */
static struct nfs4_slot *slot_k2_drainer_hold(struct slot_k2_thread *th)
{
	struct nfs4_slot *slot = NULL;

	while (!slot && !READ_ONCE(slot_k2.stop)) {
		slot_k2_prod_begin();	/* a claim is a producer too (take before set) */
		slot = nfs4_slot_claim_locked(slot_k2.tbl);
		slot_k2_prod_end();
		if (!slot)
			slot_k2_poll();
	}
	if (slot) {
		slot_k2_resolve(slot->slot_nr, false);	/* the claim keeps its bit */
		th->st->args.sa_slot = slot;
		th->st->res.sr_slot = slot;
		slot_k2_own(th, slot);
	}
	return slot;
}

/* The second, signalled drain of a cycle: NULL if the run is stopping, else the slot still held. */
static struct nfs4_slot *slot_k2_hold_and_drain(struct slot_k2_thread *th)
{
	struct nfs4_slot *held = slot_k2_drainer_hold(th);

	if (!held)
		return NULL;
	send_sig(SIGUSR1, current, 0);
	if (nfs4_slot_tbl_drain(slot_k2.tbl, true) != -ERESTARTSYS)
		slot_k2_fail("K2: a signalled drain with a slot held was not interrupted", -1, -1);
	flush_signals(current);
	return held;
}

/*
 * K2W: the next drain starts only after a hold has released to a waiter since the last one, so
 * each drain-free window carries a hand-off and every run hands off by construction.  A drain
 * takes every slot back, so without this window holders rarely see a waiter under the limit.
 * Bounded: no such release within SLOT_TEST_WAIT fails the run.
 */
static void slot_k2_wait_held(long held0)
{
	unsigned long end = jiffies + SLOT_TEST_WAIT;

	while (slot_k2.hold && atomic_long_read(&slot_k2.n_held) == held0 && !READ_ONCE(slot_k2.stop)) {
		if (time_after(jiffies, end)) {
			slot_k2_fail("K2W: no hold released to a waiter within SLOT_TEST_WAIT of a drain",
				     -1, -1);
			return;
		}
		slot_k2_poll();
	}
}

static int slot_k2_drainer_thread(void *data)
{
	struct slot_k2_thread *th = data;
	struct nfs4_slot_table *tbl = slot_k2.tbl;
	long held0 = -1;

	WRITE_ONCE(th->tsk, current);
	allow_signal(SIGUSR1);
	while (!READ_ONCE(slot_k2.stop)) {
		struct nfs4_slot *held = NULL;

		if (held0 >= 0)
			slot_k2_wait_held(held0);
		if (READ_ONCE(slot_k2.stop))
			break;

		/* Every drain completes first (K5).  Every other cycle then holds a slot of its own, while
		 * DRAINING keeps the claimers out, signals itself and drains again: -ERESTARTSYS. */
		WRITE_ONCE(slot_k2.drain_t0, jiffies | 1);
		if (nfs4_slot_tbl_drain(tbl, true))
			slot_k2_fail("K2: a drain with no slot held was interrupted", -1, -1);
		else
			slot_k2_drained_check();
		if ((atomic_long_read(&slot_k2.n_drain) & 1) && (held = slot_k2_hold_and_drain(th)))
			atomic_long_inc(&slot_k2.n_drain_intr);
		WRITE_ONCE(slot_k2.drain_t0, 0);
		if (held)
			slot_k2_release(th, held);
		atomic_long_inc(&slot_k2.n_drain);
		slot_k2_pause();
		atomic_long_inc(&slot_k2.events);
		atomic_long_inc(&slot_k2.ends_begun);
		slot_k2_prod_begin();
		nfs4_slot_tbl_end_drain(tbl);
		slot_k2_prod_end();
		atomic_long_inc(&slot_k2.ends_done);
		held0 = atomic_long_read(&slot_k2.n_held);
		if (slot_k2.wide)	/* the woken claimers see their wake only at their next tick */
			schedule_timeout_uninterruptible(msecs_to_jiffies(SLOT_TEST_K2W_QUIET_MS));
		else
			slot_k2_pause();
	}
	complete(&th->done);
	return 0;
}

/* Part 2: with slot_tbl_lock and every stripe lock held, no waiter is queued beside a clear in-range bit. */
static int slot_k2_monitor_thread(void *data)
{
	struct slot_k2_thread *th = data;
	struct nfs4_slot_table *tbl = slot_k2.tbl;

	WRITE_ONCE(th->tsk, current);
	while (!READ_ONCE(slot_k2.stop)) {
		unsigned long t0 = READ_ONCE(slot_k2.drain_t0);
		bool bad = false, quiet = true;
		u32 i, max;

		if (t0 && time_after(jiffies, t0 + SLOT_TEST_WAIT))
			slot_k2_fail("K5: a drain did not complete within SLOT_TEST_WAIT", -1, -1);
		WRITE_ONCE(slot_k2.gate, true);
		smp_mb();
		while (atomic_long_read(&slot_k2.pending) && quiet) {
			quiet = !READ_ONCE(slot_k2.stop);
			slot_k2_poll();
		}
		if (quiet) {
			spin_lock(&tbl->slot_tbl_lock);
			for (i = 0; i < tbl->nws; i++)
				spin_lock_nest_lock(&tbl->ws[i].q.lock, &tbl->slot_tbl_lock);
			max = READ_ONCE(tbl->max_slotid);
			for (i = 0; i <= max && test_bit(i, tbl->used_slots); i++)
				;	/* marked reads: a claimer sets bits without these locks */
			if (i <= max)
				for (i = 0; i < tbl->nws; i++)
					if (READ_ONCE(tbl->ws[i].q.qlen) && (i == 0 || !nfs4_slot_tbl_draining(tbl)))
						bad = true;
			for (i = tbl->nws; i-- > 0; )
				spin_unlock(&tbl->ws[i].q.lock);
			spin_unlock(&tbl->slot_tbl_lock);
		}
		WRITE_ONCE(slot_k2.gate, false);
		if (!quiet)
			atomic_long_inc(&slot_k2.n_mon_skip);
		else
			atomic_long_inc(&slot_k2.n_mon);
		if (bad)
			slot_k2_fail("lost wake: a waiter is queued beside a clear in-range bit", -1, -1);
		usleep_range(SLOT_TEST_K2_MON_PERIOD_US, 2 * SLOT_TEST_K2_MON_PERIOD_US);
	}
	complete(&th->done);
	return 0;
}

/*
 * H sampler: an owned slot's bit is never read clear.  The owner's count is odd from its own
 * to its release, and the release counts before anything can clear the bit, so a clear read
 * between two equal odd reads of the count is a violation.
 */
static int slot_k2_sampler_thread(void *data)
{
	struct slot_k2_thread *th = data;
	struct nfs4_slot_table *tbl = slot_k2.tbl;

	WRITE_ONCE(th->tsk, current);
	while (!READ_ONCE(slot_k2.stop)) {
		u32 l;

		for (l = 0; l < slot_k2.nslots; l++) {
			long s = atomic_long_read_acquire(&slot_k2.oseq[l]);
			bool set;

			if (!(s & 1))
				continue;
			set = test_bit(l, tbl->used_slots);
			smp_rmb();
			if (!set && atomic_long_read(&slot_k2.oseq[l]) == s)
				slot_k2_fail("H: an owned slot's bit read clear", l, -1);
			atomic_long_inc(&slot_k2.n_hsample);
		}
		slot_k2_poll();
	}
	complete(&th->done);
	return 0;
}

static void slot_k2_start(struct kunit *test, struct slot_k2_thread *th,
			  int (*fn)(void *), const char *name)
{
	init_completion(&th->done);
	KUNIT_ASSERT_FALSE(test, IS_ERR(kthread_run(fn, th, "%s", name)));
	slot_k2.started++;
}

/*
 * Start the K2 shape on @tbl of @nslots: @claimers (claimer 0 privileged), @changers,
 * a drainer, a monitor, an H sampler.
 */
static void slot_k2_launch(struct kunit *test, struct nfs4_slot_table *tbl, u32 nslots,
			   u32 claimers, u32 changers, bool hold)
{
	struct slot_k2_thread *th = slot_k2.th;
	u32 i;

	memset(&slot_k2, 0, sizeof(slot_k2));
	slot_k2.tbl = tbl;
	slot_k2.nslots = nslots;
	init_waitqueue_head(&slot_k2.hold_wq);
	slot_k2.hold = hold;
	slot_k2.nclaimers = claimers;
	slot_k2.wide = nslots > SLOT_TEST_K2_SLOTS;	/* K2W only: K2 and the stress shape keep 5 slots */
	slot_k2.nthreads = claimers + changers + SLOT_TEST_K2_OTHERS;
	th[claimers + changers].st = slot_test_task(test, claimers + changers + 1, true);
	for (i = 0; i < claimers; i++) {
		th[i].priv = i == 0;
		th[i].hold = hold && (i & 1);	/* half the claimers, never the privileged one */
		th[i].st = slot_test_task(test, i + 1, th[i].priv);
	}
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_k2_hook);
	for (i = 0; i < claimers; i++)
		slot_k2_start(test, &th[i], slot_k2_claimer_thread, "slot-k2-claim");
	for (; i < claimers + changers; i++)
		slot_k2_start(test, &th[i], slot_k2_changer_thread, "slot-k2-limit");
	slot_k2_start(test, &th[i], slot_k2_drainer_thread, "slot-k2-drain");
	slot_k2_start(test, &th[i + 1], slot_k2_monitor_thread, "slot-k2-mon");
	slot_k2_start(test, &th[i + 2], slot_k2_sampler_thread, "slot-k2-hsamp");
}

/* Stop and join the started threads (bounded); a second call does nothing. False: one did not end. */
static bool slot_k2_stop(void)
{
	bool joined = true;
	u32 i;

	WRITE_ONCE(slot_k2.stop, true);
	for (i = 0; i < slot_k2.started; i++)
		joined &= wait_for_completion_timeout(&slot_k2.th[i].done, SLOT_TEST_WAIT) > 0;
	slot_k2.started = 0;
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	return joined;
}

/*
 * K21: a drain with a signal pending returns -ERESTARTSYS only when it must wait, that is when a
 * slot is held; with every slot free it completes and leaves the signal pending.  Deterministic:
 * the K2 drainer holds a slot across each signalled drain for this reason.  The held-slot half
 * repeats K15; a drain that did not see the signal would sleep, so a failure there is a timeout.
 */
static void slot_k21_signalled_drain_needs_held_slot_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_SMALL);
	struct nfs4_slot *slot;

	allow_signal(SIGUSR1);
	send_sig(SIGUSR1, current, 0);
	KUNIT_EXPECT_EQ(test, nfs4_slot_tbl_drain(tbl, true), 0);
	KUNIT_EXPECT_TRUE(test, signal_pending(current));
	flush_signals(current);
	nfs4_slot_tbl_end_drain(tbl);

	slot = slot_test_claim(test, tbl);
	send_sig(SIGUSR1, current, 0);
	KUNIT_EXPECT_EQ(test, nfs4_slot_tbl_drain(tbl, true), -ERESTARTSYS);
	flush_signals(current);
	KUNIT_EXPECT_TRUE(test, nfs4_slot_tbl_draining(tbl));
	nfs4_slot_put(tbl, slot->slot_nr);
	nfs4_slot_tbl_end_drain(tbl);
	disallow_signal(SIGUSR1);
	slot_test_put_table(tbl);
}

/*
 * K2's forced hand-off: the timed run can end with no hand-off at 2 CPUs (n2-c2:
 * 3815 sleeps, 0 hand-offs in 5 s), so the ASSIGN oracle (H, ghost keep) is made
 * to run at least once, whatever the timing.  The run's threads are joined.  With
 * the K2 hook on, the test thread stands in for claimer 1, fills the table at its
 * full limit, parks claimer 2's request (a get on a full table) and puts one slot:
 * the put's serve must hand it to the waiter through nfs41_assign_slot (as G8).
 */
static void slot_k2_force_handoff(struct kunit *test, struct nfs4_slot_table *tbl)
{
	struct slot_k2_thread *me = &slot_k2.th[1], *w = &slot_k2.th[2];
	struct rpc_task *task = &w->st->task;
	struct nfs4_slot *held[SLOT_TEST_K2_SLOTS], *got;
	long ho0 = atomic_long_read(&slot_k2.n_ho_checked);
	u32 n = 0;

	static_assert(SLOT_TEST_K2_CLAIMERS >= 3);	/* claimers 1 and 2 are not privileged */
	slot_test_set_limit(tbl, slot_k2.nslots - 1);	/* the run left a random limit */
	WRITE_ONCE(me->tsk, current);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_k2_hook);
	for (; n < slot_k2.nslots; n++) {
		held[n] = nfs4_slot_claim(tbl, true);	/* FULL: never misses below the limit */
		KUNIT_EXPECT_NOT_NULL(test, held[n]);
		if (!held[n])
			goto out;
		slot_k2_resolve(held[n]->slot_nr, false);	/* the claim keeps its bit */
	}
	w->st->res.sr_slot = NULL;
	got = nfs4_slot_get(tbl, task, &w->st->args);	/* full: parks */
	KUNIT_EXPECT_NULL(test, got);
	if (got) {
		nfs4_slot_put(tbl, got->slot_nr);
		goto out;
	}
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(task));
	n--;
	nfs4_slot_put(tbl, held[n]->slot_nr);		/* the put hands its slot to the waiter */
	got = w->st->res.sr_slot;
	KUNIT_EXPECT_NOT_NULL(test, got);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(task));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&slot_k2.n_ho_checked), ho0 + 1);
	if (got)
		nfs4_slot_put(tbl, got->slot_nr);
	else if (RPC_IS_QUEUED(task))
		rpc_wake_up_queued_task(READ_ONCE(task->tk_waitqueue), task);
out:
	while (n)
		nfs4_slot_put(tbl, held[--n]->slot_nr);
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	WRITE_ONCE(me->tsk, NULL);
}

static void slot_k02_concurrent_lowest_free_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, SLOT_TEST_K2_SLOTS);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;

	long timed_ho;
	bool joined;

	slot_k2_launch(test, tbl, SLOT_TEST_K2_SLOTS, SLOT_TEST_K2_CLAIMERS, SLOT_TEST_K2_CHANGERS,
		       false);
	schedule_timeout_uninterruptible(SLOT_TEST_K2_RUN);
	joined = slot_k2_stop();
	KUNIT_EXPECT_TRUE(test, joined);
	timed_ho = atomic_long_read(&slot_k2.n_ho_checked);
	if (joined)
		slot_k2_force_handoff(test, tbl);

	kunit_info(test, "K2: hand-offs in the timed run %ld, forced %ld",
		   timed_ho, atomic_long_read(&slot_k2.n_ho_checked) - timed_ho);
	kunit_info(test, "K2: selections checked %ld, hand-offs checked %ld, crossed by an event %ld, skipped %ld, serve-bit skips %ld",
		   atomic_long_read(&slot_k2.n_select), atomic_long_read(&slot_k2.n_ho_checked),
		   atomic_long_read(&slot_k2.n_ho_crossed), atomic_long_read(&slot_k2.n_ho_skipped),
		   atomic_long_read(&slot_k2.n_servebit_skip));
	kunit_info(test, "K2: claims %ld, sleeps %ld, left unsent %ld, limit changes %ld, drains %ld (interrupted %ld), monitor checks %ld (skipped %ld)",
		   atomic_long_read(&slot_k2.n_claim), atomic_long_read(&slot_k2.n_sleep),
		   atomic_long_read(&slot_k2.n_leave), atomic_long_read(&slot_k2.n_limit),
		   atomic_long_read(&slot_k2.n_drain), atomic_long_read(&slot_k2.n_drain_intr),
		   atomic_long_read(&slot_k2.n_mon), atomic_long_read(&slot_k2.n_mon_skip));
	kunit_info(test, "K2: H samples %ld", atomic_long_read(&slot_k2.n_hsample));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&slot_k2.n_fail), 0L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&slot_k2.n_ho_skipped), 0L);
	KUNIT_EXPECT_GE(test, atomic_long_read(&slot_k2.n_ho_checked), (long)SLOT_TEST_K2_MIN_HANDOFFS);
	KUNIT_EXPECT_GT(test, atomic_long_read(&slot_k2.n_hsample), 0L);
	KUNIT_EXPECT_GE(test, atomic_long_read(&slot_k2.n_mon), (long)SLOT_TEST_K2_MIN_MON);
	KUNIT_EXPECT_GE(test, atomic_long_read(&slot_k2.n_drain), (long)SLOT_TEST_K2_MIN_DRAINS);
	KUNIT_EXPECT_GE(test, atomic_long_read(&slot_k2.n_drain_intr), 1L);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_tbl_draining(tbl));
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * K2W: the K2 oracle (P-low at every claim and hand-off, K3 and H at every own and
 * hand-off, the H sampler, the lost-wake monitor) on a 128-slot table, two words,
 * with 64 claimers: the table runs full and not full as the limit moves. Odd claimers
 * keep each slot until a claimer is queued and the slot can be handed off (bounded:
 * slot_k2_hold()), so a release finds a waiter and every run hands off.
 * Hand-offs: 64 claimers + 4 > SLOT_TEST_K2_THREADS, so a parked claimer polls
 * its wake a tick at a time (slot_k2_poll). Back-to-back drains (drain, pause,
 * end, pause, drain) then keep DRAINING set at nearly every tick: each end of
 * drain woke ~62 claimers that re-park on the drain queue at their next tick
 * (sleeps ~= 62 x drains), and a drain refuses every non-privileged hand-off
 * (nfs4_slot_eligible, B20), so the run saw 0-1. So K2W (slot_k2.wide) leaves
 * SLOT_TEST_K2W_QUIET_MS with no drain after each end, and every other limit
 * is below SLOT_TEST_K2W_LOW (16 slots for 63 non-privileged claimers, the
 * rest still uniform over both words): with more claimers holding (preempted
 * in their hold) than slots, a claim parks, and each release while one is
 * parked hands to it (every turn in this suite).
 */
/*
 * G (gated get, stripe pick): directed cases for nfs4_slot_get() and the hand-off
 * stripe choice. One thread; a hook counts claim passes and stands in for the
 * racing side at one point.
 */
enum { SLOT_G_NONE, SLOT_G_PUB_CLEAR, SLOT_G_SCAN_SET, SLOT_G_PUB_DRAIN, SLOT_G_ELIG_JOIN };
static atomic_t slot_g_scans;
static struct slot_test_task *slot_g_joiner;
static int slot_g_mode;
static u32 slot_g_bit;
static struct nfs4_slot *slot_g_nested;

static void slot_g_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point == NFS4_SLOT_HOOK_CLAIM_SCAN)
		atomic_inc(&slot_g_scans);
	else if ((point == NFS4_SLOT_HOOK_PUBLISH || point == NFS4_SLOT_HOOK_PARK_ADDED) &&
		 slot_g_mode == SLOT_G_PUB_CLEAR) {	/* locked or lock-free park, before its publish */
		slot_g_mode = SLOT_G_NONE;
		slot_test_free(tbl, slot_g_bit);	/* a put whose serve read no waiter (B8, B-L1: listed) */
	} else if (point == NFS4_SLOT_HOOK_PUBLISH && slot_g_mode == SLOT_G_PUB_DRAIN) {
		slot_g_mode = SLOT_G_NONE;
		set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);	/* a drain starts after the joiner's check */
	} else if (point == NFS4_SLOT_HOOK_AFTER_ELIGIBLE && slot_g_mode == SLOT_G_ELIG_JOIN) {
		slot_g_mode = SLOT_G_NONE;	/* a get joins inside a put's offer window */
		WARN_ON(!nfs4_slot_sleep(tbl, &slot_g_joiner->task, &slot_g_joiner->args, &(bool){ true }));
	} else if (point == NFS4_SLOT_HOOK_AFTER_SCAN && slot_g_mode == SLOT_G_SCAN_SET) {
		slot_g_mode = SLOT_G_NONE;
		slot_g_nested = nfs4_slot_claim(tbl, false);	/* another claimer, between this take and its set */
	}
}

static void slot_g_arm(struct kunit *test, int mode, u32 bit)
{
	atomic_set(&slot_g_scans, 0);
	slot_g_mode = mode;
	slot_g_bit = bit;
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_g_hook);
}

static void slot_g_disarm(void)
{
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
}

/* The release path: hand off, else give the bit back. */
static void slot_g_release(struct nfs4_slot_table *tbl, struct nfs4_slot *slot)
{
	if (!nfs4_slot_offer(tbl, slot))
		nfs4_slot_put(tbl, slot->slot_nr);
}

/* Waiters on stripe @i: listed (qlen) plus lock-free parks not yet absorbed (ws->in). */
static u32 slot_g_depth(struct nfs4_slot_table *tbl, u32 i)
{
	struct llist_node *n;
	u32 k = READ_ONCE(tbl->ws[i].q.qlen);

	llist_for_each(n, READ_ONCE(tbl->ws[i].in.first))
		k++;
	return k;
}

static u32 slot_g_local_stripe(struct nfs4_slot_table *tbl)
{
	return NFS4_SLOT_WS_CPU0 + raw_smp_processor_id() % (tbl->nws - NFS4_SLOT_WS_CPU0);
}

/* Queue @st on stripe @i as a sleeper from that stripe's CPU would be. */
static void slot_g_queue_on(struct nfs4_slot_table *tbl, struct slot_test_task *st, u32 i)
{
	spin_lock(&tbl->ws[i].q.lock);
	rpc_sleep_on_locked(&tbl->ws[i].q, &st->task, NULL);
	set_bit(i, &tbl->waiters);
	spin_unlock(&tbl->ws[i].q.lock);
}

/*
 * tl10: the lock-free park (nfs4_slot_park_task) never takes a park back on
 * supply: it hands from the free stacks to the stripe head.
 * K-L1: slot_tl10_nput idle puts land between task A's llist_add and its
 * publish (waiters still 0, so the ids are only listed). A's supply check must
 * hand one to A: the sleep returns true, A is not queued and owns a slot.
 * K-S (the tl8b stranding order): with B set, B parks on the same stripe
 * inside A's park, after A's publish and before A's supply check, so B checks
 * first. B's hand must serve A (the head) and then B: no member stays parked
 * beside a free slot.
 */
static struct slot_test_task *slot_tl10_a, *slot_tl10_b;
static unsigned int slot_tl10_nput;

static void slot_tl10_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	struct slot_test_task *b;
	unsigned int id;

	if (!slot_tl10_a || arg != &slot_tl10_a->task)
		return;
	if (point == NFS4_SLOT_HOOK_PARK_ADDED) {
		for (id = 0; id < slot_tl10_nput; id++)
			KUNIT_EXPECT_TRUE(kunit_get_current_test(), nfs4_slot_put(tbl, id));	/* idle */
	} else if (point == NFS4_SLOT_HOOK_PARK_PUBLISHED && slot_tl10_b) {
		b = slot_tl10_b;
		slot_tl10_b = NULL;
		KUNIT_EXPECT_TRUE(kunit_get_current_test(),
				  nfs4_slot_sleep(tbl, &b->task, &b->args, &(bool){ true }));
	}
}

static void slot_tl10_run(struct kunit *test, unsigned int n)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, n);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct slot_test_task *b = n > 1 ? slot_test_task(test, 2, false) : NULL;
	unsigned int k;

	for (k = 0; k < n; k++)
		slot_test_claim(test, tbl);
	slot_tl10_a = a;
	slot_tl10_b = b;
	slot_tl10_nput = n;
	migrate_disable();			/* A and B on one stripe */
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_tl10_hook);
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &a->task, &a->args, &(bool){ true }));
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	migrate_enable();
	slot_tl10_a = NULL;
	KUNIT_EXPECT_NULL(test, slot_tl10_b);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&a->task));	/* handed, not taken back */
	KUNIT_EXPECT_NOT_NULL(test, a->res.sr_slot);
	if (b) {
		KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&b->task));
		KUNIT_EXPECT_NOT_NULL(test, b->res.sr_slot);
		KUNIT_EXPECT_PTR_NE(test, a->res.sr_slot, b->res.sr_slot);
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_TRUE(test, llist_empty(&tbl->ws[slot_g_local_stripe(tbl)].in));
	KUNIT_EXPECT_EQ(test, tbl->ws[slot_g_local_stripe(tbl)].q.qlen, 0U);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));	/* every slot is owned: none free beside a waiter */
	for (k = 0; k < n; k++)
		nfs4_slot_put(tbl, k);
	slot_test_put_table(tbl);
}

static void slot_tl10_kl1_put_before_publish_test(struct kunit *test)
{
	slot_tl10_run(test, 1);
}

static void slot_tl10_ks_second_parker_checks_first_test(struct kunit *test)
{
	slot_tl10_run(test, 2);
}

/*
 * tl11 sa_highest (the cached sa_highest_slotid). K-SA1: a claim above the
 * cache raises it. K-SA2: a rescan after puts lowers it to the highest used
 * slot. K-SA3: a claim between the rescan's first scan and its cmpxchg down
 * (it reads the old, higher cache and does not raise) ends with sa_highest >=
 * its id: the rescan's second scan covers it. (Mutation, second scan
 * removed: K-SA3 red.)
 */
static void slot_sa_claim_all(struct kunit *test, struct nfs4_slot_table *tbl,
			      unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		slot_test_claim(test, tbl);
	KUNIT_ASSERT_NULL(test, nfs4_slot_claim(tbl, false));
}

static void slot_tl11_sa_claim_raises_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 4);

	nfs4_slot_sa_rescan(tbl);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->sa_highest), 0U);
	slot_sa_claim_all(test, tbl, 4);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->sa_highest), 3U);
	KUNIT_EXPECT_EQ(test, nfs4_slot_sa_highest(tbl, 1), 3U);
	slot_test_put_table(tbl);
}

static void slot_tl11_sa_rescan_lowers_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 4);

	slot_sa_claim_all(test, tbl, 4);
	nfs4_slot_put(tbl, 3);
	nfs4_slot_put(tbl, 2);
	nfs4_slot_put(tbl, 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->sa_highest), 3U);	/* puts never lower */
	nfs4_slot_sa_rescan(tbl);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->sa_highest), 0U);
	KUNIT_EXPECT_EQ(test, nfs4_slot_sa_highest(tbl, 2), 2U);	/* >= own */
	nfs4_slot_put(tbl, 0);
	nfs4_slot_sa_rescan(tbl);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->sa_highest), 0U);	/* empty scans as 0 */
	slot_test_put_table(tbl);
}

/*
 * r1relax gate (design step 1): a release hands only on a hand turn (every
 * eighth pass of the CPU's cursor, or a published privileged waiter); else
 * nfs4_slot_put() pushes it and arms the sweep. These cases clear
 * nfs4_slot_kunit_every_turn (the suite init sets it for the older cases).
 * GT1 a non-turn offer hands nothing and the id goes to a fresh claim; GT2 a
 * turn hands across stripes; GT3 the sweep serves a waiter stranded when
 * traffic stops; GT4 a privileged waiter is never gated; GT5 drain and
 * destroy with the sweep armed leave it cancelled; GT6 with a waiter on every
 * CPU stripe and the sweep held off, turns alone serve the last stripe's head
 * within 8 * (nws - NFS4_SLOT_WS_CPU0) passes; GT7 sa_highest after a lower
 * never drops below a held id; GT8 (M1) a turn hands its own slot only and
 * leaves the rest to the sweep, though free ids are listed.
 */
static void slot_ns_put_all(struct nfs4_slot_table *tbl, u32 n);

static struct nfs4_slot_table *slot_gt_table(struct kunit *test, u32 slots,
					     struct nfs4_slot **held)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, slots);
	u32 i;

	WRITE_ONCE(nfs4_slot_kunit_every_turn, false);
	for (i = 0; i < slots; i++)
		held[i] = slot_test_claim(test, tbl);
	return tbl;
}

/* Release @slot on pass @pass of this CPU's cursor (pass % 8 == 0: a turn). */
static bool slot_gt_release(struct nfs4_slot_table *tbl, struct nfs4_slot *slot, u32 pass)
{
	bool handed;

	migrate_disable();
	this_cpu_write(nfs4_slot_offer_cursor, pass - 1);
	handed = nfs4_slot_offer(tbl, slot);
	migrate_enable();
	if (!handed)
		nfs4_slot_put(tbl, slot->slot_nr);
	return handed;
}

static bool slot_gt_wait_served(struct slot_test_task *st)
{
	unsigned long end = jiffies + SLOT_TEST_WAIT;

	while (!READ_ONCE(st->res.sr_slot) && time_before(jiffies, end))
		msleep(1);
	return !!READ_ONCE(st->res.sr_slot);
}

static void slot_gt_finish(struct nfs4_slot_table *tbl, u32 n)
{
	nfs4_slot_tbl_wake_all(tbl);
	slot_ns_put_all(tbl, n);
	slot_test_put_table(tbl);
}

static void slot_gt1_non_turn_pushes_test(struct kunit *test)
{
	struct nfs4_slot *h[2], *s;
	struct nfs4_slot_table *tbl = slot_gt_table(test, 2, h);
	struct slot_test_task *w = slot_test_task(test, 1, false);

	slot_g_queue_on(tbl, w, NFS4_SLOT_WS_CPU0);
	set_bit(NFS4_SLOT_SWEEP_ARMED, &tbl->sweep_armed);	/* no sweep: the push stays */
	KUNIT_EXPECT_FALSE(test, slot_gt_release(tbl, h[0], 1));
	KUNIT_EXPECT_NULL(test, w->res.sr_slot);
	s = nfs4_slot_claim(tbl, false);			/* a fresh claim takes the pushed id */
	KUNIT_EXPECT_PTR_EQ(test, s, h[0]);
	clear_bit(NFS4_SLOT_SWEEP_ARMED, &tbl->sweep_armed);
	slot_gt_finish(tbl, 2);
}

static void slot_gt2_turn_hands_test(struct kunit *test)
{
	struct nfs4_slot *h[2];
	struct nfs4_slot_table *tbl = slot_gt_table(test, 2, h);
	struct slot_test_task *w = slot_test_task(test, 1, false);

	slot_g_queue_on(tbl, w, tbl->nws - 1);		/* the last stripe: any rotor reaches it */
	KUNIT_EXPECT_TRUE(test, slot_gt_release(tbl, h[0], 8));
	KUNIT_EXPECT_PTR_EQ(test, w->res.sr_slot, h[0]);
	slot_gt_finish(tbl, 2);
}

static void slot_gt3_sweep_strand_test(struct kunit *test)
{
	struct nfs4_slot *h[2];
	struct nfs4_slot_table *tbl = slot_gt_table(test, 2, h);
	struct slot_test_task *w = slot_test_task(test, 1, false);

	slot_g_queue_on(tbl, w, NFS4_SLOT_WS_CPU0);
	KUNIT_EXPECT_FALSE(test, slot_gt_release(tbl, h[0], 1));	/* then no traffic */
	KUNIT_EXPECT_TRUE(test, slot_gt_wait_served(w));
	slot_gt_finish(tbl, 2);
}

static void slot_gt4_priv_not_gated_test(struct kunit *test)
{
	struct nfs4_slot *h[2];
	struct nfs4_slot_table *tbl = slot_gt_table(test, 2, h);
	struct slot_test_task *p = slot_test_task(test, 1, true);

	slot_g_queue_on(tbl, p, NFS4_SLOT_WS_PRIV);
	set_bit(NFS4_SLOT_SWEEP_ARMED, &tbl->sweep_armed);	/* only the release can serve */
	KUNIT_EXPECT_TRUE(test, slot_gt_release(tbl, h[0], 1));
	KUNIT_EXPECT_PTR_EQ(test, p->res.sr_slot, h[0]);
	clear_bit(NFS4_SLOT_SWEEP_ARMED, &tbl->sweep_armed);
	slot_gt_finish(tbl, 2);
}

static void slot_gt5_drain_destroy_armed_test(struct kunit *test)
{
	struct nfs4_slot *h[2];
	struct nfs4_slot_table *tbl = slot_gt_table(test, 2, h);
	struct slot_test_task *w = slot_test_task(test, 1, false);

	slot_g_queue_on(tbl, w, NFS4_SLOT_WS_CPU0);
	slot_gt_release(tbl, h[0], 1);			/* arms the sweep */
	nfs4_slot_tbl_wake_all(tbl);			/* the sweep now finds no waiter */
	slot_ns_put_all(tbl, 2);
	KUNIT_EXPECT_EQ(test, nfs4_slot_tbl_drain(tbl, true), 0);
	KUNIT_EXPECT_FALSE(test, test_bit(NFS4_SLOT_SWEEP_ARMED, &tbl->sweep_armed));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&tbl->sweep));
	nfs4_slot_tbl_end_drain(tbl);
	h[0] = slot_test_claim(test, tbl);
	w = slot_test_task(test, 2, false);
	slot_g_queue_on(tbl, w, NFS4_SLOT_WS_CPU0);
	slot_gt_release(tbl, h[0], 1);			/* armed again; destroy cancels it */
	slot_gt_finish(tbl, 2);
	KUNIT_EXPECT_FALSE(test, test_bit(NFS4_SLOT_SWEEP_ARMED, &tbl->sweep_armed));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&tbl->sweep));
}

static void slot_gt6_starvation_bound_test(struct kunit *test)
{
	struct nfs4_slot *h[2];
	struct nfs4_slot_table *tbl = slot_gt_table(test, 2, h);
	u32 ncpu = tbl->nws - NFS4_SLOT_WS_CPU0, bound = 8 * ncpu, pass, i;
	struct slot_test_task *w = NULL, *x;

	for (i = NFS4_SLOT_WS_CPU0; i < tbl->nws; i++) {	/* a waiter on every CPU stripe */
		x = slot_test_task(test, i + 1, false);
		slot_g_queue_on(tbl, x, i);
		w = x;					/* the target: the last stripe's head */
	}
	x = slot_test_task(test, tbl->nws + 1, false);
	slot_g_queue_on(tbl, x, NFS4_SLOT_WS_CPU0);	/* depth 2 on the first stripe */
	set_bit(NFS4_SLOT_SWEEP_ARMED, &tbl->sweep_armed);	/* no sweep: turns alone serve */
	for (pass = 1; pass <= bound; pass++) {
		if (!slot_gt_release(tbl, h[0], pass))
			h[0] = nfs4_slot_claim(tbl, false);	/* pushed: the next request takes it back */
		/* handed: its waiter runs and releases h[0] on a later pass */
		if (!h[0] || READ_ONCE(w->res.sr_slot))
			break;
	}
	KUNIT_EXPECT_NOT_NULL(test, h[0]);
	KUNIT_EXPECT_NOT_NULL(test, READ_ONCE(w->res.sr_slot));
	KUNIT_EXPECT_LE(test, pass, bound);
	clear_bit(NFS4_SLOT_SWEEP_ARMED, &tbl->sweep_armed);
	slot_gt_finish(tbl, 2);
}

/* GT8: hands seen in the releasing thread (the sweep's run in a kworker) */
static struct task_struct *slot_gt8_self;
static atomic_t slot_gt8_hands, slot_gt8_locks;

static void slot_gt8_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (current != READ_ONCE(slot_gt8_self))
		return;
	if (point == NFS4_SLOT_HOOK_ASSIGN)
		atomic_inc(&slot_gt8_hands);
	else if (point == NFS4_SLOT_HOOK_HAND_LOCKED)
		atomic_inc(&slot_gt8_locks);
}

static void slot_gt8_turn_hands_one_test(struct kunit *test)
{
	struct nfs4_slot *h[4];
	struct nfs4_slot_table *tbl = slot_gt_table(test, 4, h);
	struct slot_test_task *w[3];
	u32 k;

	nfs4_slot_put(tbl, h[1]->slot_nr);		/* free supply, listed: no waiter yet */
	nfs4_slot_put(tbl, h[2]->slot_nr);
	for (k = 0; k < 3; k++) {
		w[k] = slot_test_task(test, k + 1, false);
		slot_g_queue_on(tbl, w[k], NFS4_SLOT_WS_CPU0);
	}
	atomic_set(&slot_gt8_hands, 0);
	WRITE_ONCE(slot_gt8_self, current);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_gt8_hook);
	KUNIT_EXPECT_TRUE(test, slot_gt_release(tbl, h[0], 8));	/* a turn */
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	WRITE_ONCE(slot_gt8_self, NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_gt8_hands), 1);	/* its own slot, no pull */
	KUNIT_EXPECT_PTR_EQ(test, w[0]->res.sr_slot, h[0]);
	/* no other release follows: only the sweep the turn armed can serve these */
	KUNIT_EXPECT_TRUE(test, slot_gt_wait_served(w[1]));
	KUNIT_EXPECT_TRUE(test, slot_gt_wait_served(w[2]));
	slot_gt_finish(tbl, 4);
}

/*
 * GT8b (M1 across stripes): one waiter on the turn's first stripe (the rotor
 * stripe of pass 8) and two on the next, two ids listed by earlier puts. The
 * turn hands its own slot on the first stripe and stops at the stripe-loop
 * top (nfs4_slot_hand: capped && !n): one ASSIGN and one stripe lock in the
 * releasing thread; the armed sweep serves the next stripe's two with no
 * further release. Mutation: remove the loop-top break -> the turn locks the
 * next stripe too (2 locks), red; remove the in-stripe cap as well -> 2+
 * hands in the releasing thread, red.
 */
static void slot_gt8b_turn_cap_across_stripes_test(struct kunit *test)
{
	struct nfs4_slot *h[4];
	struct nfs4_slot_table *tbl = slot_gt_table(test, 4, h);
	u32 ncpu = tbl->nws - NFS4_SLOT_WS_CPU0, a, b;
	struct slot_test_task *w[3];
	u32 k;

	if (ncpu < 2) {
		slot_gt_finish(tbl, 4);
		kunit_skip(test, "needs two CPU stripes");
	}
	a = NFS4_SLOT_WS_CPU0 + (8 >> 3) % ncpu;	/* slot_gt_release(.., 8): the rotor after its pass */
	b = NFS4_SLOT_WS_CPU0 + (a - NFS4_SLOT_WS_CPU0 + 1) % ncpu;
	nfs4_slot_put(tbl, h[1]->slot_nr);		/* free supply, listed: no waiter yet */
	nfs4_slot_put(tbl, h[2]->slot_nr);
	for (k = 0; k < 3; k++) {
		w[k] = slot_test_task(test, k + 1, false);
		slot_g_queue_on(tbl, w[k], k ? b : a);
	}
	atomic_set(&slot_gt8_hands, 0);
	atomic_set(&slot_gt8_locks, 0);
	WRITE_ONCE(slot_gt8_self, current);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_gt8_hook);
	KUNIT_EXPECT_TRUE(test, slot_gt_release(tbl, h[0], 8));	/* a turn */
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	WRITE_ONCE(slot_gt8_self, NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_gt8_hands), 1);	/* its own slot, first stripe */
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_gt8_locks), 1);	/* the next stripe never locked */
	KUNIT_EXPECT_PTR_EQ(test, w[0]->res.sr_slot, h[0]);
	/* no other release follows: only the sweep the turn armed can serve these */
	KUNIT_EXPECT_TRUE(test, slot_gt_wait_served(w[1]));
	KUNIT_EXPECT_TRUE(test, slot_gt_wait_served(w[2]));
	slot_gt_finish(tbl, 4);
}

static void slot_gt7_sa_after_lower_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 8);
	u32 i;

	slot_sa_claim_all(test, tbl, 8);
	spin_lock(&tbl->slot_tbl_lock);
	nfs4_slot_lower_begin(tbl);
	spin_unlock(&tbl->slot_tbl_lock);
	for (i = 7; i > 3; i--)
		nfs4_slot_put(tbl, i);
	nfs4_slot_put(tbl, 2);				/* 3 stays held */
	spin_lock(&tbl->slot_tbl_lock);
	nfs4_slot_lower_end(tbl);
	spin_unlock(&tbl->slot_tbl_lock);
	WRITE_ONCE(tbl->sa_highest_stamp, jiffies - 2 * NFS4_SLOT_SA_HOLD);
	KUNIT_EXPECT_EQ(test, nfs4_slot_sa_highest(tbl, 0), 3U);	/* <= 3, never below held 3 */
	nfs4_slot_put(tbl, 3);
	WRITE_ONCE(tbl->sa_highest_stamp, jiffies - 2 * NFS4_SLOT_SA_HOLD);
	KUNIT_EXPECT_EQ(test, nfs4_slot_sa_highest(tbl, 0), 1U);
	slot_ns_put_all(tbl, 8);
	slot_test_put_table(tbl);
}

static struct nfs4_slot *slot_sa3_slot;
static bool slot_sa3_armed;

static void slot_sa3_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point != NFS4_SLOT_HOOK_SA_SCANNED || !slot_sa3_armed)
		return;
	slot_sa3_armed = false;
	slot_sa3_slot = nfs4_slot_claim(tbl, false);	/* reads the old cache: no raise */
}

static void slot_tl11_sa_claim_between_scans_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 4);

	slot_sa_claim_all(test, tbl, 4);
	nfs4_slot_put(tbl, 3);
	nfs4_slot_put(tbl, 2);
	nfs4_slot_put(tbl, 1);
	slot_sa3_slot = NULL;
	slot_sa3_armed = true;
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_sa3_hook);
	nfs4_slot_sa_rescan(tbl);
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	KUNIT_EXPECT_FALSE(test, slot_sa3_armed);
	KUNIT_ASSERT_NOT_NULL(test, slot_sa3_slot);
	KUNIT_EXPECT_GT(test, slot_sa3_slot->slot_nr, 0U);
	KUNIT_EXPECT_GE(test, READ_ONCE(tbl->sa_highest), slot_sa3_slot->slot_nr);
	slot_test_put_table(tbl);
}

/*
 * G1: a stale waiters bit with a slot free: the gated get takes the sleep path,
 * whose rescan finds the free slot, clears the stale bit, and the get claims
 * (one pass, no livelock). A privileged get ignores the gate.
 */
static void slot_g1_gate_stale_bit_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 4);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct slot_test_task *p = slot_test_task(test, 2, true);
	struct nfs4_slot *slot;
	u32 i;

	migrate_disable();
	i = slot_g_local_stripe(tbl);
	set_bit(i, &tbl->waiters);
	slot_g_arm(test, SLOT_G_NONE, 0);
	slot = nfs4_slot_get(tbl, &a->task, &a->args);
	slot_g_disarm();
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, 0U);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&a->task));
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 0);	/* tl7: no gate, a pop, no scan */
	clear_bit(i, &tbl->waiters);

	set_bit(NFS4_SLOT_WS_CPU0, &tbl->waiters);	/* stale again: the privileged get claims at once */
	slot_g_arm(test, SLOT_G_NONE, 0);
	slot = nfs4_slot_get(tbl, &p->task, &p->args);
	slot_g_disarm();
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 0);	/* tl7: hwm bump, no scan */
	KUNIT_EXPECT_TRUE(test, test_bit(NFS4_SLOT_WS_CPU0, &tbl->waiters));	/* no sleep ran */
	clear_bit(NFS4_SLOT_WS_CPU0, &tbl->waiters);
	nfs4_slot_put(tbl, 0);
	nfs4_slot_put(tbl, 1);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * G2: a full table with a queued waiter: a new get queues behind it with no
 * claim pass, and each release hands its slot down the queue in order with the
 * bit left set and no pass. The last release gives the bit back.
 */
static void slot_g2_gate_queues_behind_waiter_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct slot_test_task *b = slot_test_task(test, 2, false);
	struct nfs4_slot *slot = slot_test_claim(test, tbl);

	slot_g_arm(test, SLOT_G_NONE, 0);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &a->task, &a->args));	/* tl7: empty lists, hwm at the bound: no scan */
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 0);
	KUNIT_ASSERT_TRUE(test, RPC_IS_QUEUED(&a->task));
	atomic_set(&slot_g_scans, 0);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &b->task, &b->args));	/* tl7: no gate; the pop misses, no scan */
	KUNIT_ASSERT_TRUE(test, RPC_IS_QUEUED(&b->task));
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 0);

	slot_g_release(tbl, slot);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 0);
	KUNIT_ASSERT_NOT_NULL(test, a->res.sr_slot);
	KUNIT_EXPECT_EQ(test, a->res.sr_slot->slot_nr, 0U);
	KUNIT_EXPECT_TRUE(test, nfs4_test_locked_slot(tbl, 0));
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&b->task));
	slot_g_release(tbl, a->res.sr_slot);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 0);
	KUNIT_ASSERT_NOT_NULL(test, b->res.sr_slot);
	KUNIT_EXPECT_EQ(test, b->res.sr_slot->slot_nr, 0U);
	slot_g_release(tbl, b->res.sr_slot);
	slot_g_disarm();
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * B-3a under TB: a get behind a waiter on its stripe parks behind it. A bit
 * <= max that reads clear is supply (the bitmap is the free list): the park's
 * P3 serves the stripe HEAD with it, never the joiner, so FIFO holds and no
 * member is stranded beside a free slot. The next release serves the joiner.
 */
/* A bare bit set or clear standing in for a claim or put: D (tbl->pc->inuse) moves with it. */
static void slot_test_bit(struct nfs4_slot_table *tbl, u32 id, bool set)
{
	if (set) {
		WARN_ON(test_and_set_bit(id, tbl->used_slots));
		this_cpu_inc(tbl->pc->inuse);
	} else {
		WARN_ON(!test_and_clear_bit(id, tbl->used_slots));
		this_cpu_dec(tbl->pc->inuse);
	}
}

static void slot_b3a_park_behind_waiter_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct slot_test_task *b = slot_test_task(test, 2, false);
	struct nfs4_slot *s0 = slot_test_claim(test, tbl);
	struct nfs4_slot *s1 = slot_test_claim(test, tbl);
	u32 i = slot_g_local_stripe(tbl);

	slot_g_queue_on(tbl, a, i);			/* the stripe's first member */
	slot_test_bit(tbl, 1, false);			/* a put's clear, before its waiters read */
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &b->task, &b->args, &(bool){ true }));
	KUNIT_ASSERT_TRUE(test, RPC_IS_QUEUED(&b->task));
	KUNIT_ASSERT_NOT_NULL(test, a->res.sr_slot);	/* P3: the head takes the clear bit */
	KUNIT_EXPECT_EQ(test, a->res.sr_slot->slot_nr, 1U);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&a->task));
	KUNIT_EXPECT_EQ(test, slot_g_depth(tbl, i), 1U);	/* b alone on the stripe */
	KUNIT_EXPECT_NULL(test, b->res.sr_slot);
	slot_g_release(tbl, s0);
	KUNIT_ASSERT_NOT_NULL(test, b->res.sr_slot);
	KUNIT_EXPECT_EQ(test, b->res.sr_slot->slot_nr, 0U);
	(void)s1;					/* its bit was cleared bare above */
	slot_g_release(tbl, a->res.sr_slot);
	slot_g_release(tbl, b->res.sr_slot);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * B-3a: the joiner does not rely on the first member: once that one leaves the
 * queue (a signal), the next release still serves the joiner, and the stripe's
 * waiters bit clears when its queue empties.
 */
static void slot_b3a_first_member_leaves_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct slot_test_task *b = slot_test_task(test, 2, false);
	struct nfs4_slot *s0 = slot_test_claim(test, tbl);
	struct nfs4_slot *s1 = slot_test_claim(test, tbl);
	u32 i = slot_g_local_stripe(tbl);

	slot_g_queue_on(tbl, a, i);
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &b->task, &b->args, &(bool){ true }));
	rpc_wake_up_queued_task(&tbl->ws[i].q, &a->task);	/* a leaves */
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&a->task));
	slot_g_release(tbl, s1);
	KUNIT_EXPECT_NULL(test, a->res.sr_slot);
	KUNIT_ASSERT_NOT_NULL(test, b->res.sr_slot);
	KUNIT_EXPECT_EQ(test, b->res.sr_slot->slot_nr, 1U);
	KUNIT_EXPECT_FALSE(test, test_bit(i, &tbl->waiters));
	slot_g_release(tbl, b->res.sr_slot);
	slot_g_release(tbl, s0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * B-3a is for non-privileged parks only: a privileged get behind a privileged
 * waiter still rescans, and so finds a slot a put's window left free.
 */
static void slot_b3a_priv_rescans_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *a = slot_test_task(test, 1, true);
	struct slot_test_task *b = slot_test_task(test, 2, true);
	struct nfs4_slot *s0 = slot_test_claim(test, tbl);
	struct nfs4_slot *s1 = slot_test_claim(test, tbl);

	slot_g_queue_on(tbl, a, NFS4_SLOT_WS_PRIV);
	slot_test_free(tbl, 1);	/* tl7: the put's window, after its push, before its waiters read */
	KUNIT_EXPECT_FALSE(test, nfs4_slot_sleep(tbl, &b->task, &b->args, &(bool){ true }));
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&b->task));
	s1 = nfs4_slot_claim_locked(tbl);		/* b's retry takes the listed id */
	KUNIT_ASSERT_NOT_NULL(test, s1);
	KUNIT_EXPECT_EQ(test, s1->slot_nr, 1U);
	slot_g_release(tbl, s0);
	KUNIT_ASSERT_NOT_NULL(test, a->res.sr_slot);
	slot_g_release(tbl, a->res.sr_slot);
	slot_g_release(tbl, s1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * B-3a: a drain starts after the joiner read DRAINING clear: the joiner parks
 * behind the first member, a put during the drain serves neither, and
 * end_drain serves them in queue order, lowest slot first.
 */
static void slot_b3a_drain_stale_join_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct slot_test_task *b = slot_test_task(test, 2, false);
	struct nfs4_slot *s0 = slot_test_claim(test, tbl);
	struct nfs4_slot *s1 = slot_test_claim(test, tbl);
	u32 i = slot_g_local_stripe(tbl);

	slot_g_queue_on(tbl, a, i);
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &b->task, &b->args, &(bool){ true }));
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);	/* a drain starts after the joiner's park re-check */
	KUNIT_EXPECT_EQ(test, slot_g_depth(tbl, i), 2U);
	slot_g_release(tbl, s1);
	slot_g_release(tbl, s0);
	KUNIT_EXPECT_NULL(test, a->res.sr_slot);
	KUNIT_EXPECT_NULL(test, b->res.sr_slot);
	nfs4_slot_tbl_end_drain(tbl);
	KUNIT_ASSERT_NOT_NULL(test, a->res.sr_slot);
	KUNIT_ASSERT_NOT_NULL(test, b->res.sr_slot);
	KUNIT_EXPECT_EQ(test, a->res.sr_slot->slot_nr, 0U);
	KUNIT_EXPECT_EQ(test, b->res.sr_slot->slot_nr, 1U);
	slot_g_release(tbl, a->res.sr_slot);
	slot_g_release(tbl, b->res.sr_slot);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * B-3a: a raise while a joiner is parked behind a waiter (OB8): the raise's
 * held serve hands the new slot to the first member; the next release serves
 * the joiner.
 */
static void slot_b3a_raise_while_parked_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct slot_test_task *b = slot_test_task(test, 2, false);
	struct nfs4_slot *s0;
	u32 i;

	slot_test_set_limit(tbl, 0);
	KUNIT_ASSERT_EQ(test, READ_ONCE(tbl->max_slotid), 0U);
	s0 = slot_test_claim(test, tbl);
	/*
	 * The lower above sleeps (synchronize_rcu), so the thread may resume
	 * on another CPU; and across stripes the serve order is not FIFO. Pin
	 * the joiner to a's stripe so both park on one stripe, behind a.
	 */
	migrate_disable();
	i = slot_g_local_stripe(tbl);
	slot_g_queue_on(tbl, a, i);
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &b->task, &b->args, &(bool){ true }));
	migrate_enable();
	KUNIT_ASSERT_EQ(test, READ_ONCE(tbl->waiters), BIT(i));	/* premise: one stripe (B-3a) */
	slot_test_set_limit(tbl, 1);				/* a raise: held serve */
	KUNIT_ASSERT_EQ(test, READ_ONCE(tbl->max_slotid), 1U);
	KUNIT_ASSERT_NOT_NULL(test, a->res.sr_slot);
	KUNIT_EXPECT_EQ(test, a->res.sr_slot->slot_nr, 1U);
	KUNIT_EXPECT_NULL(test, b->res.sr_slot);
	slot_g_release(tbl, s0);
	KUNIT_ASSERT_NOT_NULL(test, b->res.sr_slot);
	KUNIT_EXPECT_EQ(test, b->res.sr_slot->slot_nr, 0U);
	slot_g_release(tbl, a->res.sr_slot);
	slot_g_release(tbl, b->res.sr_slot);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * B-3a with a real put: a get joins the stripe inside the put's offer window
 * (after the eligibility read, before the assign). The put hands its slot to
 * the first member, the next put to the joiner: queue order, no lost wake.
 * The table is full at the join, so this does not discriminate the skipped
 * rescan (slot_b3a_park_behind_waiter_test does).
 */
static void slot_b3a_join_in_put_window_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct slot_test_task *b = slot_test_task(test, 2, false);
	u32 i = slot_g_local_stripe(tbl);

	slot_test_claim(test, tbl);
	slot_test_claim(test, tbl);
	slot_g_queue_on(tbl, a, i);
	slot_g_joiner = b;
	slot_g_arm(test, SLOT_G_ELIG_JOIN, 0);
	nfs4_slot_put(tbl, 0);
	slot_g_disarm();
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 0);	/* tl7: the put's pop, then an empty table: no scan */
	KUNIT_ASSERT_NOT_NULL(test, a->res.sr_slot);
	KUNIT_EXPECT_EQ(test, a->res.sr_slot->slot_nr, 0U);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&b->task));
	nfs4_slot_put(tbl, 1);
	KUNIT_ASSERT_NOT_NULL(test, b->res.sr_slot);
	KUNIT_EXPECT_EQ(test, b->res.sr_slot->slot_nr, 1U);
	nfs4_slot_put(tbl, 0);
	nfs4_slot_put(tbl, 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

#if IS_ENABLED(CONFIG_SUNRPC_SCHED_KUNIT_TEST)
/*
 * K-C1: cancel a lock-free park at four points: between rpc_set_queued and
 * llist_add (sunrpc PRE_ADD: the canceller finds an unlisted node, the parker's
 * SB-C re-read wakes itself), after llist_add (PARK_ADDED: the canceller's
 * absorb lists it), under the offer's lock (ASSIGN: the status is set, the
 * hand-off wins and the slot rides the exit), and parked before the sleep
 * commit. Each time the task leaves the queue exactly once (one make_runnable),
 * its commit fails (it runs on), and the table ends with its one slot free.
 */
enum { SLOT_KC1_NONE, SLOT_KC1_PRE_ADD, SLOT_KC1_ADDED, SLOT_KC1_ASSIGN, SLOT_KC1_COMMIT };
static struct rpc_task *slot_kc1_task;
static int slot_kc1_point;
static atomic_t slot_kc1_runnable;

static void slot_kc1_sched_hook(unsigned int point, struct rpc_task *task)
{
	if (task != READ_ONCE(slot_kc1_task))
		return;
	if (point == RPC_SCHED_HOOK_RUNNABLE)
		atomic_inc(&slot_kc1_runnable);
	else if (point == RPC_SCHED_HOOK_PRE_ADD && slot_kc1_point == SLOT_KC1_PRE_ADD) {
		slot_kc1_point = SLOT_KC1_NONE;
		rpc_signal_task(task);
	}
}

static void slot_kc1_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	struct rpc_task *task = (struct rpc_task *)arg;

	if (task != READ_ONCE(slot_kc1_task))
		return;
	if (point == NFS4_SLOT_HOOK_PARK_ADDED && slot_kc1_point == SLOT_KC1_ADDED) {
		slot_kc1_point = SLOT_KC1_NONE;
		rpc_signal_task(task);
	} else if (point == NFS4_SLOT_HOOK_ASSIGN && slot_kc1_point == SLOT_KC1_ASSIGN) {
		slot_kc1_point = SLOT_KC1_NONE;		/* the canceller's first half; its lock waits */
		rpc_task_set_rpc_status(task, -ERESTARTSYS);
	}
}

static void slot_kc1_cancel_park_test(struct kunit *test)
{
	int p;

	for (p = SLOT_KC1_PRE_ADD; p <= SLOT_KC1_COMMIT; p++) {
		struct nfs4_slot_table *tbl = slot_test_table(test, 1);
		struct slot_test_task *st = slot_test_task(test, 1, false);
		struct rpc_wait_queue *q;
		bool parked;

		kunit_info(test, "K-C1 point %d\n", p);
		set_bit(RPC_TASK_RUNNING, &st->task.tk_runstate);	/* as __rpc_execute holds it */
		slot_test_claim(test, tbl);
		atomic_set(&slot_kc1_runnable, 0);
		slot_kc1_point = p;
		WRITE_ONCE(slot_kc1_task, &st->task);
		WRITE_ONCE(rpc_sched_kunit_hook, slot_kc1_sched_hook);
		WRITE_ONCE(nfs4_slot_kunit_hook, slot_kc1_hook);
		parked = nfs4_slot_sleep(tbl, &st->task, &st->args, &(bool){ true });
		q = READ_ONCE(st->task.tk_waitqueue);
		if (p == SLOT_KC1_COMMIT)
			rpc_signal_task(&st->task);
		nfs4_slot_put(tbl, 0);
		if (p == SLOT_KC1_ASSIGN)
			rpc_wake_up_queued_task(q, &st->task);	/* the canceller's second half */
		WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
		WRITE_ONCE(rpc_sched_kunit_hook, NULL);
		WRITE_ONCE(slot_kc1_task, NULL);

		KUNIT_EXPECT_TRUE(test, parked);
		if (p != SLOT_KC1_COMMIT)			/* hook points: each fired once */
			KUNIT_EXPECT_EQ(test, slot_kc1_point, SLOT_KC1_NONE);
		KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&st->task));
		KUNIT_EXPECT_EQ(test, atomic_read(&slot_kc1_runnable), 1);	/* one exit */
		KUNIT_EXPECT_FALSE(test, rpc_task_sleep_commit(&st->task));	/* it runs on */
		KUNIT_EXPECT_NE(test, READ_ONCE(st->task.tk_rpc_status), 0);
		if (p == SLOT_KC1_ASSIGN)
			KUNIT_EXPECT_NOT_NULL(test, st->res.sr_slot);	/* the hand-off won */
		else
			KUNIT_EXPECT_NULL(test, st->res.sr_slot);	/* no slot to an ended task */
		slot_test_exit(st);
		KUNIT_EXPECT_EQ(test, q->qlen, 0U);
		KUNIT_EXPECT_TRUE(test, llist_empty(&container_of(q, struct nfs4_slot_ws, q)->in));
		/* used + free == total: the one slot is free and claimable once */
		KUNIT_EXPECT_NOT_NULL(test, nfs4_slot_claim(tbl, false));
		KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
		nfs4_slot_put(tbl, 0);
		KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
		slot_test_put_table(tbl);
	}
}
#endif

/*
 * K-L9 (tl9): a put between the lock-free park's publish (P2, B10) and its
 * re-check (P4) reads the waiters bit, absorbs ws->in and hands its slot to
 * the parker. The park then sees the task no longer QUEUED and parks once:
 * no take-back, no retry, one park per op. (Mutation, P4 re-check removed:
 * K10, G3, K-L1, K-L2, K-L5 red.)
 */
static struct slot_test_task *slot_kl9_task;
static int slot_kl9_parks;
static bool slot_kl9_idle;

static void slot_kl9_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point == NFS4_SLOT_HOOK_PARK_ADDED && arg == &slot_kl9_task->task)
		slot_kl9_parks++;
	else if (point == NFS4_SLOT_HOOK_PARK_PUBLISHED && arg == &slot_kl9_task->task &&
		 slot_kl9_parks == 1)
		slot_kl9_idle = nfs4_slot_put(tbl, 0);	/* waiters set: hands slot 0 to the parker */
}

static void slot_kl9_put_during_park_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *st = slot_test_task(test, 1, false);

	slot_test_claim(test, tbl);
	slot_kl9_task = st;
	slot_kl9_parks = 0;
	slot_kl9_idle = true;
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_kl9_hook);
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &st->task, &st->args, &(bool){ true }));
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	KUNIT_EXPECT_EQ(test, slot_kl9_parks, 1);		/* one park, no re-park */
	KUNIT_EXPECT_FALSE(test, slot_kl9_idle);		/* the put saw the waiter */
	KUNIT_EXPECT_NOT_NULL(test, st->res.sr_slot);	/* handed */
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&st->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_TRUE(test, llist_empty(&tbl->ws[slot_g_local_stripe(tbl)].in));
	if (st->res.sr_slot)
		nfs4_slot_put(tbl, st->res.sr_slot->slot_nr);
	slot_test_put_table(tbl);
}

/*
 * K-F1: FIFO across absorbs. A, B, C park lock-free; the first put absorbs
 * them (reversed into arrival order) and serves A; D, E park on ws->in behind
 * B, C on the FIFO; four more puts serve B, C, D, E in that order. Catches an
 * absorb without reversal, or one that puts the new batch at the head.
 */
#define SLOT_KF1_N	5U
static void slot_kf1_fifo_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_KF1_N);
	struct slot_test_task *w[SLOT_KF1_N];
	u32 k, j;

	for (k = 0; k < SLOT_KF1_N; k++) {
		w[k] = slot_test_task(test, k + 1, false);
		slot_test_claim(test, tbl);
	}
	KUNIT_ASSERT_NULL(test, nfs4_slot_claim(tbl, false));
	migrate_disable();				/* one stripe for every park */
	for (k = 0; k < 3; k++)
		slot_test_park(test, tbl, w[k]);
	migrate_enable();
	KUNIT_EXPECT_EQ(test, slot_g_depth(tbl, slot_g_local_stripe(tbl)), 3U);
	for (k = 0; k < SLOT_KF1_N; k++) {
		if (k == 1) {
			migrate_disable();
			slot_test_park(test, tbl, w[3]);
			slot_test_park(test, tbl, w[4]);
			migrate_enable();
		}
		nfs4_slot_put(tbl, k);
		for (j = 0; j < SLOT_KF1_N; j++) {
			bool served = j <= k, queued = RPC_IS_QUEUED(&w[j]->task);

			if (k == 0 && j >= 3)
				continue;		/* D, E park after put 0 */
			KUNIT_EXPECT_EQ_MSG(test, w[j]->res.sr_slot != NULL, served,
					    "after put %u: task %u", k, j);
			KUNIT_EXPECT_EQ_MSG(test, queued, !served,
					    "after put %u: task %u", k, j);
		}
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	for (k = 0; k < SLOT_KF1_N; k++)
		nfs4_slot_put(tbl, w[k]->res.sr_slot->slot_nr);
	slot_test_put_table(tbl);
}

/*
 * K-L2: lost wake, park first: the task parks lock-free inside a put, between
 * its clear of the used bit (B8) and its waiters read (B9). Alone on the
 * stripe, the park's re-check (P3) sees the slot and hands it to the stripe
 * head, itself (tl10); the put reads the bit cleared and is idle. Behind a waiter
 * (B-3a), the joiner stays parked, the put reads its bit (SB1) and serves the
 * stripe's first member; the next put serves the joiner. Catches a bit cleared
 * with ws->in non-empty, a qlen-only emptiness test in the offer, an offer
 * without absorb.
 */
static struct slot_test_task *slot_kl2_task;
static bool slot_kl2_ret;

static void slot_kl2_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	struct slot_test_task *st = slot_kl2_task;

	if (point != NFS4_SLOT_HOOK_SERVE_BEFORE_WAITERS || !st)
		return;
	slot_kl2_task = NULL;
	slot_kl2_ret = nfs4_slot_sleep(tbl, &st->task, &st->args, &(bool){ true });
}

static void slot_kl2_park_before_waiters_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct slot_test_task *b = slot_test_task(test, 2, false);
	struct slot_test_task *c = slot_test_task(test, 3, false);
	u32 i;

	/* Alone: tl10: the park sees the slot and hands it to itself; the put is idle. */
	slot_test_claim(test, tbl);
	slot_test_claim(test, tbl);
	slot_kl2_task = c;
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_kl2_hook);
	KUNIT_EXPECT_TRUE(test, nfs4_slot_put(tbl, 1));
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	KUNIT_EXPECT_NULL(test, slot_kl2_task);
	KUNIT_EXPECT_TRUE(test, slot_kl2_ret);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&c->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	for (i = 0; i < tbl->nws; i++)
		KUNIT_EXPECT_EQ(test, slot_g_depth(tbl, i), 0U);
	KUNIT_EXPECT_NOT_NULL(test, c->res.sr_slot);		/* handed, no retry */

	/* Behind a waiter: the joiner stays parked and the put serves the first. */
	migrate_disable();				/* one stripe for both parks */
	i = slot_g_local_stripe(tbl);
	slot_test_park(test, tbl, a);
	slot_kl2_task = b;
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_kl2_hook);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, 0));
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	migrate_enable();
	KUNIT_EXPECT_NULL(test, slot_kl2_task);
	KUNIT_EXPECT_TRUE(test, slot_kl2_ret);		/* B-3a: parked behind a */
	KUNIT_EXPECT_NOT_NULL(test, a->res.sr_slot);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&a->task));
	KUNIT_EXPECT_NULL(test, b->res.sr_slot);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&b->task));
	KUNIT_EXPECT_EQ(test, slot_g_depth(tbl, i), 1U);
	KUNIT_EXPECT_TRUE(test, test_bit(i, &tbl->waiters));
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, 1));	/* serves b */
	KUNIT_EXPECT_NOT_NULL(test, b->res.sr_slot);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&b->task));
	KUNIT_EXPECT_EQ(test, slot_g_depth(tbl, i), 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	if (a->res.sr_slot)
		nfs4_slot_put(tbl, a->res.sr_slot->slot_nr);
	if (b->res.sr_slot)
		nfs4_slot_put(tbl, b->res.sr_slot->slot_nr);
	slot_test_put_table(tbl);
}

/*
 * K-L5: drain with parked waiters on both ws->in and the FIFO. A park that
 * sees DRAINING at P4 takes itself back and re-parks on the drain queue; puts
 * during the drain hand nothing to a CPU stripe; the end of the drain serves
 * the stripe in arrival order (held offer absorbs ws->in); wake_all empties
 * ws->in and the FIFO and clears the bit. Catches a P4 without the DRAINING
 * test, a held offer without absorb, wake_all not clearing the bit by C-clear.
 */
#define SLOT_KL5_N	6U	/* A..E on the stripe, G parks into the drain */

static void slot_kl5_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point == NFS4_SLOT_HOOK_PARK_ADDED)
		set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
}

static void slot_kl5_drain_parked_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *w[SLOT_KL5_N], *g;
	u32 k, i;

	for (k = 0; k < SLOT_KL5_N; k++)
		w[k] = slot_test_task(test, k + 1, false);
	g = w[SLOT_KL5_N - 1];
	slot_test_claim(test, tbl);
	slot_test_claim(test, tbl);
	migrate_disable();				/* one stripe for every park */
	i = slot_g_local_stripe(tbl);
	for (k = 0; k < 3; k++)
		slot_test_park(test, tbl, w[k]);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, 0));	/* absorbs A, B, C; serves A */
	KUNIT_EXPECT_NOT_NULL(test, w[0]->res.sr_slot);
	slot_test_park(test, tbl, w[3]);			/* D, E on ws->in behind B, C */
	slot_test_park(test, tbl, w[4]);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->ws[i].q.qlen), 2U);
	KUNIT_EXPECT_EQ(test, slot_g_depth(tbl, i), 4U);

	/* G pushed, then the drain begins before its P4: G takes the park back. */
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_kl5_hook);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_sleep(tbl, &g->task, &g->args, &(bool){ true }));
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	migrate_enable();
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&g->task));
	KUNIT_EXPECT_EQ(test, slot_g_depth(tbl, i), 4U);
	KUNIT_EXPECT_TRUE(test, test_bit(i, &tbl->waiters));
	slot_test_park(test, tbl, g);				/* the retry: drain queue */
	KUNIT_EXPECT_EQ(test, slot_g_depth(tbl, i), 4U);

	/* Puts during the drain hand nothing to the CPU stripe. */
	nfs4_slot_put(tbl, w[0]->res.sr_slot->slot_nr);
	nfs4_slot_put(tbl, 1);
	for (k = 1; k < 5; k++) {
		KUNIT_EXPECT_NULL_MSG(test, w[k]->res.sr_slot, "drain: task %u", k);
		KUNIT_EXPECT_TRUE_MSG(test, RPC_IS_QUEUED(&w[k]->task), "drain: task %u", k);
	}
	KUNIT_ASSERT_EQ(test, nfs4_slot_tbl_drain(tbl, true), 0);	/* quiesced */
	nfs4_slot_tbl_end_drain(tbl);

	/* The end serves B, C in arrival order; D, E stay queued; G was woken. */
	for (k = 1; k < 5; k++) {
		bool served = k < 3;

		KUNIT_EXPECT_EQ_MSG(test, w[k]->res.sr_slot != NULL, served, "end: task %u", k);
		KUNIT_EXPECT_EQ_MSG(test, RPC_IS_QUEUED(&w[k]->task), !served, "end: task %u", k);
	}
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&g->task));
	KUNIT_EXPECT_EQ(test, slot_g_depth(tbl, i), 2U);
	KUNIT_EXPECT_TRUE(test, test_bit(i, &tbl->waiters));

	/* wake_all: D, E woken without a slot; the stripe empty and its bit clear. */
	nfs4_slot_tbl_wake_all(tbl);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&w[3]->task));
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&w[4]->task));
	KUNIT_EXPECT_NULL(test, w[3]->res.sr_slot);
	KUNIT_EXPECT_EQ(test, slot_g_depth(tbl, i), 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	for (k = 1; k < 3; k++)
		if (w[k]->res.sr_slot)
			nfs4_slot_put(tbl, w[k]->res.sr_slot->slot_nr);
	slot_test_put_table(tbl);
}

/*
 * Wake/sleep stress for the one rpc_wait_queue user with
 * q->lockless: the CPU hand-off stripes (the privileged stripe and the drain
 * queue keep the locked tail; asserted below). SLOT_KWS_THREADS kthreads on
 * SLOT_KWS_SLOTS slots each run SLOT_KWS_CYCLES gets; a get that parks waits
 * for its wake, and a canceller signals parked tasks at random. Every cycle
 * completes exactly once (served, claimed, or cancelled without a slot), no
 * wait exceeds SLOT_TEST_WAIT, no task is made runnable more often than it
 * parked, and the table ends empty: waiters 0, no task on any stripe, every
 * slot claimable once.
 */
#define SLOT_KWS_THREADS	4U
#define SLOT_KWS_SLOTS		2U
#define SLOT_KWS_CYCLES		3000U
/*
 * A hold spans several yields so the other workers run into a full table on
 * most cycles: the parks (and so the canceller's chances) come from the hold,
 * not from whether a release hands (gate: a getter may pop a pushed id).
 */
#define SLOT_KWS_HOLD_YIELDS	4U

static struct slot_kws {
	struct nfs4_slot_table *tbl;
	struct slot_test_task *t[SLOT_KWS_THREADS];
	struct completion done[SLOT_KWS_THREADS + 1];	/* + the canceller */
	atomic_t left;
	atomic_long_t parks, served, claimed, cancelled, stuck, completed, runnable;
} slot_kws;

#if IS_ENABLED(CONFIG_SUNRPC_SCHED_KUNIT_TEST)
static void slot_kws_sched_hook(unsigned int point, struct rpc_task *task)
{
	u32 k;

	if (point != RPC_SCHED_HOOK_RUNNABLE)
		return;
	for (k = 0; k < SLOT_KWS_THREADS; k++)
		if (task == &slot_kws.t[k]->task)
			atomic_long_inc(&slot_kws.runnable);
}
#endif

static int slot_kws_worker(void *data)
{
	u32 k = (unsigned long)data, n;
	struct slot_test_task *st = slot_kws.t[k];
	struct nfs4_slot_table *tbl = slot_kws.tbl;

	for (n = 0; n < SLOT_KWS_CYCLES; n++) {
		struct nfs4_slot *slot;

		WRITE_ONCE(st->res.sr_slot, NULL);
		WRITE_ONCE(st->task.tk_rpc_status, 0);		/* a new request */
		slot = nfs4_slot_get(tbl, &st->task, &st->args);
		if (slot) {
			atomic_long_inc(&slot_kws.claimed);
		} else {
			unsigned long end = jiffies + SLOT_TEST_WAIT;

			atomic_long_inc(&slot_kws.parks);
			while (RPC_IS_QUEUED(&st->task) && time_before(jiffies, end))
				yield();
			if (RPC_IS_QUEUED(&st->task)) {
				atomic_long_inc(&slot_kws.stuck);	/* lost wake */
				break;
			}
			slot = READ_ONCE(st->res.sr_slot);
			atomic_long_inc(slot ? &slot_kws.served : &slot_kws.cancelled);
		}
		if (slot) {
			u32 y;

			for (y = 0; y < SLOT_KWS_HOLD_YIELDS; y++)
				yield();			/* hold it: the others run into a full table */
			nfs4_slot_put(tbl, slot->slot_nr);
		}
		atomic_long_inc(&slot_kws.completed);
	}
	atomic_dec(&slot_kws.left);
	complete(&slot_kws.done[k]);
	return 0;
}

static int slot_kws_canceller(void *data)
{
	while (atomic_read(&slot_kws.left)) {
		struct rpc_task *task = &slot_kws.t[get_random_u32_below(SLOT_KWS_THREADS)]->task;

		if (RPC_IS_QUEUED(task) && !get_random_u32_below(8))
			rpc_signal_task(task);
		yield();
	}
	complete(&slot_kws.done[SLOT_KWS_THREADS]);
	return 0;
}

static void slot_kws_wake_sleep_stress_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_KWS_SLOTS);
	u32 k;

	/* Only the CPU stripes take lock-free parks. */
	KUNIT_EXPECT_NULL(test, tbl->ws[NFS4_SLOT_WS_PRIV].q.lockless);
	KUNIT_EXPECT_NULL(test, tbl->drain_ws.q.lockless);
	for (k = NFS4_SLOT_WS_CPU0; k < tbl->nws; k++)
		KUNIT_EXPECT_PTR_EQ(test, tbl->ws[k].q.lockless, &tbl->ws[k].in);

	memset(&slot_kws, 0, sizeof(slot_kws));
	slot_kws.tbl = tbl;
	atomic_set(&slot_kws.left, SLOT_KWS_THREADS);
	for (k = 0; k < SLOT_KWS_THREADS; k++)
		slot_kws.t[k] = slot_test_task(test, k + 1, false);
	for (k = 0; k <= SLOT_KWS_THREADS; k++)
		init_completion(&slot_kws.done[k]);
#if IS_ENABLED(CONFIG_SUNRPC_SCHED_KUNIT_TEST)
	WRITE_ONCE(rpc_sched_kunit_hook, slot_kws_sched_hook);
#endif
	for (k = 0; k < SLOT_KWS_THREADS; k++)
		KUNIT_ASSERT_FALSE(test, IS_ERR(kthread_run(slot_kws_worker, (void *)(unsigned long)k,
							    "slot-kws-%u", k)));
	KUNIT_ASSERT_FALSE(test, IS_ERR(kthread_run(slot_kws_canceller, NULL, "slot-kws-c")));
	for (k = 0; k <= SLOT_KWS_THREADS; k++)
		KUNIT_EXPECT_GT(test, wait_for_completion_timeout(&slot_kws.done[k], 120 * HZ), 0UL);
#if IS_ENABLED(CONFIG_SUNRPC_SCHED_KUNIT_TEST)
	WRITE_ONCE(rpc_sched_kunit_hook, NULL);
	KUNIT_EXPECT_LE(test, atomic_long_read(&slot_kws.runnable), atomic_long_read(&slot_kws.parks));
#endif
	kunit_info(test, "kws: parks %ld served %ld claimed %ld cancelled %ld stuck %ld runnable %ld\n",
		   atomic_long_read(&slot_kws.parks), atomic_long_read(&slot_kws.served),
		   atomic_long_read(&slot_kws.claimed), atomic_long_read(&slot_kws.cancelled),
		   atomic_long_read(&slot_kws.stuck), atomic_long_read(&slot_kws.runnable));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&slot_kws.stuck), 0L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&slot_kws.completed),
			(long)(SLOT_KWS_THREADS * SLOT_KWS_CYCLES));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&slot_kws.parks),
			atomic_long_read(&slot_kws.served) + atomic_long_read(&slot_kws.cancelled));
	KUNIT_EXPECT_GT(test, atomic_long_read(&slot_kws.parks), 0L);
	KUNIT_EXPECT_GT(test, atomic_long_read(&slot_kws.served), 0L);
	KUNIT_EXPECT_GT(test, atomic_long_read(&slot_kws.cancelled), 0L);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	for (k = 0; k < tbl->nws; k++)
		KUNIT_EXPECT_EQ_MSG(test, slot_g_depth(tbl, k), 0U, "stripe %u", k);
	for (k = 0; k < SLOT_KWS_SLOTS; k++)
		KUNIT_EXPECT_NOT_NULL_MSG(test, nfs4_slot_claim(tbl, false), "slot %u leaked", k);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
	for (k = 0; k < SLOT_KWS_SLOTS; k++)
		nfs4_slot_put(tbl, k);
	slot_test_put_table(tbl);
}

/*
 * K-R2 (SUNRPC built in: rpc_new_task and rpc_execute are not exported): a
 * parked async task takes no ws->q.lock from its park to its sleep
 * commit. A client-less async rpc_task runs inline (RPC_TASK_INLINE_OK) in
 * this thread: its prepare action gets a slot from a full table, so it parks
 * lock-free, and __rpc_execute's lockless tail commits (RUNNING cleared) and
 * returns. A kthread bound to the other CPU holds every CPU stripe lock for
 * the whole run: any q.lock take blocks the run until the holder gives up
 * (SLOT_KR2_HOLD), which the holder reports. Then a put hands the task the
 * slot, rpciod runs it, the prepare ends it and puts the slot. Catches the
 * locked tail left on for a lockless queue.
 */
#if IS_BUILTIN(CONFIG_SUNRPC)
#define SLOT_KR2_HOLD	(2 * HZ)

static struct slot_kr2 {
	struct nfs4_slot_table *tbl;
	struct nfs4_sequence_args args;
	struct nfs4_sequence_res res;
	struct completion released;
	bool held, done, timed_out;
	u32 slot_nr;
} slot_kr2;

static void slot_kr2_prepare(struct rpc_task *task, void *data)
{
	struct nfs4_slot *slot;

	task->tk_msg.rpc_argp = &slot_kr2.args;
	task->tk_msg.rpc_resp = &slot_kr2.res;
	slot = READ_ONCE(slot_kr2.res.sr_slot);
	if (!slot)
		slot = nfs4_slot_get(slot_kr2.tbl, task, &slot_kr2.args);
	if (slot) {				/* handed (second run): done */
		slot_kr2.slot_nr = slot->slot_nr;
		task->tk_action = NULL;
	}
}

static void slot_kr2_release(void *data)
{
	complete(&slot_kr2.released);
}

static const struct rpc_call_ops slot_kr2_ops = {
	.rpc_call_prepare = slot_kr2_prepare,
	.rpc_release = slot_kr2_release,
};

static int slot_kr2_holder(void *data)
{
	struct nfs4_slot_table *tbl = slot_kr2.tbl;
	unsigned long end;
	u32 i;

	for (i = NFS4_SLOT_WS_CPU0; i < tbl->nws; i++)
		spin_lock_nested(&tbl->ws[i].q.lock, i - NFS4_SLOT_WS_CPU0);	/* nws <= CPU0 + 2 here */
	WRITE_ONCE(slot_kr2.held, true);
	end = jiffies + SLOT_KR2_HOLD;
	while (!READ_ONCE(slot_kr2.done) && time_before(jiffies, end))
		cpu_relax();
	slot_kr2.timed_out = !READ_ONCE(slot_kr2.done);
	for (i = tbl->nws; i-- > NFS4_SLOT_WS_CPU0; )
		spin_unlock(&tbl->ws[i].q.lock);
	WRITE_ONCE(slot_kr2.held, false);
	return 0;
}

static void slot_kr2_parked_task_no_qlock_test(struct kunit *test)
{
	struct rpc_task_setup setup = {
		.callback_ops = &slot_kr2_ops,
		.flags = RPC_TASK_ASYNC | RPC_TASK_INLINE_OK,
	};
	struct task_struct *holder;
	struct rpc_task *task;
	unsigned long end;
	int cpu;

	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two CPUs");
	memset(&slot_kr2, 0, sizeof(slot_kr2));
	slot_kr2.tbl = slot_test_table(test, 1);
	init_completion(&slot_kr2.released);
	slot_test_claim(test, slot_kr2.tbl);			/* full */

	if (slot_kr2.tbl->nws - NFS4_SLOT_WS_CPU0 > MAX_LOCKDEP_SUBCLASSES)
		kunit_skip(test, "more CPU stripes than lockdep subclasses");
	migrate_disable();
	cpu = cpumask_any_but(cpu_online_mask, raw_smp_processor_id());
	holder = kthread_create(slot_kr2_holder, NULL, "slot-kr2-hold");
	KUNIT_ASSERT_FALSE(test, IS_ERR(holder));
	kthread_bind(holder, cpu);
	wake_up_process(holder);
	end = jiffies + SLOT_TEST_WAIT;
	while (!READ_ONCE(slot_kr2.held) && time_before(jiffies, end))
		cpu_relax();
	KUNIT_ASSERT_TRUE(test, READ_ONCE(slot_kr2.held));
	task = rpc_new_task(&setup);			/* client-less: as rpc_run_task, no rpc_task_set_client */
	if (!IS_ERR(task)) {
		atomic_inc(&task->tk_count);
		rpc_execute(task);			/* park + commit, inline */
	}
	WRITE_ONCE(slot_kr2.done, true);
	migrate_enable();
	while (READ_ONCE(slot_kr2.held))
		cpu_relax();
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_EXPECT_FALSE_MSG(test, slot_kr2.timed_out, "the park or its commit took a stripe lock");
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(task));
	KUNIT_EXPECT_FALSE(test, test_bit(RPC_TASK_RUNNING, &task->tk_runstate));	/* committed */
	KUNIT_EXPECT_EQ(test, READ_ONCE(task->tk_waitqueue)->qlen, 0U);		/* on ws->in */

	nfs4_slot_put(slot_kr2.tbl, 0);				/* hands the slot: rpciod runs it */
	rpc_put_task(task);
	KUNIT_EXPECT_GT(test, wait_for_completion_timeout(&slot_kr2.released, SLOT_TEST_WAIT), 0UL);
	KUNIT_EXPECT_EQ(test, slot_kr2.slot_nr, 0U);
	nfs4_slot_put(slot_kr2.tbl, slot_kr2.slot_nr);
	KUNIT_EXPECT_EQ(test, READ_ONCE(slot_kr2.tbl->waiters), 0UL);
	slot_test_put_table(slot_kr2.tbl);
}
#endif

/*
 * G3: lost-wake order for the gated get: a put frees the id (B8, push) after the get's
 * claim failed and before it publishes. The B-L1 read sees it listed and the
 * park hands it to itself (tl10): the get returns NULL with sr_slot set.
 */
static void slot_g3_publish_race_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct nfs4_slot *slot;

	slot_test_claim(test, tbl);
	slot_g_arm(test, SLOT_G_PUB_CLEAR, 0);
	slot = nfs4_slot_get(tbl, &a->task, &a->args);
	slot_g_disarm();
	KUNIT_EXPECT_NULL(test, slot);			/* tl10: the park handed it */
	slot = a->res.sr_slot;
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, 0U);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&a->task));
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 0);	/* tl7: hwm full, then the retry's pop */
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	nfs4_slot_put(tbl, 0);
	slot_test_put_table(tbl);
}

/*
 * G4: the limit lowered below a held slot: its hand-off is refused and its bit
 * cleared; the waiter gets the lowest slot <= max when one is released.
 */
static void slot_g4_limit_lowered_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 3);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct nfs4_slot *s[3];
	u32 i;

	for (i = 0; i < 3; i++)
		s[i] = slot_test_claim(test, tbl);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &a->task, &a->args));
	slot_test_set_limit(tbl, 1);
	KUNIT_ASSERT_EQ(test, READ_ONCE(tbl->max_slotid), 1U);
	slot_g_release(tbl, s[2]);
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, 2));
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&a->task));
	KUNIT_EXPECT_NULL(test, a->res.sr_slot);
	slot_g_release(tbl, s[1]);
	KUNIT_ASSERT_NOT_NULL(test, a->res.sr_slot);
	KUNIT_EXPECT_EQ(test, a->res.sr_slot->slot_nr, 1U);
	slot_test_check_encoder(test, tbl, 1, 1);
	slot_g_release(tbl, a->res.sr_slot);
	slot_g_release(tbl, s[0]);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * G5: DRAINING during gated gets: non-privileged gets park on the drain queue,
 * whether or not a sleeper is published; the privileged one queues on its
 * stripe and is served by the next release; the end of the drain wakes the
 * others to retry.
 */
static void slot_g5_drain_gated_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *n1 = slot_test_task(test, 1, false);
	struct slot_test_task *n2 = slot_test_task(test, 2, false);
	struct slot_test_task *p = slot_test_task(test, 3, true);
	struct nfs4_slot *s0 = slot_test_claim(test, tbl);

	slot_test_claim(test, tbl);
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &n1->task, &n1->args));
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &p->task, &p->args));
	KUNIT_EXPECT_TRUE(test, test_bit(NFS4_SLOT_WS_PRIV, &tbl->waiters));
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &n2->task, &n2->args));	/* gated by the PRIV sleeper */
	KUNIT_EXPECT_EQ(test, tbl->drain_ws.q.qlen, 2U);
	slot_g_release(tbl, s0);
	KUNIT_ASSERT_NOT_NULL(test, p->res.sr_slot);
	KUNIT_EXPECT_EQ(test, p->res.sr_slot->slot_nr, 0U);
	KUNIT_EXPECT_NULL(test, n1->res.sr_slot);
	KUNIT_EXPECT_NULL(test, n2->res.sr_slot);
	nfs4_slot_tbl_end_drain(tbl);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&n1->task));
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&n2->task));
	nfs4_slot_put(tbl, 0);
	nfs4_slot_put(tbl, 1);
	slot_test_put_table(tbl);
}

/*
 * G6: the hand-off stripe: a turn starts at the rotor stripe, so over
 * 8 * nws passes both the local and the other stripe are served (G9).
 */
static void slot_g6_stripe_pick_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct nfs4_slot *slot = slot_test_claim(test, tbl);
	bool other_served = false, local_served = false;
	u32 local, other, r;

	if (tbl->nws < NFS4_SLOT_WS_CPU0 + 2)
		kunit_skip(test, "needs two CPU stripes (ncpus >= 2)");
	migrate_disable();
	local = slot_g_local_stripe(tbl);
	other = local == NFS4_SLOT_WS_CPU0 ? NFS4_SLOT_WS_CPU0 + 1 : NFS4_SLOT_WS_CPU0;
	for (r = 0; r < 8 * tbl->nws; r++) {
		struct slot_test_task *w[2];
		u32 got;

		w[0] = slot_test_task(test, 1, false);
		w[1] = slot_test_task(test, 2, false);
		slot_g_queue_on(tbl, w[0], local);
		slot_g_queue_on(tbl, w[1], other);
		this_cpu_write(nfs4_slot_offer_cursor, r - 1);	/* this offer's pass is r */
		if (!nfs4_slot_offer(tbl, slot) || !w[0]->res.sr_slot == !w[1]->res.sr_slot) {
			KUNIT_FAIL(test, "offer %u: not exactly one waiter served", r);
			break;	/* no assert while migration is disabled */
		}
		got = w[0]->res.sr_slot ? local : other;
		local_served |= got == local;
		other_served |= got == other;
		nfs4_slot_tbl_wake_all(tbl);	/* the unserved one leaves; the slot stays held */
	}
	nfs4_slot_tbl_wake_all(tbl);
	migrate_enable();
	KUNIT_EXPECT_TRUE(test, local_served);
	KUNIT_EXPECT_TRUE(test, other_served);
	nfs4_slot_put(tbl, slot->slot_nr);
	slot_test_put_table(tbl);
}

/*
 * G7 (tl7): a claim that races another claimer between its take and its set:
 * the take is exclusive (hwm issue), so each keeps a distinct id, no scan.
 */
static void slot_g7_scan_collision_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 5);
	struct nfs4_slot *slot;

	slot_g_nested = NULL;
	slot_g_arm(test, SLOT_G_SCAN_SET, 0);
	slot = nfs4_slot_claim(tbl, false);
	slot_g_disarm();
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_ASSERT_NOT_NULL(test, slot_g_nested);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, 0U);		/* issued first, set after the other's */
	KUNIT_EXPECT_EQ(test, slot_g_nested->slot_nr, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 0);
	KUNIT_EXPECT_TRUE(test, nfs4_test_locked_slot(tbl, 0));
	KUNIT_EXPECT_TRUE(test, nfs4_test_locked_slot(tbl, 1));
	KUNIT_EXPECT_EQ(test, bitmap_weight(tbl->used_slots, 2), 2U);
	nfs4_slot_put(tbl, 0);
	nfs4_slot_put(tbl, 1);
	slot_test_put_table(tbl);
}

/*
 * G8 (A1 case 1, without R2): a waiter that publishes between a release's false
 * offer and its put is served by the put's serve loop with the cleared slot.
 * Today that costs one claim pass; R2's re-take would make it zero.
 */
static void slot_g8_publish_after_false_offer_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct nfs4_slot *slot = slot_test_claim(test, tbl);

	KUNIT_EXPECT_FALSE(test, nfs4_slot_offer(tbl, slot));
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &a->task, &a->args));
	slot_g_arm(test, SLOT_G_NONE, 0);
	nfs4_slot_put(tbl, 0);
	slot_g_disarm();
	KUNIT_ASSERT_NOT_NULL(test, a->res.sr_slot);
	KUNIT_EXPECT_EQ(test, a->res.sr_slot->slot_nr, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 0);	/* tl7: the put's pop, no scan */
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	nfs4_slot_put(tbl, 0);
	slot_test_put_table(tbl);
}

static void slot_k02w_wide_lowest_free_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, SLOT_TEST_K2_MAX_SLOTS);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;

	slot_k2_launch(test, tbl, SLOT_TEST_K2_MAX_SLOTS, SLOT_TEST_K2W_CLAIMERS, 1, true);
	schedule_timeout_uninterruptible(SLOT_TEST_K2_RUN);
	KUNIT_EXPECT_TRUE(test, slot_k2_stop());

	kunit_info(test, "K2W: selections %ld, hand-offs %ld, claims %ld, sleeps %ld, limit changes %ld, drains %ld (interrupted %ld), monitor checks %ld, H samples %ld, holds to a waiter %ld",
		   atomic_long_read(&slot_k2.n_select), atomic_long_read(&slot_k2.n_ho_checked),
		   atomic_long_read(&slot_k2.n_claim), atomic_long_read(&slot_k2.n_sleep),
		   atomic_long_read(&slot_k2.n_limit), atomic_long_read(&slot_k2.n_drain),
		   atomic_long_read(&slot_k2.n_drain_intr), atomic_long_read(&slot_k2.n_mon),
		   atomic_long_read(&slot_k2.n_hsample), atomic_long_read(&slot_k2.n_held));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&slot_k2.n_fail), 0L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&slot_k2.n_ho_skipped), 0L);
	KUNIT_EXPECT_GE(test, atomic_long_read(&slot_k2.n_ho_checked), (long)SLOT_TEST_K2_MIN_HANDOFFS);
	KUNIT_EXPECT_GT(test, atomic_long_read(&slot_k2.n_hsample), 0L);
	KUNIT_EXPECT_GT(test, atomic_long_read(&slot_k2.n_mon), 0L);
	KUNIT_EXPECT_GT(test, atomic_long_read(&slot_k2.n_drain), 0L);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_tbl_draining(tbl));
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * K4a: a reader parked in a bare rcu_read_lock() section, calling nothing. K4a and K16
 * (its claim parked between scan and set) spin a helper inside an RCU reader until the
 * test thread releases it, so, like K13 and K15b, they need two online CPUs: with one
 * (UML without CONFIG_SMP ignores ncpus=), the spinning helper keeps the only CPU, the
 * test thread runs again only after the helper's SLOT_TEST_WAIT bound, and no other
 * thread can run inside the section the case observes.
 */
struct slot_test_reader {
	atomic_t entered;
	atomic_t release;
};

static int slot_test_reader_thread(void *data)
{
	struct slot_test_reader *r = data;
	unsigned long end = jiffies + SLOT_TEST_WAIT;

	rcu_read_lock();
	atomic_set(&r->entered, 1);
	while (!atomic_read(&r->release) && time_before(jiffies, end))
		cpu_relax();
	rcu_read_unlock();
	atomic_set(&r->entered, 2);
	return 0;
}

/* K4a: the drain does not return until a bare RCU reader leaves its section. */
static void slot_k04a_drain_waits_for_reader_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl;
	struct slot_test_reader r = { };
	struct slot_test_drainer d = { .quiesce = true };
	unsigned long end;

	if (num_online_cpus() < 2)	/* first: nothing is allocated yet; the reader spins in its section */
		kunit_skip(test, "needs two online CPUs");
	tbl = slot_test_table(test, SLOT_TEST_SMALL);
	d.tbl = tbl;
	end = jiffies + SLOT_TEST_WAIT;
	init_completion(&d.done);
	KUNIT_ASSERT_FALSE(test, IS_ERR(kthread_run(slot_test_reader_thread, &r,
						    "slot-test-rcu")));
	while (atomic_read(&r.entered) != 1) {
		KUNIT_ASSERT_TRUE(test, time_before(jiffies, end));
		msleep(1);
	}
	KUNIT_ASSERT_FALSE(test, IS_ERR(kthread_run(slot_test_drain_thread, &d,
						    "slot-test-drain")));
	msleep(jiffies_to_msecs(SLOT_TEST_K4A_HOLD));
	KUNIT_EXPECT_EQ(test, atomic_read(&r.entered), 1);	/* the reader is still inside */
	KUNIT_EXPECT_EQ(test, wait_for_completion_timeout(&d.done, 1), 0UL);
	atomic_set(&r.release, 1);
	KUNIT_EXPECT_GT(test, wait_for_completion_timeout(&d.done, SLOT_TEST_WAIT), 0UL);
	KUNIT_EXPECT_EQ(test, atomic_read(&r.entered), 2);	/* it left before the drain returned */
	nfs4_slot_tbl_end_drain(tbl);
	while (atomic_read(&r.entered) != 2)
		msleep(1);
	slot_test_put_table(tbl);
}

/* K4b: claims from kthreads that hold no RCU section of the test's making. */
static atomic_t slot_k4b_sets, slot_k4b_outside_rcu;

/* K4b (r6, m-4 row 8): every lock-free set is inside the claim's own RCU section (lockdep builds) */
static void slot_k4b_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point != NFS4_SLOT_HOOK_AFTER_SCAN)
		return;
	atomic_inc(&slot_k4b_sets);
	if (!rcu_read_lock_held())
		atomic_inc(&slot_k4b_outside_rcu);
}

struct slot_test_claimer {
	struct nfs4_slot_table *tbl;
	struct completion done;
};

static int slot_test_claimer_thread(void *data)
{
	struct slot_test_claimer *c = data;
	unsigned int i;

	for (i = 0; i < SLOT_TEST_K4B_CLAIMS; i++) {
		struct nfs4_slot *slot = nfs4_slot_claim(c->tbl, false);

		if (slot)
			nfs4_slot_put(c->tbl, slot->slot_nr);
	}
	complete(&c->done);
	return 0;
}

/*
 * K4b: runs last in the suite. Every earlier case claims from the KUnit
 * kthread with no test-held RCU section; here several kthreads claim at
 * once. "suspicious RCU usage" is a splat (counted by the run script);
 * debug_locks is what a lockdep or RCU splat clears.
 */
static void slot_k04b_claim_in_own_section_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_SMALL);
	struct slot_test_claimer c[SLOT_TEST_K4B_THREADS];
	unsigned int i;

	atomic_set(&slot_k4b_sets, 0);
	atomic_set(&slot_k4b_outside_rcu, 0);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_k4b_hook);
	for (i = 0; i < SLOT_TEST_K4B_THREADS; i++) {
		c[i].tbl = tbl;
		init_completion(&c[i].done);
		KUNIT_ASSERT_FALSE(test, IS_ERR(kthread_run(slot_test_claimer_thread,
							    &c[i], "slot-test-claim")));
	}
	for (i = 0; i < SLOT_TEST_K4B_THREADS; i++)
		KUNIT_EXPECT_GT(test, wait_for_completion_timeout(&c[i].done,
								  SLOT_TEST_WAIT), 0UL);
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	KUNIT_EXPECT_GT(test, atomic_read(&slot_k4b_sets), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_k4b_outside_rcu), 0);
	KUNIT_EXPECT_TRUE(test, debug_locks);
	slot_test_put_table(tbl);
}

/*
 * K13-K16: the table's events racing one another, from kthreads with random
 * delays. Slot 0 and 1 stay held; TOP is the highest slot, HOLE the clear slot
 * below it; the limit is lowered to LOW. K16 adds test hooks (the existing points).
 */
#define SLOT_TEST_RK_REPS	300U	/* K13-K16: repetitions of each race (design 10^4; scaled for UML) */
#define SLOT_TEST_RK_SLOTS	4U	/* table size */
#define SLOT_TEST_RK_TOP	(SLOT_TEST_RK_SLOTS - 1)
#define SLOT_TEST_RK_HOLE	2U
#define SLOT_TEST_RK_LOW	1U
#define SLOT_TEST_RK_HOLD_US	200U	/* K16: longest busy delay between a claim's scan and its set */
#define SLOT_TEST_RK_ROLES	3U

enum slot_rk_mode {
	RK_RAISE,		/* K13 */
	RK_DRAIN_START,		/* K14 */
	RK_DRAIN_END,		/* K15 */
	RK_RAISE_PARK,		/* K13, directed: the raise's held serve parked at its scan */
	RK_K16_RANDOM,		/* K16: random delays */
	RK_K16_PARK_CLAIM,	/* K16: the claim is held between its scan and its set */
	RK_K16_PARK_LOWER,	/* K16, M9: the lower is held after nfs4_slot_lower_begin */
};

static struct slot_rk {
	struct nfs4_slot_table *tbl;
	struct slot_test_task *w;
	enum slot_rk_mode mode;
	unsigned int nthreads;
	struct task_struct *tsk[SLOT_TEST_RK_ROLES];
	struct completion start[SLOT_TEST_RK_ROLES], done[SLOT_TEST_RK_ROLES];
	struct completion lower_parked, lower_go, raise_parked;
	struct nfs4_slot *claimed;
	atomic_t drain_set;	/* DRAINING is known set (read under every lock) */
	atomic_t drain_ending;	/* the end of the drain has begun */
	atomic_t at_scan, release_claim, scan_hits, bad;
	unsigned int limit_seen;	/* the claimer's limit read at CLAIM_RECHECK, before B26's */
	atomic_t serve_skips;	/* W handed TOP while a serve held HOLE; K13 directed: the crossings */
	bool stop;
} slot_rk;

static void slot_rk_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	bool claimer = current == READ_ONCE(slot_rk.tsk[0]);

	switch (point) {
	case NFS4_SLOT_HOOK_ASSIGN:
		if (arg == &slot_rk.w->task && atomic_read(&slot_rk.drain_set) &&
		    !atomic_read(&slot_rk.drain_ending))
			atomic_inc(&slot_rk.bad);	/* a non-privileged hand-off while DRAINING */
		/*
		 * tl7 no-scan contract: TOP while HOLE is clear is legal (LIFO ids); the
		 * oracle is distinct ids, no lost wait (slot_rk_expect_w_served) and the
		 * drain check above. Count the hand-offs of TOP while HOLE is held.
		 */
		if (arg == &slot_rk.w->task && slot_rk.mode < RK_K16_RANDOM &&
		    slot_rk.w->res.sr_slot->slot_nr == SLOT_TEST_RK_TOP &&
		    nfs4_test_locked_slot(tbl, SLOT_TEST_RK_HOLE))
			atomic_inc(&slot_rk.serve_skips);
		break;
	case NFS4_SLOT_HOOK_AFTER_SCAN:
		if (!claimer || slot_rk.mode < RK_K16_RANDOM)
			break;
		atomic_inc(&slot_rk.scan_hits);
		if (slot_rk.mode == RK_K16_PARK_CLAIM) {
			unsigned long end = jiffies + SLOT_TEST_WAIT;

			atomic_set(&slot_rk.at_scan, 1);
			while (!atomic_read(&slot_rk.release_claim) && time_before(jiffies, end))
				cpu_relax();	/* inside the claim's RCU section: no sleep */
		} else {
			udelay(get_random_u32_below(SLOT_TEST_RK_HOLD_US));
		}
		break;
	case NFS4_SLOT_HOOK_CLAIM_RECHECK:
		if (claimer && slot_rk.mode >= RK_K16_RANDOM)
			slot_rk.limit_seen = READ_ONCE(tbl->max_slotid);
		break;
	case NFS4_SLOT_HOOK_CLAIM_SET:
		/*
		 * The limit only falls while a claim runs, and the claim keeps id only if B26 read
		 * id <= limit, so a kept id above the limit read before B26 is a violation. A lower
		 * that stores after B26 orders the claim before it (Lemma S): it is not one, and
		 * the retire then sees the bit (slot_k16_after).
		 */
		if (claimer && slot_rk.mode >= RK_K16_RANDOM &&
		    ((const struct nfs4_slot *)arg)->slot_nr > slot_rk.limit_seen)
			atomic_inc(&slot_rk.bad);	/* above the limit in force at B26 */
		/*
		 * K13 directed: the raise's held serve parks after its set (it holds HOLE,
		 * the id the raise listed, and every stripe lock); the put's lock-free
		 * serve then claims TOP and releases it.
		 */
		if (slot_rk.mode == RK_RAISE_PARK && claimer &&
		    READ_ONCE(tbl->max_slotid) == SLOT_TEST_RK_TOP &&
		    !atomic_xchg(&slot_rk.at_scan, 1)) {
			unsigned long end = jiffies + SLOT_TEST_WAIT;

			if (((const struct nfs4_slot *)arg)->slot_nr != SLOT_TEST_RK_HOLE)
				atomic_inc(&slot_rk.bad);
			complete(&slot_rk.raise_parked);
			while (!atomic_read_acquire(&slot_rk.release_claim) &&
			       time_before(jiffies, end))
				cpu_relax();	/* held serve, under spinlocks: no sleep */
		}
		if (slot_rk.mode == RK_RAISE_PARK && current == READ_ONCE(slot_rk.tsk[1]) &&
		    ((const struct nfs4_slot *)arg)->slot_nr == SLOT_TEST_RK_TOP) {
			atomic_inc(&slot_rk.serve_skips);		/* the crossing ran */
			atomic_set_release(&slot_rk.release_claim, 1);	/* put's serve has TOP */
		}
		break;
	case NFS4_SLOT_HOOK_AFTER_ELIGIBLE:
		/*
		 * K13 directed (c2, tl7 B1): the put's unheld hand-off reaches W's
		 * stripe, held by the parked raise; it takes the hand bit and waits
		 * for the event's hold (spin_lock), it does not skip. Once per race,
		 * this releases the raise; TOP stays listed.
		 */
		if (slot_rk.mode == RK_RAISE_PARK && current == READ_ONCE(slot_rk.tsk[1]) &&
		    !atomic_xchg_release(&slot_rk.release_claim, 1))
			atomic_inc(&slot_rk.serve_skips);
		break;
	case NFS4_SLOT_HOOK_AFTER_LOWER_BEGIN:
		if (slot_rk.mode == RK_K16_PARK_LOWER && current == READ_ONCE(slot_rk.tsk[1])) {
			complete(&slot_rk.lower_parked);
			wait_for_completion_timeout(&slot_rk.lower_go, SLOT_TEST_WAIT);
		}
		break;
	}
}

/* Begin a drain that an already pending signal ends, with the slots still held. */
static void slot_rk_drain_interrupted(void)
{
	struct nfs4_slot_table *tbl = slot_rk.tbl;
	u32 i;

	send_sig(SIGUSR1, current, 0);
	if (nfs4_slot_tbl_drain(tbl, true) != -ERESTARTSYS)
		atomic_inc(&slot_rk.bad);
	flush_signals(current);
	/* DRAINING is now set; marking under every lock orders it against any assign in progress */
	spin_lock(&tbl->slot_tbl_lock);
	for (i = 0; i < tbl->nws; i++)
		spin_lock_nest_lock(&tbl->ws[i].q.lock, &tbl->slot_tbl_lock);
	atomic_set(&slot_rk.drain_set, 1);
	for (i = tbl->nws; i-- > 0; )
		spin_unlock(&tbl->ws[i].q.lock);
	spin_unlock(&tbl->slot_tbl_lock);
}

static void slot_rk_action(unsigned long role)
{
	struct nfs4_slot_table *tbl = slot_rk.tbl;

	if (slot_rk.mode >= RK_K16_RANDOM) {		/* role 0 claims, role 1 lowers */
		if (slot_rk.mode == RK_K16_RANDOM)
			slot_k2_pause();
		if (role == 0)
			WRITE_ONCE(slot_rk.claimed, nfs4_slot_claim(tbl, false));
		else
			nfs41_set_target_slotid(tbl, SLOT_TEST_RK_LOW);
		return;
	}
	if (slot_rk.mode != RK_RAISE_PARK)
		slot_k2_pause();
	if (role == 0) {
		slot_test_set_limit(tbl, SLOT_TEST_RK_TOP);
	} else if (role == 1) {
		nfs4_slot_put(tbl, SLOT_TEST_RK_TOP);
	} else {
		if (slot_rk.mode == RK_DRAIN_START) {
			slot_rk_drain_interrupted();
			slot_k2_pause();
		}
		atomic_set(&slot_rk.drain_ending, 1);
		nfs4_slot_tbl_end_drain(tbl);
	}
}

static int slot_rk_thread(void *data)
{
	unsigned long role = (unsigned long)data;

	WRITE_ONCE(slot_rk.tsk[role], current);
	allow_signal(SIGUSR1);
	for (;;) {
		wait_for_completion(&slot_rk.start[role]);
		if (READ_ONCE(slot_rk.stop))
			break;
		slot_rk_action(role);
		complete(&slot_rk.done[role]);
	}
	complete(&slot_rk.done[role]);
	return 0;
}

static void slot_rk_begin(struct kunit *test, struct nfs4_slot_table *tbl,
			  enum slot_rk_mode mode, unsigned int nthreads)
{
	unsigned int i;

	memset(&slot_rk, 0, sizeof(slot_rk));
	slot_rk.tbl = tbl;
	slot_rk.mode = mode;
	slot_rk.nthreads = nthreads;
	slot_rk.w = slot_test_task(test, 1, false);
	init_completion(&slot_rk.lower_parked);
	init_completion(&slot_rk.lower_go);
	init_completion(&slot_rk.raise_parked);
	for (i = 0; i < nthreads; i++) {
		struct task_struct *t;

		init_completion(&slot_rk.start[i]);
		init_completion(&slot_rk.done[i]);
		t = kthread_run(slot_rk_thread, (void *)(unsigned long)i, "slot-rk");
		KUNIT_ASSERT_FALSE(test, IS_ERR(t));
		WRITE_ONCE(slot_rk.tsk[i], t);
	}
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_rk_hook);
}

static void slot_rk_end(void)
{
	unsigned int i;

	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	WRITE_ONCE(slot_rk.stop, true);
	for (i = 0; i < slot_rk.nthreads; i++)
		complete(&slot_rk.start[i]);
	for (i = 0; i < slot_rk.nthreads; i++)
		wait_for_completion_timeout(&slot_rk.done[i], SLOT_TEST_WAIT);
	slot_rk.nthreads = 0;
}

static void slot_rk_start(unsigned int role)
{
	complete(&slot_rk.start[role]);
}

static void slot_rk_wait(struct kunit *test, unsigned int role)
{
	KUNIT_ASSERT_GT(test, wait_for_completion_timeout(&slot_rk.done[role], SLOT_TEST_WAIT), 0UL);
}

static void slot_rk_run(struct kunit *test, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		slot_rk_start(i);
	for (i = 0; i < n; i++)
		slot_rk_wait(test, i);
}

/*
 * Hold slots 0..n-1 (tl7: free stacks are LIFO, so claim every slot, n distinct
 * ids, then put n..TOP highest first onto one stripe: the next pop is n).
 */
static void slot_rk_hold(struct kunit *test, struct nfs4_slot_table *tbl, u32 n)
{
	unsigned long got = 0;
	u32 i, nr;

	for (i = 0; i < SLOT_TEST_RK_SLOTS; i++) {
		nr = slot_test_claim(test, tbl)->slot_nr;
		KUNIT_ASSERT_LT(test, nr, SLOT_TEST_RK_SLOTS);
		KUNIT_ASSERT_FALSE(test, __test_and_set_bit(nr, &got));	/* no double claim */
	}
	for (i = SLOT_TEST_RK_SLOTS; i-- > n;) {
		tbl->chunk[0][i].home = NFS4_SLOT_WS_CPU0;
		nfs4_slot_put(tbl, i);
	}
}

static void slot_rk_release_all(struct nfs4_slot_table *tbl)
{
	u32 i;

	for (i = 0; i < SLOT_TEST_RK_SLOTS; i++)
		if (nfs4_test_locked_slot(tbl, i))
			nfs4_slot_put(tbl, i);
}

static void slot_rk_park_w(struct kunit *test, struct nfs4_slot_table *tbl)
{
	slot_rk.w->res.sr_slot = NULL;
	slot_rk.w->args.sa_slot = NULL;
	slot_test_park(test, tbl, slot_rk.w);
}

/*
 * The waiter's slot after the race: HOLE, or TOP when a serve held HOLE at the assign
 * (the serve bit, checked at the assign by slot_rk_hook); the other one is free again.
 */
static u32 slot_rk_expect_w_served(struct kunit *test, struct nfs4_slot_table *tbl)
{
	u32 nr;

	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&slot_rk.w->task));
	KUNIT_ASSERT_NOT_NULL(test, slot_rk.w->res.sr_slot);
	nr = slot_rk.w->res.sr_slot->slot_nr;
	KUNIT_EXPECT_TRUE(test, nr == SLOT_TEST_RK_HOLE || nr == SLOT_TEST_RK_TOP);
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, nr == SLOT_TEST_RK_HOLE ?
						       SLOT_TEST_RK_TOP : SLOT_TEST_RK_HOLE));
	KUNIT_EXPECT_FALSE(test, nfs4_slot_tbl_draining(tbl));
	return nr;
}

/* K13-K15: limit TOP, all held; lowered to LOW (the retire aborts); HOLE released; W queued. */
/* The roles a K13-K15 mode runs: the raise and the put, and for K14/K15 the drain. */
static unsigned int slot_rk_roles(enum slot_rk_mode mode)
{
	return mode == RK_RAISE || mode == RK_RAISE_PARK ? 2 : SLOT_TEST_RK_ROLES;
}

/* One K13-K15 race on @tbl (the caller allows SIGUSR1). */
static void slot_rk_raise_rep(struct kunit *test, struct nfs4_slot_table *tbl,
			      enum slot_rk_mode mode)
{
	u32 nr;

	slot_rk.mode = mode;
	slot_rk_hold(test, tbl, SLOT_TEST_RK_SLOTS);
	slot_test_set_limit(tbl, SLOT_TEST_RK_LOW);
	KUNIT_ASSERT_EQ(test, tbl->server_highest_slotid, SLOT_TEST_RK_TOP);	/* the retire aborted */
	KUNIT_ASSERT_EQ(test, tbl->max_slotid, SLOT_TEST_RK_LOW);
	nfs4_slot_put(tbl, SLOT_TEST_RK_HOLE);
	slot_rk_park_w(test, tbl);
	atomic_set(&slot_rk.drain_set, 0);
	atomic_set(&slot_rk.drain_ending, 0);
	if (mode == RK_DRAIN_END)
		slot_rk_drain_interrupted();	/* the raise runs inside the drain */
	if (mode == RK_RAISE_PARK) {
		/* The raise parks in its held serve holding HOLE; the put's serve then claims TOP. */
		reinit_completion(&slot_rk.raise_parked);
		atomic_set(&slot_rk.at_scan, 0);
		atomic_set(&slot_rk.release_claim, 0);
		slot_rk_start(0);
		KUNIT_ASSERT_GT(test, wait_for_completion_timeout(&slot_rk.raise_parked,
								  SLOT_TEST_WAIT), 0UL);
		slot_rk_start(1);
		slot_rk_wait(test, 0);
		slot_rk_wait(test, 1);
	} else {
		slot_rk_run(test, slot_rk_roles(mode));
	}
	nr = slot_rk_expect_w_served(test, tbl);
	if (mode == RK_RAISE_PARK)
		KUNIT_EXPECT_EQ(test, nr, SLOT_TEST_RK_HOLE);	/* the held serve's id; TOP refused, free */
	slot_rk_release_all(tbl);
}

static void slot_rk_raise_test(struct kunit *test, enum slot_rk_mode mode)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_RK_SLOTS);
	unsigned int k = mode == RK_RAISE_PARK ? RK_RAISE : mode;
	unsigned int rep;

	slot_rk_begin(test, tbl, mode, slot_rk_roles(mode));
	allow_signal(SIGUSR1);
	for (rep = 0; rep < SLOT_TEST_RK_REPS; rep++)
		slot_rk_raise_rep(test, tbl, mode);
	slot_rk_end();
	kunit_info(test, "K%u: %u iterations, oracle failures %d, serve-bit hand-offs of TOP %d",
		   13 + k, rep, atomic_read(&slot_rk.bad), atomic_read(&slot_rk.serve_skips));
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_rk.bad), 0);
	if (mode == RK_RAISE_PARK)
		KUNIT_EXPECT_EQ(test, atomic_read(&slot_rk.serve_skips), (int)rep);
	slot_test_put_table(tbl);
}

static void slot_k13_raise_crossing_test(struct kunit *test)
{
	slot_rk_raise_test(test, RK_RAISE);
}

/*
 * K13, directed (r11, restated for c2): the arm64 QA crossing. The raise's held serve is
 * parked after its claim of HOLE, inside the event (every stripe lock held). The put of
 * TOP lists TOP and its unheld hand-off reaches W's stripe (AFTER_ELIGIBLE, once per
 * race) and waits for the event's hold (tl7 B1: no skip on q.lock). The held serve then
 * hands W HOLE; the put finds the queue empty and TOP stays free. Before c2 the put's
 * serve claimed and blocked on the stripe.
 */
static void slot_k13_serve_bit_crossing_test(struct kunit *test)
{
	if (num_online_cpus() < 2)	/* first: nothing is allocated yet; the raise spins under every stripe lock */
		kunit_skip(test, "needs two online CPUs");
	slot_rk_raise_test(test, RK_RAISE_PARK);
}

/*
 * K14, directed (r6, m-3): the real window. A non-privileged waiter is parked by a full
 * table on its own CPU stripe; a put's offer reads that stripe eligible, and the drain
 * starts (the hook sets DRAINING) between that read and the assign. The R-hand check
 * (B20) refuses the waiter, the freed slot is not handed over, and the serve then ends
 * on its own: the waiter's stripe is no longer eligible.
 */
static atomic_t slot_k14_windows;

static void slot_k14_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point == NFS4_SLOT_HOOK_AFTER_ELIGIBLE && atomic_inc_return(&slot_k14_windows) == 1)
		set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);	/* the drain starts in the window */
}

static void slot_k14_draining_refuses_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *w = slot_test_task(test, 1, false);

	atomic_set(&slot_k14_windows, 0);
	slot_test_claim(test, tbl);			/* slot 0 */
	slot_test_claim(test, tbl);			/* slot 1: the table is full */
	slot_test_park(test, tbl, w);			/* the product path: its CPU stripe */
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_k14_hook);
	nfs4_slot_put(tbl, 0);				/* claim + offer: eligible read, DRAINING, assign */
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_k14_windows), 1);	/* one offer, through the window */
	KUNIT_EXPECT_NULL(test, w->res.sr_slot);			/* R-hand refused W */
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&w->task));
	KUNIT_EXPECT_FALSE(test, test_bit(0, tbl->used_slots));	/* the refused slot is free again */
	KUNIT_EXPECT_TRUE(test, test_bit(1, tbl->used_slots));	/* the other claim is untouched */
	clear_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	slot_test_put_table(tbl);
}

static void slot_k14_drain_start_crossing_test(struct kunit *test)
{
	slot_rk_raise_test(test, RK_DRAIN_START);
}

static void slot_k15_interrupted_drain_test(struct kunit *test)
{
	slot_rk_raise_test(test, RK_DRAIN_END);
}

/*
 * K15b (r6, m-4 row 16): DRAINING is cleared only inside the all-stripes hold (R-event,
 * B16). A privileged waiter publishing on its stripe holds that stripe's lock; while it
 * holds it, an end of drain started on the other CPU must not clear DRAINING. The hook
 * holds the lock until the other thread signals that it is calling the end of drain, then
 * for a settle in which an unheld clear would land.
 */
#define SLOT_TEST_K15B_SETTLE_MS	10	/* after that signal, still under the stripe lock */

static struct {
	struct completion go, ending, done;
	atomic_t hits;
	int before, ended, after;
} slot_k15b;

static void slot_k15b_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	unsigned long end = jiffies + SLOT_TEST_WAIT;

	if (point != NFS4_SLOT_HOOK_PUBLISH || atomic_inc_return(&slot_k15b.hits) != 1)
		return;
	slot_k15b.before = nfs4_slot_tbl_draining(tbl);
	complete(&slot_k15b.go);
	while (!completion_done(&slot_k15b.ending) && time_before(jiffies, end))
		cpu_relax();			/* under the stripe lock: spin, not sleep */
	slot_k15b.ended = completion_done(&slot_k15b.ending);
	mdelay(SLOT_TEST_K15B_SETTLE_MS);
	slot_k15b.after = nfs4_slot_tbl_draining(tbl);
}

static int slot_k15b_thread(void *data)
{
	struct nfs4_slot_table *tbl = data;

	if (wait_for_completion_timeout(&slot_k15b.go, SLOT_TEST_WAIT)) {
		complete(&slot_k15b.ending);	/* just before the end of drain */
		nfs4_slot_tbl_end_drain(tbl);
	}
	complete(&slot_k15b.done);
	return 0;
}

static void slot_k15b_end_drain_in_hold_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl;
	struct slot_test_task *priv;
	struct slot_test_exit *ex;

	if (num_online_cpus() < 2)	/* first: nothing is allocated yet; the hook spins under the stripe lock */
		kunit_skip(test, "needs two online CPUs");
	tbl = slot_test_table(test, 1);
	priv = slot_test_task(test, 1, true);
	memset(&slot_k15b, 0, sizeof(slot_k15b));
	init_completion(&slot_k15b.go);
	init_completion(&slot_k15b.ending);
	init_completion(&slot_k15b.done);
	ex = slot_test_put_on_exit(test, tbl, &slot_k15b.go);
	slot_test_claim(test, tbl);			/* the table is full */
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	slot_test_start_worker(test, ex, slot_k15b_thread, "slot-test-k15b");
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_k15b_hook);
	slot_test_park(test, tbl, priv);		/* the privileged stripe, during the drain */
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	KUNIT_ASSERT_GT(test, wait_for_completion_timeout(&slot_k15b.done, SLOT_TEST_WAIT), 0UL);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_k15b.hits), 1);
	KUNIT_EXPECT_EQ(test, slot_k15b.before, 1);
	KUNIT_EXPECT_EQ(test, slot_k15b.ended, 1);	/* the end of drain ran inside the hold */
	KUNIT_EXPECT_EQ(test, slot_k15b.after, 1);	/* not cleared while a stripe lock was held */
	KUNIT_EXPECT_FALSE(test, nfs4_slot_tbl_draining(tbl));
}

/*
 * K20 (B26): a lock-free claim whose limit is lowered between its bit set and its
 * second read of the limit gives the bit back untouched and starts a new pass from
 * bit 0. Three shapes: the lower leaves no slot (NULL); the lower comes with a freed
 * lower slot (that slot, P-low per pass); no lower (the claim keeps its slot). A lower
 * in its grace period (LOWERING set) no longer sends the claim to slot_tbl_lock.
 * The hook runs in the claimer's RCU section: it takes the lock and stores the limit
 * as nfs41_set_max_slotid_locked() does for a lower; it does not sleep.
 */
#define SLOT_TEST_K20_SLOTS	8U
#define SLOT_TEST_K20_LOW	2U	/* slots 0..LOW held; the claim finds LOW + 1 */
static struct {
	bool lower, free0;
	unsigned int hits;
	bool bit_seen;
} slot_k20;

static void slot_k20_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point != NFS4_SLOT_HOOK_CLAIM_RECHECK || slot_k20.hits++)
		return;
	slot_k20.bit_seen = test_bit(SLOT_TEST_K20_LOW + 1, tbl->used_slots);
	if (!slot_k20.lower)
		return;
	spin_lock(&tbl->slot_tbl_lock);
	WRITE_ONCE(tbl->max_slotid, SLOT_TEST_K20_LOW);		/* the lower's store */
	spin_unlock(&tbl->slot_tbl_lock);
	if (slot_k20.free0)
		nfs4_slot_put(tbl, 0);				/* no waiter: only the clear */
}

static struct nfs4_slot *slot_k20_claim(struct kunit *test, struct nfs4_slot_table *tbl,
					bool lower, bool free0)
{
	struct nfs4_slot *slot;

	memset(&slot_k20, 0, sizeof(slot_k20));
	slot_k20.lower = lower;
	slot_k20.free0 = free0;
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_k20_hook);
	slot = nfs4_slot_claim(tbl, false);
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	KUNIT_EXPECT_GE(test, slot_k20.hits, 1U);
	KUNIT_EXPECT_TRUE(test, slot_k20.bit_seen);		/* the claim had set LOW + 1 */
	return slot;
}

static void slot_k20_claim_recheck_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_K20_SLOTS);
	struct nfs4_slot *slot;
	u32 i;

	for (i = 0; i <= SLOT_TEST_K20_LOW; i++) {
		slot = nfs4_slot_claim(tbl, false);
		KUNIT_ASSERT_NOT_NULL(test, slot);
		KUNIT_ASSERT_EQ(test, slot->slot_nr, i);
	}

	/* No lower, but one pending in its grace period: lock-free, keeps LOW + 1. */
	spin_lock(&tbl->slot_tbl_lock);
	nfs4_slot_lower_begin(tbl);
	spin_unlock(&tbl->slot_tbl_lock);
	slot = slot_k20_claim(test, tbl, false, false);
	spin_lock(&tbl->slot_tbl_lock);
	nfs4_slot_lower_end(tbl);
	spin_unlock(&tbl->slot_tbl_lock);
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, SLOT_TEST_K20_LOW + 1);
	KUNIT_EXPECT_EQ(test, slot_k20.hits, 1U);
	nfs4_slot_put(tbl, slot->slot_nr);

	/* Lowered after the set, every slot at or below the new limit held: no slot. */
	slot = slot_k20_claim(test, tbl, true, false);
	KUNIT_EXPECT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot_k20.hits, 1U);		/* the second pass set no bit */
	KUNIT_EXPECT_FALSE(test, test_bit(SLOT_TEST_K20_LOW + 1, tbl->used_slots));
	KUNIT_EXPECT_EQ(test, bitmap_weight(tbl->used_slots, NFS4_MAX_SLOT_TABLE),
			SLOT_TEST_K20_LOW + 1);
	slot_test_set_limit(tbl, SLOT_TEST_K20_SLOTS - 1);

	/* Lowered after the set, slot 0 freed: the new pass starts at bit 0. */
	slot = slot_k20_claim(test, tbl, true, true);
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, 0U);
	KUNIT_EXPECT_EQ(test, slot_k20.hits, 2U);		/* one give-back, one kept set */
	KUNIT_EXPECT_FALSE(test, test_bit(SLOT_TEST_K20_LOW + 1, tbl->used_slots));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), SLOT_TEST_K20_LOW);

	for (i = 0; i <= SLOT_TEST_K20_LOW; i++)
		nfs4_slot_put(tbl, i);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * K22, lower then raise inside one claim: slots 0..2 held, the claim sets 3, the limit is
 * lowered to 2 and raised to 4 before its limit read. A waiter parked in between is served
 * the free slot 4 by the raise; the claim reads limit 4 and keeps 3. No slot above the limit
 * is handed out and the waiter is not lost.
 *
 * The hook runs inside the claim's RCU section, so it must not sleep: not
 * slot_test_set_limit() (nfs41_set_target_slotid() and nfs41_update_target_slotid()
 * are might_sleep()). The raise is made as nfs41_set_target_slotid(4) then a
 * reply (4, 4) leave the table, under slot_tbl_lock, and its R-event serve is
 * nfs4_slot_tbl_end_drain()'s: DRAINING is set in the same lock hold and cleared
 * there between nfs4_slot_event_begin() and nfs4_slot_event_end(), whose serve
 * reads the raised limit. The claim tested DRAINING at entry (B23) and never
 * again, and the serve runs after the clear, so the bit changes nothing else.
 */
static struct slot_test_task *slot_k22_w;

static void slot_k22_raise(struct nfs4_slot_table *tbl, u32 n)
{
	spin_lock(&tbl->slot_tbl_lock);
	WRITE_ONCE(tbl->target_highest_slotid, n);
	WRITE_ONCE(tbl->generation, tbl->generation + 1);
	WRITE_ONCE(tbl->d_target_highest_slotid, 0);
	WRITE_ONCE(tbl->d2_target_highest_slotid, 0);
	WRITE_ONCE(tbl->server_highest_slotid, n);
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	smp_store_release(&tbl->max_slotid, n);			/* the raise's store (B12) */
	spin_unlock(&tbl->slot_tbl_lock);
	nfs4_slot_tbl_end_drain(tbl);				/* the R-event: serves the waiter */
}

static void slot_k22_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point != NFS4_SLOT_HOOK_CLAIM_RECHECK || slot_k22_w->res.sr_slot)
		return;
	spin_lock(&tbl->slot_tbl_lock);
	WRITE_ONCE(tbl->max_slotid, 2);				/* the lower's store */
	spin_unlock(&tbl->slot_tbl_lock);
	nfs4_slot_sleep(tbl, &slot_k22_w->task, &slot_k22_w->args, &(bool){ true });
	slot_k22_raise(tbl, 4);					/* the raise, serves the waiter */
}

static void slot_k22_lower_raise_one_claim_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 5);
	struct nfs4_slot *slot;
	u32 i;

	slot_k22_w = slot_test_task(test, 1, false);
	slot_test_set_limit(tbl, 3);
	for (i = 0; i < 3; i++)
		KUNIT_ASSERT_NOT_NULL(test, nfs4_slot_claim(tbl, false));
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_k22_hook);
	slot = nfs4_slot_claim(tbl, false);
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, 3U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), 4U);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&slot_k22_w->task));
	KUNIT_ASSERT_NOT_NULL(test, slot_k22_w->res.sr_slot);
	KUNIT_EXPECT_EQ(test, slot_k22_w->res.sr_slot->slot_nr, 4U);
	for (i = 0; i <= 4; i++)
		nfs4_slot_put(tbl, i);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * K16 after a lower and its claim: the retire reply aborts on a claim that kept HOLE
 * (and succeeds on a refused one); then a raise with a queued waiter, the claim given up.
 */
static void slot_k16_after(struct kunit *test, struct nfs4_slot_table *tbl)
{
	struct nfs4_slot *got = READ_ONCE(slot_rk.claimed);

	KUNIT_EXPECT_TRUE(test, !got || got->slot_nr == SLOT_TEST_RK_HOLE);
	slot_test_set_limit(tbl, SLOT_TEST_RK_LOW);		/* the retire reply */
	KUNIT_EXPECT_LE(test, tbl->max_slotid, SLOT_TEST_RK_LOW);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid,
			got ? SLOT_TEST_RK_TOP : SLOT_TEST_RK_LOW);
	KUNIT_EXPECT_EQ(test, nfs4_test_locked_slot(tbl, SLOT_TEST_RK_HOLE), !!got);
	slot_rk_park_w(test, tbl);
	if (got)
		nfs4_slot_put(tbl, got->slot_nr);		/* the claim is given up */
	slot_test_set_limit(tbl, SLOT_TEST_RK_TOP);
	/* serial: no serve bit, so HOLE */
	KUNIT_EXPECT_EQ(test, slot_rk_expect_w_served(test, tbl), SLOT_TEST_RK_HOLE);
	slot_rk_release_all(tbl);
}

/* K16 with random delays, one race: true if the claim kept HOLE. */
static bool slot_k16_random_rep(struct kunit *test, struct nfs4_slot_table *tbl)
{
	bool kept;

	slot_rk.mode = RK_K16_RANDOM;
	slot_rk_hold(test, tbl, SLOT_TEST_RK_LOW + 1);
	WRITE_ONCE(slot_rk.claimed, NULL);
	slot_rk_run(test, 2);
	kept = slot_rk.claimed;
	slot_k16_after(test, tbl);
	return kept;
}

static void slot_k16_lower_vs_claim_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl;
	unsigned long end;
	unsigned int rep, kept = 0;

	if (num_online_cpus() < 2)	/* first: nothing is allocated yet; the claim spins in its RCU section */
		kunit_skip(test, "needs two online CPUs");
	tbl = slot_test_table(test, SLOT_TEST_RK_SLOTS);
	end = jiffies + SLOT_TEST_WAIT;

	/* Directed: the claim is held between its scan and its set while the lower begins. */
	slot_rk_begin(test, tbl, RK_K16_PARK_CLAIM, 2);
	slot_rk_hold(test, tbl, SLOT_TEST_RK_LOW + 1);
	slot_rk_start(0);
	while (!atomic_read(&slot_rk.at_scan)) {
		KUNIT_ASSERT_TRUE(test, time_before(jiffies, end));
		msleep(1);
	}
	slot_rk_start(1);
	while (!test_bit(NFS4_SLOT_TBL_LOWERING, &tbl->slot_tbl_state)) {
		KUNIT_ASSERT_TRUE(test, time_before(jiffies, end));
		msleep(1);
	}
	msleep(jiffies_to_msecs(SLOT_TEST_K4A_HOLD));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), SLOT_TEST_RK_TOP);	/* the lower has not stored */
	KUNIT_EXPECT_EQ(test, wait_for_completion_timeout(&slot_rk.done[1], 1), 0UL);
	atomic_set(&slot_rk.release_claim, 1);
	slot_rk_wait(test, 0);
	slot_rk_wait(test, 1);
	KUNIT_ASSERT_NOT_NULL(test, slot_rk.claimed);			/* the claim got HOLE and keeps it */
	slot_k16_after(test, tbl);
	slot_rk_end();

	/* Random delays. */
	slot_rk_begin(test, tbl, RK_K16_RANDOM, 2);
	for (rep = 0; rep < SLOT_TEST_RK_REPS; rep++)
		kept += slot_k16_random_rep(test, tbl);
	slot_rk_end();
	kunit_info(test, "K16: %u iterations, claim kept %u, refused %u, scan hook hits %d",
		   rep, kept, rep - kept, atomic_read(&slot_rk.scan_hits));
	slot_test_put_table(tbl);
}

/*
 * K24: where the lower's store falls against a claim's B26 limit read. At CLAIM_RECHECK
 * (before B26): the claim gives LOW + 1 back and is refused, no slot above the limit is kept.
 * At CLAIM_SET (after B26): the claim is ordered before the lower and keeps LOW + 1 (Lemma S),
 * which is not a violation; the retire then aborts on its bit.
 */
static unsigned int slot_k24_point;
static bool slot_k24_done;

static void slot_k24_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point == slot_k24_point && !slot_k24_done) {
		slot_k24_done = true;
		spin_lock(&tbl->slot_tbl_lock);
		WRITE_ONCE(tbl->max_slotid, SLOT_TEST_RK_LOW);	/* the lower's store */
		spin_unlock(&tbl->slot_tbl_lock);
	}
	slot_rk_hook(tbl, point, arg);
}

static void slot_k24_lower_vs_set_test(struct kunit *test)
{
	static const unsigned int points[] = { NFS4_SLOT_HOOK_CLAIM_RECHECK, NFS4_SLOT_HOOK_CLAIM_SET };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(points); i++) {
		unsigned int point = points[i];
		bool after_b26 = point == NFS4_SLOT_HOOK_CLAIM_SET;
		struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_RK_SLOTS);
		struct nfs4_slot *got;

		slot_rk_begin(test, tbl, RK_K16_RANDOM, 0);
		WRITE_ONCE(slot_rk.tsk[0], current);
		slot_k24_point = point;
		slot_k24_done = false;
		slot_rk_hold(test, tbl, SLOT_TEST_RK_LOW + 1);
		WRITE_ONCE(nfs4_slot_kunit_hook, slot_k24_hook);
		got = nfs4_slot_claim(tbl, false);
		WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
		KUNIT_EXPECT_TRUE(test, slot_k24_done);
		KUNIT_EXPECT_EQ(test, atomic_read(&slot_rk.bad), 0);
		KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), SLOT_TEST_RK_LOW);
		if (after_b26) {
			KUNIT_ASSERT_NOT_NULL(test, got);
			KUNIT_EXPECT_EQ(test, got->slot_nr, SLOT_TEST_RK_HOLE);
		} else {
			KUNIT_EXPECT_NULL(test, got);
			KUNIT_EXPECT_FALSE(test, test_bit(SLOT_TEST_RK_HOLE, tbl->used_slots));
		}
		slot_rk_end();
		slot_rk_release_all(tbl);
		slot_test_put_table(tbl);
	}
}

/* K16, second shape (M9), one race; @refused: every slot held, the claim is refused. */
static void slot_k16_parked_rep(struct kunit *test, struct nfs4_slot_table *tbl, bool refused)
{
	int hits = atomic_read(&slot_rk.scan_hits), bad = atomic_read(&slot_rk.bad);

	slot_rk.mode = RK_K16_PARK_LOWER;
	init_completion(&slot_rk.lower_parked);
	init_completion(&slot_rk.lower_go);
	slot_rk_hold(test, tbl, refused ? SLOT_TEST_RK_SLOTS : SLOT_TEST_RK_LOW + 1);
	slot_rk_start(1);
	KUNIT_ASSERT_GT(test, wait_for_completion_timeout(&slot_rk.lower_parked, SLOT_TEST_WAIT), 0UL);
	slot_rk_start(0);
	slot_rk_wait(test, 0);			/* the claim ends while the lower is parked */
	/* c2 restated (was GE, vacuous): a kept claim passed AFTER_SCAN lock-free during the lower; a refused one took no id */
	if (refused)
		KUNIT_EXPECT_EQ(test, atomic_read(&slot_rk.scan_hits), hits);
	else
		KUNIT_EXPECT_GT(test, atomic_read(&slot_rk.scan_hits), hits);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_rk.bad), bad);
	KUNIT_EXPECT_EQ(test, !!slot_rk.claimed, !refused);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), SLOT_TEST_RK_TOP);
	complete(&slot_rk.lower_go);
	slot_rk_wait(test, 1);
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, SLOT_TEST_RK_LOW);
	slot_rk_release_all(tbl);
	slot_test_set_limit(tbl, SLOT_TEST_RK_TOP);
}

/* K16, second shape (M9): a lower parked after nfs4_slot_lower_begin; a new claim stays lock-free (B26). */
static void slot_k16_lower_parked_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_RK_SLOTS);
	unsigned int rep;

	slot_rk_begin(test, tbl, RK_K16_PARK_LOWER, 2);
	for (rep = 0; rep < 2 * SLOT_TEST_RK_REPS; rep++)
		slot_k16_parked_rep(test, tbl, rep & 1);
	slot_rk_end();
	kunit_info(test, "K16 M9: %u iterations, oracle failures %d", rep, atomic_read(&slot_rk.bad));
	slot_test_put_table(tbl);
}

/*
 * K18: a task signalled between the event's assign and its finish (the task is dequeued and
 * collected, not yet started). An async task, so the wake is deferred; its callback counts wakes.
 */
static struct slot_k18 {
	struct slot_test_task *victim;
	atomic_t wakes;
	struct completion released;
} slot_k18;

static void slot_k18_callback(struct rpc_task *task)
{
	atomic_inc(&slot_k18.wakes);
}

static void slot_k18_release(void *calldata)
{
	complete(&slot_k18.released);
}

static const struct rpc_call_ops slot_k18_ops = { .rpc_release = slot_k18_release };

static void slot_k18_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point == NFS4_SLOT_HOOK_BEFORE_FINISH && arg == &slot_k18.victim->task)
		rpc_signal_task(&slot_k18.victim->task);
}

static void slot_k18_signal_deferred_wake_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *st = slot_test_task(test, 1, false);

	memset(&slot_k18, 0, sizeof(slot_k18));
	init_completion(&slot_k18.released);
	st->task.tk_flags |= RPC_TASK_ASYNC;
	atomic_set(&st->task.tk_count, 1);
	st->task.tk_ops = &slot_k18_ops;
	slot_test_claim(test, tbl);				/* limit 0, slot 0 held */
	slot_test_park(test, tbl, st);
	st->task.tk_callback = slot_k18_callback;
	slot_k18.victim = st;
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_k18_hook);
	slot_test_set_limit(tbl, 1);				/* the raise assigns slot 1 to st */
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);

	KUNIT_EXPECT_GT(test, wait_for_completion_timeout(&slot_k18.released, SLOT_TEST_WAIT), 0UL);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_k18.wakes), 1);	/* exactly one wake */
	KUNIT_EXPECT_EQ(test, READ_ONCE(st->task.tk_rpc_status), -ERESTARTSYS);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&st->task));
	KUNIT_ASSERT_NOT_NULL(test, st->res.sr_slot);
	KUNIT_EXPECT_EQ(test, st->res.sr_slot->slot_nr, 1U);
	KUNIT_EXPECT_TRUE(test, debug_locks);
	nfs4_slot_put(tbl, 0);
	nfs4_slot_put(tbl, 1);
	slot_test_put_table(tbl);
}

/*
 * nfs4-slot-table-stress (design r4 9.4, packet hard gate "arm64 stress"): the K2 shape at full
 * width (claimers, limit changers, a drain cycler, the lost-wake monitor) on the session table,
 * carrying the K2, K3, K5 and K11 oracles in its hooks, while this thread repeats the K13-K16
 * races on a second, 4-slot table (their oracles need its exact state). One hook serves both
 * tables. The window is slot_stress_seconds; 0 (the default) skips the case. The window runs
 * as parts of at most SLOT_TEST_STRESS_PART_SECS, each a self-contained KUnit case; the last
 * part judges the counters summed over every part.
 */
#define SLOT_TEST_STRESS_SECS	0U	/* default window: the case skips */
/* The KUnit runner waits uninterruptibly on a case and the hung-task check fires at 120 s. */
#define SLOT_TEST_STRESS_PART_SECS	100U
/* The "every component ran" expectations below are certain at the gate window (set by the kit); shorter windows can miss a component. */

static unsigned int slot_stress_seconds = SLOT_TEST_STRESS_SECS;
module_param(slot_stress_seconds, uint, 0444);
MODULE_PARM_DESC(slot_stress_seconds, "stress window in seconds (0: the stress case skips)");

enum { STRESS_K13, STRESS_K14, STRESS_K15, STRESS_K16, STRESS_RK };

/* The counters of every part so far (reset by part 1); the last part judges and prints them. */
static struct slot_stress_total {
	long n_claim, n_sleep, n_select, n_own, n_drain, n_drain_intr, n_wake, n_ho_checked;
	long n_raise, n_lower, peak_lower, n_mon, n_fail, n_ho_skipped;
	unsigned int reps[STRESS_RK];
	int bad;
} slot_stress_tot;

static unsigned int slot_stress_parts(void)
{
	return max(1U, DIV_ROUND_UP(slot_stress_seconds, SLOT_TEST_STRESS_PART_SECS));
}

/* Seconds of part i (1-based): the rest of the window, at most one part. */
static unsigned int slot_stress_part_secs(unsigned int i)
{
	return min(SLOT_TEST_STRESS_PART_SECS,
		   slot_stress_seconds - (i - 1) * SLOT_TEST_STRESS_PART_SECS);
}

static const void *slot_stress_gen_params(struct kunit *test, const void *prev, char *desc)
{
	unsigned long i = (unsigned long)prev + 1;

	if (i > slot_stress_parts())
		return NULL;
	if (slot_stress_seconds)
		snprintf(desc, KUNIT_PARAM_DESC_SIZE, "part %lu/%u %us", i, slot_stress_parts(),
			 slot_stress_part_secs(i));
	else
		snprintf(desc, KUNIT_PARAM_DESC_SIZE, "part 1/1 window 0");
	return (const void *)i;
}

static void slot_stress_accumulate(unsigned int part, const unsigned int *reps)
{
	struct slot_stress_total *t = &slot_stress_tot;
	unsigned int c;

	if (part == 1)
		memset(t, 0, sizeof(*t));
	t->n_claim += atomic_long_read(&slot_k2.n_claim);
	t->n_sleep += atomic_long_read(&slot_k2.n_sleep);
	t->n_select += atomic_long_read(&slot_k2.n_select);
	t->n_own += atomic_long_read(&slot_k2.n_own);
	t->n_drain += atomic_long_read(&slot_k2.n_drain);
	t->n_drain_intr += atomic_long_read(&slot_k2.n_drain_intr);
	t->n_wake += atomic_long_read(&slot_k2.n_wake);
	t->n_ho_checked += atomic_long_read(&slot_k2.n_ho_checked);
	t->n_raise += atomic_long_read(&slot_k2.n_raise);
	t->n_lower += atomic_long_read(&slot_k2.n_lower);
	t->peak_lower = max(t->peak_lower, atomic_long_read(&slot_k2.peak_lower));
	t->n_mon += atomic_long_read(&slot_k2.n_mon);
	t->n_fail += atomic_long_read(&slot_k2.n_fail);
	t->n_ho_skipped += atomic_long_read(&slot_k2.n_ho_skipped);
	t->bad += atomic_read(&slot_rk.bad);
	for (c = 0; c < STRESS_RK; c++)
		t->reps[c] += reps[c];
}

static void slot_stress_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (tbl == slot_rk.tbl)
		slot_rk_hook(tbl, point, arg);
	else
		slot_k2_hook(tbl, point, arg);
}

struct slot_stress_exit {
	struct kunit *test;
	struct nfs4_slot_table *k2, *rk;
	const char *at;			/* the K13-K16 shape in progress */
};

/* Runs after an aborting assert too: no thread outlives the tables. */
static void slot_stress_unhook_put(void *data)
{
	struct slot_stress_exit *ex = data;
	unsigned int i;

	if (ex->at) {			/* an assert ended the case inside a shape */
		kunit_err(ex->test, "%s: a role did not finish within SLOT_TEST_WAIT", ex->at);
		for (i = 0; i < SLOT_TEST_RK_ROLES; i++)
			sched_show_task(slot_rk.tsk[i]);
	}
	slot_k2_stop();
	atomic_set_release(&slot_rk.release_claim, 1);
	complete_all(&slot_rk.lower_go);
	slot_rk_end();
	slot_test_put_table(ex->rk);
	slot_test_put_table(ex->k2);
}

/*
 * The K13 parked raise spins under every stripe lock until the put runs.  On a loaded machine
 * the put can be queued behind the spinner on its CPU, so the raise and the other roles never
 * share one.
 */
static void slot_stress_pin_rk(void)
{
	unsigned int a = cpumask_first(cpu_online_mask), b = cpumask_next(a, cpu_online_mask);
	unsigned int i;

	if (b >= nr_cpu_ids)
		return;				/* one CPU: the parked raise does not run */
	set_cpus_allowed_ptr(slot_rk.tsk[0], cpumask_of(a));
	for (i = 1; i < SLOT_TEST_RK_ROLES; i++)
		set_cpus_allowed_ptr(slot_rk.tsk[i], cpumask_of(b));
}

/* One race of each K13-K16 shape; false at the first oracle failure, named by component. */
static bool slot_stress_rk_round(struct kunit *test, struct slot_stress_exit *ex,
				 unsigned int *reps, unsigned int round)
{
	struct nfs4_slot_table *tbl = ex->rk;
	static const char * const name[STRESS_RK] = { "K13", "K14", "K15", "K16" };
	unsigned int c;

	for (c = 0; c < STRESS_RK; c++) {
		int bad = atomic_read(&slot_rk.bad);

		ex->at = name[c];
		switch (c) {
		case STRESS_K13:
			slot_rk_raise_rep(test, tbl, RK_RAISE);
			if (num_online_cpus() > 1)	/* the raise spins under every stripe lock */
				slot_rk_raise_rep(test, tbl, RK_RAISE_PARK);
			break;
		case STRESS_K14:
			slot_rk_raise_rep(test, tbl, RK_DRAIN_START);
			break;
		case STRESS_K15:
			slot_rk_raise_rep(test, tbl, RK_DRAIN_END);
			break;
		case STRESS_K16:
			slot_k16_random_rep(test, tbl);
			slot_k16_parked_rep(test, tbl, round & 1);
			break;
		}
		ex->at = NULL;
		reps[c]++;
		if (atomic_read(&slot_rk.bad) != bad || test->status == KUNIT_FAILURE) {
			KUNIT_FAIL(test, "%s oracle failed at race %u (oracle failures %d)",
				   name[c], reps[c], atomic_read(&slot_rk.bad));
			return false;
		}
	}
	return true;
}

static void slot_stress_test(struct kunit *test)
{
	struct slot_stress_total *t = &slot_stress_tot;
	struct slot_stress_exit *ex;
	struct nfs4_session *ses;
	unsigned int reps[STRESS_RK] = {}, round = 0, c;
	unsigned int part = (unsigned long)test->param_value, parts = slot_stress_parts();
	unsigned long end;

	if (!slot_stress_seconds)
		kunit_skip(test, "window 0: set localio_cpu_kunit.slot_stress_seconds");
	ses = slot_test_session(test, SLOT_TEST_K2_SLOTS);
	ex = kunit_kzalloc(test, sizeof(*ex), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ex);
	ex->test = test;
	ex->k2 = &ses->fc_slot_table;
	ex->rk = slot_test_table(test, SLOT_TEST_RK_SLOTS);
	allow_signal(SIGUSR1);
	slot_rk_begin(test, ex->rk, RK_RAISE, SLOT_TEST_RK_ROLES);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, slot_stress_unhook_put, ex), 0);
	slot_stress_pin_rk();
	slot_k2_launch(test, ex->k2, SLOT_TEST_K2_SLOTS, SLOT_TEST_STRESS_CLAIMERS,
		       SLOT_TEST_STRESS_CHANGERS, false);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_stress_hook);

	end = jiffies + slot_stress_part_secs(part) * HZ;
	while (time_before(jiffies, end) && !READ_ONCE(slot_k2.stop) &&
	       slot_stress_rk_round(test, ex, reps, round))
		round++;
	KUNIT_EXPECT_TRUE(test, slot_k2_stop());
	slot_rk_end();
	slot_stress_accumulate(part, reps);

	kunit_info(test, "part %u/%u (%us): K2 claims %ld, K13 %u K14 %u K15 %u K16 %u, oracle failures %ld/%d",
		   part, parts, slot_stress_part_secs(part), atomic_long_read(&slot_k2.n_claim),
		   reps[STRESS_K13], reps[STRESS_K14], reps[STRESS_K15], reps[STRESS_K16],
		   atomic_long_read(&slot_k2.n_fail), atomic_read(&slot_rk.bad));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&slot_k2.n_fail), 0L);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_rk.bad), 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&slot_k2.n_ho_skipped), 0L);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_tbl_draining(ex->k2));
	KUNIT_EXPECT_TRUE(test, bitmap_empty(ex->k2->used_slots, NFS4_MAX_SLOT_TABLE));
	if (IS_ENABLED(CONFIG_PROVE_LOCKING))
		KUNIT_EXPECT_TRUE(test, debug_locks);
	if (part != parts)
		return;

	kunit_info(test, "stress %us, %u+%u kthreads: K2 claims %ld sleeps %ld selections %ld, K3 checks %ld, K5 drains %ld (interrupted %ld), K11 wakes %ld, K13 %u, K14 %u, K15 %u, K16 %u, hand-offs %ld, raises %ld, lowers %ld, peak lower-path sleepers %ld, monitor checks %ld, oracle failures K2-K11 %ld K13-K16 %d",
		   slot_stress_seconds, slot_k2.nthreads, SLOT_TEST_RK_ROLES, t->n_claim, t->n_sleep,
		   t->n_select, t->n_own, t->n_drain, t->n_drain_intr, t->n_wake,
		   t->reps[STRESS_K13], t->reps[STRESS_K14], t->reps[STRESS_K15],
		   t->reps[STRESS_K16], t->n_ho_checked, t->n_raise, t->n_lower, t->peak_lower,
		   t->n_mon, t->n_fail, t->bad);
	KUNIT_EXPECT_EQ(test, t->n_fail, 0L);
	KUNIT_EXPECT_EQ(test, t->bad, 0);
	KUNIT_EXPECT_EQ(test, t->n_ho_skipped, 0L);
	/* every component ran, over the whole window */
	KUNIT_EXPECT_GT(test, t->n_claim, 0L);
	KUNIT_EXPECT_GT(test, t->n_own, 0L);
	KUNIT_EXPECT_GT(test, t->n_drain, 0L);
	KUNIT_EXPECT_GT(test, t->n_drain_intr, 0L);
	KUNIT_EXPECT_GT(test, t->n_wake, 0L);
	KUNIT_EXPECT_GT(test, t->n_ho_checked, 0L);
	KUNIT_EXPECT_GT(test, t->n_raise, 0L);
	KUNIT_EXPECT_GT(test, t->n_lower, 0L);
	KUNIT_EXPECT_GT(test, t->n_mon, 0L);
	for (c = 0; c < STRESS_RK; c++)
		KUNIT_EXPECT_GT(test, t->reps[c], 0U);
}

/*
 * C1: a session's table reaches NFS4_MAX_SLOT_TABLE (65536) slots and stops
 * there, whatever the server grants; the NFSv4.0 table stays at 1024.  Slot
 * structs follow the grant: one chunk before the raise, every chunk after.
 */
static void slot_c1_cap_65536_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct nfs4_slot reply_slot = {};
	struct nfs4_slot *slot;

	KUNIT_EXPECT_EQ(test, NFS4_MAX_SLOT_TABLE, 65536U);
	KUNIT_EXPECT_EQ(test, NFS40_SLOT_TABLE_SIZE, 1024U);
	KUNIT_EXPECT_EQ(test, ARRAY_SIZE(tbl->used_slots),
			(size_t)(NFS4_MAX_SLOT_TABLE / BITS_PER_LONG));
	KUNIT_EXPECT_EQ(test, ARRAY_SIZE(tbl->chunk), ARRAY_SIZE(tbl->used_slots));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->nchunks), 1U);
	slot_test_set_limit(tbl, NFS4_MAX_SLOTID);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), NFS4_MAX_SLOTID);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->nchunks), (u32)SLOT_TABLE_SZ);

	/* A grant past the cap leaves the table at the cap */
	reply_slot.generation = READ_ONCE(tbl->generation);
	slot_test_reply(tbl, &reply_slot, 2 * NFS4_MAX_SLOT_TABLE - 1,
			2 * NFS4_MAX_SLOT_TABLE - 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), NFS4_MAX_SLOTID);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->server_highest_slotid),
			NFS4_MAX_SLOTID);

	/* The top slot exists; none above it */
	spin_lock(&tbl->slot_tbl_lock);
	slot = nfs4_lookup_slot(tbl, NFS4_MAX_SLOTID);
	KUNIT_EXPECT_FALSE(test, IS_ERR_OR_NULL(slot));
	if (!IS_ERR_OR_NULL(slot))
		KUNIT_EXPECT_EQ(test, slot->slot_nr, NFS4_MAX_SLOTID);
	KUNIT_EXPECT_TRUE(test, IS_ERR(nfs4_lookup_slot(tbl, NFS4_MAX_SLOT_TABLE)));

	/* Slot 65535 (last used_slots bit, last chunk slot) claims and frees */
	slot = nfs4_slot_claim_id_locked(tbl, NFS4_MAX_SLOTID);
	KUNIT_EXPECT_NOT_NULL(test, slot);
	if (slot)
		KUNIT_EXPECT_EQ(test, slot->slot_nr, NFS4_MAX_SLOTID);
	KUNIT_EXPECT_TRUE(test, nfs4_test_locked_slot(tbl, NFS4_MAX_SLOTID));
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim_id_locked(tbl, NFS4_MAX_SLOTID));
	spin_unlock(&tbl->slot_tbl_lock);
	if (slot)
		nfs4_slot_put(tbl, NFS4_MAX_SLOTID);
	KUNIT_EXPECT_FALSE(test, nfs4_test_locked_slot(tbl, NFS4_MAX_SLOTID));
	slot_test_put_table(tbl);
}

/*
 * C1b (F5): a grant above NFS4_SLOT_TOP_FIXED raises max_slotid but not the
 * claim bound. top starts at the ceiling and never rises above
 * min(NFS4_SLOT_TOP_FIXED, max_slotid) | 63 = 49151, so with [0, 49150] in use
 * a FULL take gets 49151 and then nothing, while every id in
 * (49151, 65535] stays a clear, populated bit.
 */
static void slot_c1b_grant_above_ceiling_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct nfs4_slot *slot;
	u32 i;

	KUNIT_EXPECT_EQ(test, NFS4_SLOT_TOP_FIXED | 63U, NFS4_SLOT_TOP_FIXED);
	slot_test_set_limit(tbl, NFS4_MAX_SLOTID);
	KUNIT_ASSERT_EQ(test, READ_ONCE(tbl->max_slotid), NFS4_MAX_SLOTID);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), NFS4_SLOT_TOP_FIXED);
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), NFS4_SLOT_TOP_FIXED);

	nfs4_slot_kunit_fill(tbl, 0, NFS4_SLOT_TOP_FIXED - 1);
	slot = nfs4_slot_claim(tbl, true);	/* FULL: a FAST take may miss one free id */
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, NFS4_SLOT_TOP_FIXED);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, true));
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim_locked(tbl));
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), NFS4_SLOT_TOP_FIXED);
	KUNIT_EXPECT_EQ(test, (u32)find_next_bit(tbl->used_slots, NFS4_MAX_SLOT_TABLE,
						 NFS4_SLOT_TOP_FIXED + 1),
			NFS4_MAX_SLOT_TABLE);
	KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tbl), NFS4_SLOT_TOP_FIXED + 1);

	for (i = 0; i <= NFS4_SLOT_TOP_FIXED; i++)
		nfs4_slot_put(tbl, i);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	KUNIT_EXPECT_LE(test, READ_ONCE(tbl->top), NFS4_SLOT_TOP_FIXED);
	slot_test_put_table(tbl);
}

/*
 * C2: do_renew_lease() takes no cl_lock; under concurrent renewers
 * cl_last_renewal never moves backwards and ends at the latest timestamp
 * any renewer stored.
 */
#define SLOT_TEST_RENEWERS	4
#define SLOT_TEST_RENEWS	20000U

struct slot_test_renew {
	struct nfs_client	*clp;
	unsigned long		base, max;
	struct completion	done;
};

static int slot_test_renew_thread(void *data)
{
	struct slot_test_renew *r = data;
	unsigned int i;

	for (i = 0; i < SLOT_TEST_RENEWS; i++) {
		unsigned long t = r->base + get_random_u32_below(1U << 20);

		do_renew_lease(r->clp, t);
		if (time_after(t, r->max))
			r->max = t;
	}
	complete(&r->done);
	return 0;
}

static void slot_c2_renew_monotonic_test(struct kunit *test)
{
	struct nfs_client *clp = kunit_kzalloc(test, sizeof(*clp), GFP_KERNEL);
	struct slot_test_renew r[SLOT_TEST_RENEWERS];
	unsigned long base = jiffies, last, now, max;
	unsigned int i, started, back = 0;
	bool running;

	KUNIT_ASSERT_NOT_NULL(test, clp);
	clp->cl_last_renewal = base;
	for (started = 0; started < SLOT_TEST_RENEWERS; started++) {
		struct slot_test_renew *p = &r[started];

		p->clp = clp;
		p->base = p->max = base;
		init_completion(&p->done);
		if (IS_ERR(kthread_run(slot_test_renew_thread, p, "c2-renew")))
			break;
	}
	last = base;
	do {
		now = READ_ONCE(clp->cl_last_renewal);
		back += time_before(now, last);
		last = now;
		for (running = false, i = 0; i < started; i++)
			running |= !completion_done(&r[i].done);
		cond_resched();
	} while (running);
	for (max = base, i = 0; i < started; i++) {
		wait_for_completion(&r[i].done);
		if (time_after(r[i].max, max))
			max = r[i].max;
	}
	KUNIT_ASSERT_EQ(test, started, SLOT_TEST_RENEWERS);
	KUNIT_EXPECT_EQ(test, back, 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_last_renewal), max);
}

static int slot_test_renew_once(void *data)
{
	struct slot_test_renew *r = data;

	do_renew_lease(r->clp, r->max);
	complete(&r->done);
	return 0;
}

/*
 * C2: a renewer bound to another CPU completes while the case holds
 * cl_lock (a do_renew_lease() that took cl_lock would time out here).
 */
static void slot_c2_renew_no_cl_lock_test(struct kunit *test)
{
	struct nfs_client *clp;
	struct slot_test_renew r = {};
	struct task_struct *task;
	unsigned int ms;
	bool done;

	if (num_online_cpus() < 2)	/* first: the renewer must run while this CPU spins */
		kunit_skip(test, "needs two online CPUs");
	clp = kunit_kzalloc(test, sizeof(*clp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clp);
	spin_lock_init(&clp->cl_lock);
	clp->cl_last_renewal = jiffies;
	r.clp = clp;
	r.max = clp->cl_last_renewal + 1;
	init_completion(&r.done);
	task = kthread_create(slot_test_renew_once, &r, "c2-renew1");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	migrate_disable();
	kthread_bind(task, cpumask_any_but(cpu_online_mask, raw_smp_processor_id()));
	spin_lock(&clp->cl_lock);
	wake_up_process(task);
	for (ms = 0; !(done = completion_done(&r.done)) && ms < 1000; ms++)
		mdelay(1);
	spin_unlock(&clp->cl_lock);
	migrate_enable();
	wait_for_completion(&r.done);
	KUNIT_EXPECT_TRUE(test, done);
	KUNIT_EXPECT_EQ(test, READ_ONCE(clp->cl_last_renewal), r.max);
}

/*
 * G9 (audit M1): at the maximum stripe count, with every CPU stripe non-empty,
 * the offers of one slot serve every CPU stripe within 8 * (nws - CPU0) offers,
 * though this CPU's own stripe never empties.
 */
static void slot_g9_rotation_fair_max_stripes_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *w[NFS4_SLOT_NWS_MAX] = {};
	DECLARE_BITMAP(served, NFS4_SLOT_NWS_MAX) = {};
	struct nfs4_slot *slot;
	u32 i, r, n, bound;

	slot_test_max_stripes(test, tbl);
	slot = slot_test_claim(test, tbl);
	n = tbl->nws - NFS4_SLOT_WS_CPU0;
	bound = 8 * n;
	migrate_disable();
	for (i = NFS4_SLOT_WS_CPU0; i < tbl->nws; i++) {
		w[i] = slot_test_task(test, i, false);
		slot_g_queue_on(tbl, w[i], i);
	}
	/* tl7 (M6): no rr cursor; every stripe is served within the stated bound. */
	for (r = 0; r < bound; r++) {
		u32 got = tbl->nws;

		if (!nfs4_slot_offer(tbl, slot)) {
			KUNIT_FAIL(test, "offer %u: no waiter served", r);
			break;	/* no assert while migration is disabled */
		}
		for (i = NFS4_SLOT_WS_CPU0; i < tbl->nws; i++)
			if (w[i]->res.sr_slot) {
				if (got != tbl->nws)
					KUNIT_FAIL(test, "offer %u: stripes %u and %u served", r, got, i);
				got = i;
			}
		if (got == tbl->nws) {
			KUNIT_FAIL(test, "offer %u: no queued task served", r);
			break;
		}
		__set_bit(got, served);
		w[got] = slot_test_task(test, got, false);	/* the stripe stays non-empty */
		slot_g_queue_on(tbl, w[got], got);
	}
	nfs4_slot_tbl_wake_all(tbl);
	migrate_enable();
	for (i = NFS4_SLOT_WS_CPU0; i < tbl->nws; i++)
		KUNIT_EXPECT_TRUE_MSG(test, test_bit(i, served), "stripe %u not served in %u offers", i, bound);
	nfs4_slot_put(tbl, slot->slot_nr);
	slot_test_put_table(tbl);
}

/*
 * Top law (card 1913, design-top-law r2): the fore-channel claim bound is
 * min(max_slotid, max(top, NFS4_SLOT_TOP_FLOOR)). Single-thread cases on a
 * 1024-slot table; a hook stands in for the racing side at one point.
 */
#define SLOT_TEST_TOP_SLOTS	1024U

enum { SLOT_TOP_H_NONE, SLOT_TOP_H_IDLE_PARK, SLOT_TOP_H_ELIG_LEAVE, SLOT_TOP_H_GROWN_LOWER,
       SLOT_TOP_H_GROWN_DRAIN, SLOT_TOP_H_GROWN_FREE, SLOT_TOP_H_GROWN_COUNT,
       SLOT_TOP_H_GROW_RISEN, SLOT_TOP_H_GROW_FALLEN };
static int slot_top_mode;
static int slot_top_hits;
static int slot_top_grown;	/* NFS4_SLOT_HOOK_GROWN while armed, in any mode */
static u32 slot_top_arg;
static struct slot_test_task *slot_top_w;

static void slot_top_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	int mode = slot_top_mode;

	if (point == NFS4_SLOT_HOOK_GROWN)
		slot_top_grown++;
	if ((mode == SLOT_TOP_H_IDLE_PARK && point == NFS4_SLOT_HOOK_SHRINK_WINDOW) ||
	    (mode == SLOT_TOP_H_ELIG_LEAVE && point == NFS4_SLOT_HOOK_AFTER_ELIGIBLE) ||
	    (mode >= SLOT_TOP_H_GROW_RISEN && point == NFS4_SLOT_HOOK_GROW_READ) ||
	    (mode >= SLOT_TOP_H_GROWN_LOWER && mode <= SLOT_TOP_H_GROWN_COUNT &&
	     point == NFS4_SLOT_HOOK_GROWN)) {
		slot_top_mode = SLOT_TOP_H_NONE;
		slot_top_hits++;
	} else {
		return;
	}
	switch (mode) {
	case SLOT_TOP_H_IDLE_PARK: {	/* target chosen, before the top cmpxchg: claimers fill to the bound, a get parks */
		struct nfs4_slot *slot;

		/* tl7: real claims; FULL, so they fill every free id; none above @arg */
		while ((slot = nfs4_slot_claim(tbl, true)))
			WARN_ON(slot->slot_nr > slot_top_arg);
		WARN_ON(!nfs4_slot_sleep(tbl, &slot_top_w->task, &slot_top_w->args, &(bool){ false }));
		break;
	}
	case SLOT_TOP_H_ELIG_LEAVE:	/* the only waiter leaves inside the offer: the next pass reads none */
		rpc_wake_up_queued_task(&tbl->ws[slot_top_arg].q, &slot_top_w->task);
		break;
	case SLOT_TOP_H_GROWN_LOWER:	/* a server lower (retire) between the grow and its retry */
		slot_test_set_limit(tbl, slot_top_arg);
		break;
	case SLOT_TOP_H_GROWN_DRAIN:	/* a drain begins between the grow and its retry */
		set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
		break;
	case SLOT_TOP_H_GROWN_FREE:	/* a put's B8 clear of a lower slot, before its re-claim */
		slot_test_free(tbl, slot_top_arg);	/* tl7: the put lists it (B-L1) */
		break;
	case SLOT_TOP_H_GROW_RISEN: {	/* another get's grow (one step) lands between the top read and the cmpxchg */
		u32 t = READ_ONCE(tbl->top);

		WRITE_ONCE(tbl->top, (t + NFS4_SLOT_GROW_STEP(t)) | 63U);	/* a grow ends on a band end */
		break;
	}
	case SLOT_TOP_H_GROW_FALLEN:	/* a shrink (one fixed step) lands between the top read and the cmpxchg */
		WRITE_ONCE(tbl->top, READ_ONCE(tbl->top) - NFS4_SLOT_SHRINK_STEP);
		break;
	default:			/* GROWN_COUNT: only count the grow */
		break;
	}
}

static void slot_top_arm(int mode, u32 arg, struct slot_test_task *w)
{
	slot_top_hits = 0;
	slot_top_grown = 0;
	slot_top_arg = arg;
	slot_top_w = w;
	slot_top_mode = mode;
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_top_hook);
}

static void slot_top_disarm(void)
{
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	slot_top_mode = SLOT_TOP_H_NONE;
}

/* A fore-channel release as nfs41_release_slot() makes it: hand off, else put, and shrink if idle. */
static void slot_top_release(struct nfs4_slot_table *tbl, struct nfs4_slot *slot)
{
	if (!nfs4_slot_offer(tbl, slot) && nfs4_slot_put(tbl, slot->slot_nr))
		nfs4_slot_top_shrink(tbl, slot->slot_nr);
}

#define SLOT_TEST_TOP	600U	/* top in the queue cases */
#define SLOT_TEST_TOP_N	18U	/* waiters in the queue cases: any count */
/* top after one grow from SLOT_TEST_TOP: (t + max(64, t / 32)) | 63 = 703 (below the ceiling 1023) */
#define SLOT_TEST_TOP_GROWN	((SLOT_TEST_TOP + 64U) | 63U)	/* 703: a grow ends on a band end */

/* The claimed-slot array of the queue cases, off the stack. */
static struct nfs4_slot **slot_top_slots(struct kunit *test)
{
	struct nfs4_slot **s = kunit_kcalloc(test, SLOT_TEST_TOP + 1, sizeof(*s), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, s);
	return s;
}

struct slot_top_knob {
	unsigned int *knob;
	unsigned int v;
};

static void slot_top_knob_restore(void *data)
{
	struct slot_top_knob *k = data;

	WRITE_ONCE(*k->knob, k->v);
}

/* Set a grow or hold value for this case; the case's end restores it. */
static void slot_top_set_knob(struct kunit *test, unsigned int *knob, unsigned int v)
{
	struct slot_top_knob *k = kunit_kzalloc(test, sizeof(*k), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, k);
	k->knob = knob;
	k->v = READ_ONCE(*knob);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, slot_top_knob_restore, k), 0);
	WRITE_ONCE(*knob, v);
}

/*
 * The grow threshold n = max(@min, ceil(s x @permille / (1000 x CPU stripes))),
 * s = max(64, top / 32) the grow step,
 * for this case, and the shrink hold pinned at 0 (shrink on every idle put):
 * the hold cases set it after.
 */
static void slot_top_set_grow(struct kunit *test, unsigned int permille, unsigned int min)
{
	slot_top_set_knob(test, &nfs4_slot_grow_permille, permille);
	slot_top_set_knob(test, &nfs4_slot_grow_min, min);
	slot_top_set_knob(test, &nfs4_slot_shrink_hold_ms, 0);
}

/*
 * A 1024-slot table with top set and slots 0..@nclaim-1 claimed into @s (if
 * non-NULL). The grow threshold is pinned at permille 0, min 1 (grow on the
 * miss): the cases below that test the threshold set it after.
 */
static struct nfs4_slot_table *slot_top_table(struct kunit *test, u32 top, u32 nclaim,
					      struct nfs4_slot **s)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_TOP_SLOTS);
	u32 i;

	slot_top_set_grow(test, 0, 1);
	WRITE_ONCE(tbl->top, top);
	for (i = 0; i < nclaim; i++) {
		struct nfs4_slot *slot = slot_test_claim(test, tbl);

		KUNIT_ASSERT_EQ(test, slot->slot_nr, i);
		if (s)
			s[i] = slot;
	}
	return tbl;
}

/* N3: outside a drain, a parked waiter has a set bit at or below the bound. */
static void slot_top_check_n3(struct kunit *test, struct nfs4_slot_table *tbl)
{
	u32 b = nfs4_slot_bound(tbl);

	if (READ_ONCE(tbl->waiters) && !nfs4_slot_tbl_draining(tbl))
		KUNIT_EXPECT_LE(test, nfs4_slot_find(tbl, 0, b + 1, true), b);
}

/* Release every slot still claimed in [0, n): the table goes back empty. */
static void slot_top_release_all(struct nfs4_slot_table *tbl, struct nfs4_slot **s, u32 n)
{
	u32 i;

	for (i = 0; i < n; i++)
		if (s[i] && test_bit(s[i]->slot_nr, tbl->used_slots))
			slot_top_release(tbl, s[i]);
}

/*
 * Shrink, the moving top, hold 0: te = min(top,
 * max_slotid) = 1023. With bit 1000 in use (D 1, D_prev 0) the target is
 * max(63, 1 + 64) = 65, so top falls by the fixed step to max(65, 1023 - 64)
 * = 959: an in-use bit above the new top stops nothing (it is parked at its
 * release). With it free (D 0, D_prev 1) top falls one more step to 895.
 * Floor row (N5): the bound is min(max_slotid, max(top, 63)), a max_slotid
 * below the floor wins, and a raise stores no top.
 * Mutation: shrink by te - 1 (the old law) -> 1022 -> red; drop the
 * max(D_prev, D) + 64 term -> the same 959/895 here (K-LT covers it).
 */
static void slot_top_shrink_rule_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_top_table(test, NFS4_MAX_SLOTID, 0, NULL);
	const u32 te = SLOT_TEST_TOP_SLOTS - 1;

	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), te);
	slot_test_bit(tbl, 1000, true);
	KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tbl), 1U);
	nfs4_slot_top_shrink(tbl, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), te - NFS4_SLOT_SHRINK_STEP);	/* 959 */
	slot_test_bit(tbl, 1000, false);
	KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tbl), 0U);
	nfs4_slot_top_shrink(tbl, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), te - 2 * NFS4_SLOT_SHRINK_STEP);	/* 895 */

	WRITE_ONCE(tbl->top, 30);			/* below the floor: the reader applies it */
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), NFS4_SLOT_TOP_FLOOR);
	slot_test_set_limit(tbl, 40);
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), 40U);
	slot_test_set_limit(tbl, SLOT_TEST_TOP_SLOTS - 1);
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), NFS4_SLOT_TOP_FLOOR);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), 30U);	/* no raise stores top */
	slot_test_put_table(tbl);
}

/*
 * The proof counters. Off (the key's default):
 * takes, puts and a hold leave every pk field 0 and take no snapshot. On
 * (the event's reg): inuse follows the bits, the hold emits peak, max_excess
 * (id - inuse before the take), max_id and the per-tier takes, then resets
 * them by xchg (peak to the inuse it read). One stripe (migration off).
 * Mutation: drop the static_branch test in nfs4_slot_inuse_take -> PK1 red;
 * drop the xchg reset of peak -> PK2's second hold reads 8, red.
 */
static struct nfs4_slot_pk_snap slot_pk_snap;
static unsigned int slot_pk_holds;

static void slot_pk_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point == NFS4_SLOT_HOOK_PK_HOLD) {
		slot_pk_snap = *(const struct nfs4_slot_pk_snap *)arg;
		slot_pk_holds++;
	}
}

static void slot_pk_unhook(void *data)
{
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
}

static void slot_pk_key_off(void *data)
{
	WRITE_ONCE(slot_test_pk_live, false);
	nfs4_slot_pk_unreg();
}

static void slot_pk_arm(struct kunit *test)
{
	memset(&slot_pk_snap, 0, sizeof(slot_pk_snap));
	slot_pk_holds = 0;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, slot_pk_unhook, NULL), 0);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_pk_hook);
}

static void slot_pk_expect_zero(struct kunit *test, struct nfs4_slot_table *tbl)
{
	u32 i;

	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.inuse), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.peak), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.max_excess), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.max_id), 0);
	for (i = 0; i < NFS4_SLOT_PK_NTIER; i++)
		KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ntake[i]), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.flushes), 0);
}

static void slot_pk_off_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl;
	u32 k;

	slot_pk_arm(test);
	slot_top_set_knob(test, &nfs4_slot_shrink_hold_ms, 0);	/* every shrink evaluates */
	migrate_disable();
	tbl = slot_top_table(test, SLOT_TEST_TOP_SLOTS - 1, 8, NULL);
	for (k = 0; k < 6; k++)
		slot_test_free(tbl, k);
	KUNIT_EXPECT_EQ(test, slot_test_claim(test, tbl)->slot_nr, 0U);	/* FULL, no hint: ffz, the lowest */
	nfs4_slot_top_shrink(tbl, 0);
	KUNIT_EXPECT_EQ(test, slot_pk_holds, 0U);
	slot_pk_expect_zero(test, tbl);
	slot_test_free(tbl, 0);
	for (k = 6; k < 8; k++)
		slot_test_free(tbl, k);
	slot_pk_expect_zero(test, tbl);
	migrate_enable();
	slot_test_put_table(tbl);
}

static void slot_pk_on_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl;
	u32 k;

	slot_pk_arm(test);
	KUNIT_ASSERT_EQ(test, nfs4_slot_pk_reg(), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, slot_pk_key_off, NULL), 0);
	WRITE_ONCE(slot_test_pk_live, true);
	slot_top_set_knob(test, &nfs4_slot_shrink_hold_ms, 0);	/* every shrink evaluates */
	migrate_disable();
	tbl = slot_top_table(test, SLOT_TEST_TOP_SLOTS - 1, 8, NULL);	/* 0..7 first issues */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.inuse), 8);
	for (k = 0; k < 6; k++)				/* 6 and 7 stay */
		slot_test_free(tbl, k);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.inuse), 2);
	KUNIT_ASSERT_EQ(test, slot_test_claim(test, tbl)->slot_nr, 0U);	/* FULL, no hint: ffz, the lowest; excess 0 - 2 */
	nfs4_slot_top_shrink(tbl, 0);
	KUNIT_ASSERT_EQ(test, slot_pk_holds, 1U);
	KUNIT_EXPECT_EQ(test, slot_pk_snap.inuse, 3);
	KUNIT_EXPECT_EQ(test, slot_pk_snap.peak, 8);
	KUNIT_EXPECT_EQ(test, slot_pk_snap.max_excess, 0);	/* floor 0 */
	KUNIT_EXPECT_EQ(test, slot_pk_snap.max_id, 7);
	/* design 6: LOW = hint hits, HIGH = probe hits, HWM = window hits; ffz runs apart */
	KUNIT_EXPECT_EQ(test, slot_pk_snap.ntake[NFS4_SLOT_PK_HINT], 0U);	/* slot_test_free writes no hint */
	KUNIT_EXPECT_EQ(test, slot_pk_snap.ntake[NFS4_SLOT_PK_WIN], 9U);	/* API: a FULL take's ffz counts as WIN: 8 set-up + 1 */
	KUNIT_EXPECT_EQ(test, slot_pk_snap.ntake[NFS4_SLOT_PK_PROBE], 0U);	/* no FAST take */
	KUNIT_EXPECT_GE(test, slot_pk_snap.ffz, 1U);			/* the FULL claim above */
	KUNIT_EXPECT_EQ(test, slot_pk_snap.flushes, 0U);			/* flushes: 9 takes, 6 frees, |drift| < 16 */
	/* the xchg reset: peak restarts at inuse, the rest at 0 */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.peak), 3);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.max_excess), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.max_id), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ntake[NFS4_SLOT_PK_WIN]), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ntake[NFS4_SLOT_PK_HINT]), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ntake[NFS4_SLOT_PK_PROBE]), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ffz), 0);
	nfs4_slot_top_shrink(tbl, 0);			/* a hold with no take */
	KUNIT_ASSERT_EQ(test, slot_pk_holds, 2U);
	KUNIT_EXPECT_EQ(test, slot_pk_snap.peak, 3);
	KUNIT_EXPECT_EQ(test, slot_pk_snap.max_id, 0);
	KUNIT_EXPECT_EQ(test, slot_pk_snap.ntake[NFS4_SLOT_PK_WIN], 0U);
	slot_test_free(tbl, 0);
	for (k = 6; k < 8; k++)
		slot_test_free(tbl, k);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.inuse), 0);
	migrate_enable();
	slot_test_put_table(tbl);
}

static void slot_top_lowest_tend_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl;
	struct nfs4_slot *got[64];
	u32 k, r, t, n = 0;

	migrate_disable();				/* one stripe, one hint slot */
	tbl = slot_top_table(test, SLOT_TEST_TOP_SLOTS - 1, 512, NULL);
	for (k = 0; k < 448; k++)
		slot_test_free(tbl, k);
	KUNIT_ASSERT_EQ(test, nfs4_slot_inuse_sum(tbl), 64U);
	nfs4_slot_top_shrink(tbl, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_SLOTS - 1 - NFS4_SLOT_SHRINK_STEP);
	for (k = 448; k < 512; k++)
		slot_test_free(tbl, k);
	for (r = 0; r < 2; r++) {
		for (k = 0; k < 64; k++) {
			/*
			 * T as the pick reads it: the take's own counter step
			 * can flush the frees' drift and lower T after the pick.
			 */
			t = READ_ONCE(tbl->tb_t);
			got[k] = nfs4_slot_claim(tbl, false);		/* FAST: hint, probes, window */
			KUNIT_ASSERT_NOT_NULL(test, got[k]);
			/* TB: in range [0, T] (T = roundup(count + K, Q) >= 512), not the lowest */
			KUNIT_EXPECT_LE(test, got[k]->slot_nr, t);
		}
		for (k = 0; k < 64; k++)
			slot_test_free(tbl, got[k]->slot_nr);
	}
	for (k = 0; k < SLOT_TEST_TOP_SLOTS - NFS4_SLOT_SHRINK_STEP; k++)	/* 0..959 */
		n += slot_test_claim(test, tbl)->slot_nr <= SLOT_TEST_TOP_SLOTS - 1 - NFS4_SLOT_SHRINK_STEP;
	KUNIT_EXPECT_EQ(test, n, SLOT_TEST_TOP_SLOTS - NFS4_SLOT_SHRINK_STEP);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_SLOTS - 1 - NFS4_SLOT_SHRINK_STEP);
	for (k = 0; k < SLOT_TEST_TOP_SLOTS - NFS4_SLOT_SHRINK_STEP; k++)
		slot_test_free(tbl, k);
	migrate_enable();
	slot_test_put_table(tbl);
}

/*
 * Idle releases through the sequence path (nfs41_release_slot), hold 0: a
 * session table starts at top NFS4_SLOT_TOP_FIXED (te = max_slotid 1023) and
 * each idle release with nothing in use (D = D_prev = 0, target
 * max(63, 0 + max(K, 0)) | 63 = 575) steps top down by 64: 959,
 * 895, ..., 639, 575 (the target), after 7 releases; an 8th keeps 575. The
 * bound is then 575, and exactly the 576 slots 0..575 can be claimed.
 * Mutation: drop the fixed-step term max(target, te - 64) -> the first
 * release lowers top straight to 575 -> red; headroom 64 -> 127 -> red.
 */
#define SLOT_TEST_TOP_IDLE	(NFS4_SLOT_TB_K | 63U)	/* (max(63, 0 + max(K, 0))) | 63 = 575 */
static void slot_top_shrink_to_floor_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, SLOT_TEST_TOP_SLOTS);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	struct slot_test_task *st = slot_test_task(test, 1, false);
	const u32 te = SLOT_TEST_TOP_SLOTS - 1;
	u32 i;

	slot_top_set_knob(test, &nfs4_slot_shrink_hold_ms, 0);	/* no hold: every idle release evaluates */
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), NFS4_SLOT_TOP_FIXED);
	st->res.sr_slot = slot_test_claim(test, tbl);
	slot_test_exit(st);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), te - NFS4_SLOT_SHRINK_STEP);	/* 959 */
	st->res.sr_slot = slot_test_claim(test, tbl);
	slot_test_exit(st);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), te - 2 * NFS4_SLOT_SHRINK_STEP);	/* 895 */
	for (i = 0; i < 4; i++) {
		st->res.sr_slot = slot_test_claim(test, tbl);
		slot_test_exit(st);
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_IDLE + NFS4_SLOT_SHRINK_STEP);	/* 639 */
	st->res.sr_slot = slot_test_claim(test, tbl);
	slot_test_exit(st);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_IDLE);	/* 639 -> 575 = (max(63, 512)) | 63 */
	st->res.sr_slot = slot_test_claim(test, tbl);
	slot_test_exit(st);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_IDLE);	/* at the target: kept */
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), SLOT_TEST_TOP_IDLE);
	KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tbl), 0U);
	for (i = 0; i <= SLOT_TEST_TOP_IDLE; i++)
		KUNIT_EXPECT_NOT_NULL(test, nfs4_slot_claim(tbl, false));
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim_locked(tbl));
	KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tbl), SLOT_TEST_TOP_IDLE + 1);
	for (i = 0; i <= SLOT_TEST_TOP_IDLE; i++)
		nfs4_slot_put(tbl, i);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * Band law: every target below is | 63, so the grow lands on 703, every
 * release before release_all keeps 703 (each target | 63 >= te) and release_all
 * ends at 575 (headroom max(K, D / 32)); the numbers in the rest of this comment are the pre-band law.
 * Grow under a queue, site 2 (B-3a): a get that misses behind waiters raises
 * top by one step to 600 + max(64, 18) = 664, and its retry claims the first
 * issue 601 (no bit set by the grow); a sleep that has used its one grow
 * parks. No stranded waiter: the first release (every turn) hands s[0] to the
 * head and pulls 602..617 for the other 16, so no waiter is left and top did
 * not shrink while they waited. D is then 601 + 1 + 16 = 618. Hold 0: each
 * later s[k] release is idle, D = 618 - k, D_prev = D + 1 (k >= 2; 0 at
 * k = 1), so top = min(664, D + 1 + 64) = min(664, 683 - k): kept through
 * k = 16 (667). The idle release of 601 (D 601, D_prev 602, target 666)
 * keeps it; the waiters' slots (0, 602..617) keep it to D_prev 600, then lower
 * it one per put to 649; release_all frees 17..600 in order, top following D_prev + 64 =
 * 665 - x down to 332 at x = 333, after which every id is above te and the
 * shrink returns (SHRINK_ABOVE): top ends at 332.
 * Mutation: the grow by one (old law) -> top 601 -> red; the grow by t / 8
 * -> 675 -> red; drop D_prev (use D) -> the waiters' puts end at 648 -> red.
 */
static void slot_top_grow_under_queue_test(struct kunit *test)
{
	struct nfs4_slot **s = slot_top_slots(test);
	struct nfs4_slot_table *tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, s);
	struct slot_test_task *w[SLOT_TEST_TOP_N - 1];
	struct slot_test_task *g = slot_test_task(test, 100, false);
	struct nfs4_slot *slot;
	u32 i, k;
	const u32 nw = SLOT_TEST_TOP_N - 1;

	migrate_disable();				/* one stripe */
	i = slot_g_local_stripe(tbl);
	for (k = 0; k < nw; k++)
		w[k] = slot_test_task(test, k + 1, false);
	for (k = 0; k + 1 < nw; k++)
		slot_g_queue_on(tbl, w[k], i);
	/* its one grow used: parks */
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &w[nw - 1]->task, &w[nw - 1]->args, &(bool){ false }));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	slot_top_arm(SLOT_TOP_H_GROWN_COUNT, 0, NULL);
	slot = nfs4_slot_get(tbl, &g->task, &g->args);	/* a miss: grows */
	slot_top_disarm();
	migrate_enable();
	KUNIT_EXPECT_EQ(test, slot_top_hits, 1);
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_GROWN);
	/* the grow stays within the bound max(D_prev, D) + max(64, D / 32) at D 602 */
	KUNIT_EXPECT_LE(test, READ_ONCE(tbl->top), (SLOT_TEST_TOP + 2 + 64) | 63U);
	slot_top_check_n3(test, tbl);

	slot_top_release(tbl, s[0]);			/* every turn: s[0] to the head, the rest pulled */
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_GROWN);	/* no shrink while queued */
	KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tbl), SLOT_TEST_TOP + 1 + nw);	/* 618 */
	for (k = 0; k < nw; k++) {
		KUNIT_ASSERT_NOT_NULL(test, w[k]->res.sr_slot);
		KUNIT_EXPECT_LE(test, w[k]->res.sr_slot->slot_nr, SLOT_TEST_TOP + nw);
	}
	for (k = 1; k < nw; k++) {
		u32 d = SLOT_TEST_TOP + 1 + nw - k;	/* D after this idle release */

		slot_top_release(tbl, s[k]);
		KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tbl), d);
		KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top),
				min(SLOT_TEST_TOP_GROWN, ((k == 1 ? d : d + 1) + NFS4_SLOT_TB_K) | 63U));
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_GROWN);	/* 703: (602 + 1 + 64) | 63 */
	slot_top_release(tbl, slot);			/* idle, D 601, D_prev 602: (602 + 64) | 63 >= te */
	KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tbl), SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_GROWN);	/* 703: kept */
	for (k = 0; k < nw; k++)
		slot_top_release(tbl, w[k]->res.sr_slot);
	/* D_prev 585: (585 + 64) | 63 = 703 >= te: kept */
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_GROWN);
	/* 17..600: D_prev = 601 - x, target (1113 - x) | 63: 639 at x 474, 575 at x 538 (D 0 -> 575) */
	slot_top_release_all(tbl, s, SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tbl), 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), NFS4_SLOT_TB_K | 63U);	/* 575 */
	slot_test_put_table(tbl);
}

/*
 * Grow, site 1 (the rescan): with many stripes published and its own stripe
 * empty, a get that misses grows by one step (600 -> 664); it unpublishes
 * its stripe and its retry claims the first issue 601. A privileged waiter stops any grow (m5), and a privileged
 * sleep never grows.
 */
static void slot_top_grow_site1_test(struct kunit *test)
{
	struct nfs4_slot **s = slot_top_slots(test);
	struct nfs4_slot_table *tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, s);
	struct slot_test_task *g = slot_test_task(test, 100, false);
	struct slot_test_task *p = slot_test_task(test, 101, true);
	struct slot_test_task *w[NFS4_SLOT_NWS_MAX];
	struct nfs4_slot *slot;
	u32 i, j, k = 0;

	slot_test_max_stripes(test, tbl);
	migrate_disable();
	i = slot_g_local_stripe(tbl);
	for (j = NFS4_SLOT_WS_CPU0; j < tbl->nws && k < SLOT_TEST_TOP_N; j++) {
		if (j == i)
			continue;
		w[k] = slot_test_task(test, k + 1, false);
		slot_g_queue_on(tbl, w[k++], j);
	}
	KUNIT_ASSERT_EQ(test, k, SLOT_TEST_TOP_N);
	slot_g_queue_on(tbl, p, NFS4_SLOT_WS_PRIV);	/* a privileged waiter: no grow */
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &g->task, &g->args, &(bool){ true }));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&g->task));
	rpc_wake_up_queued_task(&tbl->ws[NFS4_SLOT_WS_PRIV].q, &p->task);	/* p leaves */
	spin_lock(&tbl->ws[NFS4_SLOT_WS_PRIV].q.lock);
	clear_bit(NFS4_SLOT_WS_PRIV, &tbl->waiters);
	spin_unlock(&tbl->ws[NFS4_SLOT_WS_PRIV].q.lock);
	rpc_wake_up_queued_task(&tbl->ws[i].q, &g->task);	/* g leaves; its stripe empties */
	spin_lock(&tbl->ws[i].q.lock);
	clear_bit(i, &tbl->waiters);
	spin_unlock(&tbl->ws[i].q.lock);
	slot = nfs4_slot_get(tbl, &g->task, &g->args);	/* site 1 grows */
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_GROWN);
	KUNIT_EXPECT_FALSE(test, test_bit(i, &tbl->waiters));	/* unpublished */
	slot_top_check_n3(test, tbl);
	for (j = 0; j < k; j++)
		slot_top_release(tbl, s[j]);
	for (j = 0; j < k; j++) {
		KUNIT_ASSERT_NOT_NULL(test, w[j]->res.sr_slot);
		KUNIT_EXPECT_LE(test, w[j]->res.sr_slot->slot_nr, nfs4_slot_bound(tbl));
		s[w[j]->res.sr_slot->slot_nr] = w[j]->res.sr_slot;
	}
	slot_top_release(tbl, slot);
	for (j = 0; j < k; j++)
		slot_top_release(tbl, w[j]->res.sr_slot);
	slot_top_release_all(tbl, s, SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/* Queue SLOT_TEST_TOP_N - 1 waiters on @i: the next get on @i misses behind them and grows (site 2). */
static void slot_top_fill_queue(struct kunit *test, struct nfs4_slot_table *tbl, u32 i,
				struct slot_test_task **w)
{
	u32 k;

	for (k = 0; k + 1 < SLOT_TEST_TOP_N; k++) {
		w[k] = slot_test_task(test, k + 1, false);
		slot_g_queue_on(tbl, w[k], i);
	}
}

/*
 * Grow against a server lower (retire) before the retry: the retry's claim
 * reads the lowered bound and finds nothing; the next sleep cannot grow past
 * max_slotid and parks. Grow against a drain beginning on the B-3a path: the
 * retry's claim sees DRAINING (B23) and the task parks on the drain queue. In
 * both, the grow set no bit.
 */
static void slot_top_grow_races_test(struct kunit *test)
{
	struct nfs4_slot **s = slot_top_slots(test);
	struct nfs4_slot_table *tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, s);
	struct slot_test_task *w[SLOT_TEST_TOP_N];
	struct slot_test_task *g = slot_test_task(test, 100, false);
	struct slot_test_task *h = slot_test_task(test, 101, false);
	u32 i;

	migrate_disable();
	i = slot_g_local_stripe(tbl);
	slot_top_fill_queue(test, tbl, i, w);
	slot_top_arm(SLOT_TOP_H_GROWN_LOWER, SLOT_TEST_TOP, NULL);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &g->task, &g->args));
	slot_top_disarm();
	KUNIT_EXPECT_EQ(test, slot_top_hits, 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->max_slotid), SLOT_TEST_TOP);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_GROWN);	/* kept; the bound is max_slotid */
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&g->task));
	KUNIT_EXPECT_FALSE(test, test_bit(SLOT_TEST_TOP + 1, tbl->used_slots));
	migrate_enable();
	slot_test_put_table(tbl);

	tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, s);
	migrate_disable();
	i = slot_g_local_stripe(tbl);
	slot_top_fill_queue(test, tbl, i, w);
	slot_top_arm(SLOT_TOP_H_GROWN_DRAIN, 0, NULL);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &h->task, &h->args));
	slot_top_disarm();
	migrate_enable();
	KUNIT_EXPECT_EQ(test, slot_top_hits, 1);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&h->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->drain_ws.q.qlen), 1U);
	KUNIT_EXPECT_FALSE(test, test_bit(SLOT_TEST_TOP + 1, tbl->used_slots));
	nfs4_slot_tbl_end_drain(tbl);
	slot_test_put_table(tbl);
}

/*
 * N1: grow, and the retry takes a lower slot a put cleared at B8; the put's
 * own serve pass then claims the grown slot (t + 1) and hands it to a waiter.
 */
static void slot_top_grow_lower_retry_test(struct kunit *test)
{
	struct nfs4_slot **s = slot_top_slots(test);
	struct nfs4_slot_table *tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, s);
	struct slot_test_task *w[SLOT_TEST_TOP_N];
	struct slot_test_task *g = slot_test_task(test, 100, false);
	struct nfs4_slot *slot;
	u32 i;

	migrate_disable();
	i = slot_g_local_stripe(tbl);
	slot_top_fill_queue(test, tbl, i, w);
	slot_top_arm(SLOT_TOP_H_GROWN_FREE, 5, NULL);
	slot = nfs4_slot_get(tbl, &g->task, &g->args);
	slot_top_disarm();
	migrate_enable();
	KUNIT_EXPECT_EQ(test, slot_top_hits, 1);
	KUNIT_ASSERT_NOT_NULL(test, slot);
	/* TB: the retry takes either free id (5 or the grown t + 1); the put's pass the other */
	KUNIT_EXPECT_TRUE(test, slot->slot_nr == 5U || slot->slot_nr == SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, NFS4_NO_SLOT));	/* the put's pass after B9 */
	KUNIT_ASSERT_NOT_NULL(test, w[0]->res.sr_slot);
	KUNIT_EXPECT_EQ(test, w[0]->res.sr_slot->slot_nr,
			slot->slot_nr == 5U ? SLOT_TEST_TOP + 1 : 5U);
	slot_top_check_n3(test, tbl);
	nfs4_slot_tbl_wake_all(tbl);
	slot_test_put_table(tbl);
}

/*
 * A lost grow cmpxchg (site 2): top risen since the grow read it (another
 * get's grow, one step to 664) counts as grown, and the retry claims the
 * first issue that rise allows (601); top fallen since (a shrink, one fixed
 * step to 536) does not, and the get parks with its grow spent, with no
 * retry and top left where the shrink put it.
 */
static void slot_top_grow_lost_test(struct kunit *test)
{
	struct nfs4_slot **s = slot_top_slots(test);
	struct nfs4_slot_table *tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, s);
	struct slot_test_task *w[SLOT_TEST_TOP_N];
	struct slot_test_task *g = slot_test_task(test, 100, false);
	struct slot_test_task *h = slot_test_task(test, 101, false);
	struct nfs4_slot *slot;
	u32 i;

	migrate_disable();
	i = slot_g_local_stripe(tbl);
	slot_top_fill_queue(test, tbl, i, w);
	slot_top_arm(SLOT_TOP_H_GROW_RISEN, 0, NULL);
	slot = nfs4_slot_get(tbl, &g->task, &g->args);
	slot_top_disarm();
	migrate_enable();
	KUNIT_EXPECT_EQ(test, slot_top_hits, 1);
	KUNIT_EXPECT_EQ(test, slot_top_grown, 1);
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_GROWN);	/* the other get's; the lost grow stored nothing */
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&g->task));
	nfs4_slot_tbl_wake_all(tbl);
	slot_test_put_table(tbl);

	tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, s);
	migrate_disable();
	i = slot_g_local_stripe(tbl);
	slot_top_fill_queue(test, tbl, i, w);
	slot_top_arm(SLOT_TOP_H_GROW_FALLEN, 0, NULL);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &h->task, &h->args));
	slot_top_disarm();
	migrate_enable();
	KUNIT_EXPECT_EQ(test, slot_top_hits, 1);
	KUNIT_EXPECT_EQ(test, slot_top_grown, 0);	/* no retry */
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&h->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->ws[i].q.qlen), SLOT_TEST_TOP_N);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP - NFS4_SLOT_SHRINK_STEP);
	nfs4_slot_tbl_wake_all(tbl);
	slot_test_put_table(tbl);
}

/*
 * One grow per get (M1, design m7 "keep the raise, park"): top 600 with slots
 * 0..713 in flight above it and a queue. The get misses and grows one step
 * to the band end 703, its retry finds every id <= 703 in use (hwm 714), and
 * it parks: no second grow. (Probe1 red: GROWN was 664, BUSY 675, so the band
 * grow to 703 left 675..703 free: a test bug, not the allocator.)
 */
#define SLOT_TEST_TOP_BUSY	(SLOT_TEST_TOP_GROWN + 11)	/* in flight past the whole step */
static void slot_top_one_grow_per_get_test(struct kunit *test)
{
	struct nfs4_slot **s = kunit_kcalloc(test, SLOT_TEST_TOP_BUSY, sizeof(*s), GFP_KERNEL);
	struct slot_test_task **w = kunit_kcalloc(test, SLOT_TEST_TOP_N, sizeof(*w), GFP_KERNEL);
	struct slot_test_task *g = slot_test_task(test, 100, false);
	struct nfs4_slot_table *tbl;
	u32 i;

	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_NOT_NULL(test, w);
	tbl = slot_top_table(test, SLOT_TEST_TOP_BUSY, SLOT_TEST_TOP_BUSY, s);
	WRITE_ONCE(tbl->top, SLOT_TEST_TOP);		/* shrunk below the in-flight slots */
	migrate_disable();
	i = slot_g_local_stripe(tbl);
	slot_top_fill_queue(test, tbl, i, w);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &g->task, &g->args));
	migrate_enable();
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_GROWN);
	KUNIT_EXPECT_EQ(test, slot_g_depth(tbl, i), SLOT_TEST_TOP_N);	/* the get queued */
	KUNIT_EXPECT_FALSE(test, test_bit(SLOT_TEST_TOP_BUSY, tbl->used_slots));
	nfs4_slot_tbl_wake_all(tbl);
	slot_test_put_table(tbl);
}

/*
 * The parked-waiter property (M3): top never falls while a task is parked.
 * Headroom max(K, D/32), K = NFS4_SLOT_TB_K = 512: a shrink needs te above
 * D + K, so the case runs at te = 1023 (top 1023, max_slotid 1023). Hold 0,
 * slots 0..1023 in use; 447..1022 are put (576), so the idle release of 1023
 * reads D 447, D_prev 0: target max(63, 447 + max(512, 447 / 32 = 13)) = 959,
 * max(959, 1023 - 64 = 959) | 63 = 959, below te 1023. The SHRINK_WINDOW hook
 * (target chosen, before the top cmpxchg) stands in for the racing side:
 * claimers (FULL, so they fill to the bound) re-take 447..1023 (none above
 * the bound 1023) and w (its one grow used) parks. The cmpxchg then lowers top
 * to 959, reads w's waiters bit and puts top back to 1023 (the put-back; no
 * unpark since B1: the put-back re-lists nothing). So top is 1023 while w is
 * parked, w has an in-flight slot at or below the bound (N3), and that slot's
 * release hands it to w: nothing is stranded.
 * Mutation: drop the put-back's waiters re-read -> top 959 with w parked -> red.
 */
#define SLOT_TEST_PW_TOP	(SLOT_TEST_TOP_SLOTS - 1)			/* 1023 */
#define SLOT_TEST_PW_D		(SLOT_TEST_PW_TOP - 64U - NFS4_SLOT_TB_K)	/* 447 */
static void slot_top_parked_waiter_test(struct kunit *test)
{
	struct nfs4_slot **s = kunit_kcalloc(test, SLOT_TEST_TOP_SLOTS, sizeof(*s), GFP_KERNEL);
	struct nfs4_slot_table *tbl;
	struct slot_test_task *w = slot_test_task(test, 1, false);
	u32 k;

	KUNIT_ASSERT_NOT_NULL(test, s);
	tbl = slot_top_table(test, SLOT_TEST_PW_TOP, SLOT_TEST_PW_TOP + 1, s);
	KUNIT_ASSERT_EQ(test, READ_ONCE(tbl->max_slotid), SLOT_TEST_PW_TOP);
	for (k = SLOT_TEST_PW_D; k < SLOT_TEST_PW_TOP; k++)	/* 447..1022 freed */
		KUNIT_EXPECT_TRUE(test, nfs4_slot_put(tbl, k));
	migrate_disable();
	slot_top_arm(SLOT_TOP_H_IDLE_PARK, SLOT_TEST_PW_TOP, w);
	slot_top_release(tbl, s[SLOT_TEST_PW_TOP]);
	slot_top_disarm();
	migrate_enable();
	KUNIT_ASSERT_EQ(test, slot_top_hits, 1);	/* the hook re-took 447..1023 and parked w */
	KUNIT_ASSERT_TRUE(test, RPC_IS_QUEUED(&w->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_PW_TOP);	/* put back */
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->d_prev), SLOT_TEST_PW_D);
	KUNIT_ASSERT_TRUE(test, test_bit(SLOT_TEST_PW_TOP, tbl->used_slots));
	KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tbl), SLOT_TEST_PW_TOP + 1);
	migrate_disable();
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, true));	/* 0..1023 all in flight */
	migrate_enable();
	slot_top_check_n3(test, tbl);

	slot_top_release(tbl, s[SLOT_TEST_PW_TOP]);	/* at the bound: handed to w */
	KUNIT_ASSERT_NOT_NULL(test, w->res.sr_slot);
	KUNIT_EXPECT_EQ(test, w->res.sr_slot->slot_nr, SLOT_TEST_PW_TOP);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&w->task));
	KUNIT_EXPECT_TRUE(test, test_bit(SLOT_TEST_PW_TOP, tbl->used_slots));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_PW_TOP);
	slot_top_check_n3(test, tbl);
	s[SLOT_TEST_PW_TOP] = w->res.sr_slot;
	slot_top_release_all(tbl, s, SLOT_TEST_PW_TOP + 1);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/* Park @st with its one grow used (top below max_slotid would grow on the miss). */
static void slot_top_park(struct kunit *test, struct nfs4_slot_table *tbl,
			  struct slot_test_task *st)
{
	KUNIT_ASSERT_TRUE(test, nfs4_slot_sleep(tbl, &st->task, &st->args, &(bool){ false }));
	KUNIT_ASSERT_TRUE(test, RPC_IS_QUEUED(&st->task));
}

/*
 * N3 clause (1): no shrink from a put whose first pass read a waiter (it
 * hands off), that saw DRAINING with no waiter, or with stripe waiters parked
 * by a drain (M1: the eligible mask hides them), nor from a put whose first
 * pass saw a waiter and whose second did not (m3).
 */
static void slot_top_no_shrink_test(struct kunit *test)
{
	struct nfs4_slot **s = slot_top_slots(test);
	struct nfs4_slot_table *tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, s);
	struct slot_test_task *w = slot_test_task(test, 1, false);
	struct slot_test_task *v = slot_test_task(test, 2, false);
	u32 i;

	migrate_disable();
	i = slot_g_local_stripe(tbl);
	slot_top_park(test, tbl, w);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, 5));	/* re-claimed and handed to w */
	KUNIT_ASSERT_NOT_NULL(test, w->res.sr_slot);
	KUNIT_EXPECT_EQ(test, w->res.sr_slot->slot_nr, 5U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);

	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);	/* no waiter, DRAINING */
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, 6));
	nfs4_slot_tbl_end_drain(tbl);
	KUNIT_ASSERT_TRUE(test, nfs4_slot_claim(tbl, false) == s[6]);

	slot_top_park(test, tbl, v);			/* M1: a stripe waiter, then a drain */
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, 7));
	KUNIT_EXPECT_NULL(test, v->res.sr_slot);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	nfs4_slot_tbl_end_drain(tbl);
	nfs4_slot_put(tbl, NFS4_NO_SLOT);		/* a later put's serve pass, if the event did not */
	KUNIT_ASSERT_NOT_NULL(test, v->res.sr_slot);
	KUNIT_EXPECT_EQ(test, v->res.sr_slot->slot_nr, 7U);

	v = slot_test_task(test, 3, false);		/* m3: the waiter leaves inside the offer */
	slot_top_park(test, tbl, v);
	slot_top_arm(SLOT_TOP_H_ELIG_LEAVE, i, v);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, 8));
	slot_top_disarm();
	migrate_enable();
	KUNIT_EXPECT_EQ(test, slot_top_hits, 1);
	KUNIT_EXPECT_NULL(test, v->res.sr_slot);
	KUNIT_EXPECT_FALSE(test, test_bit(8, tbl->used_slots));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	s[8] = NULL;
	slot_top_release_all(tbl, s, SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * nfs4_slot_offer_many with a slot above top at slots[n - 1]: the refusal
 * breaks the batch (m2), both slots go to the per-slot put; the lower one
 * serves the first waiter, the one above top is cleared, and the second
 * waiter keeps in-flight slots at or below the bound.
 */
static void slot_top_offer_many_test(struct kunit *test)
{
	struct nfs4_slot **s = slot_top_slots(test);
	struct nfs4_slot_table *tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, s);
	struct slot_test_task *w1 = slot_test_task(test, 1, false);
	struct slot_test_task *w2 = slot_test_task(test, 2, false);
	struct nfs4_slot *batch[2];
	unsigned int left, k;

	WRITE_ONCE(tbl->top, SLOT_TEST_TOP - 1);	/* slot 600 is now above top */
	migrate_disable();
	slot_top_park(test, tbl, w1);
	slot_top_park(test, tbl, w2);
	migrate_enable();
	batch[0] = s[3];
	batch[1] = s[SLOT_TEST_TOP];
	left = nfs4_slot_offer_many(tbl, batch, 2, NULL);
	KUNIT_EXPECT_EQ(test, left, 2U);
	for (k = 0; k < left; k++)		/* nfs41_release_batch's leftover loop */
		if (nfs4_slot_put(tbl, batch[k]->slot_nr))
			nfs4_slot_top_shrink(tbl, batch[k]->slot_nr);
	KUNIT_ASSERT_NOT_NULL(test, w1->res.sr_slot);
	KUNIT_EXPECT_EQ(test, w1->res.sr_slot->slot_nr, 3U);
	KUNIT_EXPECT_NULL(test, w2->res.sr_slot);
	KUNIT_EXPECT_FALSE(test, test_bit(SLOT_TEST_TOP, tbl->used_slots));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP - 1);
	slot_top_check_n3(test, tbl);
	s[SLOT_TEST_TOP] = NULL;
	slot_top_release(tbl, s[0]);
	KUNIT_ASSERT_NOT_NULL(test, w2->res.sr_slot);
	KUNIT_EXPECT_EQ(test, w2->res.sr_slot->slot_nr, 0U);
	s[0] = w2->res.sr_slot;
	slot_top_release_all(tbl, s, SLOT_TEST_TOP);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * Stable top: closed loops on a
 * table with max_slotid 65534, top starting at the floor. Every slot a get
 * takes is held until the loop releases it (through the fore-channel release
 * and nfs4_slot_top_shrink). With grow on the miss and shrink only when the
 * W = max(64, te / 32) slots below the bound are free, top stops moving once
 * demand is steady and no get parks. Single thread on this CPU's stripe: a get
 * that parks ends the case (no release would come for it).
 */
#define SLOT_TEST_TL_SLOTS	NFS4_MAX_SLOTID		/* max_slotid 65534 */
#define SLOT_TEST_TL_SWING_D	2049U	/* held at the peak: top 2048, bit 0 of a word */
#define SLOT_TEST_TL_SWING	32U	/* the swing: D - 32 .. D held, each 64 steps */
#define SLOT_TEST_TL_WIDE_D	36000U	/* held at the peak: te 35999, W = te / 32 = 1124 */
#define SLOT_TEST_TL_WIDE	1024U	/* swing in (te / 64, te / 32): 64 < 562 < 1024 < 1124 */
#define SLOT_TEST_TL_CYCLES	64U	/* swing cycles; top is checked over the last half */
#define SLOT_TEST_TL_SQUEEZE_D	2000U

struct slot_tl {
	struct kunit *test;
	struct nfs4_slot_table *tbl;
	struct slot_test_task *g;
	u32 rng;	/* xorshift32: the release order is the same every run */
	u32 last_top;
	u32 moves;	/* top read changed, after a release or a get */
	u32 n;		/* slots held */
};

static struct nfs4_slot *slot_tl_slot(struct nfs4_slot_table *tbl, u32 nr)
{
	return &tbl->chunk[nr / BITS_PER_LONG][nr % BITS_PER_LONG];
}

static void slot_tl_init(struct kunit *test, struct slot_tl *tl, u32 top)
{
	tl->test = test;
	tl->tbl = slot_test_table(test, SLOT_TEST_TL_SLOTS);
	KUNIT_ASSERT_EQ(test, READ_ONCE(tl->tbl->max_slotid), SLOT_TEST_TL_SLOTS - 1);
	tl->g = slot_test_task(test, 100, false);
	slot_top_set_grow(test, 0, 1);	/* grow on the miss; the threshold cases set it after */
	tl->rng = 0x9e3779b9;
	tl->moves = 0;
	tl->n = 0;
	WRITE_ONCE(tl->tbl->top, top);
	tl->last_top = top;
}

static void slot_tl_look(struct slot_tl *tl)
{
	u32 t = READ_ONCE(tl->tbl->top);

	if (t != tl->last_top) {
		tl->moves++;
		tl->last_top = t;
	}
}

/*
 * TB: a get whose FAST take misses (the free ids sit in words its probes did not
 * draw) goes through nfs4_slot_sleep, whose supply read (P3) sees the clear bit
 * and hands it to the task itself: nfs4_slot_get returns NULL with the task not
 * queued and holding res.sr_slot. That is a take, not a park; collect it.
 */
static struct nfs4_slot *slot_test_get(struct nfs4_slot_table *tbl, struct slot_test_task *st)
{
	struct nfs4_slot *slot = nfs4_slot_get(tbl, &st->task, &st->args);

	if (!slot && !RPC_IS_QUEUED(&st->task) && st->res.sr_slot) {
		slot = st->res.sr_slot;
		st->res.sr_slot = NULL;
	}
	return slot;
}

/* One get that must not park. */
static bool slot_tl_get(struct slot_tl *tl, const char *phase)
{
	struct nfs4_slot *slot = slot_test_get(tl->tbl, tl->g);

	if (!slot) {
		KUNIT_FAIL(tl->test, "%s: get parked with %u held, top %u", phase, tl->n,
			   READ_ONCE(tl->tbl->top));
		return false;
	}
	tl->n++;
	slot_tl_look(tl);
	return true;
}

static void slot_tl_release(struct slot_tl *tl, u32 nr)
{
	slot_top_release(tl->tbl, slot_tl_slot(tl->tbl, nr));
	tl->n--;
	slot_tl_look(tl);
}

/* A held slot chosen by the test RNG. */
static u32 slot_tl_pick(struct slot_tl *tl)
{
	u32 x = tl->rng, last, r;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	tl->rng = x;
	last = find_last_bit(tl->tbl->used_slots, SLOT_TEST_TL_SLOTS);
	r = find_next_bit(tl->tbl->used_slots, last + 1, x % (last + 1));
	return r <= last ? r : last;
}

/* Hold @d slots through nfs4_slot_get, from top at the floor. */
static bool slot_tl_ramp(struct slot_tl *tl, u32 d)
{
	u32 k;

	for (k = 0; k < d; k++)
		if (!slot_tl_get(tl, "ramp"))
			return false;
	return true;
}

/*
 * Closed loop at @d requesters: ramp to @d held, then 20 x @d steps of one
 * release of a random held slot and one new get, hold 0 (every idle put
 * evaluates). The ramp grows top past D - 1 by at most one grow step; the
 * first release lowers it to at most (D - 1) + max(64, (D - 1) / 32), the
 * target with D_prev = D = D - 1 held. Over the last 10 x @d steps top does
 * not move, no get parks, and D - 1 <= top <= D - 1 + max(64, (D - 1) / 32).
 */
static void slot_tl_closed_loop(struct kunit *test, u32 d)
{
	struct slot_tl tl;
	u32 k, top;

	slot_tl_init(test, &tl, NFS4_SLOT_TOP_FLOOR);
	slot_top_set_knob(test, &nfs4_slot_shrink_hold_ms, 0);	/* decisive: every idle put evaluates */
	if (!slot_tl_ramp(&tl, d))
		goto out;
	for (k = 0; k < 20 * d; k++) {
		if (k == 10 * d)
			tl.moves = 0;
		slot_tl_release(&tl, slot_tl_pick(&tl));
		if (!slot_tl_get(&tl, "loop"))
			goto out;
		if (!(k & 1023))
			cond_resched();
	}
	top = READ_ONCE(tl.tbl->top);
	KUNIT_EXPECT_EQ_MSG(test, tl.moves, 0U, "D %u: top moved in the last 10 x D steps (now %u)",
			    d, top);
	KUNIT_EXPECT_GE(test, top, d - 1);
	KUNIT_EXPECT_LE(test, top, d - 1 + max(64U, (d - 1) / 32));
out:
	slot_test_put_table(tl.tbl);
}

static void slot_top_closed_loop_2k_test(struct kunit *test)
{
	slot_tl_closed_loop(test, 2000);
}

/*
 * Demand past the table: NFS4_SLOT_TOP_FIXED + 1 (49152) requesters, max_slotid
 * 65534. The ramp from the floor grows top by steps of max(64, t / 32),
 * clamped at the ceiling NFS4_SLOT_TOP_FIXED: 49152 gets claim, a closed loop
 * of 20 x 49152 steps (release a random held slot, get one) never moves top
 * from 49151 nor parks (any shrink's target D + max(64, D / 32) is above te),
 * and the next get past the table parks with top still 49151.
 * Mutation: drop the NFS4_SLOT_TOP_FIXED term from the ceiling c in
 * nfs4_slot_top_grow and from nfs4_slot_grow_room -> the get past the table
 * grows top toward max_slotid and claims -> red.
 */
static void slot_top_closed_loop_36k_test(struct kunit *test)
{
	const u32 d = NFS4_SLOT_TOP_FIXED + 1;
	struct slot_tl tl;
	u32 k;

	slot_tl_init(test, &tl, NFS4_SLOT_TOP_FLOOR);
	if (!slot_tl_ramp(&tl, d))
		goto out;
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top), NFS4_SLOT_TOP_FIXED);
	tl.moves = 0;
	for (k = 0; k < 20 * d; k++) {
		slot_tl_release(&tl, slot_tl_pick(&tl));
		if (!slot_tl_get(&tl, "loop"))
			goto out;
		if (!(k & 1023))
			cond_resched();
	}
	KUNIT_EXPECT_EQ_MSG(test, tl.moves, 0U, "top moved in the loop (now %u)",
			    READ_ONCE(tl.tbl->top));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top), NFS4_SLOT_TOP_FIXED);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tl.tbl, &tl.g->task, &tl.g->args));
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&tl.g->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top), NFS4_SLOT_TOP_FIXED);
out:
	slot_test_put_table(tl.tbl);
}

/*
 * A swing: @d held, then each cycle releases the @amp highest held slots and
 * gets @amp again, hold 0 (every idle put evaluates). top stays d - 1 when
 * the target max(D_prev, D) + max(64, D / 32), D >= @d - @amp held, is at or
 * above te = d - 1, i.e. when @amp <= max(64, D / 32) - 1.
 */
static void slot_tl_swing(struct kunit *test, u32 d, u32 amp)
{
	struct slot_tl tl;
	u32 c, k;

	slot_tl_init(test, &tl, d - 1);
	slot_top_set_knob(test, &nfs4_slot_shrink_hold_ms, 0);	/* decisive: every idle put evaluates */
	for (k = 0; k < d; k++)
		KUNIT_ASSERT_EQ(test, slot_test_claim(test, tl.tbl)->slot_nr, k);
	tl.n = d;
	for (c = 0; c < SLOT_TEST_TL_CYCLES; c++) {
		if (c == SLOT_TEST_TL_CYCLES / 2)
			tl.moves = 0;
		for (k = 0; k < amp; k++)
			slot_tl_release(&tl, find_last_bit(tl.tbl->used_slots, SLOT_TEST_TL_SLOTS));
		for (k = 0; k < amp; k++)
			if (!slot_tl_get(&tl, "swing"))
				goto out;
		cond_resched();
	}
	KUNIT_EXPECT_EQ_MSG(test, tl.moves, 0U, "D %u swing %u: top moved (now %u)", d, amp,
			    READ_ONCE(tl.tbl->top));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top), d - 1);
out:
	slot_test_put_table(tl.tbl);
}

/*
 * A swing at a word boundary: SLOT_TEST_TL_SWING_D held puts the bound on
 * bit 0 of a word (top 2048). Each cycle releases the 32 highest held slots,
 * then gets 32 again. D >= 2017, so the target D + 64 >= 2081 is above te
 * 2048: top stays constant (a slack of top's own bitmap word would shrink
 * and regrow every swing here).
 */
static void slot_top_swing_test(struct kunit *test)
{
	slot_tl_swing(test, SLOT_TEST_TL_SWING_D, SLOT_TEST_TL_SWING);
}

/*
 * A wide swing where the margin is D / 32 (D > 2048): SLOT_TEST_TL_WIDE_D
 * held, each cycle releases the 1024 highest and gets them again. D >= 34976,
 * so the target D + D / 32 >= 36069 is above te 35999 and top stays; a margin
 * of 64, or of D / 64 = 546, would step top down in every release phase and
 * regrow it.
 */
static void slot_top_swing_wide_test(struct kunit *test)
{
	slot_tl_swing(test, SLOT_TEST_TL_WIDE_D, SLOT_TEST_TL_WIDE);
}

/*
 * A squeeze: ramp to D held, then release every slot, highest first, with
 * no new get, hold 0. The ramp grows top to within one grow step above
 * D - 1. Each release evaluates: top falls by at most NFS4_SLOT_SHRINK_STEP
 * per release, never below the held ids, and tracks the target
 * max(D_prev, D) + max(K, D / 32); the last release (D 0, D_prev 1) leaves
 * top at max(NFS4_SLOT_TOP_FLOOR, 1 + 512) | 63 = 575 with the table empty.
 * Mutation: shrink to the target in one store (no step) -> a release lowers
 * top by more than 64 -> red.
 */
static void slot_top_squeeze_test(struct kunit *test)
{
	const u32 d = SLOT_TEST_TL_SQUEEZE_D;
	struct slot_tl tl;
	u32 k;

	u32 prev;

	slot_tl_init(test, &tl, NFS4_SLOT_TOP_FLOOR);
	slot_top_set_knob(test, &nfs4_slot_shrink_hold_ms, 0);
	if (!slot_tl_ramp(&tl, d))
		goto out;
	prev = READ_ONCE(tl.tbl->top);
	KUNIT_EXPECT_GE(test, prev, d - 1);
	KUNIT_EXPECT_LT(test, prev, d - 1 + NFS4_SLOT_GROW_STEP(d - 1));
	for (k = d; k-- > 0; ) {
		u32 t;

		slot_tl_release(&tl, k);
		t = READ_ONCE(tl.tbl->top);
		KUNIT_EXPECT_LE(test, t, prev);
		KUNIT_EXPECT_LE(test, prev - t, NFS4_SLOT_SHRINK_STEP);
		if (k)
			KUNIT_EXPECT_GE(test, t, k - 1);	/* ids 0..k-1 held stay <= bound */
		prev = t;
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top), (1U + NFS4_SLOT_TB_K) | 63U);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tl.tbl->used_slots, NFS4_MAX_SLOT_TABLE));
out:
	slot_test_put_table(tl.tbl);
}

#define SLOT_TEST_HOLD_MS	10000U	/* the hold cap: no case runs this long */
#define SLOT_TEST_HOLD_D	2001U	/* held after the grow: top 2000, W 64 */
#define SLOT_TEST_HUNT_D	1000U	/* te 999: W 64 */
#define SLOT_TEST_HUNT_CYCLES	100U

/* Release the highest held slot as the fore channel does. */
static void slot_tl_release_high(struct slot_tl *tl)
{
	slot_tl_release(tl, find_last_bit(tl->tbl->used_slots, SLOT_TEST_TL_SLOTS));
}

/*
 * Shrink hold: hold SLOT_TEST_HOLD_MS, no waiter. One grow (top 1999 ->
 * (1999 + max(64, 1999 / 32)) | 63 = 2111) stamps top. Releasing the highest 612
 * (K + 100) held slots, idle, lowers top on none of them (within the hold). With
 * the stamp one tick older than the hold, the next idle put evaluates once
 * (D_prev 0): D 1388 gives the target (1388 + 512) | 63 = 1919, below te - 64, so top falls one step to 2047 and the
 * stamp is taken; the 100 puts after it are within the new hold and keep top.
 * Mutation: drop the hold return in nfs4_slot_top_shrink -> the 100 puts
 * after the step lower top further -> red.
 */
static void slot_top_shrink_hold_test(struct kunit *test)
{
	const u32 d = SLOT_TEST_HOLD_D;
	const u32 tg = (d - 2 + NFS4_SLOT_GROW_STEP(d - 2)) | 63U;	/* 2111: band end */
	struct slot_tl tl;
	u32 k;

	slot_tl_init(test, &tl, d - 2);
	slot_top_set_knob(test, &nfs4_slot_shrink_hold_ms, SLOT_TEST_HOLD_MS);
	for (k = 0; k < d - 1; k++)
		KUNIT_ASSERT_EQ(test, slot_test_claim(test, tl.tbl)->slot_nr, k);
	tl.n = d - 1;
	if (!slot_tl_get(&tl, "grow"))
		goto out;
	KUNIT_ASSERT_EQ(test, READ_ONCE(tl.tbl->top), tg);
	tl.moves = 0;
	for (k = 0; k < NFS4_SLOT_TB_K + 100; k++)
		slot_tl_release_high(&tl);
	KUNIT_EXPECT_EQ_MSG(test, tl.moves, 0U, "top moved within the hold of the grow (now %u)",
			    READ_ONCE(tl.tbl->top));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top), tg);
	WRITE_ONCE(tl.tbl->top_stamp, jiffies - msecs_to_jiffies(SLOT_TEST_HOLD_MS) - 1);
	slot_tl_release_high(&tl);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top),
			tg - NFS4_SLOT_SHRINK_STEP);
	tl.moves = 0;
	for (k = 0; k < 100; k++)
		slot_tl_release_high(&tl);
	KUNIT_EXPECT_EQ_MSG(test, tl.moves, 0U, "a second shrink within the hold (now %u)",
			    READ_ONCE(tl.tbl->top));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top),
			tg - NFS4_SLOT_SHRINK_STEP);
out:
	slot_test_put_table(tl.tbl);
}

/*
 * No hunting under the hold (grow on the miss, hold SLOT_TEST_HOLD_MS): each
 * cycle fills to SLOT_TEST_HUNT_D held, releases the highest 4 x W, then the
 * rest, all idle. Cycle 1 grows top in steps to within one grow step above
 * D - 1; over the other cycles top never moves (no grow, no shrink) and no
 * get parks. Without the hold every cycle steps top down toward the floor and
 * regrows it.
 */
static void slot_top_no_hunt_test(struct kunit *test)
{
	const u32 d = SLOT_TEST_HUNT_D;
	struct slot_tl tl;
	u32 c, k, top = 0;

	slot_tl_init(test, &tl, NFS4_SLOT_TOP_FLOOR);
	slot_top_set_knob(test, &nfs4_slot_shrink_hold_ms, SLOT_TEST_HOLD_MS);
	for (c = 0; c < SLOT_TEST_HUNT_CYCLES; c++) {
		if (c == 1)
			tl.moves = 0;
		if (!slot_tl_ramp(&tl, d))
			goto out;
		if (c == 0) {
			top = READ_ONCE(tl.tbl->top);
			KUNIT_ASSERT_GE(test, top, d - 1);
			KUNIT_ASSERT_LT(test, top, d - 1 + NFS4_SLOT_GROW_STEP(d - 1));
		}
		for (k = 0; k < 4 * 64; k++)
			slot_tl_release_high(&tl);
		while (tl.n)
			slot_tl_release_high(&tl);
		cond_resched();
	}
	KUNIT_EXPECT_EQ_MSG(test, tl.moves, 0U, "top moved after cycle 1 (now %u)",
			    READ_ONCE(tl.tbl->top));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top), top);
out:
	slot_test_put_table(tl.tbl);
}

/* @st leaves its stripe @i, and the stripe is unpublished if it empties. */
static void slot_top_leave(struct nfs4_slot_table *tbl, struct slot_test_task *st, u32 i)
{
	rpc_wake_up_queued_task(&tbl->ws[i].q, &st->task);
	spin_lock(&tbl->ws[i].q.lock);
	if (!tbl->ws[i].q.qlen)
		clear_bit(i, &tbl->waiters);
	spin_unlock(&tbl->ws[i].q.lock);
}

/* The CPU stripe @k places after @i, never @i. */
static u32 slot_top_other_stripe(struct nfs4_slot_table *tbl, u32 i, u32 k)
{
	u32 n = tbl->nws - NFS4_SLOT_WS_CPU0;

	return NFS4_SLOT_WS_CPU0 + (i - NFS4_SLOT_WS_CPU0 + 1 + k % (n - 1)) % n;
}

/*
 * Grow iff the own stripe holds n (card 1940): permille 0, min 4, table full
 * at top 600 < max_slotid. Three gets on this CPU's stripe park (site 1, then
 * site 2 twice) with top unchanged; the fourth finds three ahead of it, grows
 * once by one step to SLOT_TEST_TOP_GROWN (664) and claims 601, and the stripe
 * stays published with its three (a grow serves no waiter).
 */
static void slot_top_grow_stripe_n_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, NULL);
	struct slot_test_task *w[4];
	struct nfs4_slot *slot;
	u32 i, k;

	slot_top_set_grow(test, 0, 4);
	for (k = 0; k < 4; k++)
		w[k] = slot_test_task(test, k + 1, false);
	migrate_disable();
	i = slot_g_local_stripe(tbl);
	for (k = 0; k < 3; k++)
		KUNIT_EXPECT_NULL_MSG(test, nfs4_slot_get(tbl, &w[k]->task, &w[k]->args),
				      "get %u of 3 did not park", k + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->ws[i].q.qlen), 3U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	slot = nfs4_slot_get(tbl, &w[3]->task, &w[3]->args);		/* 4th on the stripe: grows */
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_GROWN);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->ws[i].q.qlen), 3U);
	KUNIT_EXPECT_TRUE(test, test_bit(i, &tbl->waiters));
	slot_top_check_n3(test, tbl);
	slot_test_put_table(tbl);
}

/*
 * Only the own stripe counts: permille 0, min 4, table full at top 600, 63
 * CPU stripes. With three waiters on each of five other stripes (15 in all),
 * a get on its empty stripe parks (site 1), and so does a get behind two on
 * its own stripe (site 2, the 3rd there); top unchanged throughout.
 */
static void slot_top_grow_own_stripe_only_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, NULL);
	struct slot_test_task *o[15], *w = slot_test_task(test, 100, false);
	struct slot_test_task *v = slot_test_task(test, 101, false);
	struct slot_test_task *g = slot_test_task(test, 102, false);
	u32 i, k;

	slot_test_max_stripes(test, tbl);
	slot_top_set_grow(test, 0, 4);
	for (k = 0; k < 15; k++)
		o[k] = slot_test_task(test, k + 1, false);
	migrate_disable();
	i = slot_g_local_stripe(tbl);
	for (k = 0; k < 15; k++)
		slot_g_queue_on(tbl, o[k], slot_top_other_stripe(tbl, i, k / 3));
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &w->task, &w->args));	/* site 1: 1 < 4 */
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&w->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	slot_g_queue_on(tbl, v, i);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &g->task, &g->args));	/* site 2: 3 < 4 */
	migrate_enable();
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&g->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->ws[i].q.qlen), 3U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	slot_top_check_n3(test, tbl);
	slot_test_put_table(tbl);
}

/*
 * n from the per-mille on the step, min 1, 63 CPU stripes.
 * Permille 6800 at top 703 (a band end), step s = max(64, 703 / 32) = 64,
 * so n = ceil(64 x 6800 / 63000) = ceil(6.91) = 7, and again 7 at
 * top 767. Table full at top 703: six gets on this CPU's stripe park, the
 * seventh grows to 767 and claims 704. The test claims 705..767 (a grow serves
 * no waiter, so the six stay queued); then the next get, again the 7th on the
 * stripe, grows to 831 and claims 768. Small table: top at the floor 63, permille
 * 100, s 64: n = ceil(0.10) = 1, the first miss grows to 127.
 * Mutation: the threshold on top (ceil(703 x 6800 / 63000) = 76) -> the
 * seventh get parks -> red; the step t / 8 -> top 831 -> red.
 */
#define SLOT_TEST_TOP_P		703U	/* 63 mod 64 */
#define SLOT_TEST_PERMILLE	6800U
#define SLOT_TEST_TOP_P1	(SLOT_TEST_TOP_P + 64U)		/* 767 */
#define SLOT_TEST_TOP_P2	(SLOT_TEST_TOP_P1 + 64U)	/* 831 */
static void slot_top_grow_permille_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_top_table(test, SLOT_TEST_TOP_P, SLOT_TEST_TOP_P + 1, NULL);
	struct slot_test_task *w[9];
	struct nfs4_slot *slot;
	u32 i, k;

	slot_test_max_stripes(test, tbl);
	KUNIT_ASSERT_EQ(test, tbl->nws - NFS4_SLOT_WS_CPU0, 63U);
	slot_top_set_grow(test, SLOT_TEST_PERMILLE, 1);
	for (k = 0; k < 9; k++)
		w[k] = slot_test_task(test, k + 1, false);
	migrate_disable();
	i = slot_g_local_stripe(tbl);
	for (k = 0; k < 6; k++)
		KUNIT_EXPECT_NULL_MSG(test, nfs4_slot_get(tbl, &w[k]->task, &w[k]->args),
				      "n 7: get %u of 6 did not park", k + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_P);
	slot = nfs4_slot_get(tbl, &w[6]->task, &w[6]->args);		/* 7th: grows */
	KUNIT_EXPECT_NOT_NULL(test, slot);
	if (slot)
		KUNIT_EXPECT_EQ(test, slot->slot_nr, SLOT_TEST_TOP_P + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_P1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->ws[i].q.qlen), 6U);
	for (k = SLOT_TEST_TOP_P + 2; k <= SLOT_TEST_TOP_P1; k++)	/* fill to the new top */
		KUNIT_EXPECT_EQ(test, slot_test_claim(test, tbl)->slot_nr, k);
	slot = nfs4_slot_get(tbl, &w[7]->task, &w[7]->args);		/* 7th again: grows */
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, SLOT_TEST_TOP_P1 + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_P2);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->ws[i].q.qlen), 6U);
	slot_top_check_n3(test, tbl);
	slot_test_put_table(tbl);

	tbl = slot_top_table(test, NFS4_SLOT_TOP_FLOOR, NFS4_SLOT_TOP_FLOOR + 1, NULL);
	slot_test_max_stripes(test, tbl);
	slot_top_set_grow(test, 100, 1);
	w[0] = slot_test_task(test, 100, false);
	slot = nfs4_slot_get(tbl, &w[0]->task, &w[0]->args);		/* n = 1: grows */
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, NFS4_SLOT_TOP_FLOOR + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), NFS4_SLOT_TOP_FLOOR + 64);	/* 127 */
	slot_test_put_table(tbl);
}

/*
 * N = 2. A privileged waiter stops the grow (m5). After it leaves, a lone get
 * is the 1st on its stripe and parks; behind one waiter on its own stripe it
 * is the 2nd and grows by one step, to SLOT_TEST_TOP_GROWN (703).
 */
static void slot_top_grow_n_priv_test(struct kunit *test)
{
	struct nfs4_slot **s = slot_top_slots(test);
	struct nfs4_slot_table *tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, s);
	struct slot_test_task *p = slot_test_task(test, 1, true);
	struct slot_test_task *w = slot_test_task(test, 2, false);
	struct slot_test_task *g = slot_test_task(test, 100, false);
	struct nfs4_slot *slot;
	u32 i;

	slot_test_max_stripes(test, tbl);
	slot_top_set_grow(test, 0, 2);
	migrate_disable();
	i = slot_g_local_stripe(tbl);
	slot_g_queue_on(tbl, p, NFS4_SLOT_WS_PRIV);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &g->task, &g->args));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	slot_top_leave(tbl, p, NFS4_SLOT_WS_PRIV);
	slot_top_leave(tbl, g, i);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &g->task, &g->args));	/* alone: 1 < 2 */
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&g->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	slot_top_leave(tbl, g, i);
	slot_g_queue_on(tbl, w, i);
	slot = nfs4_slot_get(tbl, &g->task, &g->args);			/* 2nd: grows */
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_GROWN);
	nfs4_slot_tbl_wake_all(tbl);
	slot_test_put_table(tbl);
}

/*
 * Closed loops with a queue: the KUnit thread is one requester at a time on
 * this CPU's stripe (migration off), so its requesters share one stripe; the
 * rule reads only that one. Gets take a ring task that is not parked.
 */
/*
 * The ramp from the floor grows one step a miss, max(64, t / 32) (63, 127,
 * .. 2047, 2111, 2176, .. 3777, 3895, ..): D = te + 4 ends it with top
 * exactly te, the table full.
 */
#define SLOT_TEST_TL_QUEUE_D	2115U	/* te 2111 */
#define SLOT_TEST_TL_BAND_D	3907U	/* te 3903 (a band-law grow end): W = te / 32 = 121 */
#define SLOT_TEST_TL_BAND_DOWN	65U	/* drain releases past the swing: to D 3328 (D + 1 + K = 3841) */
#define SLOT_TEST_TL_RING	8U

static void slot_top_ring(struct kunit *test, struct slot_test_task **r)
{
	u32 k;

	for (k = 0; k < SLOT_TEST_TL_RING; k++)
		r[k] = slot_test_task(test, k + 1, false);
}

static struct slot_test_task *slot_top_ring_task(struct slot_tl *tl, struct slot_test_task **r)
{
	u32 k;

	for (k = 0; k < SLOT_TEST_TL_RING; k++)
		if (!RPC_IS_QUEUED(&r[k]->task))
			return r[k];
	KUNIT_FAIL(tl->test, "every ring task is parked");
	return NULL;
}

/*
 * @d gets from top at the floor at min @n on stripe @i: n - 1 park, the rest
 * hold; each later miss grows one step and claims up to it, so top = d - n
 * when d - n is a top of the step sequence (SLOT_TEST_TL_QUEUE_D).
 */
static bool slot_top_queue_ramp(struct slot_tl *tl, struct slot_test_task **r, u32 i, u32 d, u32 n)
{
	struct slot_test_task *t;
	u32 k, parks = 0;

	for (k = 0; k < d; k++) {
		t = slot_top_ring_task(tl, r);
		if (!t)
			return false;
		if (slot_test_get(tl->tbl, t))
			tl->n++;
		else
			parks++;
	}
	KUNIT_EXPECT_EQ(tl->test, parks, n - 1);
	KUNIT_EXPECT_EQ(tl->test, tl->n, d - n + 1);
	KUNIT_EXPECT_EQ(tl->test, READ_ONCE(tl->tbl->ws[i].q.qlen), n - 1);
	tl->last_top = READ_ONCE(tl->tbl->top);
	KUNIT_EXPECT_EQ_MSG(tl->test, tl->last_top, d - n, "d %u n %u", d, n);
	tl->moves = 0;
	return parks == n - 1 && tl->last_top == d - n;
}

struct slot_top_far {
	struct nfs4_slot_table *tbl;
	struct nfs4_slot *slot;
	struct completion done;
	bool handed;		/* nfs4_slot_offer handed the slot on */
	bool idle;		/* else nfs4_slot_put returned idle */
};

static int slot_top_far_release_fn(void *data)
{
	struct slot_top_far *f = data;

	f->handed = nfs4_slot_offer(f->tbl, f->slot);
	f->idle = !f->handed && nfs4_slot_put(f->tbl, f->slot->slot_nr);
	if (f->idle)
		nfs4_slot_top_shrink(f->tbl, f->slot->slot_nr);
	complete(&f->done);
	return 0;
}

/* The fore-channel release of @slot on another CPU, whose own stripe is empty. */
static bool slot_top_far_release(struct kunit *test, struct nfs4_slot_table *tbl,
				 struct nfs4_slot *slot, bool *idle)
{
	struct slot_top_far f = { .tbl = tbl, .slot = slot };
	struct task_struct *task;

	init_completion(&f.done);
	task = kthread_create(slot_top_far_release_fn, &f, "top-far");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	kthread_bind(task, cpumask_any_but(cpu_online_mask, raw_smp_processor_id()));
	wake_up_process(task);
	wait_for_completion(&f.done);
	*idle = f.idle;
	return f.handed;
}

/*
 * A standing queue, permille 0, min 4: D requesters from top at the floor,
 * each holding its slot. Gets 65..67 park (1st..3rd on the stripe), every
 * later ramp miss finds 3 ahead and grows one step: top = D - 4 = 2111 (a
 * step top), D - 3 held (the table full to top), 3 parked.
 * Then 20 x D steps of releasing a random held slot and one new get: every
 * release hands off (so no idle put and no shrink), every get parks as the
 * 3rd, the stripe never holds more than 3, and top never moves. Every
 * 1024th release runs on the other CPU, whose own stripe has no waiter (the
 * idle test is table-wide, r3 section 2): it hands off too, and no put of
 * those releases is idle (puts_idle 0).
 */
static void slot_top_standing_queue_test(struct kunit *test)
{
	const u32 d = SLOT_TEST_TL_QUEUE_D, n = 4;
	struct slot_test_task *r[SLOT_TEST_TL_RING], *t;
	struct slot_tl tl;
	u32 i, k, far = 0, puts_idle = 0;
	bool handed, idle;

	slot_tl_init(test, &tl, NFS4_SLOT_TOP_FLOOR);
	slot_top_set_grow(test, 0, n);
	slot_top_ring(test, r);
	migrate_disable();
	i = slot_g_local_stripe(tl.tbl);
	if (!slot_top_queue_ramp(&tl, r, i, d, n))
		goto out;
	for (k = 0; k < 20 * d; k++) {
		struct nfs4_slot *slot = slot_tl_slot(tl.tbl, slot_tl_pick(&tl));

		if ((k & 1023) == 512 && num_online_cpus() > 1) {
			far++;
			handed = slot_top_far_release(test, tl.tbl, slot, &idle);
			puts_idle += idle;
		} else {
			handed = nfs4_slot_offer(tl.tbl, slot);
		}
		if (!handed) {
			KUNIT_FAIL(test, "step %u: a release with %u parked did not hand off", k,
				   READ_ONCE(tl.tbl->ws[i].q.qlen));
			goto out;
		}
		slot_tl_look(&tl);
		t = slot_top_ring_task(&tl, r);
		if (!t)
			goto out;
		if (nfs4_slot_get(tl.tbl, &t->task, &t->args)) {
			KUNIT_FAIL(test, "step %u: get did not park, top %u", k,
				   READ_ONCE(tl.tbl->top));
			goto out;
		}
		slot_tl_look(&tl);
		if (READ_ONCE(tl.tbl->ws[i].q.qlen) > n - 1) {
			KUNIT_FAIL(test, "step %u: the stripe holds %u", k,
				   READ_ONCE(tl.tbl->ws[i].q.qlen));
			goto out;
		}
		if (!(k & 1023))
			cond_resched();
	}
	KUNIT_EXPECT_EQ(test, tl.moves, 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top), d - n);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->ws[i].q.qlen), n - 1);
	KUNIT_EXPECT_EQ(test, puts_idle, 0U);
	if (num_online_cpus() > 1)
		KUNIT_EXPECT_EQ(test, far, (20 * d + 511) / 1024);	/* k % 1024 == 512 in [0, 20d) */
out:
	migrate_enable();
	slot_test_put_table(tl.tbl);
}

/* Release the highest slot in use as the fore channel does. */
static void slot_top_release_high(struct slot_tl *tl)
{
	slot_top_release(tl->tbl, slot_tl_slot(tl->tbl,
			 find_last_bit(tl->tbl->used_slots, SLOT_TEST_TL_SLOTS)));
	slot_tl_look(tl);
}

/*
 * The band (headroom W = max(K, D / 32); K = NFS4_SLOT_TB_K = 512),
 * permille 0, min 4, D = 3907: top te = D - 4 = 3903 (63 mod 64) with 3
 * parked, W = max(512, 3903 / 32 = 121) = 512. A demand swing of
 * n - 1 + W - 1 = 514 (release the highest 514 times: 3 hand-offs, then 511
 * idle puts to D 3393; get 514 again: 511 claims, 3 parks) moves top neither
 * way: hold 0, each idle put's target max(D_prev, D) + 512 >= 3394 + 512 =
 * 3906, | 63 = 3967 >= te. Then a drain of 514 + 65 = 579 releases: the 3
 * parked are served, 576 idle puts take D 3904 -> 3328, and after each top
 * is min(te, (D + 1 + max(512, D / 32)) | 63) (D_prev = D + 1) = te: at the
 * last, 3329 + 512 = 3841. An idle put of the lowest slot (D 3327, D_prev
 * 3328: 3328 + 512 = 3840, | 63 = 3903) keeps te; one more (D 3326, D_prev
 * 3327: 3839, = max(3839, te - 64)) lowers it to 3839.
 * Mutation: drop W from the target (D_prev + 1) -> the swing's idle puts
 * lower top -> red; drop D_prev -> the lowest-slot put lowers top -> red.
 */
static void slot_top_band_test(struct kunit *test)
{
	const u32 d = SLOT_TEST_TL_BAND_D, n = 4;
	struct slot_test_task *r[SLOT_TEST_TL_RING], *t;
	struct slot_tl tl;
	u32 i, c, k, te, w, amp;

	slot_tl_init(test, &tl, NFS4_SLOT_TOP_FLOOR);
	slot_top_set_grow(test, 0, n);
	slot_top_ring(test, r);
	migrate_disable();
	i = slot_g_local_stripe(tl.tbl);
	if (!slot_top_queue_ramp(&tl, r, i, d, n))
		goto out;
	te = d - n;
	w = max(NFS4_SLOT_TB_K, te / 32);
	amp = n - 1 + w - 1;
	for (c = 0; c < SLOT_TEST_TL_CYCLES; c++) {
		for (k = 0; k < amp; k++)
			slot_top_release_high(&tl);
		for (k = 0; k < amp; k++) {
			t = slot_top_ring_task(&tl, r);
			if (!t)
				goto out;
			nfs4_slot_get(tl.tbl, &t->task, &t->args);
			slot_tl_look(&tl);
		}
		if (READ_ONCE(tl.tbl->ws[i].q.qlen) != n - 1) {
			KUNIT_FAIL(test, "swing %u: %u parked, top %u", c,
				   READ_ONCE(tl.tbl->ws[i].q.qlen), READ_ONCE(tl.tbl->top));
			goto out;
		}
		cond_resched();
	}
	KUNIT_EXPECT_EQ_MSG(test, tl.moves, 0U, "swing %u: top moved (now %u)", amp,
			    READ_ONCE(tl.tbl->top));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top), te);
	for (k = 0; k < amp + SLOT_TEST_TL_BAND_DOWN; k++) {
		slot_top_release_high(&tl);
		c = nfs4_slot_inuse_sum(tl.tbl);
		if (READ_ONCE(tl.tbl->top) != min(te, (c + 1 + max(NFS4_SLOT_TB_K, c / 32)) | 63U)) {
			KUNIT_FAIL(test, "drain release %u: top %u, want %u", k,
				   READ_ONCE(tl.tbl->top), min(te, (c + 1 + max(NFS4_SLOT_TB_K, c / 32)) | 63U));
			goto out;
		}
		if (k < amp && READ_ONCE(tl.tbl->top) != te) {
			KUNIT_FAIL(test, "drain release %u: top %u moved in the swing", k,
				   READ_ONCE(tl.tbl->top));
			goto out;
		}
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->ws[i].q.qlen), 0U);
	KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tl.tbl), d - n + 1 - (amp + SLOT_TEST_TL_BAND_DOWN - (n - 1)));	/* 3328 */
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top), te);
	slot_top_release(tl.tbl, slot_tl_slot(tl.tbl,
			 find_first_bit(tl.tbl->used_slots, SLOT_TEST_TL_SLOTS)));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top), te);	/* D 3327, D_prev 3328: (3328 + 512) | 63 = 3903 */
	slot_top_release_high(&tl);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tl.tbl->top), te - 64);	/* D 3326, D_prev 3327: (3327 + 512) | 63 = 3839 */
out:
	migrate_enable();
	slot_test_put_table(tl.tbl);
}

/*
 * No-scan slot claim.
 * Hook-counted: the per-CPU counters are static in nfs4session.c. Red on
 * the scanning claim by CLAIM_SCAN, PUBLISH or SHRINK_WINDOW hook counts, or by the
 * tbl->hwm stub (declared, never set).
 */
static atomic_t slot_ns_hits[NFS4_SLOT_HOOK_SHRINK_WINDOW + 1];

static void slot_ns_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point < ARRAY_SIZE(slot_ns_hits))
		atomic_inc(&slot_ns_hits[point]);
}

static void slot_ns_hook_on(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(slot_ns_hits); i++)
		atomic_set(&slot_ns_hits[i], 0);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_ns_hook);
}

static void slot_ns_hook_off(void)
{
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
}

/* Release every id still in use. */
static void slot_ns_put_all(struct nfs4_slot_table *tbl, u32 n)
{
	u32 i;

	for (i = 0; i < n; i++)
		if (test_bit(i, tbl->used_slots))
			nfs4_slot_put(tbl, i);
}

/* K-a standing load: 32 holders below top, 10000 put/claim pairs, no scan. */
static void slot_ns_ka_standing_load_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 64);
	struct nfs4_slot *s[32];
	u32 i;

	for (i = 0; i < ARRAY_SIZE(s); i++)
		s[i] = slot_test_claim(test, tbl);
	slot_ns_hook_on();
	for (i = 0; i < 10000; i++) {
		u32 k = i % ARRAY_SIZE(s);

		nfs4_slot_put(tbl, s[k]->slot_nr);
		s[k] = nfs4_slot_claim(tbl, false);
		if (!s[k])
			break;
	}
	slot_ns_hook_off();
	KUNIT_EXPECT_EQ(test, i, 10000U);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_ns_hits[NFS4_SLOT_HOOK_CLAIM_SCAN]), 0);
	slot_ns_put_all(tbl, 64);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * K-b cap below demand (restated per review F: the hand-off is the callers'
 * offer): one slot, a get per round that parks, the release hands the slot to
 * it with the bit left set. No claim scans anywhere, every release hands.
 */
static void slot_ns_kb_cap_below_demand_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct nfs4_slot *slot = slot_test_claim(test, tbl);
	u32 i, handed = 0, cleared = 0;

	slot_ns_hook_on();
	for (i = 0; i < 1000; i++) {
		struct slot_test_task *w = slot_test_task(test, i + 1, false);

		if (nfs4_slot_get(tbl, &w->task, &w->args) || !RPC_IS_QUEUED(&w->task))
			break;
		if (!nfs4_slot_offer(tbl, slot))
			break;
		if (!test_bit(0, tbl->used_slots))
			cleared++;
		if (!w->res.sr_slot)
			break;
		handed++;
		slot = w->res.sr_slot;
	}
	slot_ns_hook_off();
	KUNIT_EXPECT_EQ(test, handed, 1000U);
	KUNIT_EXPECT_EQ(test, cleared, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_ns_hits[NFS4_SLOT_HOOK_CLAIM_SCAN]), 0);
	nfs4_slot_tbl_wake_all(tbl);
	slot_ns_put_all(tbl, 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	slot_test_put_table(tbl);
}

/* K-c cold start (sequential part): ids 0..47 densely, no scan, hwm == 48. */
static void slot_ns_kc_cold_start_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 64);
	u32 i;

	slot_ns_hook_on();
	for (i = 0; i < 48; i++)
		KUNIT_EXPECT_EQ(test, slot_test_claim(test, tbl)->slot_nr, i);
	slot_ns_hook_off();
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_ns_hits[NFS4_SLOT_HOOK_CLAIM_SCAN]), 0);
	KUNIT_EXPECT_EQ(test, bitmap_weight(tbl->used_slots, NFS4_MAX_SLOT_TABLE), 48U);
	slot_ns_put_all(tbl, 64);
	slot_test_put_table(tbl);
}

/*
 * K-e no gate: another stripe's waiter bit is published and id 1 is listed: a
 * non-privileged get returns it at once, with no sleep pass (no PUBLISH) and
 * no scan.
 */
static void slot_ns_ke_no_gate_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 4);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct nfs4_slot *slot;
	u32 i, other;

	slot_test_max_stripes(test, tbl);
	slot_test_claim(test, tbl);
	nfs4_slot_put(tbl, slot_test_claim(test, tbl)->slot_nr);
	migrate_disable();
	i = slot_g_local_stripe(tbl);
	other = i == NFS4_SLOT_WS_CPU0 ? i + 1 : NFS4_SLOT_WS_CPU0;
	set_bit(other, &tbl->waiters);
	slot_ns_hook_on();
	slot = nfs4_slot_get(tbl, &a->task, &a->args);
	slot_ns_hook_off();
	clear_bit(other, &tbl->waiters);
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, 1U);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&a->task));
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_ns_hits[NFS4_SLOT_HOOK_PUBLISH]), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_ns_hits[NFS4_SLOT_HOOK_CLAIM_SCAN]), 0);
	slot_ns_put_all(tbl, 4);
	slot_test_put_table(tbl);
}

/*
 * Two offerers on one stripe with waiters. Offerer A holds
 * the stripe, its last pull found nothing; offerer B's put lands then (hook
 * at HAND_UNLOCK): B must not spin (it runs on A's thread, so a spin is a
 * hang), counts a TRYLOCK_FAIL and leaves its slot listed; A's post-unlock
 * re-check (SB-T) must hand it. Every waiter served, no waiters bit left.
 * Mutation: drop the holder's re-check -> w2 unserved, red.
 */
static struct nfs4_slot *slot_kt1_b;
static atomic_t slot_kt1_fail;

static void slot_kt1_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	struct nfs4_slot *b;

	if (point == NFS4_SLOT_HOOK_TRYLOCK_FAIL)
		atomic_inc(&slot_kt1_fail);
	if (point != NFS4_SLOT_HOOK_HAND_UNLOCK)
		return;
	b = xchg(&slot_kt1_b, NULL);
	if (b)
		nfs4_slot_put(tbl, b->slot_nr);	/* offerer B, stripe held by A */
}

static void slot_ns_kt1_two_offerers_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *w1 = slot_test_task(test, 1, false);
	struct slot_test_task *w2 = slot_test_task(test, 2, false);
	struct nfs4_slot *a = slot_test_claim(test, tbl);
	bool served;
	u32 i;

	slot_kt1_b = slot_test_claim(test, tbl);
	atomic_set(&slot_kt1_fail, 0);
	migrate_disable();
	i = slot_g_local_stripe(tbl);
	slot_g_queue_on(tbl, w1, i);
	slot_g_queue_on(tbl, w2, i);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_kt1_hook);
	served = nfs4_slot_offer(tbl, a);		/* offerer A */
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	migrate_enable();
	KUNIT_EXPECT_TRUE(test, served);
	KUNIT_EXPECT_NULL(test, slot_kt1_b);		/* B's put ran inside A's hold */
	KUNIT_EXPECT_GT(test, atomic_read(&slot_kt1_fail), 0);
	KUNIT_EXPECT_NOT_NULL(test, w1->res.sr_slot);
	KUNIT_EXPECT_NOT_NULL(test, w2->res.sr_slot);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&w2->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	if (!w1->res.sr_slot || !w2->res.sr_slot)
		nfs4_slot_tbl_wake_all(tbl);
	slot_ns_put_all(tbl, 2);
	slot_test_put_table(tbl);
}

/*
 * K-T3 (tl7 B1): a non-offerer holds the stripe lock, as __rpc_execute does
 * after a park (or a signal, cancel, rpc_exit), across a put. That holder
 * never re-checks after its unlock, so the put must wait for it, not skip
 * the stripe: on release the parked waiter owns the slot with no further
 * put. Mutation: skip a stripe whose q.lock is held (trylock) -> w unserved,
 * red.
 */
struct slot_kt3 {
	struct nfs4_slot_table *tbl;
	u32 id;
	atomic_t at_eligible;
	struct completion done;
};
static struct slot_kt3 *slot_kt3_cur;

static void slot_kt3_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	struct slot_kt3 *k = READ_ONCE(slot_kt3_cur);

	if (k && point == NFS4_SLOT_HOOK_AFTER_ELIGIBLE)
		atomic_set(&k->at_eligible, 1);
}

static int slot_kt3_put_thread(void *data)
{
	struct slot_kt3 *k = data;

	nfs4_slot_put(k->tbl, k->id);
	complete(&k->done);
	return 0;
}

static void slot_ns_kt3_foreign_holder_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl;
	struct slot_test_task *w;
	struct slot_kt3 *k;
	struct task_struct *t;
	unsigned int n, cpu;
	bool done;
	u32 i;

	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two online CPUs");
	tbl = slot_test_table(test, 1);
	w = slot_test_task(test, 1, false);
	k = kunit_kzalloc(test, sizeof(*k), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, k);
	k->tbl = tbl;
	k->id = slot_test_claim(test, tbl)->slot_nr;
	init_completion(&k->done);
	/*
	 * The put runs bound to another CPU: the holder spins with preemption
	 * off, so a put on its CPU could never reach the lock. The thread is
	 * created (it sleeps on kthreadd) before the lock, and only woken
	 * (atomic-safe) under it.
	 */
	migrate_disable();
	i = slot_g_local_stripe(tbl);
	cpu = cpumask_any_but(cpu_online_mask, raw_smp_processor_id());
	if (cpu >= nr_cpu_ids) {
		migrate_enable();
		kunit_skip(test, "no second online CPU");
	}
	t = kthread_create(slot_kt3_put_thread, k, "slot-kt3");
	if (IS_ERR(t)) {
		migrate_enable();
		KUNIT_ASSERT_FALSE(test, IS_ERR(t));
	}
	kthread_bind(t, cpu);
	slot_g_queue_on(tbl, w, i);
	WRITE_ONCE(slot_kt3_cur, k);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_kt3_hook);
	spin_lock(&tbl->ws[i].q.lock);			/* the sunrpc holder */
	wake_up_process(t);
	for (n = 0; n < 5000 && !atomic_read(&k->at_eligible); n++)
		udelay(1000);
	mdelay(20);				/* a skipping put returns in this window */
	spin_unlock(&tbl->ws[i].q.lock);		/* no re-check, as sunrpc */
	migrate_enable();
	done = wait_for_completion_timeout(&k->done, 10 * HZ);
	if (!done) {
		/* k, w and tbl are the thread's: never return while it runs */
		KUNIT_FAIL(test, "put did not finish in 10 s after the unlock");
		wait_for_completion(&k->done);
	}
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	WRITE_ONCE(slot_kt3_cur, NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&k->at_eligible), 1);
	KUNIT_EXPECT_NOT_NULL(test, w->res.sr_slot);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&w->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->ws[i].hand), 0UL);
	if (!w->res.sr_slot)
		nfs4_slot_tbl_wake_all(tbl);
	slot_ns_put_all(tbl, 1);
	slot_test_put_table(tbl);
}

/*
 * K-T4 (tl7 M1): a session reset runs inside a put, between its B8 clear
 * (which let the drain end) and its push. The late push must not list an
 * id the reset made unissued: the four ids come back once each, four bits
 * are set, and the next FULL claim (ffz) is 4. TB: no list exists; the case
 * checks the bit is the only free-id state.
 */
static struct nfs4_session *slot_kt4_ses;
static int slot_kt4_rc;

static void slot_kt4_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	struct nfs4_session *ses;

	if (point != NFS4_SLOT_HOOK_PUT_CLEARED)
		return;
	ses = xchg(&slot_kt4_ses, NULL);
	if (!ses)
		return;
	slot_kt4_rc = nfs4_slot_tbl_drain(tbl, true);
	if (!slot_kt4_rc)
		slot_kt4_rc = nfs4_setup_session_slot_tables(ses);
	nfs4_slot_tbl_end_drain(tbl);
}

static void slot_ns_kt4_reset_under_put_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, 8);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	unsigned long got = 0;
	u32 i;

	for (i = 0; i < 4; i++)
		slot_test_claim(test, tbl);
	for (i = 0; i < 3; i++)
		nfs4_slot_put(tbl, i);
	slot_kt4_rc = -1;
	WRITE_ONCE(slot_kt4_ses, ses);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_kt4_hook);
	nfs4_slot_put(tbl, 3);			/* the reset runs before its push */
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	KUNIT_EXPECT_NULL(test, slot_kt4_ses);
	KUNIT_EXPECT_EQ(test, slot_kt4_rc, 0);
	for (i = 0; i < 4; i++)
		got |= BIT(slot_test_claim(test, tbl)->slot_nr);
	KUNIT_EXPECT_EQ(test, got, 0xfUL);
	KUNIT_EXPECT_EQ(test, bitmap_weight(tbl->used_slots, NFS4_MAX_SLOT_TABLE), 4U);	/* TB: the bits only */
	KUNIT_EXPECT_EQ(test, slot_test_claim(test, tbl)->slot_nr, 4U);
	slot_ns_put_all(tbl, 8);
	slot_test_put_table(tbl);
}

/*
 * K-T5 (tl7 M2): one put frees one slot with a waiter on each of five
 * stripes. One waiter is served; the hand-off then finds no supply and
 * returns: at most 1 + (slots handed) stripe locks. Mutation: walk on after
 * a NULL pull -> 5 stripe locks, red.
 */
static atomic_t slot_kt5_locked;

static void slot_kt5_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point == NFS4_SLOT_HOOK_HAND_LOCKED)
		atomic_inc(&slot_kt5_locked);
}

static void slot_ns_kt5_dry_hand_returns_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *w[5];
	struct nfs4_slot *a;
	unsigned int served = 0;
	u32 k;

	slot_test_max_stripes(test, tbl);
	a = slot_test_claim(test, tbl);
	for (k = 0; k < ARRAY_SIZE(w); k++) {
		w[k] = slot_test_task(test, k + 1, false);
		slot_g_queue_on(tbl, w[k], NFS4_SLOT_WS_CPU0 + k);
	}
	atomic_set(&slot_kt5_locked, 0);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_kt5_hook);
	nfs4_slot_put(tbl, a->slot_nr);
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	for (k = 0; k < ARRAY_SIZE(w); k++)
		served += !!w[k]->res.sr_slot;
	KUNIT_EXPECT_EQ(test, served, 1U);
	KUNIT_EXPECT_LE(test, atomic_read(&slot_kt5_locked), 2);
	nfs4_slot_tbl_wake_all(tbl);
	slot_ns_put_all(tbl, 1);
	slot_test_put_table(tbl);
}

/*
 * K-T6 (tl7 N1): the drain begins between an unheld hand-off's pull and its
 * assign. The put of the last in-flight slot Z pulls Z back for the parked
 * non-privileged waiter (hook PULLED, stripe locked); a drainer thread then
 * sets DRAINING and sleeps on slot_waitq (Z's bit is set). The assign
 * refuses, M3 clears Z: that clear must wake the drain, which returns 0 with
 * no further put. Mutation: drop the refusal wake -> the drain sleeps until
 * the 5 s timeout, red.
 */
struct slot_kt6 {
	struct nfs4_slot_table *tbl;
	atomic_t go;
	int rc;
	struct completion done;
};
static struct slot_kt6 *slot_kt6_cur;

static int slot_kt6_drain_thread(void *data)
{
	struct slot_kt6 *k = data;

	while (!atomic_read(&k->go))
		usleep_range(100, 200);
	k->rc = nfs4_slot_tbl_drain(k->tbl, false);	/* no RCU wait: the puller is spinning */
	complete(&k->done);
	return 0;
}

static void slot_kt6_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	struct slot_kt6 *k;
	unsigned int n;

	if (point != NFS4_SLOT_HOOK_PULLED)
		return;
	k = xchg(&slot_kt6_cur, NULL);
	if (!k)
		return;
	atomic_set(&k->go, 1);
	for (n = 0; n < 5000 && !waitqueue_active(&tbl->slot_waitq); n++)
		udelay(1000);			/* the drainer runs on the other CPU */
}

static void slot_ns_kt6_drain_between_pull_assign_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *w = slot_test_task(test, 1, false);
	struct slot_kt6 *k = kunit_kzalloc(test, sizeof(*k), GFP_KERNEL);
	struct task_struct *t;
	struct nfs4_slot *z;
	bool done;

	KUNIT_ASSERT_NOT_NULL(test, k);
	k->tbl = tbl;
	k->rc = -1;
	init_completion(&k->done);
	z = slot_test_claim(test, tbl);
	t = kthread_run(slot_kt6_drain_thread, k, "slot-kt6");
	KUNIT_ASSERT_FALSE(test, IS_ERR(t));
	migrate_disable();
	slot_g_queue_on(tbl, w, slot_g_local_stripe(tbl));
	WRITE_ONCE(slot_kt6_cur, k);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_kt6_hook);
	nfs4_slot_put(tbl, z->slot_nr);		/* pull Z, drain begins, assign refuses */
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	migrate_enable();
	KUNIT_EXPECT_NULL(test, slot_kt6_cur);	/* the pull ran */
	atomic_set(&k->go, 1);
	done = wait_for_completion_timeout(&k->done, 5 * HZ);
	KUNIT_EXPECT_TRUE(test, done);
	if (!done) {				/* unstick the drainer: the missing wake */
		nfs4_slot_waitq_wake(tbl);
		wait_for_completion(&k->done);
	}
	KUNIT_EXPECT_EQ(test, k->rc, 0);
	KUNIT_EXPECT_NULL(test, w->res.sr_slot);	/* refused: drain */
	KUNIT_EXPECT_FALSE(test, test_bit(z->slot_nr, tbl->used_slots));
	nfs4_slot_tbl_end_drain(tbl);		/* drain end serves w */
	KUNIT_EXPECT_NOT_NULL(test, w->res.sr_slot);
	if (!w->res.sr_slot)
		nfs4_slot_tbl_wake_all(tbl);
	slot_ns_put_all(tbl, 1);
	slot_test_put_table(tbl);
}

/*
 * K-f (M6): a stall stays within the per-waiter bound at depth > 1. Full table;
 * three waiters on stripe X, 48 on the offering CPU's home stripe H; one held
 * slot per pass is handed from H's CPU with home H. With cursor 0 the rotor starts a pass on
 * X once per 8 * (nws - CPU0) passes, so X's waiter at depth d is served
 * within d * 8 * (nws - CPU0) passes. Two CPU stripes on any runner (the
 * bound grows with the stripe count past the 64-slot table). Mutation: never
 * start at the rotor (home always first) -> X starved, red.
 */
#define SLOT_KF_DEPTH	3U
#define SLOT_KF_HOME	48U

static void slot_ns_kf_stall_bound_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 64);
	struct slot_test_task *x[SLOT_KF_DEPTH];
	struct nfs4_slot *held[64];
	u32 h, xs, q, pass, served = 0, bound;

	slot_test_set_stripes(test, tbl, NFS4_SLOT_WS_CPU0 + 2);
	migrate_disable();
	for (pass = 0; pass < 64; pass++)	/* full table: only the offered slot moves */
		held[pass] = slot_test_claim(test, tbl);
	h = slot_g_local_stripe(tbl);
	xs = h == NFS4_SLOT_WS_CPU0 ? h + 1 : NFS4_SLOT_WS_CPU0;
	q = 8 * (tbl->nws - NFS4_SLOT_WS_CPU0);
	bound = SLOT_KF_DEPTH * q;
	KUNIT_ASSERT_LE(test, bound, SLOT_KF_HOME);
	for (pass = 0; pass < SLOT_KF_DEPTH; pass++) {
		x[pass] = slot_test_task(test, 100 + pass, false);
		slot_g_queue_on(tbl, x[pass], xs);
	}
	for (pass = 0; pass < SLOT_KF_HOME; pass++)
		slot_g_queue_on(tbl, slot_test_task(test, 200 + pass, false), h);
	this_cpu_write(nfs4_slot_offer_cursor, 0);
	for (pass = 0; pass < bound && served < SLOT_KF_DEPTH; pass++) {
		struct nfs4_slot *slot = held[pass];

		KUNIT_ASSERT_EQ(test, slot->home, h);
		KUNIT_ASSERT_TRUE(test, nfs4_slot_offer(tbl, slot));
		served = 0;
		for (q = 0; q < SLOT_KF_DEPTH; q++)
			served += !!x[q]->res.sr_slot;
	}
	migrate_enable();
	kunit_info(test, "K-f: depth %u on stripe %u served after %u passes (bound %u)",
		   served, xs, pass, bound);
	KUNIT_EXPECT_EQ(test, served, SLOT_KF_DEPTH);
	for (q = 0; q < SLOT_KF_DEPTH; q++)
		KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&x[q]->task));
	nfs4_slot_tbl_wake_all(tbl);
	slot_ns_put_all(tbl, 64);
	slot_test_put_table(tbl);
}

/*
 * K-T2 (lead decision, 2-CPU runner): the hand-off start is a per-CPU cursor.
 * 8 CPU stripes, all published, each with its hand bit set by the test (another
 * offerer, tl7 B1) so every hand-off skips them (TRYLOCK_FAIL in visit order) and the slot stays the caller's;
 * the slot's home is not eligible, so every pass starts at the rotor. CPU0
 * (cursor 0) and CPU1 (cursor 32) start on different stripes; 64 passes of
 * one CPU (8 rotor quanta) start on all 8 stripes; CPU0's passes do not move
 * CPU1's start. Mutation: a shared cursor -> CPU1's first start moves, red.
 */
#define SLOT_KT2_STRIPES	8U
#define SLOT_KT2_PASSES		(8U * SLOT_KT2_STRIPES)

struct slot_kt2_run {
	struct nfs4_slot_table *tbl;
	struct nfs4_slot *slot;
	u32 first[SLOT_KT2_PASSES];
	unsigned int pass, left;
};

static struct slot_kt2_run *slot_kt2_cur;

static void slot_kt2_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	struct slot_kt2_run *r = READ_ONCE(slot_kt2_cur);

	if (point == NFS4_SLOT_HOOK_TRYLOCK_FAIL && r && r->first[r->pass] == U32_MAX)
		r->first[r->pass] = (u32)(unsigned long)arg;
}

static long slot_kt2_offer_on_cpu(void *data)
{
	struct slot_kt2_run *r = data;
	u32 i;

	for (i = NFS4_SLOT_WS_CPU0; i < r->tbl->nws; i++)	/* another offerer on each (tl7 B1) */
		set_bit(NFS4_SLOT_WS_HANDING, &r->tbl->ws[i].hand);
	WRITE_ONCE(slot_kt2_cur, r);
	for (r->pass = 0; r->pass < SLOT_KT2_PASSES; r->pass++)
		r->left += !nfs4_slot_offer(r->tbl, r->slot);	/* never spins: all skipped */
	WRITE_ONCE(slot_kt2_cur, NULL);
	for (i = NFS4_SLOT_WS_CPU0; i < r->tbl->nws; i++)
		clear_bit(NFS4_SLOT_WS_HANDING, &r->tbl->ws[i].hand);
	return 0;
}

static void slot_ns_kt2_cursor_per_cpu_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_kt2_run *r = kunit_kcalloc(test, 2, sizeof(*r), GFP_KERNEL);
	unsigned long seen;
	u32 i, home;
	int cpu;

	if (!cpu_online(0) || !cpu_online(1))
		kunit_skip(test, "needs CPUs 0 and 1 online");
	KUNIT_ASSERT_NOT_NULL(test, r);
	slot_test_set_stripes(test, tbl, NFS4_SLOT_WS_CPU0 + SLOT_KT2_STRIPES);
	r[0].slot = slot_test_claim(test, tbl);
	home = r[0].slot->home;
	r[0].slot->home = NFS4_SLOT_WS_PRIV;		/* not eligible: every pass starts at the rotor */
	r[1].slot = r[0].slot;
	per_cpu(nfs4_slot_offer_cursor, 0) = 0;
	per_cpu(nfs4_slot_offer_cursor, 1) = 4 * 8;	/* starts SLOT_KT2_STRIPES / 2 stripes on */
	WRITE_ONCE(tbl->waiters, GENMASK(tbl->nws - 1, NFS4_SLOT_WS_CPU0));
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_kt2_hook);
	for (cpu = 0; cpu < 2; cpu++) {
		r[cpu].tbl = tbl;
		memset(r[cpu].first, 0xff, sizeof(r[cpu].first));
		work_on_cpu(cpu, slot_kt2_offer_on_cpu, &r[cpu]);
	}
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
	WRITE_ONCE(tbl->waiters, 0);
	r[0].slot->home = home;
	for (cpu = 0; cpu < 2; cpu++) {
		KUNIT_EXPECT_EQ(test, r[cpu].left, SLOT_KT2_PASSES);	/* every stripe skipped */
		seen = 0;
		for (i = 0; i < SLOT_KT2_PASSES; i++)
			if (r[cpu].first[i] < tbl->nws)
				__set_bit(r[cpu].first[i], &seen);
		KUNIT_EXPECT_EQ(test, seen, GENMASK(tbl->nws - 1, NFS4_SLOT_WS_CPU0));
	}
	KUNIT_EXPECT_EQ(test, r[0].first[0], NFS4_SLOT_WS_CPU0);
	KUNIT_EXPECT_EQ(test, r[1].first[0], NFS4_SLOT_WS_CPU0 + SLOT_KT2_STRIPES / 2);
	KUNIT_EXPECT_NE(test, r[0].first[0], r[1].first[0]);
	nfs4_slot_put(tbl, r[0].slot->slot_nr);
	slot_test_put_table(tbl);
}

/*
 * K-g shrink, top above max_slotid: te = min(top, max_slotid) = 1023. With
 * the table empty (hold 0, D 0, target the floor) each call is one hold and
 * lowers top by the fixed NFS4_SLOT_SHRINK_STEP from te, not from top: the
 * first reads the window once (SHRINK_WINDOW hits 1) and sets 959, the second
 * 895. The bound is 895 and exactly 896 ids (highest 895) are claimed again.
 * Mutation: step from top, not te -> top 65470 -> red; lower to the target
 * in one go -> top 64 -> red.
 */
static void slot_ns_kg_shrink_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_top_table(test, NFS4_MAX_SLOTID, SLOT_TEST_TOP, NULL);
	struct nfs4_slot *slot;
	u32 i, t, n, hi;

	slot_top_set_knob(test, &nfs4_slot_shrink_hold_ms, 0);
	for (i = 0; i < SLOT_TEST_TOP; i++)
		nfs4_slot_put(tbl, i);
	slot_ns_hook_on();
	nfs4_slot_top_shrink(tbl, 0);
	slot_ns_hook_off();
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_ns_hits[NFS4_SLOT_HOOK_SHRINK_WINDOW]), 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_SLOTS - 1 - NFS4_SLOT_SHRINK_STEP);
	nfs4_slot_top_shrink(tbl, 0);
	t = READ_ONCE(tbl->top);
	KUNIT_EXPECT_EQ(test, t, SLOT_TEST_TOP_SLOTS - 1 - 2 * NFS4_SLOT_SHRINK_STEP);	/* 895 */
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), t);
	for (n = 0, hi = 0; (slot = nfs4_slot_claim(tbl, false)); n++)
		hi = max(hi, slot->slot_nr);
	KUNIT_EXPECT_EQ(test, n, t + 1);
	KUNIT_EXPECT_EQ(test, hi, t);
	slot_ns_put_all(tbl, SLOT_TEST_TOP_SLOTS);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * tl7 c1 cases below (K-c concurrent, K-i, K-j, K-k, K-n): NOT red-first. They
 * read hwm, listed, free_head and fstate, which do not exist on the base.
 */
#define SLOT_NS_KC_THREADS	8U
#define slot_ns_at(tbl, id)	(&(tbl)->chunk[(id) / BITS_PER_LONG][(id) % BITS_PER_LONG])

struct slot_ns_claimer {
	struct nfs4_slot_table *tbl;
	u32 id;
	struct completion done;
};

static int slot_ns_claimer_thread(void *data)
{
	struct slot_ns_claimer *c = data;
	struct nfs4_slot *slot = nfs4_slot_claim(c->tbl, false);

	c->id = slot ? slot->slot_nr : NFS4_NO_SLOT;
	complete(&c->done);
	return 0;
}

/* K-c cold start (concurrent part): D kthreads on an empty table get ids exactly 0..D-1, no scan. */
static void slot_ns_kc_concurrent_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 64);
	struct slot_ns_claimer c[SLOT_NS_KC_THREADS];
	unsigned long seen = 0;
	u32 i;

	slot_ns_hook_on();
	for (i = 0; i < SLOT_NS_KC_THREADS; i++) {
		c[i].tbl = tbl;
		c[i].id = NFS4_NO_SLOT;
		init_completion(&c[i].done);
		KUNIT_ASSERT_FALSE(test, IS_ERR(kthread_run(slot_ns_claimer_thread,
							    &c[i], "slot-ns-kc")));
	}
	for (i = 0; i < SLOT_NS_KC_THREADS; i++)
		KUNIT_EXPECT_GT(test, wait_for_completion_timeout(&c[i].done,
								  SLOT_TEST_WAIT), 0UL);
	slot_ns_hook_off();
	for (i = 0; i < SLOT_NS_KC_THREADS; i++) {
		KUNIT_ASSERT_LT(test, c[i].id, SLOT_NS_KC_THREADS);
		KUNIT_EXPECT_FALSE(test, __test_and_set_bit(c[i].id, &seen));	/* no double claim */
	}
	KUNIT_EXPECT_EQ(test, bitmap_weight(tbl->used_slots, NFS4_MAX_SLOT_TABLE), SLOT_NS_KC_THREADS);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_ns_hits[NFS4_SLOT_HOOK_CLAIM_SCAN]), 0);
	slot_ns_put_all(tbl, 64);
	slot_test_put_table(tbl);
}

/*
 * K-i drain and reset with ids free: the drain quiesces at once, a free id's
 * seqid is not in use, and a reset puts T back at 512 and tb_count at 0,
 * resets the seqids, and the four ids come back once each.
 */
static void slot_ns_ki_drain_reset_listed_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, 8);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	struct nfs4_slot *slot;
	unsigned long got = 0;
	u32 i, seq;

	for (i = 0; i < 4; i++)
		slot_test_claim(test, tbl);
	for (i = 0; i < 4; i++)
		nfs4_slot_put(tbl, i);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, 8));	/* TB: free = clear bit */
	slot = slot_ns_at(tbl, 2);
	seq = READ_ONCE(slot->seq_nr);
	KUNIT_EXPECT_EQ(test, nfs4_slot_wait_on_seqid(tbl, 2, seq, 1), 0);
	KUNIT_ASSERT_EQ(test, nfs4_slot_tbl_drain(tbl, true), 0);
	KUNIT_ASSERT_EQ(test, nfs4_setup_session_slot_tables(ses), 0);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, 8));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), roundup(NFS4_SLOT_TB_K, NFS4_SLOT_TB_Q));	/* reset: T 512 */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count), 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(slot->seq_nr), 1U);
	nfs4_slot_tbl_end_drain(tbl);
	for (i = 0; i < 4; i++)
		got |= BIT(slot_test_claim(test, tbl)->slot_nr);
	KUNIT_EXPECT_EQ(test, got, 0xfUL);
	KUNIT_EXPECT_EQ(test, slot_test_claim(test, tbl)->slot_nr, 4U);
	slot_ns_put_all(tbl, 8);
	slot_test_put_table(tbl);
}

/* A by_id (back-channel) table: claim by id, put; no TB counter moves. */
static void slot_ns_kj_by_id_never_listed_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 4);
	struct nfs4_slot *slot;
	u32 i;

	int drift0 = 0, drift1 = 0, count0;

	tbl->by_id = true;
	for (i = 0; i < tbl->nws; i++)
		drift0 += atomic_read(&tbl->ws[i].tb_drift);
	count0 = atomic_read(&tbl->tb_count);
	spin_lock(&tbl->slot_tbl_lock);
	slot = nfs4_slot_claim_id_locked(tbl, 2);
	spin_unlock(&tbl->slot_tbl_lock);
	KUNIT_ASSERT_NOT_NULL(test, slot);
	nfs4_slot_put(tbl, 2);
	KUNIT_EXPECT_FALSE(test, test_bit(2, tbl->used_slots));
	for (i = 0; i < tbl->nws; i++)
		drift1 += atomic_read(&tbl->ws[i].tb_drift);
	KUNIT_EXPECT_EQ(test, drift1, drift0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count), count0);
	slot_test_put_table(tbl);
}

/*
 * K-k refusals: a put during a drain, and a put of an id above a lowered
 * bound, each leave the bit clear (TB: the only free state), the waiter queued, and no claim loop. The next put in bound serves.
 */
static void slot_ns_kk_refusals_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *w = slot_test_task(test, 1, false);
	struct slot_test_task *v = slot_test_task(test, 2, false);

	slot_test_claim(test, tbl);
	slot_test_park(test, tbl, w);
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	slot_ns_hook_on();
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, 0));
	slot_ns_hook_off();
	clear_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	KUNIT_EXPECT_FALSE(test, test_bit(0, tbl->used_slots));
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&w->task));
	KUNIT_EXPECT_NULL(test, w->res.sr_slot);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_ns_hits[NFS4_SLOT_HOOK_CLAIM_SET]), 0);
	slot_test_put_table(tbl);

	tbl = slot_test_table(test, 2);
	slot_test_claim(test, tbl);
	slot_test_claim(test, tbl);
	slot_test_park(test, tbl, v);
	slot_test_set_limit(tbl, 0);
	KUNIT_ASSERT_EQ(test, READ_ONCE(tbl->max_slotid), 0U);
	slot_ns_hook_on();
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, 1));
	slot_ns_hook_off();
	KUNIT_EXPECT_FALSE(test, test_bit(1, tbl->used_slots));
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&v->task));
	KUNIT_EXPECT_NULL(test, v->res.sr_slot);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_ns_hits[NFS4_SLOT_HOOK_CLAIM_SET]), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_ns_hits[NFS4_SLOT_HOOK_SERVE_REFUSED]), 0);
	nfs4_slot_put(tbl, 0);
	KUNIT_ASSERT_NOT_NULL(test, v->res.sr_slot);
	KUNIT_EXPECT_EQ(test, v->res.sr_slot->slot_nr, 0U);
	nfs4_slot_put(tbl, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * Skewed cold start: D ids freed with a foreign home (their drift decs go
 * there); D claims on this stripe reuse them: D bits set, all below D, no scan.
 */
static void slot_ns_kn_skewed_cold_start_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 64);
	struct nfs4_slot *s[SLOT_NS_KC_THREADS];
	u32 i;

	for (i = 0; i < SLOT_NS_KC_THREADS; i++) {
		s[i] = slot_test_claim(test, tbl);
		s[i]->home = NFS4_SLOT_WS_PRIV;	/* not the local stripe */
	}
	for (i = 0; i < SLOT_NS_KC_THREADS; i++)
		nfs4_slot_put(tbl, s[i]->slot_nr);
	slot_ns_hook_on();
	for (i = 0; i < SLOT_NS_KC_THREADS; i++)
		KUNIT_EXPECT_LT(test, slot_test_claim(test, tbl)->slot_nr, SLOT_NS_KC_THREADS);
	slot_ns_hook_off();
	KUNIT_EXPECT_EQ(test, bitmap_weight(tbl->used_slots, NFS4_MAX_SLOT_TABLE), SLOT_NS_KC_THREADS);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_ns_hits[NFS4_SLOT_HOOK_CLAIM_SCAN]), 0);
	slot_ns_put_all(tbl, 64);
	slot_test_put_table(tbl);
}

/*
 * The token-bucket free list: a free id is a clear bit;
 * T, the hint and the counters only pick candidates. Each case pins its
 * stripe count with nfs4_slot_ws_init (slot_test_set_stripes), so nothing
 * depends on the runner's CPU count. Counters need the pk key on.
 */
#define SLOT_TB_T0	roundup(NFS4_SLOT_TB_K, NFS4_SLOT_TB_Q)	/* 512 */

static struct nfs4_slot_table *slot_tb_table(struct kunit *test, u32 slots, u32 nws)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, slots);

	slot_pk_arm(test);
	KUNIT_ASSERT_EQ(test, nfs4_slot_pk_reg(), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, slot_pk_key_off, NULL), 0);
	WRITE_ONCE(slot_test_pk_live, true);
	slot_test_set_stripes(test, tbl, nws);
	KUNIT_ASSERT_EQ(test, READ_ONCE(tbl->tb_t), SLOT_TB_T0);
	KUNIT_ASSERT_EQ(test, atomic_read(&tbl->tb_count), 0);
	return tbl;
}

static u32 slot_tb_words(struct nfs4_slot_table *tbl)	/* takes counted in the histogram */
{
	u32 i, n = 0;

	for (i = 0; i < ARRAY_SIZE(tbl->pk.w); i++)
		n += atomic_read(&tbl->pk.w[i]);
	return n;
}

/*
 * nfs4_slot_kunit_fill counts its takes, so its flushes raise T to the filled
 * count (1536 for 1024 ids, clamped to the bound): every id is then in [0, T].
 * The probe-range cases model a T loaded before those flushes landed (the
 * count lags by up to b * nws): pin tb_t to T0. The next flush re-stores it.
 */
static void slot_tb_stale_t(struct kunit *test, struct nfs4_slot_table *tbl)
{
	KUNIT_ASSERT_GT(test, READ_ONCE(tbl->tb_t), SLOT_TB_T0);
	WRITE_ONCE(tbl->tb_t, SLOT_TB_T0);
}

/*
 * Fold every stripe's drift into tb_count, no flush counted and no T store:
 * a fill of a count not a multiple of B leaves its stripe a residue, which
 * a case that wants tb_count == inuse settles.
 */
static void slot_tb_settle(struct nfs4_slot_table *tbl)
{
	u32 j;

	for (j = 0; j < tbl->nws; j++)
		atomic_add(atomic_xchg(&tbl->ws[j].tb_drift, 0), &tbl->tb_count);
}

/*
 * The take's first draw (nfs4_slot_tb_rnd, xorshift32) from @seed, so a case
 * can pin pc->rnd and name the drawn word. The pk words histogram counts the
 * hint as one word only when it is tried (non-empty, <= T'); with the hint
 * cleared, a find in the k-th probed word is nw = k.
 */
#define SLOT_TB_SEED	0x9e3779b9U	/* first draw 0x510c4619: % 9 = 2, % 8 = 1 */
static u32 slot_tb_draw(u32 x)
{
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	return x;
}

static u32 slot_tb_bucket(u32 nw)	/* nfs4_slot_pk_words: 1, 2, 3-8, 9-16, more */
{
	return nw <= 1 ? 0 : nw == 2 ? 1 : nw <= 8 ? 2 : nw <= 16 ? 3 : 4;
}

/* 1: a put of id <= T leaves it as this CPU's hint; the next FAST take on this CPU gets it in one word. */
static void slot_tb_hint_hit_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 64, 4);
	struct nfs4_slot *a, *b;
	u32 w0;

	migrate_disable();
	a = slot_test_claim(test, tbl);
	b = slot_test_claim(test, tbl);
	KUNIT_EXPECT_TRUE(test, nfs4_slot_put(tbl, b->slot_nr));	/* no waiters: idle (true) */
	KUNIT_EXPECT_EQ(test, this_cpu_read(tbl->pc->hint1), b->slot_nr + 1);
	w0 = atomic_read(&tbl->pk.w[0]);
	a = nfs4_slot_claim(tbl, false);
	KUNIT_ASSERT_NOT_NULL(test, a);
	KUNIT_EXPECT_EQ(test, a->slot_nr, b->slot_nr);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.w[0]), w0 + 1);	/* the hint is one word */
	KUNIT_EXPECT_EQ(test, this_cpu_read(tbl->pc->hint1), 0U);	/* consumed by the xchg */
	migrate_enable();
	slot_test_put_table(tbl);
}

/*
 * 2: one free id in every word of [0, T]: whatever word the draw picks holds one.
 * T' = min(T0 512, bound 1023) = 512: words 0..8. Seed SLOT_TB_SEED draws word
 * 0x510c4619 % 9 = 2, so the take is id 65 * 2 = 130, in nw 1 (the drawn
 * word; the cleared hint reads none): pk.w[0] + 1, pk.w[1] unchanged.
 */
static void slot_tb_random_word_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 1024, 4);
	const u32 wd = slot_tb_draw(SLOT_TB_SEED) % (SLOT_TB_T0 / BITS_PER_LONG + 1);
	struct nfs4_slot *s;
	u32 k, w0, w1;

	nfs4_slot_kunit_fill(tbl, 0, 1023);
	slot_tb_stale_t(test, tbl);
	/* word k < 8 frees id 65k; word 8 holds one id <= T, 512 itself */
	for (k = 0; k < SLOT_TB_T0 / BITS_PER_LONG; k++)
		clear_bit(k * BITS_PER_LONG + k, tbl->used_slots);
	clear_bit(SLOT_TB_T0, tbl->used_slots);
	KUNIT_ASSERT_EQ(test, nfs4_slot_bound(tbl), 1023U);
	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 0);
	this_cpu_write(tbl->pc->rnd, SLOT_TB_SEED);
	w0 = atomic_read(&tbl->pk.w[0]);
	w1 = atomic_read(&tbl->pk.w[1]);
	s = nfs4_slot_claim(tbl, false);
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_EQ(test, s->slot_nr, wd < 8 ? wd * (BITS_PER_LONG + 1) : SLOT_TB_T0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.w[0]), w0 + 1);	/* one word, no hint */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.w[1]), w1);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ffz), 0);
	slot_test_put_table(tbl);
}

/*
 * 3: bound 511 is one line; its only free id (word 7) is found within the line's
 * 8 words: nw <= 8 (the cleared hint reads none), so a one-line take never
 * reaches w16. Seed SLOT_TB_SEED draws word 0x510c4619 % 8 = 1; the line runs
 * 1..7, so nw = 7 - 1 + 1 = 7 (w[2], 3-8).
 */
static void slot_tb_line_probe_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 512, 4);
	const u32 id = 7 * BITS_PER_LONG + 5;
	const u32 wd = slot_tb_draw(SLOT_TB_SEED) % 8, nw = 7 - wd + 1;
	struct nfs4_slot *s;

	nfs4_slot_kunit_fill(tbl, 0, 511);
	clear_bit(id, tbl->used_slots);
	KUNIT_ASSERT_EQ(test, nfs4_slot_bound(tbl), 511U);
	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 0);
	this_cpu_write(tbl->pc->rnd, SLOT_TB_SEED);
	s = nfs4_slot_claim(tbl, false);
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_EQ(test, s->slot_nr, id);
	KUNIT_EXPECT_EQ(test, slot_tb_words(tbl), 1U);		/* one take */
	KUNIT_EXPECT_EQ(test, nw, 7U);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.w[slot_tb_bucket(nw)]), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.w[2]), 1);		/* 3-8: one line */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.w[3]), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.w[4]), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ffz), 0);
	slot_test_put_table(tbl);
}

/*
 * 4: T 512 (ids 0..512: lines 0 and 1); line 0 full, the free id is 512 (line 1). A draw in
 * line 0 misses it, and the second line is line 1 (l1 == l0 moves on): found in <= 16 words,
 * no window take, no ffz.
 */
static void slot_tb_two_line_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 1024, 4);
	struct nfs4_slot *s;

	nfs4_slot_kunit_fill(tbl, 0, 1023);
	slot_tb_stale_t(test, tbl);
	clear_bit(SLOT_TB_T0, tbl->used_slots);
	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 0);
	s = nfs4_slot_claim(tbl, false);
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_EQ(test, s->slot_nr, SLOT_TB_T0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.w[4]), 0);	/* <= 16 words */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ntake[NFS4_SLOT_PK_WIN]), 0);	/* no window */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ffz), 0);
	slot_test_put_table(tbl);
}

/*
 * 5: [0, T] full, 600 and 700 free in (T, T + 256]: the window issues the lowest, 600, and
 * counts takes_first (PK_WIN); a stale hint 700 above T is not used. Then with the bound
 * lowered below T + 256 nothing above the bound is issued.
 */
static void slot_tb_window_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 1024, 4);
	struct nfs4_slot *s;
	u32 n0;

	nfs4_slot_kunit_fill(tbl, 0, 1023);
	slot_tb_stale_t(test, tbl);
	clear_bit(600, tbl->used_slots);
	clear_bit(700, tbl->used_slots);
	n0 = atomic_read(&tbl->pk.ntake[NFS4_SLOT_PK_WIN]);
	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 700 + 1);		/* stale: above T */
	s = nfs4_slot_claim(tbl, false);
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_EQ(test, s->slot_nr, 600U);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ntake[NFS4_SLOT_PK_WIN]), n0 + 1);
	KUNIT_EXPECT_TRUE(test, test_bit(700, tbl->used_slots) == false);
	slot_test_set_limit(tbl, 650);				/* bound 650 < T + 256 */
	KUNIT_ASSERT_LE(test, nfs4_slot_bound(tbl), 650U);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));	/* 700 is above the bound */
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, true));	/* ffz is bounded too */
	KUNIT_EXPECT_FALSE(test, test_bit(700, tbl->used_slots));
	slot_test_put_table(tbl);
}

/*
 * 6: [0, T + 256] full, 769 free and in bound (1023).
 * (a) Filled as takes would (tb_count 1024), T stale at T0: the FAST miss
 * raises T (640, clamped up to the formula's 1536) and its second pick
 * issues 769, no ffz.
 * (b) 2048 slots, the bits set but tb_count 0: a FAST miss steps T by Q
 * to 640 and steps do not stack (formula 512 + Q), so the claim and the get's
 * FAST try miss a free 1500 without ffz (windows to 896) and the get's sleep
 * path issues it. top starts at
 * NFS4_SLOT_TOP_FIXED, above max_slotid, so the get has no grow room and parks
 * lock-free (nfs4_slot_park_task); its P3 supply read (any_free: ffz) sees 769
 * and hands it to the stripe head, this task: get returns NULL with the task
 * handed, not queued.
 */
#define SLOT_TB_FAR	1500U
static void slot_tb_ffz_only_asleep_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 1024, 4);
	struct slot_test_task *st = slot_test_task(test, 1, false);
	const u32 id = SLOT_TB_T0 + NFS4_SLOT_TB_WIN + 1;
	struct nfs4_slot *s;

	nfs4_slot_kunit_fill(tbl, 0, 1023);
	slot_tb_settle(tbl);
	slot_tb_stale_t(test, tbl);
	clear_bit(id, tbl->used_slots);
	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 0);
	s = nfs4_slot_claim(tbl, false);
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_EQ(test, s->slot_nr, id);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), roundup(1024U + NFS4_SLOT_TB_K, NFS4_SLOT_TB_Q));
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.raises), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ffz), 0);
	slot_test_put_table(tbl);

	tbl = slot_tb_table(test, 2048, 4);
	bitmap_set(tbl->used_slots, 0, 2048);			/* (b): no count */
	clear_bit(SLOT_TB_FAR, tbl->used_slots);
	KUNIT_ASSERT_EQ(test, nfs4_slot_bound(tbl), 2047U);
	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 0);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
	migrate_enable();
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), SLOT_TB_T0 + NFS4_SLOT_TB_Q);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.raises), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ffz), 0);
	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 0);
	migrate_enable();
	s = nfs4_slot_get(tbl, &st->task, &st->args);
	if (!s) {				/* the sleep path handed it */
		KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&st->task));
		s = st->res.sr_slot;
	}
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_EQ(test, s->slot_nr, SLOT_TB_FAR);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), SLOT_TB_T0 + NFS4_SLOT_TB_Q);	/* no stack */
	KUNIT_EXPECT_GE(test, atomic_read(&tbl->pk.ffz), 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	slot_test_put_table(tbl);
}

/*
 * 7: 40 takes on one stripe flush every B (24: once, tb_count 24, drift 16),
 * T = roundup(tb_count + 512, 128) = 640; |inuse - tb_count| < B * nws. A put of an id
 * whose home is another stripe decs THAT stripe's drift, not the local one.
 */
#define SLOT_TB_T7_N	40U
static void slot_tb_t_tracks_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 2048, 4);
	struct nfs4_slot *s[SLOT_TB_T7_N];
	u32 i, me, other;
	int dl, dot;

	migrate_disable();
	me = slot_g_local_stripe(tbl);
	other = (me + 1) % tbl->nws;
	for (i = 0; i < SLOT_TB_T7_N; i++)
		s[i] = slot_test_claim(test, tbl);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count), SLOT_TB_T7_N / NFS4_SLOT_TB_B * NFS4_SLOT_TB_B);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->ws[me].tb_drift), SLOT_TB_T7_N % NFS4_SLOT_TB_B);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t),
			roundup(SLOT_TB_T7_N / NFS4_SLOT_TB_B * NFS4_SLOT_TB_B + NFS4_SLOT_TB_K, NFS4_SLOT_TB_Q));
	KUNIT_EXPECT_LT(test, abs((int)nfs4_slot_inuse_sum(tbl) - atomic_read(&tbl->tb_count)),
			(int)(NFS4_SLOT_TB_B * tbl->nws));
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.flushes), SLOT_TB_T7_N / NFS4_SLOT_TB_B);
	s[0]->home = other;
	dl = atomic_read(&tbl->ws[me].tb_drift);
	dot = atomic_read(&tbl->ws[other].tb_drift);
	nfs4_slot_put(tbl, s[0]->slot_nr);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->ws[other].tb_drift), dot - 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->ws[me].tb_drift), dl);
	for (i = 1; i < SLOT_TB_T7_N; i++)
		nfs4_slot_put(tbl, s[i]->slot_nr);
	migrate_enable();
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * The fill's flushes count in pk (flushes, t_stores): zero them so a case
 * counts only its own takes.
 */
static void slot_tb_pk_zero(struct nfs4_slot_table *tbl)
{
	atomic_set(&tbl->pk.flushes, 0);
	atomic_set(&tbl->pk.t_stores, 0);
	atomic_set(&tbl->pk.raises, 0);
}

/*
 * A window take raises T once per crossing, with one store of the
 * clamped value. (a) Filled as takes would (tb_count 1024), T stale at T0: a
 * FAST take of 600 from the window stores T 512 -> 1536 (the step 640 clamped
 * up to the formula). A second raise still carrying the old 512 is a no-op.
 * (b) tb_count 0: the formula 512 is below the step, so T is exactly 640; a
 * raise from the current 640 is already at formula + Q and stores nothing:
 * steps do not stack.
 */
static void slot_tb_raise_once_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 1024, 4);
	struct nfs4_slot *s;

	nfs4_slot_kunit_fill(tbl, 0, 1023);
	slot_tb_stale_t(test, tbl);
	slot_tb_pk_zero(tbl);
	clear_bit(600, tbl->used_slots);
	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 0);
	s = nfs4_slot_claim(tbl, false);
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_EQ(test, s->slot_nr, 600U);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ntake[NFS4_SLOT_PK_WIN]), 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t),
			roundup(1024U + NFS4_SLOT_TB_K, NFS4_SLOT_TB_Q));	/* 1536 */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.raises), 1);	/* one clamped store */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.t_stores), 0);
	nfs4_slot_kunit_tb_raise(tbl, SLOT_TB_T0);		/* stale: T moved */
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), 1536U);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.raises), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.t_stores), 0);
	slot_test_put_table(tbl);

	tbl = slot_tb_table(test, 1024, 4);
	bitmap_set(tbl->used_slots, 0, 1024);			/* (b): no count */
	clear_bit(600, tbl->used_slots);
	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 0);
	s = nfs4_slot_claim(tbl, false);
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_EQ(test, s->slot_nr, 600U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), SLOT_TB_T0 + NFS4_SLOT_TB_Q);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.raises), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.t_stores), 0);
	nfs4_slot_kunit_tb_raise(tbl, SLOT_TB_T0);		/* stale */
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), SLOT_TB_T0 + NFS4_SLOT_TB_Q);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.raises), 1);
	nfs4_slot_kunit_tb_raise(tbl, SLOT_TB_T0 + NFS4_SLOT_TB_Q);	/* at formula + Q: no store */
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), SLOT_TB_T0 + NFS4_SLOT_TB_Q);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.raises), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.t_stores), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.flushes), 0);
	slot_test_put_table(tbl);
}

/*
 * A FAST miss raises T and its retry picks in the raised
 * window. tb_count 0, [0, 1023] set but 800: T0's probes and window (512, 768]
 * miss; the raise steps T to 640 (the formula 512 is lower, no store) and the
 * retry takes 800 from (640, 896]: one raise, no ffz.
 */
static void slot_tb_miss_raise_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 1024, 4);
	struct nfs4_slot *s;

	bitmap_set(tbl->used_slots, 0, 1024);
	clear_bit(800, tbl->used_slots);
	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 0);
	s = nfs4_slot_claim(tbl, false);
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_EQ(test, s->slot_nr, 800U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), SLOT_TB_T0 + NFS4_SLOT_TB_Q);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.raises), 1);	/* one per take, the retry none */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.t_stores), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ntake[NFS4_SLOT_PK_WIN]), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ffz), 0);
	slot_test_put_table(tbl);
}

/*
 * A flush keeps T in [formula, formula + Q]. One stripe, takes flush at +B,
 * puts at -BN; n = lcm(B, BN) (60 at 20/12) so each phase ends on a flush.
 * (a) n takes: tb_count n, formula 640; T set to 768 by hand.
 * (b) n more: tb_count 2n, formula 640, T 768 inside the band stays (no
 * store). (c) n puts: tb_count n, T stays. (d) n puts: tb_count 0, formula
 * 512, T 768 above 512 + Q falls to 512 (one store). (e) n takes: tb_count
 * n, T 512 below the formula 640 rises at once (one store).
 */
#define SLOT_TB_BAND_MAX	64U
static void slot_tb_flush_band_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 2048, 4);
	struct nfs4_slot *s[2 * SLOT_TB_BAND_MAX];
	const u32 n = lcm(NFS4_SLOT_TB_B, NFS4_SLOT_TB_BN);
	const u32 f16 = roundup(n + NFS4_SLOT_TB_K, NFS4_SLOT_TB_Q);	/* 640 */
	u32 i;

	KUNIT_ASSERT_LE(test, n, SLOT_TB_BAND_MAX);
	KUNIT_ASSERT_EQ(test, roundup(2 * n + NFS4_SLOT_TB_K, NFS4_SLOT_TB_Q), f16);
	migrate_disable();
	for (i = 0; i < n; i++)			/* (a) */
		s[i] = slot_test_claim(test, tbl);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count), (int)n);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), f16);
	WRITE_ONCE(tbl->tb_t, f16 + NFS4_SLOT_TB_Q);
	slot_tb_pk_zero(tbl);
	for (; i < 2 * n; i++)			/* (b) */
		s[i] = slot_test_claim(test, tbl);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count), 2 * (int)n);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), f16 + NFS4_SLOT_TB_Q);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.flushes), (int)(n / NFS4_SLOT_TB_B));
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.t_stores), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.raises), 0);
	for (i = 0; i < n; i++)			/* (c) */
		nfs4_slot_put(tbl, s[i]->slot_nr);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count), (int)n);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), f16 + NFS4_SLOT_TB_Q);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.t_stores), 0);
	for (; i < 2 * n; i++)			/* (d) */
		nfs4_slot_put(tbl, s[i]->slot_nr);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count), 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), SLOT_TB_T0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.t_stores), 1);
	for (i = 0; i < n; i++)			/* (e) */
		s[i] = slot_test_claim(test, tbl);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), f16);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.t_stores), 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.raises), 0);
	for (i = 0; i < n; i++)
		nfs4_slot_put(tbl, s[i]->slot_nr);
	migrate_enable();
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * At the bound no raise. 512 slots, bound 511 < T0: [0, 511]
 * full as takes would fill it (tb_count 512, T 1024). A FAST claim misses,
 * does not raise T (t >= bound) and still picks once more (two picks in the
 * words histogram), then returns NULL: no store, no ffz.
 */
static void slot_tb_bound_edge_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 512, 4);

	KUNIT_ASSERT_LE(test, nfs4_slot_bound(tbl), SLOT_TB_T0);
	nfs4_slot_kunit_fill(tbl, 0, 511);
	slot_tb_pk_zero(tbl);
	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 0);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl, false));
	migrate_enable();
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), roundup(512U + NFS4_SLOT_TB_K, NFS4_SLOT_TB_Q));
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.raises), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.t_stores), 0);
	KUNIT_EXPECT_EQ(test, slot_tb_words(tbl), 2U);		/* the miss picked twice */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ffz), 0);
	slot_test_put_table(tbl);
}

/* count + sum(drift) == the set bits: the drifts' sum */
static int slot_tb_drift_sum(struct nfs4_slot_table *tbl)
{
	int sum = 0;
	u32 i;

	for (i = 0; i < tbl->nws; i++)
		sum += atomic_read(&tbl->ws[i].tb_drift);
	return sum;
}

/*
 * 8: the excess bound (nfs4_slot_excess_bound, 1208 at nws 8 and 2 CPUs) is
 * below the table size (4096), so it binds; random take/put keeps every issued
 * id within it. The puts are homed round-robin on all 8 stripes, so every
 * stripe drifts down: after each op count - inuse is the negated drift sum and
 * at most nws * (BN - 1) = 56 (a symmetric flush at -16 lets it reach 105).
 */
#define SLOT_TB_X_SLOTS	4096U
#define SLOT_TB_X_OPS	20000U
static void slot_tb_excess_bound_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, SLOT_TB_X_SLOTS, 8);
	const int cap = tbl->nws * (NFS4_SLOT_TB_BN - 1);
	u32 xb = nfs4_slot_excess_bound(tbl), held = 0, k, rr = 0;
	struct nfs4_slot *s, **ids;
	int over, mx = 0;

	KUNIT_ASSERT_EQ(test, xb, NFS4_SLOT_TB_K + 3 * NFS4_SLOT_TB_Q + NFS4_SLOT_TB_WIN +
			tbl->nws * (NFS4_SLOT_TB_BN - 1) + nr_cpu_ids * NFS4_SLOT_TB_BN);
	KUNIT_ASSERT_LT(test, xb, nfs4_slot_bound(tbl));	/* non-vacuous */
	ids = kunit_kcalloc(test, SLOT_TB_X_SLOTS, sizeof(*ids), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ids);
	for (k = 0; k < SLOT_TB_X_OPS; k++) {
		bool take = held < 64 || (held < 1500 && (get_random_u32() & 1));

		if (take) {
			s = nfs4_slot_claim(tbl, false);
			if (!s)
				s = slot_test_claim(test, tbl);
			KUNIT_ASSERT_LE(test, s->slot_nr, held + xb);
			ids[held++] = s;
		} else {
			u32 j = get_random_u32_below(held);

			ids[j]->home = rr++ % tbl->nws;	/* puts land on every stripe */
			nfs4_slot_put(tbl, ids[j]->slot_nr);
			ids[j] = ids[--held];
		}
		over = atomic_read(&tbl->tb_count) - (int)held;
		KUNIT_ASSERT_EQ(test, over, -slot_tb_drift_sum(tbl));
		KUNIT_ASSERT_LE(test, over, cap);
		mx = max(mx, over);
	}
	while (held)
		nfs4_slot_put(tbl, ids[--held]->slot_nr);
	KUNIT_EXPECT_GT(test, mx, 0);			/* puts did leave the count above inuse */
	KUNIT_EXPECT_LE(test, atomic_read(&tbl->pk.max_excess), (int)xb);
	slot_test_put_table(tbl);
}

/*
 * A count left short by unflushed takes, at the maximum stripe count. The
 * CPU stripes each hold B - 1 = 15 takes, one short of their flush: tb_count
 * 0, in use 63 * 15 = 945, more than K. T sits at the clamp of that count,
 * 640 (formula 512 + Q), so [0, T + WIN] = [0, 896] cannot hold the set ids
 * [0, 944]. A FAST take whose hint (id 0, held) misses finds no free id in
 * [0, T] or (T, T + WIN]; its raise recounts (one xchg per CPU stripe, the
 * privileged stripe's zero drift only read: count 945, T 1536 in one store)
 * and the retry takes an id above 944 on the FAST path: the claim does not
 * return NULL (no sleep) and no ffz (no FULL retry). A raise clamped to the
 * stale count stores nothing there and the claim returns NULL. 64-bit only:
 * at 32 stripes 31 * 15 < K.
 */
#define SLOT_TB_SHORT_HELD	(NFS4_SLOT_TB_B - 1)
#define SLOT_TB_SHORT_INUSE	((NFS4_SLOT_NWS_MAX - NFS4_SLOT_WS_CPU0) * SLOT_TB_SHORT_HELD)	/* 945 */
#define SLOT_TB_SHORT_T		(SLOT_TB_T0 + NFS4_SLOT_TB_Q)				/* 640 */
static struct nfs4_slot_table *slot_tb_short_count(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 2048, NFS4_SLOT_NWS_MAX);
	u32 i;

	if (SLOT_TB_SHORT_INUSE <= SLOT_TB_SHORT_T + NFS4_SLOT_TB_WIN)
		kunit_skip(test, "the count's shortfall fits the window");
	nfs4_slot_kunit_fill(tbl, 0, SLOT_TB_SHORT_INUSE - 1);
	/* the fill's takes as every CPU stripe's unflushed drift: count + sum(drift) == inuse */
	atomic_set(&tbl->tb_count, 0);
	for (i = 0; i < tbl->nws; i++)
		atomic_set(&tbl->ws[i].tb_drift, i < NFS4_SLOT_WS_CPU0 ? 0 : SLOT_TB_SHORT_HELD);
	KUNIT_ASSERT_EQ(test, slot_tb_drift_sum(tbl), (int)SLOT_TB_SHORT_INUSE);
	WRITE_ONCE(tbl->tb_t, SLOT_TB_SHORT_T);
	KUNIT_ASSERT_EQ(test, nfs4_slot_bound(tbl), 2047U);
	return tbl;
}

static struct nfs4_slot *slot_tb_short_claim(struct nfs4_slot_table *tbl)
{
	struct nfs4_slot *s;

	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 0 + 1);			/* id 0: held, so the hint misses */
	s = nfs4_slot_claim(tbl, false);
	migrate_enable();
	return s;
}

/* The claim after the recount: FAST above the held ids, count and T exact. */
static void slot_tb_short_recounted(struct kunit *test, struct nfs4_slot_table *tbl,
				    struct nfs4_slot *s)
{
	KUNIT_ASSERT_NOT_NULL(test, s);				/* FAST: no sleep */
	KUNIT_EXPECT_GE(test, s->slot_nr, SLOT_TB_SHORT_INUSE);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ffz), 0);	/* no FULL retry */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count), (int)SLOT_TB_SHORT_INUSE);	/* recounted */
	KUNIT_EXPECT_EQ(test, slot_tb_drift_sum(tbl), 1);	/* the take's own +1 */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.flushes),
			(int)(NFS4_SLOT_NWS_MAX - NFS4_SLOT_WS_CPU0));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t),
			roundup(SLOT_TB_SHORT_INUSE + NFS4_SLOT_TB_K, NFS4_SLOT_TB_Q));	/* 1536 */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.t_stores), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.raises), 0);	/* T moved under the raise */
}

static void slot_tb_short_count_nws_max_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_short_count(test);

	slot_tb_pk_zero(tbl);
	slot_tb_short_recounted(test, tbl, slot_tb_short_claim(tbl));
	slot_test_put_table(tbl);
}

/*
 * The same short count with the recount gate (NFS4_SLOT_TB_RECOUNTED) entered
 * set at T = 640: an earlier miss recounted at this T, then the count went
 * stale again with no flush and so no store of T to re-arm the gate. The
 * first claim skips the recount, its raise stores nothing (T is at the clamp
 * of the stale count), its retry misses and it returns NULL for the sleep
 * path; that double miss re-arms the gate. The second claim recounts and
 * takes FAST as above. A gate re-armed only by a store of T stays set, and
 * every FAST claim returns NULL until a stripe flushes.
 */
static void slot_tb_recount_gate_stuck_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_short_count(test);

	set_bit(NFS4_SLOT_TB_RECOUNTED, &tbl->sweep_armed);
	slot_tb_pk_zero(tbl);
	KUNIT_EXPECT_NULL(test, slot_tb_short_claim(tbl));	/* no recount: the retry misses */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.flushes), 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->tb_t), SLOT_TB_SHORT_T);	/* no store */
	KUNIT_EXPECT_FALSE(test, test_bit(NFS4_SLOT_TB_RECOUNTED, &tbl->sweep_armed));
	slot_tb_pk_zero(tbl);
	slot_tb_short_recounted(test, tbl, slot_tb_short_claim(tbl));
	slot_test_put_table(tbl);
}

/*
 * A session reset keeps tb_count and the stripe drifts, so count +
 * sum(drift) == the set bits across it (zeroing the count alone biased T by the
 * kept drifts). 40 takes on the local stripe, 5 puts homed on another stripe
 * (drift -5), 35 local: every id is put, so count == -sum(drift), and the
 * other stripe's -5 is never flushed (at 20/12: sum -16, count 16). After the
 * reset the next FAST take hits, no FULL retry (no ffz).
 */

static void slot_tb_reset_drift_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, 2048);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	struct nfs4_slot *s[SLOT_TB_T7_N], *a;
	u32 i, me, other;
	int ffz0, sum;

	slot_pk_arm(test);
	KUNIT_ASSERT_EQ(test, nfs4_slot_pk_reg(), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, slot_pk_key_off, NULL), 0);
	WRITE_ONCE(slot_test_pk_live, true);
	slot_test_set_stripes(test, tbl, 4);
	migrate_disable();
	me = slot_g_local_stripe(tbl);
	other = (me + 1) % tbl->nws;
	for (i = 0; i < SLOT_TB_T7_N; i++)
		s[i] = slot_test_claim(test, tbl);
	for (i = 0; i < 5; i++)
		s[i]->home = other;
	for (i = 0; i < SLOT_TB_T7_N; i++)
		nfs4_slot_put(tbl, s[i]->slot_nr);
	migrate_enable();
	sum = slot_tb_drift_sum(tbl);
	KUNIT_EXPECT_LE(test, sum, -5);			/* the reset has drifts to keep */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count), -sum);
	KUNIT_ASSERT_EQ(test, nfs4_slot_tbl_drain(tbl, true), 0);
	KUNIT_ASSERT_EQ(test, nfs4_setup_session_slot_tables(ses), 0);
	nfs4_slot_tbl_end_drain(tbl);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count) + slot_tb_drift_sum(tbl),
			(int)bitmap_weight(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	migrate_disable();
	this_cpu_write(tbl->pc->hint1, 0);
	ffz0 = atomic_read(&tbl->pk.ffz);
	a = nfs4_slot_claim(tbl, false);
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, a);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ffz), ffz0);	/* FAST hit: no FULL retry */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count) + slot_tb_drift_sum(tbl), 1);
	nfs4_slot_put(tbl, a->slot_nr);
	slot_test_put_table(tbl);
}

/*
 * Asymmetric flush: a falling burst. 1024 / B * B takes (1020 at B 20) on one
 * stripe of an 8-stripe table flush every B (tb_count = takes, drift 0); the puts are homed
 * round-robin on all 8 stripes, so every stripe drifts down together. Each
 * put flushes at -BN, so after every put each drift is > -BN, count - inuse
 * (the negated drift sum) <= nws * (BN - 1) and reaches it (all stripes at
 * -(BN - 1) after 8 * (BN - 1) puts), and T + WIN -
 * inuse stays below the excess bound.
 */
#define SLOT_TB_FB_N	(1024U / NFS4_SLOT_TB_B * NFS4_SLOT_TB_B)
static void slot_tb_falling_burst_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 4096, 8);
	struct nfs4_slot **s = kunit_kcalloc(test, SLOT_TB_FB_N, sizeof(*s), GFP_KERNEL);
	const int cap = tbl->nws * (NFS4_SLOT_TB_BN - 1);
	u32 xb = nfs4_slot_excess_bound(tbl), i, j, held;
	int over, mx = 0;

	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_EQ(test, tbl->nws, 8U);
	migrate_disable();
	for (i = 0; i < SLOT_TB_FB_N; i++)
		s[i] = slot_test_claim(test, tbl);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count), (int)SLOT_TB_FB_N);
	KUNIT_EXPECT_EQ(test, slot_tb_drift_sum(tbl), 0);
	for (i = 0; i < SLOT_TB_FB_N; i++)
		s[i]->home = i % tbl->nws;
	for (i = 0; i < SLOT_TB_FB_N; i++) {
		nfs4_slot_put(tbl, s[i]->slot_nr);
		held = nfs4_slot_inuse_sum(tbl);
		KUNIT_ASSERT_EQ(test, held, SLOT_TB_FB_N - 1 - i);
		for (j = 0; j < tbl->nws; j++)
			KUNIT_ASSERT_GT(test, atomic_read(&tbl->ws[j].tb_drift),
					-NFS4_SLOT_TB_BN);
		over = atomic_read(&tbl->tb_count) - (int)held;
		KUNIT_ASSERT_EQ(test, over, -slot_tb_drift_sum(tbl));
		KUNIT_ASSERT_LE(test, over, cap);
		mx = max(mx, over);
		KUNIT_ASSERT_LT(test, READ_ONCE(tbl->tb_t) + NFS4_SLOT_TB_WIN - held, xb);
	}
	migrate_enable();
	KUNIT_EXPECT_EQ(test, mx, cap);				/* the bound is reached */
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/* 9: full table, one sleeper; a put hands it the freed id via the hint: no ffz, one word. */
static void slot_tb_handoff_waiters_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 4, 4);
	struct slot_test_task *st = slot_test_task(test, 1, false);
	u32 k, ffz0, w, w0;

	migrate_disable();
	for (k = 0; k < 4; k++)
		slot_test_claim(test, tbl);
	slot_test_park(test, tbl, st);
	ffz0 = atomic_read(&tbl->pk.ffz);
	w = slot_tb_words(tbl);
	w0 = atomic_read(&tbl->pk.w[0]);
	nfs4_slot_put(tbl, 2);
	migrate_enable();
	KUNIT_ASSERT_NOT_NULL(test, st->res.sr_slot);
	KUNIT_EXPECT_EQ(test, st->res.sr_slot->slot_nr, 2U);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.ffz), ffz0);
	KUNIT_EXPECT_EQ(test, slot_tb_words(tbl), w + 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->pk.w[0]), w0 + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	slot_ns_put_all(tbl, 4);
	slot_test_put_table(tbl);
}

/*
 * 10: lost wake (B9/B10, B-L1). A 64-slot table full to the bound (63), one
 * sleeper with no grow (lock-free park). A put of id 5 lands, by hook, at
 * three points of the park; or the park inside the put. Every interleaving
 * ends with the sleeper holding 5, not queued, waiters clear, 64 bits set:
 *   ADDED:     the put clears 5 before the publish and reads no waiter (idle);
 *              the park's P3 supply read sees 5 and hands it to itself.
 *   PUBLISHED: the put's B9 read sees the published bit and hands 5 (a turn
 *              on every pass in KUnit); P3 then reads no supply.
 *   SERVE:     the park runs between the put's B8 clear and its B9 read: P3
 *              sees 5 and hands it to itself; the put then reads no waiter.
 * Mutation: drop the park's P3 any_free -> ADDED leaves the task queued -> red.
 */
enum { SLOT_TB_LW_ADDED, SLOT_TB_LW_PUBLISHED, SLOT_TB_LW_SERVE, SLOT_TB_LW_N };
static int slot_tb_lw_mode = -1;
static struct slot_test_task *slot_tb_lw_task;
static bool slot_tb_lw_ret;

static void slot_tb_lw_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	int mode = READ_ONCE(slot_tb_lw_mode);

	if (!((mode == SLOT_TB_LW_ADDED && point == NFS4_SLOT_HOOK_PARK_ADDED) ||
	      (mode == SLOT_TB_LW_PUBLISHED && point == NFS4_SLOT_HOOK_PARK_PUBLISHED) ||
	      (mode == SLOT_TB_LW_SERVE && point == NFS4_SLOT_HOOK_SERVE_BEFORE_WAITERS)))
		return;
	WRITE_ONCE(slot_tb_lw_mode, -1);	/* once: the nested put or park runs unhooked */
	if (mode == SLOT_TB_LW_SERVE)
		slot_tb_lw_ret = nfs4_slot_sleep(tbl, &slot_tb_lw_task->task,
						 &slot_tb_lw_task->args, &(bool){ false });
	else
		slot_tb_lw_ret = nfs4_slot_put(tbl, 5);
}

static void slot_tb_lost_wake_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 64, 4);
	slot_test_put_on_exit(test, tbl, NULL);	/* unhooks and puts the table, even on an assert */
	int mode;

	KUNIT_ASSERT_EQ(test, nfs4_slot_bound(tbl), 63U);
	nfs4_slot_kunit_fill(tbl, 0, 63);
	for (mode = 0; mode < SLOT_TB_LW_N; mode++) {
		struct slot_test_task *st = slot_test_task(test, 1 + mode, false);
		bool ret;

		slot_tb_lw_task = st;
		slot_tb_lw_ret = false;
		WRITE_ONCE(slot_tb_lw_mode, mode);
		WRITE_ONCE(nfs4_slot_kunit_hook, slot_tb_lw_hook);
		if (mode == SLOT_TB_LW_SERVE)
			ret = nfs4_slot_put(tbl, 5);	/* the park runs inside */
		else
			ret = nfs4_slot_sleep(tbl, &st->task, &st->args, &(bool){ false });
		WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(slot_tb_lw_mode), -1, "mode %d: hook not hit", mode);
		KUNIT_EXPECT_TRUE_MSG(test, mode == SLOT_TB_LW_SERVE ? slot_tb_lw_ret : ret,
				      "mode %d: the park returned false", mode);
		/* the put: idle (true) unless it read the published bit and handed */
		KUNIT_EXPECT_EQ_MSG(test, mode == SLOT_TB_LW_SERVE ? ret : slot_tb_lw_ret,
				    mode != SLOT_TB_LW_PUBLISHED, "mode %d: put idle", mode);
		KUNIT_EXPECT_FALSE_MSG(test, RPC_IS_QUEUED(&st->task), "mode %d: wake lost", mode);
		KUNIT_ASSERT_NOT_NULL_MSG(test, st->res.sr_slot, "mode %d: no slot", mode);
		KUNIT_EXPECT_EQ(test, st->res.sr_slot->slot_nr, 5U);
		KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
		KUNIT_EXPECT_EQ(test, bitmap_weight(tbl->used_slots, NFS4_MAX_SLOT_TABLE), 64U);
	}
	slot_ns_put_all(tbl, 64);
}

/*
 * 12: per-CPU state {inuse, hint1, rnd} is independent across CPUs. One
 * kthread bound to each online CPU (any count: 2 or 32) seeds its rnd,
 * takes SLOT_TB_C_H ids FAST and puts the lowest. Afterwards, per CPU c:
 * inuse is H - 1 (only c's own takes and put), hint1 is the value c read
 * right after its put (= lowest + 1: T >= T0 = 512 >= the lowest), and rnd
 * is c's own seed advanced by k draws, H <= k <= 2H (one draw per take, two
 * on a line miss): draws on another CPU would break the chain. No id twice.
 */
#define SLOT_TB_C_H	4U
struct slot_tb_c {
	struct nfs4_slot_table *tbl;
	struct completion done;
	u32 ids[SLOT_TB_C_H];
	u32 seed, hint, put;
	bool ok;
};

static int slot_tb_c_thread(void *data)
{
	struct slot_tb_c *c = data;
	struct nfs4_slot *s;
	u32 k, lo = 0;

	c->ok = true;
	migrate_disable();
	this_cpu_write(c->tbl->pc->rnd, c->seed);
	this_cpu_write(c->tbl->pc->hint1, 0);
	for (k = 0; k < SLOT_TB_C_H; k++) {
		s = nfs4_slot_claim(c->tbl, false);
		if (!s) {
			c->ok = false;
			break;
		}
		c->ids[k] = s->slot_nr;
		if (s->slot_nr < c->ids[lo])
			lo = k;
	}
	if (c->ok) {
		c->put = c->ids[lo];
		nfs4_slot_put(c->tbl, c->put);
		c->hint = this_cpu_read(c->tbl->pc->hint1);
		c->ids[lo] = NFS4_NO_SLOT;
	}
	migrate_enable();
	complete(&c->done);
	return 0;
}

static void slot_tb_cpu32_independent_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 1024, 4);
	struct slot_tb_c *c = kunit_kcalloc(test, nr_cpu_ids, sizeof(*c), GFP_KERNEL);
	unsigned long *seen = kunit_kcalloc(test, BITS_TO_LONGS(1024), sizeof(long), GFP_KERNEL);
	u32 held = 0, k, x;
	int cpu, n = 0;

	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_NOT_NULL(test, seen);
	for_each_online_cpu(cpu) {
		struct task_struct *t;

		c[cpu].tbl = tbl;
		c[cpu].seed = 0x9e3779b9U + 0x1000193U * (cpu + 1);	/* distinct, never 0 */
		init_completion(&c[cpu].done);
		t = kthread_create(slot_tb_c_thread, &c[cpu], "slot-tb-c/%d", cpu);
		KUNIT_ASSERT_FALSE(test, IS_ERR(t));
		kthread_bind(t, cpu);
		wake_up_process(t);
		n++;
	}
	for_each_online_cpu(cpu)
		KUNIT_ASSERT_GT(test, wait_for_completion_timeout(&c[cpu].done, SLOT_TEST_WAIT), 0UL);
	for_each_online_cpu(cpu) {
		struct nfs4_slot_pcpu *pc = per_cpu_ptr(tbl->pc, cpu);

		KUNIT_ASSERT_TRUE_MSG(test, c[cpu].ok, "cpu %d: a FAST take missed", cpu);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(pc->inuse), (int)SLOT_TB_C_H - 1, "cpu %d", cpu);
		KUNIT_EXPECT_LE(test, c[cpu].put, SLOT_TB_T0);
		KUNIT_EXPECT_EQ_MSG(test, c[cpu].hint, c[cpu].put + 1, "cpu %d", cpu);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(pc->hint1), c[cpu].hint, "cpu %d", cpu);
		x = c[cpu].seed;
		for (k = 1; k <= 2 * SLOT_TB_C_H; k++) {
			x = slot_tb_draw(x);
			if (k >= SLOT_TB_C_H && x == READ_ONCE(pc->rnd))
				break;
		}
		KUNIT_EXPECT_LE_MSG(test, k, 2 * SLOT_TB_C_H, "cpu %d: rnd not its own chain", cpu);
		for (k = 0; k < SLOT_TB_C_H; k++) {
			if (c[cpu].ids[k] == NFS4_NO_SLOT)
				continue;
			KUNIT_EXPECT_FALSE(test, __test_and_set_bit(c[cpu].ids[k], seen));
			KUNIT_EXPECT_TRUE(test, test_bit(c[cpu].ids[k], tbl->used_slots));
			held++;
		}
	}
	KUNIT_EXPECT_EQ(test, held, n * (SLOT_TB_C_H - 1));
	KUNIT_EXPECT_EQ(test, bitmap_weight(tbl->used_slots, NFS4_MAX_SLOT_TABLE), held);
	KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tbl), held);
	slot_ns_put_all(tbl, 1024);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/*
 * slot_stress: SLOT_TB_S_THREADS unpinned kthreads, random get/put on a
 * 4096-slot, 8-stripe table (FAST, then FULL on a miss), each holding up
 * to 64. After: no id held twice, every held id set, used_slots popcount =
 * the held count = the inuse sum, pk.max_excess <= nfs4_slot_excess_bound
 * (K + 3Q + WIN + nws * (BN - 1) + nr_cpu_ids * BN: 1224 at 2 CPUs < bound
 * 4095, so it binds), and count + sum(drift) == the held count. No take
 * misses here (4 x 64 held of 4096), so no recount runs: slot_tb_stress_recount_test.
 */
#define SLOT_TB_S_THREADS	4U
#define SLOT_TB_S_OPS		20000U
#define SLOT_TB_S_HOLD		64U
#define SLOT_TB_R_HOLD		254U	/* 4 x 254 = 1016 of 1024 */
struct slot_tb_s {
	struct nfs4_slot_table *tbl;
	struct completion done;
	u32 ids[SLOT_TB_R_HOLD];
	u32 hold, held, misses;
	bool fill;	/* take 7 of 8 below hold, not 1 of 2: the table stays near full */
};

static int slot_tb_s_thread(void *data)
{
	struct slot_tb_s *t = data;
	struct nfs4_slot *s;
	u32 k;

	for (k = 0; k < SLOT_TB_S_OPS; k++) {
		if (t->held < 8 ||
		    (t->held < t->hold && (get_random_u32() & (t->fill ? 7 : 1)))) {
			s = nfs4_slot_claim(t->tbl, false);
			if (!s)
				s = nfs4_slot_claim(t->tbl, true);
			if (!s) {
				t->misses++;
				continue;
			}
			t->ids[t->held++] = s->slot_nr;
		} else {
			u32 j = get_random_u32_below(t->held);

			nfs4_slot_put(t->tbl, t->ids[j]);
			t->ids[j] = t->ids[--t->held];
		}
		if (!(k & 255))
			cond_resched();
	}
	complete(&t->done);
	return 0;
}

/*
 * Runs SLOT_TB_S_THREADS workers holding up to @hold each, near it if @fill
 * (then a take may miss); checks ownership and conservation.
 */
static void slot_tb_stress_run(struct kunit *test, struct nfs4_slot_table *tbl, u32 hold,
			       bool fill)
{
	struct slot_tb_s *t = kunit_kcalloc(test, SLOT_TB_S_THREADS, sizeof(*t), GFP_KERNEL);
	unsigned long *seen = kunit_kcalloc(test, BITS_TO_LONGS(NFS4_MAX_SLOT_TABLE), sizeof(long),
					    GFP_KERNEL);
	u32 held = 0, i, k;

	KUNIT_ASSERT_NOT_NULL(test, t);
	KUNIT_ASSERT_NOT_NULL(test, seen);
	for (i = 0; i < SLOT_TB_S_THREADS; i++) {
		t[i].tbl = tbl;
		t[i].hold = hold;
		t[i].fill = fill;
		init_completion(&t[i].done);
		KUNIT_ASSERT_FALSE(test, IS_ERR(kthread_run(slot_tb_s_thread, &t[i], "slot-tb-s")));
	}
	for (i = 0; i < SLOT_TB_S_THREADS; i++)
		KUNIT_ASSERT_GT(test, wait_for_completion_timeout(&t[i].done, SLOT_TEST_WAIT), 0UL);
	for (i = 0; i < SLOT_TB_S_THREADS; i++) {
		if (!fill)
			KUNIT_EXPECT_EQ(test, t[i].misses, 0U);
		for (k = 0; k < t[i].held; k++) {
			KUNIT_EXPECT_FALSE_MSG(test, __test_and_set_bit(t[i].ids[k], seen),
					       "id %u held twice", t[i].ids[k]);
			KUNIT_EXPECT_TRUE(test, test_bit(t[i].ids[k], tbl->used_slots));
		}
		held += t[i].held;
	}
	KUNIT_EXPECT_EQ(test, bitmap_weight(tbl->used_slots, NFS4_MAX_SLOT_TABLE), held);
	KUNIT_EXPECT_EQ(test, nfs4_slot_inuse_sum(tbl), held);
	/* conservation: no flush or recount lost or applied twice under concurrency */
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count) + slot_tb_drift_sum(tbl), (int)held);
	for (i = 0; i < SLOT_TB_S_THREADS; i++)
		for (k = 0; k < t[i].held; k++)
			nfs4_slot_put(tbl, t[i].ids[k]);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	KUNIT_EXPECT_EQ(test, atomic_read(&tbl->tb_count) + slot_tb_drift_sum(tbl), 0);
}

static void slot_tb_stress_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, SLOT_TB_X_SLOTS, 8);
	u32 xb = nfs4_slot_excess_bound(tbl);

	KUNIT_ASSERT_EQ(test, xb, NFS4_SLOT_TB_K + 3 * NFS4_SLOT_TB_Q + NFS4_SLOT_TB_WIN +
			tbl->nws * (NFS4_SLOT_TB_BN - 1) + nr_cpu_ids * NFS4_SLOT_TB_BN);
	KUNIT_ASSERT_LT(test, xb, nfs4_slot_bound(tbl));	/* non-vacuous */
	slot_tb_stress_run(test, tbl, SLOT_TB_S_HOLD, false);	/* 4 x 64 held never fills 4096 */
	KUNIT_EXPECT_LE(test, atomic_read(&tbl->pk.max_excess), (int)xb);
	slot_test_put_table(tbl);
}

/*
 * The recount under concurrency: the same workers at NFS4_SLOT_NWS_MAX
 * stripes on a 1024-slot table, holding near 1016 of it, and a pinner that
 * keeps T stale low: it stores T0 (512) and re-arms the gate whenever T is
 * above it, as a count lagging by unflushed takes leaves T. Probe range and
 * window then fill below the bound, FAST takes miss, and their raises
 * recount (counted by the TB_RECOUNT hook) while the other workers take and
 * put on the same stripes. Ownership and conservation as in the stress.
 */
static atomic_t slot_tb_recounts;
static void slot_tb_recount_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point == NFS4_SLOT_HOOK_TB_RECOUNT)
		atomic_inc(&slot_tb_recounts);
}

static void slot_tb_hook_off(void *unused)
{
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);
}

static void slot_tb_pin_stop(void *pin)	/* also on an aborting assert: no pinner outlives the case */
{
	kthread_stop(pin);
	put_task_struct(pin);
}

static int slot_tb_pin_thread(void *data)
{
	struct nfs4_slot_table *tbl = data;

	while (!kthread_should_stop()) {
		if (READ_ONCE(tbl->tb_t) > SLOT_TB_T0) {
			WRITE_ONCE(tbl->tb_t, SLOT_TB_T0);
			clear_bit(NFS4_SLOT_TB_RECOUNTED, &tbl->sweep_armed);
		}
		cond_resched();
	}
	return 0;
}

static void slot_tb_stress_recount_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 1024, NFS4_SLOT_NWS_MAX);
	struct task_struct *pin;

	atomic_set(&slot_tb_recounts, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, slot_tb_hook_off, NULL), 0);
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_tb_recount_hook);
	pin = kthread_run(slot_tb_pin_thread, tbl, "slot-tb-pin");
	KUNIT_ASSERT_FALSE(test, IS_ERR(pin));
	get_task_struct(pin);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, slot_tb_pin_stop, pin), 0);
	slot_tb_stress_run(test, tbl, SLOT_TB_R_HOLD, true);
	kunit_release_action(test, slot_tb_pin_stop, pin);
	slot_tb_hook_off(NULL);
	KUNIT_EXPECT_GT(test, atomic_read(&slot_tb_recounts), 0);
	KUNIT_EXPECT_GT(test, atomic_read(&tbl->pk.flushes), 0);
	slot_test_put_table(tbl);
}

/* 11: nws = NFS4_SLOT_NWS_MAX: take, sleep, put (hand), drain, end drain; lockdep stays on. */
static void slot_tb_lockdep_nws_max_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 2, NFS4_SLOT_NWS_MAX);
	struct slot_test_task *st = slot_test_task(test, 1, false);
	u32 r;

	for (r = 0; r < SLOT_TEST_LOCKDEP_ITERS; r++) {
		slot_test_claim(test, tbl);
		slot_test_claim(test, tbl);
		slot_test_park(test, tbl, st);
		nfs4_slot_put(tbl, 1);
		KUNIT_ASSERT_NOT_NULL(test, st->res.sr_slot);
		st->res.sr_slot = NULL;
		nfs4_slot_put(tbl, 1);
		nfs4_slot_put(tbl, 0);
		KUNIT_ASSERT_EQ(test, nfs4_slot_tbl_drain(tbl, true), 0);
		nfs4_slot_tbl_end_drain(tbl);
	}
	KUNIT_EXPECT_TRUE(test, debug_locks);
	slot_test_put_table(tbl);
}

/*
 * The drift flush rate under batched submits (L23: 0.029 flushes per put at
 * 16/8, 64 stripes). Closed loop through the counter rule alone, on L23's
 * staircase: qd 112, 56, 11, 1 x 32 ids in flight. Each round one CPU stripe
 * takes k ids right after k completions from random stripes put theirs (the
 * rig's submit burst after a reply batch); between steps the load falls by
 * puts alone, which leaves each stripe a put residue in (-BN, 0]. Takers are
 * @ntake stripes (all CPU stripes, or 8: few submitters, L23's qd 11 step).
 * Last the load rises back from qd 1 to qd 112 by bursts of takes alone and
 * holds there: each taker stripe keeps up to B - 1 unflushed takes, so the
 * count falls short of in-use until the stripes flush. Asserts, per step,
 * the flushes per put (ppm); over the run the count's excess over in-use
 * within C - (K + Q + WIN) = 688 (judge C 1584 less the window's own reach),
 * its shortfall above K (T at or below in-use) in under 0.1% of rounds, and
 * after the rise above K for fewer than ntake * B / k rounds (the takes that
 * cross B once on every taker stripe).
 */
#define SLOT_TB_RATE_STEPS	4
#define SLOT_TB_RATE_PUTS	150000U	/* per step */
#define SLOT_TB_RATE_EXCESS	(1584 - (int)(NFS4_SLOT_TB_K + NFS4_SLOT_TB_Q + NFS4_SLOT_TB_WIN))
static const u32 slot_tb_rate_d[SLOT_TB_RATE_STEPS] = { 3585, 1793, 353, 33 };

static void slot_tb_rate_cnt(struct nfs4_slot_table *tbl, u32 n, int *ex, int *sh)
{
	int err = atomic_read(&tbl->tb_count) - (int)n;

	*ex = max(*ex, err);
	*sh = max(*sh, -err);
}

static void slot_tb_rate_run(struct kunit *test, u32 k, u32 ntake, u32 max_ppm)
{
	struct nfs4_slot_table *tbl = slot_tb_table(test, 4096, NFS4_SLOT_NWS_MAX);
	u8 *home = kunit_kmalloc(test, slot_tb_rate_d[0], GFP_KERNEL);
	u32 n = 0, i, s, st, x = SLOT_TB_SEED, puts, rounds = 0, low = 0, ppm, f0;
	u32 rlow = 0;
	int ex = 0, sh = 0, err;

	KUNIT_ASSERT_NOT_NULL(test, home);
	KUNIT_ASSERT_LE(test, ntake, tbl->nws - NFS4_SLOT_WS_CPU0);
	while (n < slot_tb_rate_d[0]) {		/* the ramp: bursts of takes */
		x = slot_tb_draw(x);
		s = NFS4_SLOT_WS_CPU0 + x % ntake;
		for (i = 0; i < k && n < slot_tb_rate_d[0]; i++) {
			home[n++] = s;
			nfs4_slot_kunit_tb_cnt(tbl, s, 1);
		}
	}
	for (st = 0; st <= SLOT_TB_RATE_STEPS; st++) {
		u32 d = slot_tb_rate_d[st % SLOT_TB_RATE_STEPS];

		f0 = atomic_read(&tbl->pk.flushes);
		puts = 0;
		while (n < d) {			/* the rise: bursts of takes alone */
			x = slot_tb_draw(x);
			s = NFS4_SLOT_WS_CPU0 + x % ntake;
			for (i = 0; i < k && n < d; i++) {
				home[n++] = s;
				nfs4_slot_kunit_tb_cnt(tbl, s, 1);
			}
			slot_tb_rate_cnt(tbl, n, &ex, &sh);
		}
		while (n > d) {	/* the fall: puts alone */
			x = slot_tb_draw(x);
			i = x % n;
			nfs4_slot_kunit_tb_cnt(tbl, home[i], -1);
			home[i] = home[--n];
			puts++;
			slot_tb_rate_cnt(tbl, n, &ex, &sh);
		}
		while (puts < SLOT_TB_RATE_PUTS) {
			u32 kk = min(k, n);

			for (i = 0; i < kk; i++) {	/* kk puts, swap-removed */
				x = slot_tb_draw(x);
				s = x % n;
				nfs4_slot_kunit_tb_cnt(tbl, home[s], -1);
				home[s] = home[--n];
			}
			x = slot_tb_draw(x);
			s = NFS4_SLOT_WS_CPU0 + x % ntake;
			for (i = 0; i < kk; i++) {
				home[n++] = s;
				nfs4_slot_kunit_tb_cnt(tbl, s, 1);
			}
			puts += kk;
			rounds++;
			err = atomic_read(&tbl->tb_count) - (int)n;
			low += -err > (int)NFS4_SLOT_TB_K;
			rlow += st == SLOT_TB_RATE_STEPS && -err > (int)NFS4_SLOT_TB_K;
			slot_tb_rate_cnt(tbl, n, &ex, &sh);
		}
		ppm = div_u64((u64)(atomic_read(&tbl->pk.flushes) - f0) * 1000000, puts);
		kunit_info(test, "rate: B %d BN %d k %u takers %u step %u inflight %u puts %u flushes %u ppm",
			   NFS4_SLOT_TB_B, NFS4_SLOT_TB_BN, k, ntake, st, n, puts, ppm);
		KUNIT_EXPECT_LE(test, ppm, max_ppm);
	}
	kunit_info(test, "rate: B %d BN %d k %u takers %u excess %d (+%u = %d vs C 1584) shortfall %d, > K in %u of %u rounds (%u after the rise), t_stores %d",
		   NFS4_SLOT_TB_B, NFS4_SLOT_TB_BN, k, ntake, ex, NFS4_SLOT_TB_K + NFS4_SLOT_TB_Q + NFS4_SLOT_TB_WIN,
		   ex + (int)(NFS4_SLOT_TB_K + NFS4_SLOT_TB_Q + NFS4_SLOT_TB_WIN), sh, low, rounds, rlow,
		   atomic_read(&tbl->pk.t_stores));
	KUNIT_EXPECT_LE(test, ex, (int)(tbl->nws * (NFS4_SLOT_TB_BN - 1)));
	KUNIT_EXPECT_LE(test, ex, SLOT_TB_RATE_EXCESS);
	KUNIT_EXPECT_LE(test, sh, (int)(tbl->nws * (NFS4_SLOT_TB_B - 1)));
	KUNIT_EXPECT_LT(test, low * 1000, rounds);
	KUNIT_EXPECT_LT(test, rlow, ntake * NFS4_SLOT_TB_B / k);
	slot_test_put_table(tbl);
}

/* Bursts of 4 (the model's match to L23's 0.029 at 16/8): every step within 0.018 per put */
static void slot_tb_flush_rate4_test(struct kunit *test)
{
	slot_tb_rate_run(test, 4, NFS4_SLOT_NWS_MAX - NFS4_SLOT_WS_CPU0, 18000);
}

/* Bursts of 4 from 8 submitters (L23's worst step, qd 11, 0.037 at 16/8): every step within the judge's 0.025 */
static void slot_tb_flush_rate4_few_test(struct kunit *test)
{
	slot_tb_rate_run(test, 4, 8, 25000);
}

/* Bursts of 8 (twice the rig's): every step within 0.032, 0.6x of 16/8's 0.054 */
static void slot_tb_flush_rate8_test(struct kunit *test)
{
	slot_tb_rate_run(test, 8, NFS4_SLOT_NWS_MAX - NFS4_SLOT_WS_CPU0, 32000);
}

static struct kunit_case nfs4_slot_table_test_cases[] = {
	KUNIT_CASE(slot_noop_reply_test),
	KUNIT_CASE(slot_target_clause_test),
	KUNIT_CASE(slot_d_clause_test),
	KUNIT_CASE(slot_outlier_then_repeats_test),
	KUNIT_CASE(slot_server_clause_test),
	KUNIT_CASE(slot_c1_cap_65536_test),
	KUNIT_CASE(slot_c1b_grant_above_ceiling_test),
	KUNIT_CASE(slot_c2_renew_monotonic_test),
	KUNIT_CASE(slot_c2_renew_no_cl_lock_test),
	KUNIT_CASE(slot_max_clause_test),
	KUNIT_CASE(slot_low_outlier_repairs_max_test),
	KUNIT_CASE(slot_grow_under_use_test),
	KUNIT_CASE(slot_shrink_under_use_test),
	KUNIT_CASE(slot_k01_lowest_free_test),
	KUNIT_CASE(slot_k03_highest_slotid_bounds_test),
	KUNIT_CASE(slot_k04c_no_bit_after_reset_test),
	KUNIT_CASE(slot_ask_caps_grant_test),
	KUNIT_CASE(slot_ask_target_cap_test),
	KUNIT_CASE(slot_ask_default_test),
	KUNIT_CASE(slot_k05_sleeping_drain_test),
	KUNIT_CASE(slot_k06_no_handoff_above_limit_test),
	KUNIT_CASE(slot_k07_retire_test),
	KUNIT_CASE(slot_k08_recall_notify_test),
	KUNIT_CASE(slot_k09_privileged_during_drain_test),
	KUNIT_CASE(slot_k10_lost_wake_test),
	KUNIT_CASE(slot_k11_wake_carries_slot_test),
	KUNIT_CASE(slot_k12_refused_offer_test),
	KUNIT_CASE(slot_k21_stripe_queue_lock_test),
	KUNIT_CASE(slot_rxb_offer_many_test),
	KUNIT_CASE(slot_rxb_own_bound_test),
	KUNIT_CASE(slot_rxb_own_skip_test),
	KUNIT_CASE(slot_rxb_batch_gate_test),
	KUNIT_CASE(slot_rxb_release_batch_test),
	KUNIT_CASE(slot_rxb_flush_serves_waiter_test),
	KUNIT_CASE(slot_rxb_flush_draining_test),
	KUNIT_CASE(slot_rxb_leave_pass_test),
	KUNIT_CASE_SLOW(slot_k17_lockdep_max_stripes_test),
	KUNIT_CASE(slot_k19_bc_claim_named_test),
	KUNIT_CASE(slot_k21_signalled_drain_needs_held_slot_test),
	KUNIT_CASE_SLOW(slot_k02_concurrent_lowest_free_test),
	KUNIT_CASE_SLOW(slot_k02w_wide_lowest_free_test),
	KUNIT_CASE(slot_g1_gate_stale_bit_test),
	KUNIT_CASE(slot_g2_gate_queues_behind_waiter_test),
	KUNIT_CASE(slot_b3a_park_behind_waiter_test),
	KUNIT_CASE(slot_b3a_first_member_leaves_test),
	KUNIT_CASE(slot_b3a_priv_rescans_test),
	KUNIT_CASE(slot_b3a_drain_stale_join_test),
	KUNIT_CASE(slot_b3a_raise_while_parked_test),
	KUNIT_CASE(slot_b3a_join_in_put_window_test),
	KUNIT_CASE(slot_tl10_kl1_put_before_publish_test),
	KUNIT_CASE(slot_tl10_ks_second_parker_checks_first_test),
	KUNIT_CASE(slot_tl11_sa_claim_raises_test),
	KUNIT_CASE(slot_tl11_sa_rescan_lowers_test),
	KUNIT_CASE(slot_tl11_sa_claim_between_scans_test),
#if IS_ENABLED(CONFIG_SUNRPC_SCHED_KUNIT_TEST)
	KUNIT_CASE(slot_kc1_cancel_park_test),
#endif
	KUNIT_CASE(slot_kl9_put_during_park_test),
	KUNIT_CASE(slot_kf1_fifo_test),
	KUNIT_CASE(slot_kl2_park_before_waiters_test),
	KUNIT_CASE(slot_kl5_drain_parked_test),
	KUNIT_CASE(slot_kws_wake_sleep_stress_test),
#if IS_BUILTIN(CONFIG_SUNRPC)
	KUNIT_CASE(slot_kr2_parked_task_no_qlock_test),
#endif
	KUNIT_CASE(slot_g3_publish_race_test),
	KUNIT_CASE(slot_g4_limit_lowered_test),
	KUNIT_CASE(slot_g5_drain_gated_test),
	KUNIT_CASE(slot_g6_stripe_pick_test),
	KUNIT_CASE(slot_g7_scan_collision_test),
	KUNIT_CASE(slot_g8_publish_after_false_offer_test),
	KUNIT_CASE(slot_g9_rotation_fair_max_stripes_test),
	KUNIT_CASE_SLOW(slot_k13_raise_crossing_test),
	KUNIT_CASE_SLOW(slot_k13_serve_bit_crossing_test),
	KUNIT_CASE(slot_k14_draining_refuses_test),
	KUNIT_CASE_SLOW(slot_k14_drain_start_crossing_test),
	KUNIT_CASE_SLOW(slot_k15_interrupted_drain_test),
	KUNIT_CASE(slot_k15b_end_drain_in_hold_test),
	KUNIT_CASE(slot_k20_claim_recheck_test),
	KUNIT_CASE(slot_k22_lower_raise_one_claim_test),
	KUNIT_CASE_SLOW(slot_k16_lower_vs_claim_test),
	KUNIT_CASE_SLOW(slot_k16_lower_parked_test),
	KUNIT_CASE(slot_top_shrink_rule_test),
	KUNIT_CASE(slot_top_lowest_tend_test),
	KUNIT_CASE(slot_pk_off_test),
	KUNIT_CASE(slot_pk_on_test),
	KUNIT_CASE(slot_top_shrink_to_floor_test),
	KUNIT_CASE(slot_top_grow_under_queue_test),
	KUNIT_CASE(slot_top_grow_site1_test),
	KUNIT_CASE(slot_top_grow_races_test),
	KUNIT_CASE(slot_top_grow_lower_retry_test),
	KUNIT_CASE(slot_top_grow_lost_test),
	KUNIT_CASE(slot_top_one_grow_per_get_test),
	KUNIT_CASE(slot_top_parked_waiter_test),
	KUNIT_CASE(slot_top_no_shrink_test),
	KUNIT_CASE(slot_top_offer_many_test),
	KUNIT_CASE(slot_top_closed_loop_2k_test),
	KUNIT_CASE(slot_top_closed_loop_36k_test),
	KUNIT_CASE(slot_top_swing_test),
	KUNIT_CASE(slot_top_swing_wide_test),
	KUNIT_CASE(slot_top_squeeze_test),
	KUNIT_CASE(slot_top_shrink_hold_test),
	KUNIT_CASE(slot_top_no_hunt_test),
	KUNIT_CASE(slot_top_grow_stripe_n_test),
	KUNIT_CASE(slot_top_grow_own_stripe_only_test),
	KUNIT_CASE(slot_top_grow_permille_test),
	KUNIT_CASE(slot_top_grow_n_priv_test),
	KUNIT_CASE(slot_top_standing_queue_test),
	KUNIT_CASE(slot_top_band_test),
	KUNIT_CASE(slot_ns_ka_standing_load_test),
	KUNIT_CASE(slot_ns_kb_cap_below_demand_test),
	KUNIT_CASE(slot_ns_kc_cold_start_test),
	KUNIT_CASE(slot_ns_ke_no_gate_test),
	KUNIT_CASE(slot_ns_kf_stall_bound_test),
	KUNIT_CASE(slot_ns_kg_shrink_test),
	KUNIT_CASE(slot_ns_kt1_two_offerers_test),
	KUNIT_CASE(slot_ns_kt3_foreign_holder_test),
	KUNIT_CASE(slot_ns_kt4_reset_under_put_test),
	KUNIT_CASE(slot_ns_kt5_dry_hand_returns_test),
	KUNIT_CASE(slot_ns_kt6_drain_between_pull_assign_test),
	KUNIT_CASE(slot_ns_kt2_cursor_per_cpu_test),
	KUNIT_CASE(slot_ns_kc_concurrent_test),
	KUNIT_CASE(slot_ns_ki_drain_reset_listed_test),
	KUNIT_CASE(slot_ns_kj_by_id_never_listed_test),
	KUNIT_CASE(slot_ns_kk_refusals_test),
	KUNIT_CASE(slot_ns_kn_skewed_cold_start_test),
	KUNIT_CASE(slot_k24_lower_vs_set_test),
	KUNIT_CASE(slot_k18_signal_deferred_wake_test),
	KUNIT_CASE(slot_k04a_drain_waits_for_reader_test),
	KUNIT_CASE(slot_gt1_non_turn_pushes_test),
	KUNIT_CASE(slot_gt2_turn_hands_test),
	KUNIT_CASE(slot_gt3_sweep_strand_test),
	KUNIT_CASE(slot_gt4_priv_not_gated_test),
	KUNIT_CASE(slot_gt5_drain_destroy_armed_test),
	KUNIT_CASE(slot_gt6_starvation_bound_test),
	KUNIT_CASE(slot_gt7_sa_after_lower_test),
	KUNIT_CASE(slot_gt8_turn_hands_one_test),
	KUNIT_CASE(slot_gt8b_turn_cap_across_stripes_test),
	KUNIT_CASE(slot_tb_hint_hit_test),
	KUNIT_CASE(slot_tb_random_word_test),
	KUNIT_CASE(slot_tb_line_probe_test),
	KUNIT_CASE(slot_tb_two_line_test),
	KUNIT_CASE(slot_tb_window_test),
	KUNIT_CASE(slot_tb_ffz_only_asleep_test),
	KUNIT_CASE(slot_tb_t_tracks_test),
	KUNIT_CASE(slot_tb_raise_once_test),
	KUNIT_CASE(slot_tb_miss_raise_test),
	KUNIT_CASE(slot_tb_flush_band_test),
	KUNIT_CASE(slot_tb_bound_edge_test),
	KUNIT_CASE(slot_tb_excess_bound_test),
	KUNIT_CASE(slot_tb_short_count_nws_max_test),
	KUNIT_CASE(slot_tb_recount_gate_stuck_test),
	KUNIT_CASE(slot_tb_reset_drift_test),
	KUNIT_CASE(slot_tb_falling_burst_test),
	KUNIT_CASE(slot_tb_handoff_waiters_test),
	KUNIT_CASE(slot_tb_lost_wake_test),
	KUNIT_CASE(slot_tb_cpu32_independent_test),
	KUNIT_CASE(slot_tb_stress_test),
	KUNIT_CASE(slot_tb_stress_recount_test),
	KUNIT_CASE(slot_tb_flush_rate4_test),
	KUNIT_CASE(slot_tb_flush_rate4_few_test),
	KUNIT_CASE(slot_tb_flush_rate8_test),
	KUNIT_CASE_SLOW(slot_tb_lockdep_nws_max_test),
	KUNIT_CASE(slot_k04b_claim_in_own_section_test),	/* keep last: it checks debug_locks at the suite end */
	{}
};

/* The pre-gate cases expect every release to hand: a turn on every pass, no sweep. */
static int slot_table_suite_init(struct kunit *test)
{
	WRITE_ONCE(nfs4_slot_kunit_every_turn, true);
	return 0;
}

static void slot_table_suite_exit(struct kunit *test)
{
	WRITE_ONCE(nfs4_slot_kunit_every_turn, false);
}

static struct kunit_suite nfs4_slot_table_test_suite = {
	.name = "nfs4-slot-table",
	.init = slot_table_suite_init,
	.exit = slot_table_suite_exit,
	.test_cases = nfs4_slot_table_test_cases,
};

static struct kunit_case nfs4_slot_table_stress_cases[] = {
	KUNIT_CASE_PARAM_ATTR(slot_stress_test, slot_stress_gen_params,	/* one case per part */
			      { .speed = KUNIT_SPEED_VERY_SLOW }),
	{}
};

static struct kunit_suite nfs4_slot_table_stress_suite = {
	.name = "nfs4-slot-table-stress",
	.test_cases = nfs4_slot_table_stress_cases,
};

kunit_test_suites(&localio_cpu_test_suite, &localio_stable_test_suite,
		  &localio_copy_test_suite,
		  &nfs_grow_test_suite, &nfs4_slot_table_test_suite,
		  &nfs4_slot_table_stress_suite);
#else
kunit_test_suites(&localio_cpu_test_suite, &localio_stable_test_suite,
		  &localio_copy_test_suite,
		  &nfs_grow_test_suite);
#endif

MODULE_DESCRIPTION("KUnit tests for the LOCALIO completion CPU choice, copy accounting, client transport growth and the NFSv4.1 slot table");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
