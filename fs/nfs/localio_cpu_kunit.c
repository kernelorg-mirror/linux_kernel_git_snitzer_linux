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
#include <linux/cpumask.h>
#include <linux/bvec.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/nfs_dio.h>
#include <linux/nfs_fs.h>
#include <linux/nfs_page.h>
#include <linux/shmem_fs.h>
#include <linux/sunrpc/clnt.h>
#include <linux/uio.h>
#include <net/net_namespace.h>

#include "internal.h"
#include "nfs.h"
#include "localio_cpu.h"
#if IS_REACHABLE(CONFIG_NFS_V4)
#include <linux/sunrpc/sched.h>
#include "nfs4_fs.h"
#include "nfs4session.h"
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

static const struct rpc_procinfo nfs_grow_test_procs[1];
static unsigned int nfs_grow_test_counts[ARRAY_SIZE(nfs_grow_test_procs)];

static const struct rpc_version nfs_grow_test_version = {
	.number = 3,
	.nrprocs = ARRAY_SIZE(nfs_grow_test_procs),
	.procs = nfs_grow_test_procs,
	.counts = nfs_grow_test_counts,
};

static const struct rpc_version *nfs_grow_test_versions[] = {
	[3] = &nfs_grow_test_version,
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
static struct nfs_client *nfs_grow_client(struct kunit *test,
					  unsigned int nconnect,
					  unsigned int nxprts)
{
	struct sockaddr_storage addr = { };
	struct sockaddr_in *sin = (struct sockaddr_in *)&addr;
	struct nfs_client_initdata cl_init = {
		.hostname = "kunit-grow",
		.addr = &addr,
		.addrlen = sizeof(*sin),
		.nfs_mod = &nfs_grow_test_mod,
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
		.version = 3,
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
static void nfs_grow_free_while_adding_test(struct kunit *test)
{
	struct nfs_client *clp = nfs_grow_client(test, 0, 1);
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

static struct kunit_case nfs_grow_test_cases[] = {
	KUNIT_CASE(nfs_grow_nconnect_one_test),
	KUNIT_CASE(nfs_grow_few_busy_test),
	KUNIT_CASE(nfs_grow_disconnected_test),
	KUNIT_CASE_SLOW(nfs_grow_free_while_adding_test),
	{}
};

static struct kunit_suite nfs_grow_test_suite = {
	.name = "nfs-client-grow",
	.test_cases = nfs_grow_test_cases,
};

#if IS_REACHABLE(CONFIG_NFS_V4)
/*
 * The NFSv4.1 session slot table: which SEQUENCE replies may skip
 * slot_tbl_lock, and how waiters on slot_tbl_waitq are ordered and handed a
 * slot.  Tasks are synthetic synchronous rpc_tasks, so a wake only flips
 * runstate bits and nothing runs.
 */
struct slot_test_task {
	struct rpc_task task;
	struct nfs4_sequence_args args;
	struct nfs4_sequence_res res;
};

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

static void slot_test_sleep(struct rpc_wait_queue *q, struct slot_test_task *st)
{
	if (st->args.sa_privileged)
		rpc_sleep_on_priority(q, &st->task, RPC_PRIORITY_PRIVILEGED);
	else
		rpc_sleep_on(q, &st->task, NULL);
}

static struct nfs4_slot_table *slot_test_table(struct kunit *test,
					       unsigned int slots)
{
	struct nfs4_slot_table *tbl = kunit_kzalloc(test, sizeof(*tbl), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, tbl);
	KUNIT_ASSERT_EQ(test, nfs4_setup_slot_table(tbl, slots, "slot-test"), 0);
	return tbl;
}

static void slot_test_put_table(struct nfs4_slot_table *tbl)
{
	rpc_wake_up(&tbl->slot_tbl_waitq);
	nfs4_shutdown_slot_table(tbl);
}

static struct nfs4_slot *slot_test_alloc(struct kunit *test,
					 struct nfs4_slot_table *tbl)
{
	struct nfs4_slot *slot;

	spin_lock(&tbl->slot_tbl_lock);
	slot = nfs4_alloc_slot(tbl);
	spin_unlock(&tbl->slot_tbl_lock);
	KUNIT_ASSERT_FALSE(test, IS_ERR(slot));
	return slot;
}

static void slot_test_free(struct nfs4_slot_table *tbl, struct nfs4_slot *slot)
{
	spin_lock(&tbl->slot_tbl_lock);
	nfs4_free_slot(tbl, slot);
	spin_unlock(&tbl->slot_tbl_lock);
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
 * The predicate's clauses, one case each.  Each case reaches a state where
 * every other clause says "no change", so only the clause under test can
 * send the reply to the locked path.
 */
static void slot_noop_reply_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 4);
	struct slot_test_task *st = slot_test_task(test, 1, false);
	struct nfs4_slot *slot = slot_test_alloc(test, tbl);

	/* Free slots and a waiter: the locked path would hand one out. */
	slot_test_sleep(&tbl->slot_tbl_waitq, st);
	slot_test_reply(tbl, slot, 3, 3);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&st->task));
	KUNIT_EXPECT_EQ(test, tbl->highest_used_slotid, 0U);
	KUNIT_EXPECT_EQ(test, tbl->slot_tbl_waitq.qlen, 1U);
	slot_test_put_table(tbl);
}

static void slot_target_clause_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 8);
	struct nfs4_slot *slot = slot_test_alloc(test, tbl);

	/* target 8 > highest 7: max_slotid stays min(8, 7) == 7. */
	slot_test_reply(tbl, slot, 8, 7);
	KUNIT_EXPECT_EQ(test, tbl->target_highest_slotid, 8U);
	KUNIT_EXPECT_EQ(test, tbl->d_target_highest_slotid, 1);
	slot_test_put_table(tbl);
}

