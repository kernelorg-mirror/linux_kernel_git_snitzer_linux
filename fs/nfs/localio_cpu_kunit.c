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
 * page, so every mid-page joint must fall on a 512-byte file offset.
 */
static void localio_frag_direct_test(struct kunit *test)
{
	static const struct localio_frag frags[] = {
		{ 0, 0, HALF_PAGE }, { 1, 0, HALF_PAGE },
		{ 2, 512, PAGE_SIZE - 512 }, { 3, 0, PAGE_SIZE / 4 },
	};
	struct localio_copy_case c = {
		LOCALIO_FRAG_CASE, .pos = 2 * PAGE_SIZE,
	};
	struct bio_vec bvec[4];
	size_t len = SIZE_MAX;

	KUNIT_EXPECT_EQ(test, localio_frags_bvec(test, frags, 4, 0, &len, bvec),
			4);
	KUNIT_EXPECT_EQ(test, len, 2 * PAGE_SIZE + PAGE_SIZE / 4 - 512);
	localio_frags_expect(test, &c, frags, 4, NFS_LOCAL_COPY_NONE, 0, 1);

	/* A device that takes gaps anywhere admits them too. */
	c.seg_boundary = NFS_DIO_SEG_BOUNDARY_NONE;
	localio_frags_expect(test, &c, frags, 4, NFS_LOCAL_COPY_NONE, 0, 1);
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
	struct nfs4_slot *slot = nfs4_slot_claim(tbl);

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
		KUNIT_ASSERT_NULL(test, nfs4_slot_claim(tbl));

		/* Freed slots come back lowest first, whatever the free order. */
		hi = n / 2;
		lo = n / 4;
		nfs4_slot_put(tbl, hi);
		nfs4_slot_put(tbl, lo);
		KUNIT_EXPECT_EQ(test, slot_test_claim(test, tbl)->slot_nr, lo);
		KUNIT_EXPECT_EQ(test, slot_test_claim(test, tbl)->slot_nr, hi);
		KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl));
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
	for (i = 0; i < 4; i++)
		KUNIT_EXPECT_EQ(test, slot_test_claim(test, tbl)->slot_nr, i);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl));
	slot_test_set_limit(tbl, 11);
	for (i = 4; i < 12; i++)
		KUNIT_EXPECT_EQ(test, slot_test_claim(test, tbl)->slot_nr, i);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl));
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
	for (i = 0; i < SLOT_TEST_SMALL; i++)
		KUNIT_EXPECT_EQ(test, slot_test_claim(test, tbl)->slot_nr, i);
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl));
	KUNIT_EXPECT_EQ(test, find_next_bit(tbl->used_slots, NFS4_MAX_SLOT_TABLE,
					    SLOT_TEST_SMALL),
			(unsigned long)NFS4_MAX_SLOT_TABLE);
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
		for (i = 0; i < SLOT_TEST_SMALL; i++) {
			st[i] = slot_test_task(test, 1, false);
			st[i]->res.sr_slot = slot_test_claim(test, tbl);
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
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl));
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
	KUNIT_EXPECT_NOT_NULL(test, nfs4_slot_claim(tbl));
	slot_test_put_table(tbl);
}

/* K10: lost-wake halves, as the two orders a put and a sleeper can meet in. */
static void slot_k10_lost_wake_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct slot_test_task *b = slot_test_task(test, 1, false);

	/* The sleeper found the table full; the put runs before it publishes: it must retry. */
	slot_test_claim(test, tbl);
	KUNIT_ASSERT_NULL(test, nfs4_slot_claim(tbl));
	nfs4_slot_put(tbl, 0);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_sleep(tbl, &a->task, &a->args, &(bool){ true }));
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&a->task));
	KUNIT_EXPECT_EQ(test, tbl->waiters, 0UL);
	KUNIT_ASSERT_NOT_NULL(test, nfs4_slot_claim(tbl));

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
	else if (point == NFS4_SLOT_HOOK_ASSIGN)
		q = READ_ONCE(task->tk_waitqueue);
	else
		return;
	if (spin_is_locked(&q->lock))
		atomic_inc(&slot_test_qlock_held);
}

/*
 * K21: the stripe lock is the stripe queue's own lock. A park publishes and
 * queues, and a put hands the slot over, each under ws->q.lock alone: the
 * slot stays set throughout, and the stripe's waiters bit clears with the
 * queue.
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
	KUNIT_EXPECT_EQ(test, q->qlen, 1U);
	KUNIT_EXPECT_NE(test, READ_ONCE(tbl->waiters) & ~NFS4_SLOT_WS_PRIV_MASK, 0UL);
	nfs4_slot_put(tbl, 0);
	WRITE_ONCE(nfs4_slot_kunit_hook, NULL);

	KUNIT_EXPECT_EQ(test, atomic_read(&slot_test_qlock_held), 2);	/* publish + assign */
	KUNIT_EXPECT_FALSE(test, spin_is_locked(&q->lock));
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&st->task));
	KUNIT_EXPECT_EQ(test, q->qlen, 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	KUNIT_ASSERT_NOT_NULL(test, st->res.sr_slot);
	KUNIT_EXPECT_EQ(test, st->res.sr_slot->slot_nr, 0U);
	KUNIT_EXPECT_TRUE(test, nfs4_test_locked_slot(tbl, 0));	/* handed over, never freed */
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl));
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
	KUNIT_ASSERT_EQ(test, nfs4_slot_offer_many(tbl, s, ARRAY_SIZE(s)), 1U);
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
	KUNIT_EXPECT_EQ(test, nfs4_slot_offer_many(tbl, s, ARRAY_SIZE(s)), 3U);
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

/* K12 hook: remove the only waiter of @victim after the claim's scan, once. */
static struct slot_test_task *slot_test_victim;