static void slot_d_clause_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 8);
	struct nfs4_slot *slot = slot_test_alloc(test, tbl);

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
	struct nfs4_slot *slot = slot_test_alloc(test, tbl);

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
	struct nfs4_slot *slot = slot_test_alloc(test, tbl);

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
	KUNIT_EXPECT_EQ(test, tbl->max_slots, 3U);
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
	struct nfs4_slot *slot = slot_test_alloc(test, tbl);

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
	struct nfs4_slot *slot = slot_test_alloc(test, tbl);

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
	struct nfs4_slot_table *tbl = slot_test_table(test, 4);
	struct slot_test_task *st = slot_test_task(test, 1, false);
	struct nfs4_slot *slot = slot_test_alloc(test, tbl);
	int i;

	for (i = 1; i < 4; i++)
		slot_test_alloc(test, tbl);
	slot_test_sleep(&tbl->slot_tbl_waitq, st);

	/* The target moves; this slot's generation is now stale. */
	slot_test_reply(tbl, slot, 7, 7);
	KUNIT_EXPECT_EQ(test, tbl->target_highest_slotid, 7U);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid, 3U);
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, 3U);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&st->task));

	/* A reply on a current slot raises the limit and wakes the waiter. */
	slot->generation = tbl->generation;
	slot_test_reply(tbl, slot, 7, 7);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid, 7U);
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, 7U);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&st->task));
	KUNIT_ASSERT_NOT_NULL(test, st->res.sr_slot);
	KUNIT_EXPECT_EQ(test, st->res.sr_slot->slot_nr, 4U);
	slot_test_put_table(tbl);
}

/* Guards a contract: a shrink differs in both server and max_slotid. */
static void slot_shrink_under_use_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 4);
	struct nfs4_slot *slot[4];
	int i;

	for (i = 0; i < 4; i++)
		slot[i] = slot_test_alloc(test, tbl);

	/* Slots above the new limit are in use, so the limit must wait. */
	slot_test_reply(tbl, slot[0], 3, 1);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid, 3U);
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, 3U);

	slot_test_free(tbl, slot[3]);
	slot_test_free(tbl, slot[2]);
	slot_test_reply(tbl, slot[0], 3, 1);
	KUNIT_EXPECT_EQ(test, tbl->server_highest_slotid, 1U);
	KUNIT_EXPECT_EQ(test, tbl->max_slotid, 1U);
	KUNIT_EXPECT_EQ(test, tbl->max_slots, 2U);
	slot_test_put_table(tbl);
}

/*
 * The hand-off nfs41_release_slot() uses.  Guards a contract: nothing in this
 * overlay's fixes changes the drain refusal.  The async task is never
 * started; it is left marked RUNNING with no work queued.
 */
static void slot_drain_with_waiters_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *normal = slot_test_task(test, 1, false);
	struct slot_test_task *privileged = slot_test_task(test, 2, true);
	struct nfs4_slot *held = slot_test_alloc(test, tbl);
	struct nfs4_slot *slot = slot_test_alloc(test, tbl);
	struct rpc_task *start = NULL;
	bool assigned;

	privileged->task.tk_flags |= RPC_TASK_ASYNC;
	set_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	slot_test_sleep(&tbl->slot_tbl_waitq, normal);
	slot_test_sleep(&tbl->slot_tbl_waitq, privileged);

	/* The privileged task gets the first slot released. */
	spin_lock(&tbl->slot_tbl_lock);
	assigned = nfs41_wake_and_assign_slot_deferred(tbl, slot, &start);
	spin_unlock(&tbl->slot_tbl_lock);
	KUNIT_EXPECT_TRUE(test, assigned);
	KUNIT_EXPECT_PTR_EQ(test, start, &privileged->task);
	KUNIT_EXPECT_PTR_EQ(test, privileged->res.sr_slot, slot);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&normal->task));

	/* The next release is refused for the normal task and freed. */
	start = NULL;
	spin_lock(&tbl->slot_tbl_lock);
	assigned = nfs41_wake_and_assign_slot_deferred(tbl, held, &start);
	if (!assigned)
		nfs4_free_slot(tbl, held);
	spin_unlock(&tbl->slot_tbl_lock);
	KUNIT_EXPECT_FALSE(test, assigned);
	KUNIT_EXPECT_NULL(test, start);
	KUNIT_EXPECT_TRUE(test, RPC_IS_QUEUED(&normal->task));
	KUNIT_EXPECT_NULL(test, normal->res.sr_slot);

	/* Ending the drain hands the free slot to the waiter. */
	clear_bit(NFS4_SLOT_TBL_DRAINING, &tbl->slot_tbl_state);
	spin_lock(&tbl->slot_tbl_lock);
	nfs41_wake_slot_table(tbl);
	spin_unlock(&tbl->slot_tbl_lock);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&normal->task));
	KUNIT_EXPECT_PTR_EQ(test, normal->res.sr_slot, held);
	slot_test_put_table(tbl);
}

static bool slot_test_take(struct rpc_task *task, void *data)
{
	return true;
}

static void slot_test_expect_order(struct kunit *test, struct rpc_wait_queue *q,
				   struct slot_test_task **order, int nr)
{
	int i;

	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_PTR_EQ(test, rpc_wake_up_first(q, slot_test_take, NULL),
				    &order[i]->task);
	KUNIT_EXPECT_EQ(test, q->qlen, 0U);
}

/* Serves the slot queue in arrival order; other priority queues still group. */
static void slot_queue_fifo_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *a1 = slot_test_task(test, 1, false);
	struct slot_test_task *a2 = slot_test_task(test, 1, false);
	struct slot_test_task *b1 = slot_test_task(test, 2, false);
	struct slot_test_task *c1 = slot_test_task(test, 1, false);
	struct slot_test_task *c2 = slot_test_task(test, 1, false);
	struct slot_test_task *d1 = slot_test_task(test, 2, false);
	struct rpc_wait_queue *grouped = kunit_kzalloc(test, sizeof(*grouped), GFP_KERNEL);
	struct slot_test_task *fifo_order[] = { a1, a2, b1 };
	struct slot_test_task *grouped_order[] = { c1, d1, c2 };

	slot_test_sleep(&tbl->slot_tbl_waitq, a1);
	slot_test_sleep(&tbl->slot_tbl_waitq, a2);
	slot_test_sleep(&tbl->slot_tbl_waitq, b1);
	slot_test_expect_order(test, &tbl->slot_tbl_waitq, fifo_order, 3);

	KUNIT_ASSERT_NOT_NULL(test, grouped);
	rpc_init_priority_wait_queue(grouped, "slot-test-grouped");
	slot_test_sleep(grouped, c1);
	slot_test_sleep(grouped, c2);
	slot_test_sleep(grouped, d1);
	slot_test_expect_order(test, grouped, grouped_order, 3);
	rpc_destroy_wait_queue(grouped);
	slot_test_put_table(tbl);
}

/* Guards a contract: FIFO applies within a level, so this holds without it. */
static void slot_queue_privileged_first_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 1);
	struct slot_test_task *normal = slot_test_task(test, 1, false);
	struct slot_test_task *privileged = slot_test_task(test, 2, true);
	struct slot_test_task *order[] = { privileged, normal };

	slot_test_sleep(&tbl->slot_tbl_waitq, normal);
	slot_test_sleep(&tbl->slot_tbl_waitq, privileged);
	slot_test_expect_order(test, &tbl->slot_tbl_waitq, order, 2);
	slot_test_put_table(tbl);
}