static void slot_test_leave_hook(struct nfs4_slot_table *tbl, unsigned int point,
				 const void *arg)
{
	struct slot_test_task *st = xchg(&slot_test_victim, NULL);

	if (st && point == NFS4_SLOT_HOOK_AFTER_SCAN)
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

/* Swap @tbl's stripes for the maximum count, as the table init would on a big machine. */
static void slot_test_max_stripes(struct kunit *test, struct nfs4_slot_table *tbl)
{
	u32 i;

	for (i = 0; i < tbl->nws; i++)
		rpc_destroy_wait_queue(&tbl->ws[i].q);
	kfree(tbl->ws);
	tbl->ws = NULL;
	KUNIT_ASSERT_EQ(test, nfs4_slot_ws_init(tbl, NFS4_SLOT_NWS_MAX), 0);
	KUNIT_ASSERT_EQ(test, tbl->nws, NFS4_SLOT_NWS_MAX);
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
	u32 limit_seen;				/* lock-free claim: the limit read at CLAIM_RECHECK, before B26's */
	bool rechecked;				/* limit_seen belongs to this pass */
	long raise0;				/* n_raise at CLAIM_SCAN */
	struct completion done;
	bool priv;
	bool defer;				/* privileged: this request waits out a drain */
	bool hold;				/* K2W: keeps each slot until a waiter is queued */
};

static struct slot_k2 {
	struct nfs4_slot_table *tbl;
	u32 nslots, nclaimers, nthreads, started;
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
	bool stop;
} slot_k2;

/* The first violation stops the run: the case fails with the component named. */
static void slot_k2_fail(const char *what, int id, int low)
{
	if (atomic_long_inc_return(&slot_k2.n_fail) == 1) {
		pr_err("slot-k2 oracle: %s: slot %d, lower slot %d\n", what, id, low);
		WRITE_ONCE(slot_k2.stop, true);
	}
}

static struct slot_k2_thread *slot_k2_self(void)
{
	u32 i;

	for (i = 0; i < slot_k2.nthreads; i++)
		if (READ_ONCE(slot_k2.th[i].tsk) == current)
			return &slot_k2.th[i];
	slot_k2_fail("hook from an unregistered thread", -1, -1);
	return NULL;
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
	u32 l;

	atomic_long_inc(&slot_k2.n_select);
	for (l = 0; l < s; l++) {
		if (!test_bit(l, sn->freew) || test_bit(l, tbl->used_slots))
			continue;
		smp_mb();
		if (atomic_long_read(&slot_k2.gen[l]) == sn->gen[l])
			slot_k2_fail(what, s, l);
	}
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
			me->rechecked = false;
			me->raise0 = atomic_long_read(&slot_k2.n_raise);
			slot_k2_snap_take(tbl, &me->scan);
		}
		break;
	case NFS4_SLOT_HOOK_CLAIM_RECHECK:
		me = slot_k2_self();
		if (me) {
			me->limit_seen = READ_ONCE(tbl->max_slotid);
			me->rechecked = true;
		}
		break;
	case NFS4_SLOT_HOOK_CLAIM_SET:
		id = ((const struct nfs4_slot *)arg)->slot_nr;
		me = slot_k2_self();
		/*
		 * A lock-free claim keeps id only if B26 read id <= limit, and a lower that
		 * stores after B26 orders the claim before it (Lemma S), so judge it by the
		 * limit read just before B26, as K16 does. A raise stored between that read
		 * and B26's is legal (lower then raise, K22) and B26 keeps id, so a claim that
		 * a raise may have crossed since CLAIM_SCAN is not judged: the changer counts
		 * n_raise before its store (a full barrier in slot_k2_prod_begin()), and the
		 * smp_rmb() orders B26's read before ours. A claim above the limit with no raise
		 * since the scan still fails. (With two changers racing, a raise can go
		 * uncounted, so the stress shape keeps a residual: a false failure, never a
		 * masked breach.) A locked claim has no recheck: it holds slot_tbl_lock, so the
		 * limit cannot change under it.
		 */
		smp_rmb();
		if (me && me->rechecked ? id > me->limit_seen &&
					  atomic_long_read(&slot_k2.n_raise) == me->raise0 :
					  id > READ_ONCE(tbl->max_slotid))
			slot_k2_fail("a claim set a bit above the limit", id, -1);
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
			slot = nfs4_slot_get(tbl, &th->st->task, &th->st->args);	/* as nfs4_setup_sequence */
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

	WRITE_ONCE(th->tsk, current);
	while (!READ_ONCE(slot_k2.stop)) {
		u32 n = get_random_u32_below(slot_k2.nslots);

		if (n > READ_ONCE(slot_k2.tbl->max_slotid))
			atomic_long_inc(&slot_k2.n_raise);
		atomic_long_inc(&slot_k2.events);
		slot_k2_prod_begin();
		slot_test_set_limit(slot_k2.tbl, n);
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
		slot = nfs4_slot_claim_locked(slot_k2.tbl);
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

static void slot_k02_concurrent_lowest_free_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, SLOT_TEST_K2_SLOTS);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;

	slot_k2_launch(test, tbl, SLOT_TEST_K2_SLOTS, SLOT_TEST_K2_CLAIMERS, SLOT_TEST_K2_CHANGERS,
		       false);
	schedule_timeout_uninterruptible(SLOT_TEST_K2_RUN);
	KUNIT_EXPECT_TRUE(test, slot_k2_stop());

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

static void slot_g_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	if (point == NFS4_SLOT_HOOK_CLAIM_SCAN)
		atomic_inc(&slot_g_scans);
	else if (point == NFS4_SLOT_HOOK_PUBLISH && slot_g_mode == SLOT_G_PUB_CLEAR) {
		slot_g_mode = SLOT_G_NONE;
		clear_bit(slot_g_bit, tbl->used_slots);	/* a put whose offer read no waiter (B8) */
	} else if (point == NFS4_SLOT_HOOK_PUBLISH && slot_g_mode == SLOT_G_PUB_DRAIN) {
		slot_g_mode = SLOT_G_NONE;
		set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);	/* a drain starts after the joiner's check */
	} else if (point == NFS4_SLOT_HOOK_AFTER_ELIGIBLE && slot_g_mode == SLOT_G_ELIG_JOIN) {
		slot_g_mode = SLOT_G_NONE;	/* a get joins inside a put's offer window */
		WARN_ON(!nfs4_slot_sleep(tbl, &slot_g_joiner->task, &slot_g_joiner->args, &(bool){ true }));
	} else if (point == NFS4_SLOT_HOOK_AFTER_SCAN && slot_g_mode == SLOT_G_SCAN_SET) {
		slot_g_mode = SLOT_G_NONE;
		set_bit(slot_g_bit, tbl->used_slots);	/* another claimer's set, between scan and set */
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
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);

	set_bit(NFS4_SLOT_WS_CPU0, &tbl->waiters);	/* stale again: the privileged get claims at once */
	slot_g_arm(test, SLOT_G_NONE, 0);
	slot = nfs4_slot_get(tbl, &p->task, &p->args);
	slot_g_disarm();
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 1);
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
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &a->task, &a->args));	/* no sleeper yet: one failed pass */
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 1);
	KUNIT_ASSERT_TRUE(test, RPC_IS_QUEUED(&a->task));
	atomic_set(&slot_g_scans, 0);
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &b->task, &b->args));	/* gated: no pass */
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
 * B-3a: a get behind a waiter on its stripe parks with no rescan, even when a
 * bit <= max reads clear (a put's window: the bit is cleared before the put
 * re-claims it for the queue). A releaser then hands slots down in order.
 */
static void slot_b3a_park_behind_waiter_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *a = slot_test_task(test, 1, false);
	struct slot_test_task *b = slot_test_task(test, 2, false);
	struct nfs4_slot *s0 = slot_test_claim(test, tbl);
	struct nfs4_slot *s1 = slot_test_claim(test, tbl);
	u32 i = slot_g_local_stripe(tbl);

	slot_g_queue_on(tbl, a, i);			/* the stripe's first member */
	clear_bit(1, tbl->used_slots);			/* the put's window */
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &b->task, &b->args, &(bool){ true }));
	KUNIT_ASSERT_TRUE(test, RPC_IS_QUEUED(&b->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->ws[i].q.qlen), 2U);
	set_bit(1, tbl->used_slots);			/* the put re-claims it for the queue */
	slot_g_release(tbl, s0);
	KUNIT_ASSERT_NOT_NULL(test, a->res.sr_slot);
	KUNIT_EXPECT_EQ(test, a->res.sr_slot->slot_nr, 0U);
	slot_g_release(tbl, s1);
	KUNIT_ASSERT_NOT_NULL(test, b->res.sr_slot);
	KUNIT_EXPECT_EQ(test, b->res.sr_slot->slot_nr, 1U);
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
	clear_bit(1, tbl->used_slots);			/* the put's window */
	KUNIT_EXPECT_FALSE(test, nfs4_slot_sleep(tbl, &b->task, &b->args, &(bool){ true }));
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&b->task));
	set_bit(1, tbl->used_slots);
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
	slot_g_arm(test, SLOT_G_PUB_DRAIN, 0);
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &b->task, &b->args, &(bool){ true }));
	slot_g_disarm();
	KUNIT_EXPECT_TRUE(test, test_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->ws[i].q.qlen), 2U);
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
	u32 i = slot_g_local_stripe(tbl);

	slot_test_set_limit(tbl, 0);
	KUNIT_ASSERT_EQ(test, READ_ONCE(tbl->max_slotid), 0U);
	s0 = slot_test_claim(test, tbl);
	slot_g_queue_on(tbl, a, i);
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &b->task, &b->args, &(bool){ true }));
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
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 2);	/* the put's claim, then its serve finds the table full */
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

/*
 * G3: lost-wake order for the gated get: a put clears the bit after the get's
 * claim failed and before it publishes. The rescan sees the slot, the get
 * claims it and does not sleep.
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
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, 0U);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&a->task));
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 2);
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
 * G6: the hand-off stripe: this CPU's own on seven of eight offers of a slot;
 * the rotation on every eighth reaches the other stripe (G9: its bound).
 */
static void slot_g6_stripe_pick_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct nfs4_slot *slot = slot_test_claim(test, tbl);
	bool other_served = false;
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
		slot->rr = r;
		if (!nfs4_slot_offer(tbl, slot) || !w[0]->res.sr_slot == !w[1]->res.sr_slot) {
			KUNIT_FAIL(test, "offer %u: not exactly one waiter served", r);
			break;	/* no assert while migration is disabled */
		}
		got = w[0]->res.sr_slot ? local : other;
		if (r & 7)
			KUNIT_EXPECT_EQ(test, got, local);
		other_served |= got == other;
		nfs4_slot_tbl_wake_all(tbl);	/* the unserved one leaves; the slot stays held */
	}
	nfs4_slot_tbl_wake_all(tbl);
	migrate_enable();
	KUNIT_EXPECT_TRUE(test, other_served);
	nfs4_slot_put(tbl, slot->slot_nr);
	slot_test_put_table(tbl);
}