/*
 * The deferred hand-off of an async task: assigned, off the queue and with
 * RPC_TASK_QUEUED clear before the slot table lock is dropped, and left for
 * the caller to queue.  Sequential, so it shows the state later wakers see;
 * races themselves are for KCSAN and lockdep on a real kernel.  The task is
 * not passed to rpc_wake_up_finish_deferred(): rpciod would run it.
 */
static void slot_deferred_async_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *st = slot_test_task(test, 1, false);
	struct nfs4_slot *slot = slot_test_alloc(test, tbl);
	struct rpc_task *start = NULL;
	bool assigned;

	st->task.tk_flags |= RPC_TASK_ASYNC;
	slot_test_sleep(&tbl->slot_tbl_waitq, st);
	spin_lock(&tbl->slot_tbl_lock);
	assigned = nfs41_wake_and_assign_slot_deferred(tbl, slot, &start);
	spin_unlock(&tbl->slot_tbl_lock);

	KUNIT_EXPECT_TRUE(test, assigned);
	KUNIT_ASSERT_PTR_EQ(test, start, &st->task);
	KUNIT_EXPECT_PTR_EQ(test, st->res.sr_slot, slot);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&st->task));
	KUNIT_EXPECT_TRUE(test, test_bit(RPC_TASK_RUNNING, &st->task.tk_runstate));
	KUNIT_EXPECT_EQ(test, tbl->slot_tbl_waitq.qlen, 0U);

	/* A later waker finds nothing to do and does not touch the queue. */
	rpc_wake_up_queued_task(&tbl->slot_tbl_waitq, &st->task);
	KUNIT_EXPECT_EQ(test, tbl->slot_tbl_waitq.qlen, 0U);
	slot_test_put_table(tbl);
}

/* A sync task is woken under the lock and never handed to the caller. */
static void slot_deferred_sync_test(struct kunit *test)
{
	struct nfs4_slot_table *tbl = slot_test_table(test, 2);
	struct slot_test_task *st = slot_test_task(test, 1, false);
	struct nfs4_slot *slot = slot_test_alloc(test, tbl);
	struct rpc_task *start = NULL;
	bool assigned;

	slot_test_sleep(&tbl->slot_tbl_waitq, st);
	spin_lock(&tbl->slot_tbl_lock);
	assigned = nfs41_wake_and_assign_slot_deferred(tbl, slot, &start);
	spin_unlock(&tbl->slot_tbl_lock);

	KUNIT_EXPECT_TRUE(test, assigned);
	KUNIT_EXPECT_NULL(test, start);
	KUNIT_EXPECT_PTR_EQ(test, st->res.sr_slot, slot);
	KUNIT_EXPECT_FALSE(test, RPC_IS_QUEUED(&st->task));
	slot_test_put_table(tbl);
}

static struct kunit_case nfs4_slot_table_test_cases[] = {
	KUNIT_CASE(slot_noop_reply_test),
	KUNIT_CASE(slot_target_clause_test),
	KUNIT_CASE(slot_d_clause_test),
	KUNIT_CASE(slot_outlier_then_repeats_test),
	KUNIT_CASE(slot_server_clause_test),
	KUNIT_CASE(slot_max_clause_test),
	KUNIT_CASE(slot_low_outlier_repairs_max_test),
	KUNIT_CASE(slot_grow_under_use_test),
	KUNIT_CASE(slot_shrink_under_use_test),
	KUNIT_CASE(slot_drain_with_waiters_test),
	KUNIT_CASE(slot_queue_fifo_test),
	KUNIT_CASE(slot_queue_privileged_first_test),
	KUNIT_CASE(slot_deferred_async_test),
	KUNIT_CASE(slot_deferred_sync_test),
	{}
};

static struct kunit_suite nfs4_slot_table_test_suite = {
	.name = "nfs4-slot-table",
	.test_cases = nfs4_slot_table_test_cases,
};

kunit_test_suites(&localio_cpu_test_suite, &localio_copy_test_suite,
		  &nfs_grow_test_suite, &nfs4_slot_table_test_suite);
#else
kunit_test_suites(&localio_cpu_test_suite, &localio_copy_test_suite,
		  &nfs_grow_test_suite);
#endif

MODULE_DESCRIPTION("KUnit tests for the LOCALIO completion CPU choice, copy accounting, client transport growth and the NFSv4.1 slot table");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