/* G7: a claim that loses its word between scan and set takes the next clear bit in the same pass. */
static void slot_g7_scan_collision_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 5);
	struct nfs4_slot *slot;

	slot_g_arm(test, SLOT_G_SCAN_SET, 0);
	slot = nfs4_slot_claim(tbl);
	slot_g_disarm();
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 1);
	KUNIT_EXPECT_TRUE(test, nfs4_test_locked_slot(tbl, 0));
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
	KUNIT_EXPECT_EQ(test, atomic_read(&slot_g_scans), 1);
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
		struct nfs4_slot *slot = nfs4_slot_claim(c->tbl);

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
	atomic_t serve_skips;	/* W handed TOP while a serve held HOLE (the r1 serve bit) */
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
		if (arg == &slot_rk.w->task && slot_rk.mode < RK_K16_RANDOM &&
		    slot_rk.w->res.sr_slot->slot_nr == SLOT_TEST_RK_TOP) {
			if (nfs4_test_locked_slot(tbl, SLOT_TEST_RK_HOLE))
				atomic_inc(&slot_rk.serve_skips);
			else
				atomic_inc(&slot_rk.bad);	/* K13: TOP while HOLE is clear */
		}
		break;
	case NFS4_SLOT_HOOK_CLAIM_SCAN:
		if (slot_rk.mode == RK_RAISE_PARK && claimer &&
		    READ_ONCE(tbl->max_slotid) == SLOT_TEST_RK_TOP &&
		    !atomic_xchg(&slot_rk.at_scan, 1)) {
			unsigned long end = jiffies + SLOT_TEST_WAIT;

			/* the event holds every stripe lock */
			complete(&slot_rk.raise_parked);
			while (!atomic_read_acquire(&slot_rk.release_claim) &&
			       time_before(jiffies, end))
				cpu_relax();	/* held serve, under spinlocks: no sleep */
		}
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
		if (slot_rk.mode == RK_RAISE_PARK && current == READ_ONCE(slot_rk.tsk[1]) &&
		    ((const struct nfs4_slot *)arg)->slot_nr == SLOT_TEST_RK_HOLE)
			atomic_set_release(&slot_rk.release_claim, 1);	/* put's serve has HOLE */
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
			WRITE_ONCE(slot_rk.claimed, nfs4_slot_claim(tbl));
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

/* Claim slots 0..n-1 in order. */
static void slot_rk_hold(struct kunit *test, struct nfs4_slot_table *tbl, u32 n)
{
	u32 i;

	for (i = 0; i < n; i++)
		KUNIT_ASSERT_EQ(test, slot_test_claim(test, tbl)->slot_nr, i);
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
		/* The raise parks in its held serve; the put's serve then claims HOLE. */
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
		KUNIT_EXPECT_EQ(test, nr, SLOT_TEST_RK_TOP);	/* the crossing ran */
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
 * K13, directed (r11): the arm64 QA crossing. The raise's held serve is parked at its
 * scan, inside the event (every stripe lock held). The put of TOP clears TOP, and its
 * unheld serve claims HOLE (now in range) and blocks on W's stripe, or finds no waiter
 * (nfs41_offer_slot reads the eligible mask lock-free first). The held serve reads
 * HOLE set and hands W TOP; the put's offer is then refused and HOLE cleared. The design
 * allows this serve bit (r1 ruling; design-p2f-r4 K13: W is never handed TOP while HOLE
 * is clear), which the assign-time oracle checks.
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
	slot = nfs4_slot_claim(tbl);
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
		slot = nfs4_slot_claim(tbl);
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
		KUNIT_ASSERT_NOT_NULL(test, nfs4_slot_claim(tbl));
	WRITE_ONCE(nfs4_slot_kunit_hook, slot_k22_hook);
	slot = nfs4_slot_claim(tbl);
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
		got = nfs4_slot_claim(tbl);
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
	KUNIT_EXPECT_GE(test, atomic_read(&slot_rk.scan_hits), hits);	/* B26: lock-free during the lower */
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
	u32 i, r, n, local, bound;

	slot_test_max_stripes(test, tbl);
	slot = slot_test_claim(test, tbl);
	n = tbl->nws - NFS4_SLOT_WS_CPU0;
	bound = 8 * n;
	migrate_disable();
	local = slot_g_local_stripe(tbl);
	for (i = NFS4_SLOT_WS_CPU0; i < tbl->nws; i++) {
		w[i] = slot_test_task(test, i, false);
		slot_g_queue_on(tbl, w[i], i);
	}
	slot->rr = 0;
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
		if (r & 7)
			KUNIT_EXPECT_EQ(test, got, local);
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
       SLOT_TOP_H_GROWN_DRAIN, SLOT_TOP_H_GROWN_FREE, SLOT_TOP_H_GROWN_COUNT };
static int slot_top_mode;
static int slot_top_hits;
static u32 slot_top_arg;
static struct slot_test_task *slot_top_w;

static void slot_top_hook(struct nfs4_slot_table *tbl, unsigned int point, const void *arg)
{
	int mode = slot_top_mode;

	if ((mode == SLOT_TOP_H_IDLE_PARK && point == NFS4_SLOT_HOOK_PUT_IDLE) ||
	    (mode == SLOT_TOP_H_ELIG_LEAVE && point == NFS4_SLOT_HOOK_AFTER_ELIGIBLE) ||
	    (mode >= SLOT_TOP_H_GROWN_LOWER && point == NFS4_SLOT_HOOK_GROWN)) {
		slot_top_mode = SLOT_TOP_H_NONE;
		slot_top_hits++;
	} else {
		return;
	}
	switch (mode) {
	case SLOT_TOP_H_IDLE_PARK:	/* between B9 and the shrink: a claimer re-takes the bit, a get parks */
		set_bit(slot_top_arg, tbl->used_slots);
		WARN_ON(!nfs4_slot_sleep(tbl, &slot_top_w->task, &slot_top_w->args, &(bool){ true }));
		break;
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
		clear_bit(slot_top_arg, tbl->used_slots);
		break;
	default:			/* GROWN_COUNT: only count the grow */
		break;
	}
}

static void slot_top_arm(int mode, u32 arg, struct slot_test_task *w)
{
	slot_top_hits = 0;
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

#define SLOT_TEST_TOP	600U	/* top in the queue cases: N = 600 / 32 = 18 */
#define SLOT_TEST_TOP_N	(SLOT_TEST_TOP / 32)

/* The claimed-slot array of the queue cases, off the stack. */
static struct nfs4_slot **slot_top_slots(struct kunit *test)
{
	struct nfs4_slot **s = kunit_kcalloc(test, SLOT_TEST_TOP + 1, sizeof(*s), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, s);
	return s;
}

/* A 1024-slot table with top set and slots 0..@nclaim-1 claimed into @s (if non-NULL). */
static struct nfs4_slot_table *slot_top_table(struct kunit *test, u32 top, u32 nclaim,
					      struct nfs4_slot **s)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, SLOT_TEST_TOP_SLOTS);
	u32 i;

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
 * Shrink: from min(top, max_slotid) (M2), down exactly one per idle release,
 * whatever the bits below (no cascade), never under the floor 511. Raise
 * row (N5): the bound is min(max_slotid, max(top, 511)) and a raise stores
 * no top.
 */
static void slot_top_shrink_rule_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_top_table(test, NFS4_MAX_SLOTID, 0, NULL);

	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), SLOT_TEST_TOP_SLOTS - 1);
	nfs4_slot_top_shrink(tbl, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_SLOTS - 2);	/* from max_slotid, not 65535 */
	set_bit(1000, tbl->used_slots);
	WRITE_ONCE(tbl->top, 1001);
	nfs4_slot_top_shrink(tbl, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), 1000U);
	nfs4_slot_top_shrink(tbl, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), 999U);	/* one step, not to the word base 960 */
	nfs4_slot_top_shrink(tbl, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), 998U);
	clear_bit(1000, tbl->used_slots);
	WRITE_ONCE(tbl->top, 513);
	nfs4_slot_top_shrink(tbl, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), 512U);
	nfs4_slot_top_shrink(tbl, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), NFS4_SLOT_TOP_FLOOR);
	nfs4_slot_top_shrink(tbl, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), NFS4_SLOT_TOP_FLOOR);

	WRITE_ONCE(tbl->top, 300);			/* below the floor: the reader applies it */
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), NFS4_SLOT_TOP_FLOOR);
	slot_test_set_limit(tbl, 400);
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), 400U);
	slot_test_set_limit(tbl, SLOT_TEST_TOP_SLOTS - 1);
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), NFS4_SLOT_TOP_FLOOR);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), 300U);	/* no raise stores top */
	slot_test_put_table(tbl);
}

/*
 * Shrink to the floor through the sequence path (nfs41_release_slot): idle
 * releases walk top one at a time from min(NFS4_MAX_SLOTID, max_slotid) down
 * to 511, and then exactly 512 slots can be claimed.
 */
static void slot_top_shrink_to_floor_test(struct kunit *test)
{
	struct nfs4_session *ses = slot_test_session(test, SLOT_TEST_TOP_SLOTS);
	struct nfs4_slot_table *tbl = &ses->fc_slot_table;
	struct slot_test_task *st = slot_test_task(test, 1, false);
	u32 i;

	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), NFS4_MAX_SLOTID);
	st->res.sr_slot = slot_test_claim(test, tbl);
	slot_test_exit(st);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP_SLOTS - 2);
	for (i = 0; i < SLOT_TEST_TOP_SLOTS - 2 - NFS4_SLOT_TOP_FLOOR; i++) {
		st->res.sr_slot = slot_test_claim(test, tbl);
		slot_test_exit(st);
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), NFS4_SLOT_TOP_FLOOR);
	KUNIT_EXPECT_EQ(test, nfs4_slot_bound(tbl), NFS4_SLOT_TOP_FLOOR);
	for (i = 0; i <= NFS4_SLOT_TOP_FLOOR; i++)
		KUNIT_EXPECT_NOT_NULL(test, nfs4_slot_claim(tbl));
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim(tbl));
	KUNIT_EXPECT_NULL(test, nfs4_slot_claim_locked(tbl));
	for (i = 0; i <= NFS4_SLOT_TOP_FLOOR; i++)
		nfs4_slot_put(tbl, i);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/* Idle-release @slotid with no waiter (nfs41_release_slot's put and shrink); return the new top. */
static u32 slot_top_idle_release(struct kunit *test, struct nfs4_slot_table *tbl, u32 slotid)
{
	KUNIT_EXPECT_TRUE(test, nfs4_slot_put(tbl, slotid));
	nfs4_slot_top_shrink(tbl, slotid);
	return READ_ONCE(tbl->top);
}

/* Put every slot still in use in [0, n) and check the table is empty. */
static void slot_top_put_all(struct kunit *test, struct nfs4_slot_table *tbl, u32 n)
{
	u32 i;

	for (i = 0; i < n; i++)
		if (test_bit(i, tbl->used_slots))
			nfs4_slot_put(tbl, i);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
}

/* top 1000 with slots 0..1000 in use and no waiter: the fixture of the unit cases. */
static struct nfs4_slot_table *slot_top_full_1000(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_top_table(test, 1000, 1001, NULL);

	KUNIT_ASSERT_GE(test, READ_ONCE(tbl->max_slotid), 1000U);
	KUNIT_ASSERT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	return tbl;
}

/*
 * One unit per idle release (David's example): releasing 998, 997, 996 takes
 * top 1000 to 999, 998, 997. The slots freed below top already paid their
 * own step, so no release cascades past them (the sealed law gave 997, 996).
 */
static void slot_top_shrink_one_per_idle_release_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_top_full_1000(test);

	KUNIT_EXPECT_EQ(test, slot_top_idle_release(test, tbl, 998), 999U);
	KUNIT_EXPECT_EQ(test, slot_top_idle_release(test, tbl, 997), 998U);	/* not 997 */
	KUNIT_EXPECT_EQ(test, slot_top_idle_release(test, tbl, 996), 997U);
	slot_top_put_all(test, tbl, 1001);
}

/*
 * A run of idle releases ending below top, ascending: 990..995 give 999 down
 * to 994, one each. The sealed law dropped to 990 on the sixth release (the
 * whole run counted twice).
 */
static void slot_top_shrink_run_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_top_full_1000(test);
	u32 k;

	for (k = 0; k < 6; k++)
		KUNIT_EXPECT_EQ(test, slot_top_idle_release(test, tbl, 990 + k), 999U - k);
	slot_top_put_all(test, tbl, 1001);
}

/*
 * An idle release of a slot above the bound does not shrink: the shrink that
 * excluded it already paid. Release 5 gives 999 and a claim takes 5 back;
 * releasing 1000 (above 999) leaves 999; releasing 999 (at the bound) gives 998.
 */
static void slot_top_shrink_above_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_top_full_1000(test);
	struct nfs4_slot *slot;

	KUNIT_EXPECT_EQ(test, slot_top_idle_release(test, tbl, 5), 999U);
	slot = nfs4_slot_claim(tbl);
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, 5U);
	KUNIT_EXPECT_EQ(test, slot_top_idle_release(test, tbl, 1000), 999U);	/* sealed: 998 */
	KUNIT_EXPECT_EQ(test, slot_top_idle_release(test, tbl, 999), 998U);
	slot_top_put_all(test, tbl, 1001);
}

/*
 * A batch's leftover puts (nfs41_release_batch): 992..999 in order give 999,
 * 998, 997, 996, 995, then 997..999 are above the bound and leave it at 995.
 * The sealed law ended at 989 (cascade, then shrinks above the bound).
 */
static void slot_top_shrink_batch_test(struct kunit *test)
{
	static const u32 want[8] = { 999, 998, 997, 996, 995, 995, 995, 995 };
	struct nfs4_slot_table *tbl = slot_top_full_1000(test);
	u32 k;

	for (k = 0; k < 8; k++)
		KUNIT_EXPECT_EQ(test, slot_top_idle_release(test, tbl, 992 + k), want[k]);
	slot_top_put_all(test, tbl, 1001);
}

/*
 * Conservation: with no waiter (so no grow) top falls by exactly one per idle
 * release of a slot at or below min(top, max_slotid) while that is above the
 * floor, and by nothing else. Seeded random claims and releases, 2000 steps
 * from top 900 with 0..799 in use; checked at every step.
 */
static void slot_top_shrink_conserved_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_top_table(test, 900, 800, NULL);
	const u32 nslots = SLOT_TEST_TOP_SLOTS;
	u32 start = READ_ONCE(tbl->top), paid = 0, step, id;
	struct rnd_state rs;

	prandom_seed_state(&rs, 0x70b1a3);
	for (step = 0; step < 2000; step++) {
		u32 r = prandom_u32_state(&rs);

		if (r & 1) {
			nfs4_slot_claim(tbl);		/* NULL when every slot to the bound is in use */
		} else {
			u32 te = min(READ_ONCE(tbl->top), READ_ONCE(tbl->max_slotid));

			id = find_next_bit(tbl->used_slots, nslots, (r >> 1) % nslots);
			if (id >= nslots)
				id = find_first_bit(tbl->used_slots, nslots);
			if (id >= nslots)
				continue;
			if (id <= te && te > NFS4_SLOT_TOP_FLOOR)
				paid++;
			slot_top_idle_release(test, tbl, id);
		}
		KUNIT_ASSERT_EQ(test, start - READ_ONCE(tbl->top), paid);
	}
	slot_top_put_all(test, tbl, nslots);
}

/*
 * Grow under a queue, site 2 (B-3a): a get behind qlen waiters raises top by
 * one once (qlen + 1) * hweight(waiters) >= top / 32, and its retry claims the
 * new slot (no bit set by the grow). No stranded waiter: releases hand slots
 * at or below the bound to every queued task, top does not shrink while they
 * wait, and once they are gone idle releases shrink it again.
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
	/* qlen 16: (16 + 1) * 1 < 18: parks */
	KUNIT_EXPECT_TRUE(test, nfs4_slot_sleep(tbl, &w[nw - 1]->task, &w[nw - 1]->args, &(bool){ true }));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	slot_top_arm(SLOT_TOP_H_GROWN_COUNT, 0, NULL);
	slot = nfs4_slot_get(tbl, &g->task, &g->args);	/* qlen 17: (17 + 1) * 1 >= 18: grows */
	slot_top_disarm();
	migrate_enable();
	KUNIT_EXPECT_EQ(test, slot_top_hits, 1);
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_EQ(test, slot->slot_nr, SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP + 1);
	slot_top_check_n3(test, tbl);

	for (k = 0; k < nw; k++) {
		slot_top_release(tbl, s[k]);
		KUNIT_ASSERT_NOT_NULL(test, w[k]->res.sr_slot);
		KUNIT_EXPECT_LE(test, w[k]->res.sr_slot->slot_nr, nfs4_slot_bound(tbl));
		KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP + 1);	/* no shrink while queued */
		slot_top_check_n3(test, tbl);
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->waiters), 0UL);
	slot_top_release(tbl, slot);			/* idle: shrinks */
	KUNIT_EXPECT_LT(test, READ_ONCE(tbl->top), SLOT_TEST_TOP + 1);
	for (k = 0; k < nw; k++)
		slot_top_release(tbl, w[k]->res.sr_slot);
	slot_top_release_all(tbl, s, SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	KUNIT_EXPECT_GE(test, READ_ONCE(tbl->top), NFS4_SLOT_TOP_FLOOR);
	slot_test_put_table(tbl);
}

/*
 * Grow, site 1 (the rescan): with many stripes published the estimate
 * (0 + 1) * hweight(waiters) reaches top / 32 on an empty stripe; the get
 * unpublishes its stripe and its retry claims top + 1. A privileged waiter
 * stops any grow (m5), and a privileged sleep never grows.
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
	KUNIT_ASSERT_EQ(test, k, SLOT_TEST_TOP_N);	/* + the get's own bit: 19 >= 18 */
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
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP + 1);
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

/* Queue SLOT_TEST_TOP_N - 1 waiters on @i so that the next get on @i grows (site 2). */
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
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP + 1);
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
	KUNIT_EXPECT_EQ(test, slot->slot_nr, 5U);	/* lowest first */
	KUNIT_EXPECT_FALSE(test, test_bit(SLOT_TEST_TOP + 1, tbl->used_slots));
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, NFS4_NO_SLOT));	/* the put's pass after B9 */
	KUNIT_ASSERT_NOT_NULL(test, w[0]->res.sr_slot);
	KUNIT_EXPECT_EQ(test, w[0]->res.sr_slot->slot_nr, SLOT_TEST_TOP + 1);
	slot_top_check_n3(test, tbl);
	nfs4_slot_tbl_wake_all(tbl);
	slot_test_put_table(tbl);
}

/*
 * One grow per get (M1, design m7 "keep the raise, park"): top 600 with slots
 * 0..610 in flight above it and a queue that satisfies the estimate. The get
 * grows to 601, its retry finds bit 601 set, and it parks: no second grow.
 */
#define SLOT_TEST_TOP_BUSY	(SLOT_TEST_TOP + 11)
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
	slot_top_fill_queue(test, tbl, i, w);		/* qlen 17: (17 + 1) * 1 >= 18 */
	KUNIT_EXPECT_NULL(test, nfs4_slot_get(tbl, &g->task, &g->args));
	migrate_enable();
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->ws[i].q.qlen), SLOT_TEST_TOP_N);	/* the get queued */
	KUNIT_EXPECT_FALSE(test, test_bit(SLOT_TEST_TOP_BUSY, tbl->used_slots));
	nfs4_slot_tbl_wake_all(tbl);
	slot_test_put_table(tbl);
}

/*
 * The parked-waiter property (M3): top never falls while a task is parked.
 * Between B9 and the shrink a claimer re-takes the bit and a get parks; the
 * put read no waiter, so the shrink runs, but it re-reads the waiters word
 * after its cmpxchg and puts top back. top is unchanged while w is parked, w
 * has an in-flight slot at or below the bound (N3), and that slot's release
 * hands it to w: nothing is stranded above a lowered top.
 */
static void slot_top_parked_waiter_test(struct kunit *test)
{
	struct nfs4_slot **s = slot_top_slots(test);
	struct nfs4_slot_table *tbl = slot_top_table(test, SLOT_TEST_TOP, SLOT_TEST_TOP + 1, s);
	struct slot_test_task *w = slot_test_task(test, 1, false);

	migrate_disable();
	slot_top_arm(SLOT_TOP_H_IDLE_PARK, SLOT_TEST_TOP, w);
	slot_top_release(tbl, s[SLOT_TEST_TOP]);
	slot_top_disarm();
	migrate_enable();
	KUNIT_EXPECT_EQ(test, slot_top_hits, 1);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&w->task));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	KUNIT_EXPECT_TRUE(test, test_bit(SLOT_TEST_TOP, tbl->used_slots));
	slot_top_check_n3(test, tbl);

	slot_top_release(tbl, s[SLOT_TEST_TOP]);	/* at the bound: handed to w */
	KUNIT_ASSERT_NOT_NULL(test, w->res.sr_slot);
	KUNIT_EXPECT_EQ(test, w->res.sr_slot->slot_nr, SLOT_TEST_TOP);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&w->task));
	KUNIT_EXPECT_TRUE(test, test_bit(SLOT_TEST_TOP, tbl->used_slots));
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	slot_top_check_n3(test, tbl);
	s[SLOT_TEST_TOP] = w->res.sr_slot;
	slot_top_release_all(tbl, s, SLOT_TEST_TOP + 1);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(tbl->used_slots, NFS4_MAX_SLOT_TABLE));
	slot_test_put_table(tbl);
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
	slot_test_park(test, tbl, w);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, 5));	/* re-claimed and handed to w */
	KUNIT_ASSERT_NOT_NULL(test, w->res.sr_slot);
	KUNIT_EXPECT_EQ(test, w->res.sr_slot->slot_nr, 5U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);

	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);	/* no waiter, DRAINING */
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, 6));
	nfs4_slot_tbl_end_drain(tbl);
	KUNIT_ASSERT_TRUE(test, nfs4_slot_claim(tbl) == s[6]);

	slot_test_park(test, tbl, v);			/* M1: a stripe waiter, then a drain */
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	KUNIT_EXPECT_FALSE(test, nfs4_slot_put(tbl, 7));
	KUNIT_EXPECT_NULL(test, v->res.sr_slot);
	KUNIT_EXPECT_EQ(test, READ_ONCE(tbl->top), SLOT_TEST_TOP);
	nfs4_slot_tbl_end_drain(tbl);
	nfs4_slot_put(tbl, NFS4_NO_SLOT);		/* a later put's serve pass, if the event did not */
	KUNIT_ASSERT_NOT_NULL(test, v->res.sr_slot);
	KUNIT_EXPECT_EQ(test, v->res.sr_slot->slot_nr, 7U);

	v = slot_test_task(test, 3, false);		/* m3: the waiter leaves inside the offer */
	slot_test_park(test, tbl, v);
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
	slot_test_park(test, tbl, w1);
	slot_test_park(test, tbl, w2);
	migrate_enable();
	batch[0] = s[3];
	batch[1] = s[SLOT_TEST_TOP];
	left = nfs4_slot_offer_many(tbl, batch, 2);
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

static struct kunit_case nfs4_slot_table_test_cases[] = {
	KUNIT_CASE(slot_noop_reply_test),
	KUNIT_CASE(slot_target_clause_test),
	KUNIT_CASE(slot_d_clause_test),
	KUNIT_CASE(slot_outlier_then_repeats_test),
	KUNIT_CASE(slot_server_clause_test),
	KUNIT_CASE(slot_c1_cap_65536_test),
	KUNIT_CASE(slot_c2_renew_monotonic_test),
	KUNIT_CASE(slot_c2_renew_no_cl_lock_test),
	KUNIT_CASE(slot_max_clause_test),
	KUNIT_CASE(slot_low_outlier_repairs_max_test),
	KUNIT_CASE(slot_grow_under_use_test),
	KUNIT_CASE(slot_shrink_under_use_test),
	KUNIT_CASE(slot_k01_lowest_free_test),
	KUNIT_CASE(slot_k03_highest_slotid_bounds_test),
	KUNIT_CASE(slot_k04c_no_bit_after_reset_test),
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
	KUNIT_CASE(slot_rxb_batch_gate_test),
	KUNIT_CASE(slot_rxb_release_batch_test),
	KUNIT_CASE(slot_rxb_flush_serves_waiter_test),
	KUNIT_CASE(slot_rxb_flush_draining_test),
	KUNIT_CASE(slot_rxb_leave_pass_test),
	KUNIT_CASE(slot_k17_lockdep_max_stripes_test),
	KUNIT_CASE(slot_k19_bc_claim_named_test),
	KUNIT_CASE(slot_k21_signalled_drain_needs_held_slot_test),
	KUNIT_CASE(slot_k02_concurrent_lowest_free_test),
	KUNIT_CASE(slot_k02w_wide_lowest_free_test),
	KUNIT_CASE(slot_g1_gate_stale_bit_test),
	KUNIT_CASE(slot_g2_gate_queues_behind_waiter_test),
	KUNIT_CASE(slot_b3a_park_behind_waiter_test),
	KUNIT_CASE(slot_b3a_first_member_leaves_test),
	KUNIT_CASE(slot_b3a_priv_rescans_test),
	KUNIT_CASE(slot_b3a_drain_stale_join_test),
	KUNIT_CASE(slot_b3a_raise_while_parked_test),
	KUNIT_CASE(slot_b3a_join_in_put_window_test),
	KUNIT_CASE(slot_g3_publish_race_test),
	KUNIT_CASE(slot_g4_limit_lowered_test),
	KUNIT_CASE(slot_g5_drain_gated_test),
	KUNIT_CASE(slot_g6_stripe_pick_test),
	KUNIT_CASE(slot_g7_scan_collision_test),
	KUNIT_CASE(slot_g8_publish_after_false_offer_test),
	KUNIT_CASE(slot_g9_rotation_fair_max_stripes_test),
	KUNIT_CASE(slot_k13_raise_crossing_test),
	KUNIT_CASE(slot_k13_serve_bit_crossing_test),
	KUNIT_CASE(slot_k14_draining_refuses_test),
	KUNIT_CASE(slot_k14_drain_start_crossing_test),
	KUNIT_CASE(slot_k15_interrupted_drain_test),
	KUNIT_CASE(slot_k15b_end_drain_in_hold_test),
	KUNIT_CASE(slot_k20_claim_recheck_test),
	KUNIT_CASE(slot_k22_lower_raise_one_claim_test),
	KUNIT_CASE(slot_k16_lower_vs_claim_test),
	KUNIT_CASE(slot_k16_lower_parked_test),
	KUNIT_CASE(slot_top_shrink_rule_test),
	KUNIT_CASE(slot_top_shrink_to_floor_test),
	KUNIT_CASE(slot_top_shrink_one_per_idle_release_test),
	KUNIT_CASE(slot_top_shrink_run_test),
	KUNIT_CASE(slot_top_shrink_above_test),
	KUNIT_CASE(slot_top_shrink_batch_test),
	KUNIT_CASE(slot_top_shrink_conserved_test),
	KUNIT_CASE(slot_top_grow_under_queue_test),
	KUNIT_CASE(slot_top_grow_site1_test),
	KUNIT_CASE(slot_top_grow_races_test),
	KUNIT_CASE(slot_top_grow_lower_retry_test),
	KUNIT_CASE(slot_top_one_grow_per_get_test),
	KUNIT_CASE(slot_top_parked_waiter_test),
	KUNIT_CASE(slot_top_no_shrink_test),
	KUNIT_CASE(slot_top_offer_many_test),
	KUNIT_CASE(slot_k24_lower_vs_set_test),
	KUNIT_CASE(slot_k18_signal_deferred_wake_test),
	KUNIT_CASE(slot_k04a_drain_waits_for_reader_test),
	KUNIT_CASE(slot_k04b_claim_in_own_section_test),	/* keep last: it checks debug_locks at the suite end */
	{}
};

static struct kunit_suite nfs4_slot_table_test_suite = {
	.name = "nfs4-slot-table",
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
