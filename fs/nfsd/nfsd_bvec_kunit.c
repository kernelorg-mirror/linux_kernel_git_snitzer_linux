// SPDX-License-Identifier: GPL-2.0-only

#include <kunit/test.h>

#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/completion.h>
#include <linux/errseq.h>
#include <linux/file.h>
#include <linux/iomap.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/magic.h>
#include <linux/mount.h>
#include <linux/pseudo_fs.h>
#include <linux/sizes.h>
#include <linux/bvec.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/nfs_dio.h>
#include <linux/pagemap.h>
#include <linux/shmem_fs.h>
#include <linux/sched/task.h>
#include <linux/sunrpc/svc.h>
#include <linux/sunrpc/svc_xprt.h>
#include <linux/sunrpc/svcsock.h>
#include <linux/sunrpc/xdr.h>
#include <linux/uio.h>
#include <net/checksum.h>

#include "cache.h"
#include "nfsd.h"
#include "nfsd_kunit_svc.h"
#include "vfs.h"
#include "xdr3.h"
#include "nfs3xdr_gen.h"
#include "filecache.h"

#define NFSD_BVEC_Q20_PAYLOAD_LEN	300U
#define NFSD_BVEC_Q20_HEAD_WORDS	7U
#define NFSD_BVEC_Q20_HEAD_LEN		(NFSD_BVEC_Q20_HEAD_WORDS * XDR_UNIT)

struct nfsd_bvec_wire_fixture {
	__be32			head[NFSD_BVEC_Q20_HEAD_WORDS];
	u8			payload[NFSD_BVEC_Q20_PAYLOAD_LEN];
	struct page		*legacy_page;
	struct page		*pages[2];
	struct bio_vec		bvec[2];
	struct xdr_buf		legacy;
	struct xdr_buf		authoritative;
};

struct nfsd_bvec_decode_context {
	struct svc_rqst		*rqstp;
	struct WRITE3args	*args;
	struct xdr_stream	stream;
};

#define NFSD_BVEC_TEST_PROGRAM	0x2000f4b3
#define NFSD_BVEC_TEST_VERSION	3

/* Its threads hold what nfsd's do; hidden, it never asks rpcbind. */
static const struct svc_version nfsd_bvec_test_version = {
	.vs_vers = NFSD_BVEC_TEST_VERSION,
	/* as nfs3proc.c's WRITE3args_wrapper, which the decoder fills */
	.vs_xdrsize = sizeof(struct WRITE3args) + sizeof(struct svc_fh),
	.vs_hidden = true,
};

static const struct svc_version *nfsd_bvec_test_versions[] = {
	[NFSD_BVEC_TEST_VERSION] = &nfsd_bvec_test_version,
};

static struct svc_program nfsd_bvec_test_program = {
	.pg_prog = NFSD_BVEC_TEST_PROGRAM,
	.pg_lovers = NFSD_BVEC_TEST_VERSION,
	.pg_hivers = NFSD_BVEC_TEST_VERSION,
	.pg_nvers = ARRAY_SIZE(nfsd_bvec_test_versions),
	.pg_vers = nfsd_bvec_test_versions,
	.pg_name = "nfsd-bvec-kunit",
	.pg_rpcbind_set = svc_generic_rpcbind_set,
};

static void nfsd_bvec_free_page(void *data)
{
	__free_page(data);
}

static struct page *nfsd_bvec_alloc_page(struct kunit *test)
{
	struct page *page = alloc_page(GFP_KERNEL);

	if (!page)
		return NULL;
	if (kunit_add_action_or_reset(test, nfsd_bvec_free_page, page))
		return NULL;
	return page;
}

static void nfsd_bvec_write(struct page *page, unsigned int offset,
			    const void *source, unsigned int length)
{
	void *address = kmap_local_page(page);

	memcpy(address + offset, source, length);
	kunmap_local(address);
}

static void nfsd_bvec_init_buf(struct xdr_buf *buf, void *head,
			       unsigned int head_len, unsigned int page_len)
{
	memset(buf, 0, sizeof(*buf));
	buf->head[0].iov_base = head;
	buf->head[0].iov_len = head_len;
	buf->page_len = page_len;
	buf->len = head_len + page_len;
	buf->buflen = buf->len;
}

static struct nfsd_bvec_wire_fixture *
nfsd_bvec_wire_fixture_alloc(struct kunit *test, unsigned int odd_split)
{
	struct nfsd_bvec_wire_fixture *fixture;
	__be32 *p;
	unsigned int i;

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	KUNIT_ASSERT_GT(test, odd_split, 0U);
	KUNIT_ASSERT_LT(test, odd_split, NFSD_BVEC_Q20_PAYLOAD_LEN);

	for (i = 0; i < ARRAY_SIZE(fixture->payload); i++)
		fixture->payload[i] = (u8)(i * 29U + 7U);

	p = fixture->head;
	*p++ = cpu_to_be32(XDR_UNIT);
	*p++ = cpu_to_be32(0x10203040);
	*p++ = cpu_to_be32(0x01020304);
	*p++ = cpu_to_be32(0x05060708);
	*p++ = cpu_to_be32(NFSD_BVEC_Q20_PAYLOAD_LEN);
	*p++ = cpu_to_be32(UNSTABLE);
	*p = cpu_to_be32(NFSD_BVEC_Q20_PAYLOAD_LEN);

	fixture->legacy_page = nfsd_bvec_alloc_page(test);
	KUNIT_ASSERT_NOT_NULL(test, fixture->legacy_page);
	nfsd_bvec_write(fixture->legacy_page, 13, fixture->payload,
			NFSD_BVEC_Q20_PAYLOAD_LEN);
	nfsd_bvec_init_buf(&fixture->legacy, fixture->head,
			   NFSD_BVEC_Q20_HEAD_LEN,
			   NFSD_BVEC_Q20_PAYLOAD_LEN);
	fixture->legacy.pages = &fixture->legacy_page;
	fixture->legacy.page_base = 13;
	fixture->legacy.page_mode = XDRBUF_PAGE_ARRAY;

	fixture->pages[0] = nfsd_bvec_alloc_page(test);
	fixture->pages[1] = nfsd_bvec_alloc_page(test);
	KUNIT_ASSERT_NOT_NULL(test, fixture->pages[0]);
	KUNIT_ASSERT_NOT_NULL(test, fixture->pages[1]);
	bvec_set_page(&fixture->bvec[0], fixture->pages[0], odd_split, 17);
	bvec_set_page(&fixture->bvec[1], fixture->pages[1],
		      NFSD_BVEC_Q20_PAYLOAD_LEN - odd_split, 31);
	nfsd_bvec_write(fixture->pages[0], 17, fixture->payload, odd_split);
	nfsd_bvec_write(fixture->pages[1], 31,
			fixture->payload + odd_split,
			NFSD_BVEC_Q20_PAYLOAD_LEN - odd_split);
	nfsd_bvec_init_buf(&fixture->authoritative, fixture->head,
			   NFSD_BVEC_Q20_HEAD_LEN,
			   NFSD_BVEC_Q20_PAYLOAD_LEN);
	fixture->authoritative.bvec = fixture->bvec;
	fixture->authoritative.bvec_count = ARRAY_SIZE(fixture->bvec);
	fixture->authoritative.page_mode = XDRBUF_PAGE_BVECS;

	return fixture;
}

static void
nfsd_bvec_decode_context_init(struct kunit *test,
			      struct nfsd_bvec_decode_context *context,
			      struct xdr_buf *buf)
{
	memset(context, 0, sizeof(*context));
	context->rqstp = nfsd_kunit_rqst(test);
	context->args = context->rqstp->rq_argp;
	xdr_init_decode(&context->stream, buf, buf->head[0].iov_base, NULL);
}

static bool
nfsd_bvec_decode_write(struct nfsd_bvec_decode_context *context)
{
	return nfs_svc_decode_WRITE3args(context->rqstp, &context->stream);
}

static void nfsd_bvec_decode_checksum_parity_test(struct kunit *test)
{
	static const unsigned int odd_splits[] = { 1, 3, 5 };
	__be32 scratch[RC_CSUMLEN / sizeof(__be32)];
	unsigned int case_index;

	nfsd_kunit_env_init(test, &nfsd_bvec_test_program);
	for (case_index = 0; case_index < ARRAY_SIZE(odd_splits);
	     case_index++) {
		struct nfsd_bvec_decode_context *authoritative_context;
		struct nfsd_bvec_decode_context *legacy_context;
		struct nfsd_bvec_wire_fixture *fixture;
		struct WRITE3args *authoritative_args;
		struct WRITE3args *legacy_args;
		const void *authoritative_fh;
		const void *legacy_fh;
		u8 *authoritative_payload;
		u8 *checksum_prefix;
		u8 *legacy_payload;
		size_t fh_size;
		size_t payload_len;
		__wsum actual;
		__wsum expected;
		bool decoded;

		kunit_info(test, "odd split %u", odd_splits[case_index]);
		fixture = nfsd_bvec_wire_fixture_alloc(test,
						       odd_splits[case_index]);
		legacy_context = kunit_kzalloc(test, sizeof(*legacy_context), GFP_KERNEL);
		authoritative_context = kunit_kzalloc(test,
						      sizeof(*authoritative_context),
						      GFP_KERNEL);
		legacy_payload = kunit_kmalloc(test, NFSD_BVEC_Q20_PAYLOAD_LEN, GFP_KERNEL);
		authoritative_payload = kunit_kmalloc(test,
						      NFSD_BVEC_Q20_PAYLOAD_LEN,
						      GFP_KERNEL);
		checksum_prefix = kunit_kmalloc(test, RC_CSUMLEN, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, legacy_context);
		KUNIT_ASSERT_NOT_NULL(test, authoritative_context);
		KUNIT_ASSERT_NOT_NULL(test, legacy_payload);
		KUNIT_ASSERT_NOT_NULL(test, authoritative_payload);
		KUNIT_ASSERT_NOT_NULL(test, checksum_prefix);

		nfsd_bvec_decode_context_init(test, legacy_context,
					      &fixture->legacy);
		legacy_args = legacy_context->args;
		decoded = nfsd_bvec_decode_write(legacy_context);
		KUNIT_ASSERT_TRUE(test, decoded);
		nfsd_bvec_decode_context_init(test, authoritative_context,
					      &fixture->authoritative);
		authoritative_args = authoritative_context->args;
		decoded = nfsd_bvec_decode_write(authoritative_context);
		KUNIT_ASSERT_TRUE(test, decoded);

		KUNIT_EXPECT_EQ(test, authoritative_args->offset,
				legacy_args->offset);
		KUNIT_EXPECT_EQ(test, authoritative_args->count,
				legacy_args->count);
		KUNIT_EXPECT_EQ(test, authoritative_args->stable,
				legacy_args->stable);
		KUNIT_EXPECT_EQ(test, authoritative_args->data.len, legacy_args->data.len);
		KUNIT_EXPECT_EQ(test, authoritative_args->file.data.len,
				legacy_args->file.data.len);
		authoritative_fh = authoritative_args->file.data.data;
		legacy_fh = legacy_args->file.data.data;
		fh_size = legacy_args->file.data.len;
		KUNIT_EXPECT_MEMEQ(test, authoritative_fh, legacy_fh, fh_size);

		KUNIT_ASSERT_EQ(test,
				read_bytes_from_xdr_buf(&legacy_args->data, 0,
							legacy_payload,
							legacy_args->data.len),
				0);
		KUNIT_ASSERT_EQ(test,
				read_bytes_from_xdr_buf(&authoritative_args->data,
							0,
							authoritative_payload,
							authoritative_args->data.len),
				0);
		payload_len = sizeof(fixture->payload);
		KUNIT_EXPECT_MEMEQ(test, legacy_payload, fixture->payload, payload_len);
		KUNIT_EXPECT_MEMEQ(test, authoritative_payload, legacy_payload, payload_len);

		memcpy(checksum_prefix, fixture->head, NFSD_BVEC_Q20_HEAD_LEN);
		memcpy(checksum_prefix + NFSD_BVEC_Q20_HEAD_LEN,
		       fixture->payload, RC_CSUMLEN - NFSD_BVEC_Q20_HEAD_LEN);
		expected = csum_partial(checksum_prefix, RC_CSUMLEN, 0);
		actual = nfsd_cache_csum(&fixture->legacy, 0,
					 fixture->legacy.len, scratch);
		KUNIT_EXPECT_EQ(test, (__force u32)actual, (__force u32)expected);
		actual = nfsd_cache_csum(&fixture->authoritative, 0,
					 fixture->authoritative.len, scratch);
		KUNIT_EXPECT_EQ(test, (__force u32)actual, (__force u32)expected);
	}
}

static void nfsd_bvec_decode_error_test(struct kunit *test)
{
	struct nfsd_bvec_decode_context *context;
	struct nfsd_bvec_wire_fixture *fixture;
	struct xdr_buf short_buf;
	bool decoded;

	nfsd_kunit_env_init(test, &nfsd_bvec_test_program);
	fixture = nfsd_bvec_wire_fixture_alloc(test, 3);
	context = kunit_kzalloc(test, sizeof(*context), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, context);

	/*
	 * The selected public decoder rejects an out-of-range stable_how;
	 * keep that provider behavior explicit while checking bvec errors.
	 */
	fixture->head[5] = cpu_to_be32(FILE_SYNC + 1);
	nfsd_bvec_decode_context_init(test, context, &fixture->authoritative);
	decoded = nfsd_bvec_decode_write(context);
	KUNIT_EXPECT_FALSE(test, decoded);
	fixture->head[5] = cpu_to_be32(UNSTABLE);

	/*
	 * A count that disagrees with the payload length decodes:
	 * nfsd3_proc_write() refuses it with NFS3ERR_INVAL.
	 */
	fixture->head[4] = cpu_to_be32(NFSD_BVEC_Q20_PAYLOAD_LEN - 1);
	nfsd_bvec_decode_context_init(test, context, &fixture->legacy);
	decoded = nfsd_bvec_decode_write(context);
	KUNIT_EXPECT_TRUE(test, decoded);
	KUNIT_EXPECT_NE(test, context->args->count, context->args->data.len);
	fixture->head[4] = cpu_to_be32(NFSD_BVEC_Q20_PAYLOAD_LEN);

	short_buf = fixture->authoritative;
	short_buf.page_len--;
	short_buf.len--;
	short_buf.buflen--;
	nfsd_bvec_decode_context_init(test, context, &short_buf);
	decoded = nfsd_bvec_decode_write(context);
	KUNIT_EXPECT_FALSE(test, decoded);
}


static char *dontcache_dir = "/var/tmp";
module_param(dontcache_dir, charp, 0444);
MODULE_PARM_DESC(dontcache_dir,
		 "directory on a file system with FOP_DONTCACHE, such as XFS");

static struct file *nfsd_bvec_dontcache;

/*
 * An unnamed file on a file system that does DONTCACHE: the file a WRITE
 * reaches nfs_dio_split() with, and nothing to clean up however the suite
 * ends.  Opened here because this runs in the task that loaded the module: a
 * test case runs in a kthread, which does not see the real root.
 */
static int nfsd_bvec_suite_init(struct kunit_suite *suite)
{
	nfsd_bvec_dontcache = filp_open(dontcache_dir, O_TMPFILE | O_RDWR, 0600);
	return 0;
}

static void nfsd_bvec_suite_exit(struct kunit_suite *suite)
{
	if (!IS_ERR(nfsd_bvec_dontcache))
		fput(nfsd_bvec_dontcache);
}

/*
 * The expected splits are written in pages: a file whose smallest folio is
 * larger would cut its ends elsewhere, which is a test of its own.
 */
static void nfsd_bvec_dio_file_check(struct kunit *test, struct file *file)
{
	if (mapping_min_folio_nrbytes(file->f_mapping) != PAGE_SIZE)
		kunit_skip(test, "%s: smallest folio is not a page",
			   file->f_inode->i_sb->s_id);
}

static struct file *nfsd_bvec_dontcache_file(struct kunit *test)
{
	struct file *file = nfsd_bvec_dontcache;

	if (IS_ERR(file))
		kunit_skip(test, "O_TMPFILE in %s: %ld", dontcache_dir,
			   PTR_ERR(file));
	nfsd_bvec_dio_file_check(test, file);
	if (!(file->f_op->fop_flags & FOP_DONTCACHE))
		kunit_skip(test, "%s (%s) does not do DONTCACHE", dontcache_dir,
			   file->f_inode->i_sb->s_type->name);
	return file;
}

static void nfsd_bvec_fput(void *data)
{
	fput(data);
}

/* A file on a file system that does not: tmpfs. */
static struct file *nfsd_bvec_plain_file(struct kunit *test)
{
	struct file *file;

	file = shmem_kernel_file_setup("nfsd_bvec_kunit", 0, EMPTY_VMA_FLAGS);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, nfsd_bvec_fput, file),
			0);
	nfsd_bvec_dio_file_check(test, file);
	KUNIT_ASSERT_FALSE(test, file->f_op->fop_flags & FOP_DONTCACHE);
	return file;
}

struct nfsd_bvec_dio_case {
	const char	*name;
	loff_t		position;
	unsigned long	total;
	u32		mem_align;
	u32		offset_align;
	u32		seg_boundary;
	fop_flags_t	fop_flags;
	unsigned int	nvecs;
	unsigned int	offsets[4];
	unsigned int	lengths[4];
	unsigned int	expected_nsegs;
	unsigned int	expected_direct_mask;
	unsigned int	expected_dontcache_mask;
	unsigned long	expected_counts[3];
};

static void nfsd_bvec_dio_segments_test(struct kunit *test)
{
	static const struct nfsd_bvec_dio_case cases[] = {
		{
			/*
			 * The fixed geometries below are whole pages, so that on any
			 * page size the write has a middle and the memory checks are
			 * what decides it: a write that holds no whole page is
			 * buffered before they are consulted.
			 */
			.name = "aligned-first-middle-last",
			.total = 2 * PAGE_SIZE,
			.mem_align = 512,
			.offset_align = 512,
			.nvecs = 3,
			.lengths = { PAGE_SIZE, PAGE_SIZE - 512, 512 },
			.expected_nsegs = 1,
			.expected_direct_mask = BIT(0),
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			.name = "later-offset-misaligned",
			.total = 2 * PAGE_SIZE,
			.mem_align = 512,
			.offset_align = 512,
			.nvecs = 3,
			.offsets = { 0, 1, 0 },
			.lengths = { PAGE_SIZE, PAGE_SIZE - 512, 512 },
			.expected_nsegs = 1,
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			.name = "later-length-misaligned",
			.total = 2 * PAGE_SIZE,
			.mem_align = 512,
			.offset_align = 512,
			.nvecs = 3,
			.lengths = { PAGE_SIZE, PAGE_SIZE - 513, 513 },
			.expected_nsegs = 1,
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			/*
			 * A misaligned write whose direct middle is smaller
			 * than the misaligned-split gate (one page, under a
			 * gate of two) must not be split: one buffered segment.
			 */
			.name = "small-middle-below-misaligned-gate",
			.position = 128,
			.total = 2 * PAGE_SIZE,
			.mem_align = 512,
			.offset_align = 512,
			.nvecs = 3,
			.offsets = { 128, 0, 0 },
			.lengths = { PAGE_SIZE - 128, PAGE_SIZE, 128 },
			.expected_nsegs = 1,
			.expected_counts = { 2 * PAGE_SIZE },
		},		{
			/*
			 * Both ends misaligned: each buffered end runs to the
			 * page boundary inside the write, not to the 512-byte
			 * one, so the middle is whole pages.  Two pages are at
			 * the misaligned-split gate, so the write is split.
			 */
			.name = "buffered-prefix-direct-middle-buffered-suffix",
			.position = 128,
			.total = 3 * PAGE_SIZE + 512,
			.mem_align = 512,
			.offset_align = 512,
			.nvecs = 4,
			.offsets = { 128, 0, 0, 0 },
			.lengths = { PAGE_SIZE - 128, PAGE_SIZE, PAGE_SIZE, 640 },
			.expected_nsegs = 3,
			.expected_direct_mask = BIT(1),
			.expected_counts = { PAGE_SIZE - 128, 2 * PAGE_SIZE, 640 },
		},
		{
			.name = "no-memory-alignment",
			.total = 4096,
			.offset_align = 512,
			.nvecs = 1,
			.lengths = { 4096 },
			.expected_nsegs = 1,
			.expected_counts = { 4096 },
		},
		{
			.name = "no-memory-alignment-dontcache",
			.total = 4096,
			.offset_align = 512,
			.fop_flags = FOP_DONTCACHE,
			.nvecs = 1,
			.lengths = { 4096 },
			.expected_nsegs = 1,
			.expected_dontcache_mask = BIT(0),
			.expected_counts = { 4096 },
		},
		{
			.name = "later-offset-misaligned-dontcache",
			.total = 2 * PAGE_SIZE,
			.mem_align = 512,
			.offset_align = 512,
			.fop_flags = FOP_DONTCACHE,
			.nvecs = 3,
			.offsets = { 0, 1, 0 },
			.lengths = { PAGE_SIZE, PAGE_SIZE - 512, 512 },
			.expected_nsegs = 1,
			.expected_dontcache_mask = BIT(0),
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			/*
			 * Interior discontinuities (fragments ending mid-page)
			 * at logical-block-aligned payload positions: the
			 * block stack can split there, so direct I/O stands.
			 * mem_align is smaller than offset_align, as on NVMe
			 * (dma_alignment=3, lbs=512).
			 */
			.name = "discontinuity-aligned-direct",
			.total = 2 * PAGE_SIZE,
			.mem_align = 4,
			.offset_align = 512,
			.nvecs = 3,
			.lengths = { PAGE_SIZE - 512, 512, PAGE_SIZE },
			.expected_nsegs = 1,
			.expected_direct_mask = BIT(0),
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			/*
			 * A discontinuity four bytes short of a page is not at
			 * a logical-block multiple: a forced split there would
			 * strand a sub-sector residue and the block stack
			 * would reject the bio, so the gate must demote the
			 * segment to buffered.
			 */
			.name = "discontinuity-misaligned-buffered",
			.total = 2 * PAGE_SIZE,
			.mem_align = 4,
			.offset_align = 512,
			.nvecs = 3,
			.lengths = { PAGE_SIZE - 4, 4, PAGE_SIZE },
			.expected_nsegs = 1,
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			.name = "discontinuity-misaligned-dontcache",
			.total = 2 * PAGE_SIZE,
			.mem_align = 4,
			.offset_align = 512,
			.fop_flags = FOP_DONTCACHE,
			.nvecs = 3,
			.lengths = { PAGE_SIZE - 4, 4, PAGE_SIZE },
			.expected_nsegs = 1,
			.expected_dontcache_mask = BIT(0),
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			.name = "short-write",
			.total = 511,
			.mem_align = 512,
			.offset_align = 512,
			.nvecs = 1,
			.lengths = { 511 },
			.expected_nsegs = 1,
			.expected_counts = { 511 },
		},
		{
			/*
			 * A device with no segment boundary takes the mid-page
			 * joint that discontinuity-misaligned-buffered demotes.
			 */
			.name = "no-boundary-mid-page-joint-direct",
			.total = 2 * PAGE_SIZE,
			.mem_align = 4,
			.offset_align = 512,
			.seg_boundary = NFS_DIO_SEG_BOUNDARY_NONE,
			.nvecs = 3,
			.lengths = { PAGE_SIZE - 4, 4, PAGE_SIZE },
			.expected_nsegs = 1,
			.expected_direct_mask = BIT(0),
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			/* TCP-segment geometry: fragments start mid-page */
			.name = "no-boundary-tcp-segments-direct",
			.total = PAGE_SIZE,
			.mem_align = 4,
			.offset_align = 512,
			.seg_boundary = NFS_DIO_SEG_BOUNDARY_NONE,
			.nvecs = 3,
			.offsets = { 0, 2048, 512 },
			.lengths = { 1448, 1448, PAGE_SIZE - 2896 },
			.expected_nsegs = 1,
			.expected_direct_mask = BIT(0),
			.expected_counts = { PAGE_SIZE },
		},
		{
			.name = "default-boundary-tcp-segments-buffered",
			.total = PAGE_SIZE,
			.mem_align = 4,
			.offset_align = 512,
			.nvecs = 3,
			.offsets = { 0, 2048, 512 },
			.lengths = { 1448, 1448, PAGE_SIZE - 2896 },
			.expected_nsegs = 1,
			.expected_counts = { PAGE_SIZE },
		},
		{
			/* no boundary does not relax memory alignment */
			.name = "no-boundary-2-byte-fragment-buffered",
			.total = 2 * PAGE_SIZE,
			.mem_align = 4,
			.offset_align = 512,
			.seg_boundary = NFS_DIO_SEG_BOUNDARY_NONE,
			.nvecs = 3,
			.lengths = { PAGE_SIZE - 2, 2, PAGE_SIZE },
			.expected_nsegs = 1,
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			/*
			 * Joints on 4 KiB multiples, the first at payload byte
			 * 3996, not a logical-block multiple: a 4096-byte
			 * boundary admits them on every page size.
			 */
			.name = "boundary-4096-joint-on-boundary-direct",
			.total = 2 * PAGE_SIZE,
			.mem_align = 4,
			.offset_align = 512,
			.seg_boundary = 4096,
			.nvecs = 3,
			.offsets = { 100, 0, 0 },
			.lengths = { 3996, PAGE_SIZE, PAGE_SIZE - 3996 },
			.expected_nsegs = 1,
			.expected_direct_mask = BIT(0),
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			/* the page-sized default admits them only on 4 KiB pages */
			.name = "default-boundary-joint-on-4096",
			.total = 2 * PAGE_SIZE,
			.mem_align = 4,
			.offset_align = 512,
			.nvecs = 3,
			.offsets = { 100, 0, 0 },
			.lengths = { 3996, PAGE_SIZE, PAGE_SIZE - 3996 },
			.expected_nsegs = 1,
			.expected_direct_mask = PAGE_SIZE == 4096 ? BIT(0) : 0,
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			.name = "boundary-4096-mid-page-joint-buffered",
			.total = 2 * PAGE_SIZE,
			.mem_align = 4,
			.offset_align = 512,
			.seg_boundary = 4096,
			.nvecs = 3,
			.lengths = { PAGE_SIZE - 4, 4, PAGE_SIZE },
			.expected_nsegs = 1,
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			/*
			 * A boundary larger than a page makes the page joint
			 * of a page-tiled payload a gap, at a position that is
			 * not an offset_align multiple.
			 */
			.name = "boundary-above-page-page-tiled-buffered",
			.total = 2 * PAGE_SIZE,
			.mem_align = 4,
			.offset_align = 2 * PAGE_SIZE,
			.seg_boundary = 2 * PAGE_SIZE,
			.nvecs = 2,
			.lengths = { PAGE_SIZE, PAGE_SIZE },
			.expected_nsegs = 1,
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			.name = "default-boundary-page-tiled-direct",
			.total = 2 * PAGE_SIZE,
			.mem_align = 4,
			.offset_align = 2 * PAGE_SIZE,
			.nvecs = 2,
			.lengths = { PAGE_SIZE, PAGE_SIZE },
			.expected_nsegs = 1,
			.expected_direct_mask = BIT(0),
			.expected_counts = { 2 * PAGE_SIZE },
		},
		{
			/*
			 * The prefix runs to the page boundary, so the middle
			 * starts PAGE_SIZE - 128 bytes into bvec[0], whose
			 * mid-page end is a joint at middle byte 100, not an
			 * offset_align multiple: no boundary admits it.
			 */
			.name = "skipped-first-no-boundary-mid-page-joint-direct",
			.position = 128,
			.total = 3 * PAGE_SIZE - 28,
			.mem_align = 4,
			.offset_align = 512,
			.seg_boundary = NFS_DIO_SEG_BOUNDARY_NONE,
			.nvecs = 3,
			.lengths = { PAGE_SIZE - 28, PAGE_SIZE, PAGE_SIZE },
			.expected_nsegs = 3,
			.expected_direct_mask = BIT(1),
			.expected_counts = { PAGE_SIZE - 128, 2 * PAGE_SIZE, 100 },
		},
		{
			.name = "skipped-first-boundary-4096-mid-page-joint-buffered",
			.position = 128,
			.total = 3 * PAGE_SIZE - 28,
			.mem_align = 4,
			.offset_align = 512,
			.seg_boundary = 4096,
			.nvecs = 3,
			.lengths = { PAGE_SIZE - 28, PAGE_SIZE, PAGE_SIZE },
			.expected_nsegs = 1,
			.expected_counts = { 3 * PAGE_SIZE - 28 },
		},
		{
			.name = "skipped-first-default-boundary-mid-page-joint-buffered",
			.position = 128,
			.total = 3 * PAGE_SIZE - 28,
			.mem_align = 4,
			.offset_align = 512,
			.nvecs = 3,
			.lengths = { PAGE_SIZE - 28, PAGE_SIZE, PAGE_SIZE },
			.expected_nsegs = 1,
			.expected_counts = { 3 * PAGE_SIZE - 28 },
		},
		{
			/*
			 * bvec[0] (offset 100) ends on a page boundary, a
			 * 4 KiB multiple on any page size, so its joint at
			 * middle byte 28 is no gap under a 4096-byte boundary;
			 * counting the PAGE_SIZE - 128 skipped bytes into its
			 * end would make it one.
			 */
			.name = "skipped-first-boundary-4096-joint-on-boundary-direct",
			.position = 128,
			.total = 3 * PAGE_SIZE - 100,
			.mem_align = 4,
			.offset_align = 512,
			.seg_boundary = 4096,
			.nvecs = 3,
			.offsets = { 100, 0, 0 },
			.lengths = { PAGE_SIZE - 100, PAGE_SIZE, PAGE_SIZE },
			.expected_nsegs = 3,
			.expected_direct_mask = BIT(1),
			.expected_counts = { PAGE_SIZE - 128, 2 * PAGE_SIZE, 28 },
		},
		{
			/*
			 * A misaligned start with DONTCACHE: the prefix is cut
			 * at the page boundary and claims its shared page.
			 * The direct middle carries DONTCACHE too, for a file
			 * system that falls back to buffered I/O.
			 */
			.name = "dontcache-misaligned-start-cut-at-page",
			.position = 128,
			.total = 3 * PAGE_SIZE - 128,
			.mem_align = 512,
			.offset_align = 512,
			.fop_flags = FOP_DONTCACHE,
			.nvecs = 3,
			.offsets = { 128, 0, 0 },
			.lengths = { PAGE_SIZE - 128, PAGE_SIZE, PAGE_SIZE },
			.expected_nsegs = 2,
			.expected_direct_mask = BIT(1),
			.expected_dontcache_mask = BIT(0) | BIT(1),
			.expected_counts = { PAGE_SIZE - 128, 2 * PAGE_SIZE },
		},
		{
			/* The cut does not depend on DONTCACHE. */
			.name = "cached-misaligned-start-cut-at-page",
			.position = 128,
			.total = 3 * PAGE_SIZE - 128,
			.mem_align = 512,
			.offset_align = 512,
			.nvecs = 3,
			.offsets = { 128, 0, 0 },
			.lengths = { PAGE_SIZE - 128, PAGE_SIZE, PAGE_SIZE },
			.expected_nsegs = 2,
			.expected_direct_mask = BIT(1),
			.expected_counts = { PAGE_SIZE - 128, 2 * PAGE_SIZE },
		},
		{
			/* A misaligned end: the suffix starts on a page boundary. */
			.name = "dontcache-misaligned-end-cut-at-page",
			.total = 2 * PAGE_SIZE + 640,
			.mem_align = 512,
			.offset_align = 512,
			.fop_flags = FOP_DONTCACHE,
			.nvecs = 3,
			.lengths = { PAGE_SIZE, PAGE_SIZE, 640 },
			.expected_nsegs = 2,
			.expected_direct_mask = BIT(0),
			.expected_dontcache_mask = BIT(0) | BIT(1),
			.expected_counts = { 2 * PAGE_SIZE, 640 },
		},
		{
			.name = "cached-misaligned-end-cut-at-page",
			.total = 2 * PAGE_SIZE + 640,
			.mem_align = 512,
			.offset_align = 512,
			.nvecs = 3,
			.lengths = { PAGE_SIZE, PAGE_SIZE, 640 },
			.expected_nsegs = 2,
			.expected_direct_mask = BIT(0),
			.expected_counts = { 2 * PAGE_SIZE, 640 },
		},
		{
			/*
			 * Both ends are offset_align multiples inside one file
			 * system block (a page, on shmem).  An end is aligned
			 * only on a block too, so the write has no whole block
			 * to go direct and is one buffered segment.
			 */
			.name = "dontcache-sector-ends-in-one-block-buffered",
			.position = 512,
			.total = 1024,
			.mem_align = 512,
			.offset_align = 512,
			.fop_flags = FOP_DONTCACHE,
			.nvecs = 1,
			.offsets = { 512 },
			.lengths = { 1024 },
			.expected_nsegs = 1,
			.expected_dontcache_mask = BIT(0),
			.expected_counts = { 1024 },
		},
		{
			/*
			 * Each end is cut on its own: the start, an offset_align
			 * multiple inside a block, has a prefix to the block
			 * boundary, and the misaligned end is cut back to one.
			 */
			.name = "dontcache-sector-start-misaligned-end",
			.position = 512,
			.total = 3 * PAGE_SIZE + 128,
			.mem_align = 512,
			.offset_align = 512,
			.fop_flags = FOP_DONTCACHE,
			.nvecs = 4,
			.offsets = { 512, 0, 0, 0 },
			.lengths = { PAGE_SIZE - 512, PAGE_SIZE, PAGE_SIZE, 640 },
			.expected_nsegs = 3,
			.expected_direct_mask = BIT(1),
			.expected_dontcache_mask = BIT(0) | BIT(1) | BIT(2),
			.expected_counts = { PAGE_SIZE - 512, 2 * PAGE_SIZE, 640 },
		},
		{
			/*
			 * An end that is an offset_align multiple inside a block
			 * is not aligned: the middle stops at the block boundary
			 * and the rest is a buffered suffix.
			 */
			.name = "dontcache-sector-end-in-block-suffix",
			.total = 2 * PAGE_SIZE + 512,
			.mem_align = 512,
			.offset_align = 512,
			.fop_flags = FOP_DONTCACHE,
			.nvecs = 3,
			.lengths = { PAGE_SIZE, PAGE_SIZE, 512 },
			.expected_nsegs = 2,
			.expected_direct_mask = BIT(0),
			.expected_dontcache_mask = BIT(0) | BIT(1),
			.expected_counts = { 2 * PAGE_SIZE, 512 },
		},
		{
			/*
			 * A misaligned write with no whole page inside it: the
			 * two cuts meet, there is no middle, and the single
			 * buffered segment is exactly the write.
			 */
			.name = "dontcache-misaligned-no-whole-page",
			.position = 128,
			.total = PAGE_SIZE,
			.mem_align = 512,
			.offset_align = 512,
			.fop_flags = FOP_DONTCACHE,
			.nvecs = 2,
			.offsets = { 128, 0 },
			.lengths = { PAGE_SIZE - 128, 128 },
			.expected_nsegs = 1,
			.expected_dontcache_mask = BIT(0),
			.expected_counts = { PAGE_SIZE },
		},
		{
			/*
			 * The layout a direct-write bounce produces: page-tiled
			 * from the file position's in-page offset.  Under a
			 * 4096-byte boundary (PRP) and 512-byte memory alignment
			 * the misaligned start is cut at the page boundary and
			 * the whole-page middle goes direct.
			 */
			.name = "bounce-layout-direct",
			.position = 3000,
			.total = 3 * PAGE_SIZE - 3000,
			.mem_align = 512,
			.offset_align = 512,
			.seg_boundary = 4096,
			.nvecs = 3,
			.offsets = { 3000, 0, 0 },
			.lengths = { PAGE_SIZE - 3000, PAGE_SIZE, PAGE_SIZE },
			.expected_nsegs = 2,
			.expected_direct_mask = BIT(1),
			.expected_counts = { PAGE_SIZE - 3000, 2 * PAGE_SIZE },
		},
	};
	struct file *dontcache_file = nfsd_bvec_dontcache_file(test);
	struct file *plain_file = nfsd_bvec_plain_file(test);
	unsigned int case_index;

	for (case_index = 0; case_index < ARRAY_SIZE(cases); case_index++) {
		const struct nfsd_bvec_dio_case *test_case = &cases[case_index];
		struct file *file = test_case->fop_flags & FOP_DONTCACHE ?
				    dontcache_file : plain_file;
		struct nfs_dio_split split = {};
		struct nfs_dio_seg *segments = split.segs;
		struct bio_vec bvec[4] = {};
		/*
		 * The policy nfsd_write_dio_iters_init() hands the split for
		 * this file with direct_misaligned_min_bytes at two pages, its
		 * default on 4 KiB pages, and direct_misaligned_dontcache set.
		 */
		const struct nfs_dio_policy policy = {
			.mem_align = test_case->mem_align,
			.offset_align = test_case->offset_align,
			.seg_boundary = test_case->seg_boundary,
			.min_middle_bytes = 2 * PAGE_SIZE,
			.dontcache = true,
		};
		unsigned long consumed = 0;
		unsigned int segment_index;
		unsigned int vector_index;
		unsigned int nvecs = test_case->nvecs;
		unsigned int nsegs;
		unsigned long total = test_case->total;
		u8 *actual;
		u8 *source;

		kunit_info(test, "%s", test_case->name);
		source = kunit_kmalloc(test, test_case->total, GFP_KERNEL);
		actual = kunit_kmalloc(test, test_case->total, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, source);
		KUNIT_ASSERT_NOT_NULL(test, actual);
		for (vector_index = 0; vector_index < test_case->total;
		     vector_index++)
			source[vector_index] = (u8)(vector_index * 17U + 3U);

		for (vector_index = 0; vector_index < test_case->nvecs;
		     vector_index++) {
			struct page *page = nfsd_bvec_alloc_page(test);

			KUNIT_ASSERT_NOT_NULL(test, page);
			bvec_set_page(&bvec[vector_index], page,
				      test_case->lengths[vector_index],
				      test_case->offsets[vector_index]);
			nfsd_bvec_write(page, test_case->offsets[vector_index],
					source + consumed,
					test_case->lengths[vector_index]);
			consumed += test_case->lengths[vector_index];
		}
		KUNIT_ASSERT_EQ(test, consumed, test_case->total);

		nfs_dio_split(file, &policy, ITER_SOURCE, bvec, nvecs,
			      test_case->position, total, IOCB_DSYNC, &split);
		nsegs = split.nsegs;
		KUNIT_EXPECT_EQ(test, nsegs, test_case->expected_nsegs);
		if (nsegs != test_case->expected_nsegs)
			continue;

		consumed = 0;
		for (segment_index = 0; segment_index < nsegs;
		     segment_index++) {
			struct iov_iter iter = segments[segment_index].iter;
			unsigned long expected =
				test_case->expected_counts[segment_index];
			bool direct;
			bool expected_direct;
			bool dontcache;
			bool expected_dontcache;
			int base_flags;
			size_t copied;

			KUNIT_EXPECT_EQ(test, iov_iter_count(&iter), expected);
			direct = segments[segment_index].flags & IOCB_DIRECT;
			expected_direct = test_case->expected_direct_mask &
					  BIT(segment_index);
			KUNIT_EXPECT_EQ(test, direct, expected_direct);
			dontcache = segments[segment_index].flags &
				    IOCB_DONTCACHE;
			expected_dontcache = test_case->expected_dontcache_mask &
					     BIT(segment_index);
			KUNIT_EXPECT_EQ(test, dontcache, expected_dontcache);
			/*
			 * The buffered ends of a split write need no
			 * serialisation beyond the folio lock
			 * (IOCB_NOSERIAL); the direct middle does not have
			 * it, nor does a write issued as one buffered segment.
			 */
			base_flags = segments[segment_index].flags &
				     ~(IOCB_DIRECT | IOCB_DONTCACHE);
			KUNIT_EXPECT_EQ(test, base_flags,
					IOCB_DSYNC |
					(!direct && nsegs > 1 ?
					 IOCB_NOSERIAL : 0));
			copied = copy_from_iter(actual, expected, &iter);
			KUNIT_ASSERT_EQ(test, copied, expected);
			KUNIT_EXPECT_MEMEQ(test, actual, source + consumed, expected);
			consumed += expected;
		}
		KUNIT_EXPECT_EQ(test, consumed, test_case->total);
	}
}

/* Only a misaligned split that a page-tiled copy can fix bounces. */
static void nfsd_bvec_dio_bounce_trigger_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_MEM_MISALIGNED, 512, 512, 0));
	KUNIT_EXPECT_TRUE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_MEM_MISALIGNED, 4, 512,
				NFS_DIO_SEG_BOUNDARY_NONE));
	KUNIT_EXPECT_TRUE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_MEM_MISALIGNED, 512, PAGE_SIZE,
				PAGE_SIZE));
	/* Aligned payloads and the other exits stay as they are. */
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_DIRECT, 512, 512, 0));
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_NO_ALIGNMENT, 512, 512, 0));
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_TOO_SMALL, 512, 512, 0));
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_NO_MIDDLE, 512, 512, 0));
	/* No alignment advertised, or one a page-tiled copy cannot meet. */
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_MEM_MISALIGNED, 0, 512, 0));
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_MEM_MISALIGNED, 512, 0, 0));
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_MEM_MISALIGNED, 4096, 512, 0));
	/* A memory alignment above PAGE_SIZE is never met by whole pages. */
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_MEM_MISALIGNED, 2 * PAGE_SIZE,
				2 * PAGE_SIZE, 0));
	/* Nor a joint boundary above PAGE_SIZE with a larger offset alignment. */
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_MEM_MISALIGNED, 512, 2 * PAGE_SIZE,
				2 * PAGE_SIZE));
	KUNIT_EXPECT_TRUE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_MEM_MISALIGNED, 512, 2 * PAGE_SIZE,
				NFS_DIO_SEG_BOUNDARY_NONE));
	/* A joint off an offset_align multiple: the page-tiled copy has none. */
	KUNIT_EXPECT_TRUE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_GAP_MISALIGNED, 512, 512, PAGE_SIZE));
	KUNIT_EXPECT_TRUE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_GAP_MISALIGNED, 4, 512, PAGE_SIZE));
	/* The same guards as for a memory-misaligned split. */
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_GAP_MISALIGNED, 0, 512, PAGE_SIZE));
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_GAP_MISALIGNED, 4096, 512, PAGE_SIZE));
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_GAP_MISALIGNED, 512, 2 * PAGE_SIZE,
				2 * PAGE_SIZE));
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_GAP_MISALIGNED, 512, 0, PAGE_SIZE));
	KUNIT_EXPECT_FALSE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_GAP_MISALIGNED, 2 * PAGE_SIZE,
				2 * PAGE_SIZE, PAGE_SIZE));
	/* Page joints off an offset_align multiple are no gap at this boundary. */
	KUNIT_EXPECT_TRUE(test, nfsd_write_dio_bounce_helps(
				NFS_DIO_GAP_MISALIGNED, 512, 2 * PAGE_SIZE,
				PAGE_SIZE));
	/*
	 * The alignment the layout is held to: the offset alignment when
	 * every page joint is a discontinuity, else the memory alignment.
	 */
	KUNIT_EXPECT_EQ(test, nfsd_write_dio_bounce_align(4, 512, 2 * PAGE_SIZE),
			512U);
	KUNIT_EXPECT_EQ(test, nfsd_write_dio_bounce_align(512, 512,
							  2 * PAGE_SIZE), 512U);
	KUNIT_EXPECT_EQ(test, nfsd_write_dio_bounce_align(4, 512, PAGE_SIZE), 4U);
	KUNIT_EXPECT_EQ(test, nfsd_write_dio_bounce_align(4, 512, 0), 4U);
	KUNIT_EXPECT_EQ(test, nfsd_write_dio_bounce_align(4, 512,
				NFS_DIO_SEG_BOUNDARY_NONE), 4U);
}

static void nfsd_bvec_dio_seg_boundary_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, nfs_dio_seg_boundary(false, 0), 0U);
	KUNIT_EXPECT_EQ(test, nfs_dio_seg_boundary(false, 4096), 0U);
	KUNIT_EXPECT_EQ(test, nfs_dio_seg_boundary(true, 0),
			NFS_DIO_SEG_BOUNDARY_NONE);
	KUNIT_EXPECT_EQ(test, nfs_dio_seg_boundary(true, 4096), 4096U);
	KUNIT_EXPECT_EQ(test, nfs_dio_seg_boundary(true, 65536), 65536U);
	KUNIT_EXPECT_EQ(test, nfs_dio_seg_boundary(true, 3000), 0U);

	/* what the split enforces, and the tracepoint reports */
	KUNIT_EXPECT_EQ(test, nfs_dio_joint_boundary(0), (u32)PAGE_SIZE);
	KUNIT_EXPECT_EQ(test,
			nfs_dio_joint_boundary(NFS_DIO_SEG_BOUNDARY_NONE), 0U);
	KUNIT_EXPECT_EQ(test, nfs_dio_joint_boundary(4096), 4096U);
	KUNIT_EXPECT_EQ(test, nfs_dio_joint_boundary(2 * PAGE_SIZE),
			(u32)(2 * PAGE_SIZE));
}

/*
 * Which of its dispositions the split reports for a payload refused direct
 * I/O, as the nfsd_write_dio_* tracepoints show it: a fragment that breaks
 * the memory alignment is NFS_DIO_MEM_MISALIGNED, an interior gap at an
 * offset that is not an offset_align multiple is NFS_DIO_GAP_MISALIGNED, on
 * a device whose segment boundary makes it a gap at all.
 */
static void nfsd_bvec_dio_disposition_test(struct kunit *test)
{
	static const struct {
		const char	*name;
		u32		seg_boundary;
		unsigned int	nvecs;
		unsigned int	lengths[3];
		enum nfs_dio_disposition expected;
	} cases[] = {
		{ "contiguous", 0, 2, { PAGE_SIZE, PAGE_SIZE },
		  NFS_DIO_DIRECT },
		{ "fragment-off-mem-align", 0, 3,
		  { PAGE_SIZE, PAGE_SIZE - 100, 100 }, NFS_DIO_MEM_MISALIGNED },
		{ "gap-off-offset-align", 0, 3,
		  { PAGE_SIZE, 512, PAGE_SIZE - 512 }, NFS_DIO_GAP_MISALIGNED },
		{ "gap-on-offset-align", 0, 3,
		  { PAGE_SIZE, 1024, PAGE_SIZE - 1024 }, NFS_DIO_DIRECT },
		{ "gap-off-offset-align-no-boundary", NFS_DIO_SEG_BOUNDARY_NONE,
		  3, { PAGE_SIZE, 512, PAGE_SIZE - 512 }, NFS_DIO_DIRECT },
	};
	struct file *file = nfsd_bvec_plain_file(test);
	unsigned int case_index;

	for (case_index = 0; case_index < ARRAY_SIZE(cases); case_index++) {
		const struct nfs_dio_policy policy = {
			.mem_align = 512,
			.offset_align = 1024,
			.seg_boundary = cases[case_index].seg_boundary,
		};
		struct nfs_dio_split split = {};
		struct bio_vec bvec[3] = {};
		unsigned int vector_index;
		bool direct;

		kunit_info(test, "%s", cases[case_index].name);
		for (vector_index = 0; vector_index < cases[case_index].nvecs;
		     vector_index++) {
			struct page *page = nfsd_bvec_alloc_page(test);

			KUNIT_ASSERT_NOT_NULL(test, page);
			bvec_set_page(&bvec[vector_index], page,
				      cases[case_index].lengths[vector_index], 0);
		}

		nfs_dio_split(file, &policy, ITER_SOURCE, bvec,
			      cases[case_index].nvecs, 0, 2 * PAGE_SIZE, 0,
			      &split);
		KUNIT_EXPECT_EQ(test, split.disposition,
				cases[case_index].expected);
		KUNIT_ASSERT_EQ(test, split.nsegs, 1U);
		direct = split.segs[0].flags & IOCB_DIRECT;
		KUNIT_EXPECT_EQ(test, direct,
				cases[case_index].expected == NFS_DIO_DIRECT);
		KUNIT_EXPECT_EQ(test, iov_iter_count(&split.segs[0].iter),
				2 * PAGE_SIZE);
	}
}

static void nfsd_bvec_proc_dispatch_parity_test(struct kunit *test)
{
	static const struct svc_procedure procedures[2] = {
		[1] = {
			.pc_argzero = sizeof(u32),
			.pc_ressize = sizeof(u32),
			.pc_xdr_bvec = true,
		},
	};
	static const struct svc_version version = {
		.vs_vers = 3,
		.vs_nproc = ARRAY_SIZE(procedures),
		.vs_proc = procedures,
	};
	static const struct svc_version *versions[4] = {
		[3] = &version,
	};
	static const struct svc_program program = {
		.pg_nvers = ARRAY_SIZE(versions),
		.pg_vers = versions,
	};
	static const struct svc_program empty_program;
	static const struct {
		const struct svc_program *program;
		u32 version;
		u32 procedure;
		__be32 expected;
		const struct svc_procedure *expected_procedure;
	} cases[] = {
		{ &program, 3, 1, rpc_success, &procedures[1] },
		{ &empty_program, 0, 0, rpc_prog_mismatch, NULL },
		{ &program, 2, 0, rpc_prog_mismatch, NULL },
		{ &program, 4, 0, rpc_prog_mismatch, NULL },
		{ &program, 3, 2, rpc_proc_unavail, NULL },
	};
	struct svc_rqst *rqst;
	unsigned int case_index;
	u32 *argument, *response;

	nfsd_kunit_env_init(test, &nfsd_bvec_test_program);
	rqst = nfsd_kunit_rqst(test);
	argument = rqst->rq_argp;
	response = rqst->rq_resp;

	for (case_index = 0; case_index < ARRAY_SIZE(cases); case_index++) {
		const struct svc_program *case_program = cases[case_index].program;
		const struct svc_procedure *procedure = ERR_PTR(-EUCLEAN);
		const struct svc_version *found_version = ERR_PTR(-EUCLEAN);
		const struct svc_procedure *sentinel = &procedures[0];
		struct svc_process_info *process;
		__be32 lookup_status;
		__be32 dispatch_status;

		process = kunit_kzalloc(test, sizeof(*process), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, process);
		rqst->rq_procinfo = sentinel;
		rqst->rq_vers = cases[case_index].version;
		rqst->rq_proc = cases[case_index].procedure;
		*argument = U32_MAX;
		*response = U32_MAX;
		lookup_status = svc_proc_lookup(case_program,
						cases[case_index].version,
						cases[case_index].procedure,
						&found_version, &procedure);
		KUNIT_EXPECT_EQ(test, (__force u32)lookup_status,
				(__force u32)cases[case_index].expected);
		KUNIT_EXPECT_PTR_EQ(test, procedure,
				    cases[case_index].expected_procedure);
		KUNIT_EXPECT_PTR_EQ(test, rqst->rq_procinfo, sentinel);

		rqst->rq_procinfo = NULL;
		dispatch_status = svc_generic_init_request(rqst, case_program, process);
		KUNIT_EXPECT_EQ(test, (__force u32)dispatch_status,
				(__force u32)lookup_status);
		KUNIT_EXPECT_PTR_EQ(test, rqst->rq_procinfo,
				    cases[case_index].expected_procedure);
		if (dispatch_status == rpc_success) {
			KUNIT_EXPECT_EQ(test, *argument, 0U);
			KUNIT_EXPECT_EQ(test, *response, 0U);
		}
	}
}

static void nfsd_bvec_nfs3_capability_test(struct kunit *test)
{
	const struct svc_procedure *procedure;
	unsigned int capable = 0;
	unsigned int i;

	for (i = 0; i <= NFSPROC3_COMMIT; i++) {
		procedure = nfsd3_procedure(i);
		KUNIT_ASSERT_NOT_NULL(test, procedure);
		capable += procedure->pc_xdr_bvec;
	}
	KUNIT_EXPECT_EQ(test, capable, 1U);
	procedure = nfsd3_procedure(NFSPROC3_WRITE);
	KUNIT_ASSERT_NOT_NULL(test, procedure);
	KUNIT_EXPECT_TRUE(test,
			svc_proc_accepts_xdr_bvec(procedure, RPC_AUTH_NULL));
	KUNIT_EXPECT_TRUE(test,
			svc_proc_accepts_xdr_bvec(procedure, RPC_AUTH_UNIX));
	KUNIT_EXPECT_FALSE(test,
			svc_proc_accepts_xdr_bvec(procedure, RPC_AUTH_GSS));
	KUNIT_EXPECT_PTR_EQ(test, nfsd3_procedure(NFSPROC3_COMMIT + 1), NULL);
}

/* These tests call the real block owners, not an eligibility/error model. */
static void nfsd_dio_geometry_status_test(struct kunit *test)
{
	static const struct {
		int error;
		blk_status_t status;
	} ordinary[] = {
		{ 0, BLK_STS_OK },
		{ -EINVAL, BLK_STS_INVAL },
		{ -EIO, BLK_STS_IOERR },
		{ -ENOSPC, BLK_STS_NOSPC },
		{ -EAGAIN, BLK_STS_AGAIN },
	};
	unsigned int i;

	KUNIT_EXPECT_EQ(test, EDIOALIGN, 532);
	KUNIT_EXPECT_EQ(test, (__force unsigned int)BLK_STS_DIOALIGN, 20U);
	KUNIT_EXPECT_EQ(test, errno_to_blk_status(-EDIOALIGN),
			BLK_STS_DIOALIGN);
	KUNIT_EXPECT_EQ(test, blk_status_to_errno_raw(BLK_STS_DIOALIGN),
			-EDIOALIGN);
	KUNIT_EXPECT_EQ(test, blk_status_to_errno(BLK_STS_DIOALIGN), -EINVAL);
	KUNIT_EXPECT_FALSE(test, blk_path_error(BLK_STS_DIOALIGN));
	for (i = 0; i < ARRAY_SIZE(ordinary); i++) {
		KUNIT_EXPECT_EQ(test, errno_to_blk_status(ordinary[i].error),
				ordinary[i].status);
		KUNIT_EXPECT_EQ(test, blk_status_to_errno(ordinary[i].status),
				ordinary[i].error);
		KUNIT_EXPECT_EQ(test, blk_status_to_errno_raw(ordinary[i].status),
				ordinary[i].error);
	}
}

static void nfsd_dio_geometry_split_test(struct kunit *test)
{
	struct queue_limits limits = {
		.max_segments = 256,
		.max_hw_sectors = 256,
		.max_sectors = 256,
		.max_segment_size = UINT_MAX,
		.max_fast_segment_size = UINT_MAX,
		.seg_boundary_mask = ULONG_MAX,
		.virt_boundary_mask = 4095,
		.dma_alignment = 3,
		.logical_block_size = 512,
		.physical_block_size = 512,
	};
	static const struct {
		blk_opf_t op;
		int expected;
	} refusals[] = {
		{ REQ_OP_WRITE, -EDIOALIGN },
		{ REQ_OP_READ, -EDIOALIGN },
		{ REQ_OP_WRITE | REQ_ATOMIC, -EINVAL },
		{ REQ_OP_WRITE | REQ_NOWAIT, -EAGAIN },
		{ REQ_OP_ZONE_APPEND, -EINVAL },
	};
	struct bio_vec vectors[3];
	struct bio bio;
	unsigned int segments = 0;
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(vectors); i++) {
		struct page *page = nfsd_bvec_alloc_page(test);

		KUNIT_ASSERT_NOT_NULL(test, page);
		bvec_set_page(&vectors[i], page, 0, 0);
	}
	/* PRP-compatible joints; 3996 and 100 need not be sector multiples. */
	vectors[0].bv_offset = 100;
	vectors[0].bv_len = 3996;
	vectors[1].bv_len = 4096;
	vectors[2].bv_len = 100;
	bio_init(&bio, NULL, vectors, ARRAY_SIZE(vectors), REQ_OP_WRITE);
	bio.bi_vcnt = ARRAY_SIZE(vectors);
	bio.bi_iter.bi_size = 8192;
	ret = bio_split_io_at(&bio, &limits, &segments, 8192, 3);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, segments, 3U);
	KUNIT_EXPECT_EQ(test, bio.bi_iter.bi_size, 8192U);
	bio_uninit(&bio);

	/* Historical remainder: 104 bytes before a mid-page successor. */
	vectors[0].bv_offset = 3992;
	vectors[0].bv_len = 104;
	vectors[1].bv_offset = 64;
	vectors[1].bv_len = 408;
	for (i = 0; i < ARRAY_SIZE(refusals); i++) {
		bio_init(&bio, NULL, vectors, 2, refusals[i].op);
		bio.bi_vcnt = 2;
		bio.bi_iter.bi_size = 512;
		ret = bio_split_io_at(&bio, &limits, &segments, 512, 3);
		KUNIT_EXPECT_EQ_MSG(test, ret, refusals[i].expected,
				    "op=%#x", refusals[i].op);
		ret = bio_split_rw_at(&bio, &limits, &segments, 512);
		KUNIT_EXPECT_EQ(test, ret, refusals[i].expected == -EDIOALIGN ?
				-EINVAL : refusals[i].expected);
		bio_uninit(&bio);
	}

	/* The other emitter is the actual per-vector DMA/length mask check. */
	vectors[0].bv_offset = 2;
	vectors[0].bv_len = 512;
	bio_init(&bio, NULL, vectors, 1, REQ_OP_WRITE);
	bio.bi_vcnt = 1;
	bio.bi_iter.bi_size = 512;
	ret = bio_split_io_at(&bio, &limits, &segments, 512, 3);
	KUNIT_EXPECT_EQ(test, ret, -EDIOALIGN);
	bio_uninit(&bio);

	/* Segment exhaustion can also leave less than one legal block. */
	limits.virt_boundary_mask = 0;
	limits.max_segments = 1;
	vectors[0].bv_offset = 0;
	vectors[0].bv_len = 104;
	vectors[1].bv_offset = 0;
	vectors[1].bv_len = 408;
	bio_init(&bio, NULL, vectors, 2, REQ_OP_WRITE);
	bio.bi_vcnt = 2;
	bio.bi_iter.bi_size = 512;
	ret = bio_split_io_at(&bio, &limits, &segments, 512, 3);
	KUNIT_EXPECT_EQ(test, ret, -EDIOALIGN);
	bio_uninit(&bio);
	vectors[0].bv_offset = 0;
	vectors[0].bv_len = 510;
	vectors[1].bv_offset = 0;
	vectors[1].bv_len = 2;
	bio_init(&bio, NULL, vectors, 2, REQ_OP_WRITE);
	bio.bi_vcnt = 2;
	bio.bi_iter.bi_size = 512;
	ret = bio_split_io_at(&bio, &limits, &segments, 512, 3);
	KUNIT_EXPECT_EQ(test, ret, -EDIOALIGN);
	bio_uninit(&bio);
}

struct nfsd_dio_chain_result {
	unsigned int calls;
	blk_status_t status;
};

static void nfsd_dio_chain_complete(struct bio *bio)
{
	struct nfsd_dio_chain_result *result = bio->bi_private;

	result->calls++;
	result->status = bio->bi_status;
}

static void nfsd_dio_geometry_chain_test(struct kunit *test)
{
	static const blk_status_t real[] = {
		BLK_STS_INVAL, BLK_STS_IOERR, BLK_STS_NOSPC,
	};
	unsigned int i, order;

	for (i = 0; i < ARRAY_SIZE(real); i++) {
		for (order = 0; order < 2; order++) {
			struct nfsd_dio_chain_result result = {};
			struct bio *parent, *geometry, *failure;

			parent = bio_alloc(NULL, 0, REQ_OP_WRITE, GFP_KERNEL);
			KUNIT_ASSERT_NOT_NULL(test, parent);
			geometry = bio_alloc(NULL, 0, REQ_OP_WRITE, GFP_KERNEL);
			if (!geometry) {
				bio_put(parent);
				KUNIT_FAIL(test, "geometry child allocation failed");
				return;
			}
			failure = bio_alloc(NULL, 0, REQ_OP_WRITE, GFP_KERNEL);
			if (!failure) {
				bio_put(geometry);
				bio_put(parent);
				KUNIT_FAIL(test, "real-error child allocation failed");
				return;
			}
			parent->bi_private = &result;
			parent->bi_end_io = nfsd_dio_chain_complete;
			geometry->bi_status = BLK_STS_DIOALIGN;
			failure->bi_status = real[i];
			bio_chain(geometry, parent);
			bio_chain(failure, parent);
			bio_endio(order ? failure : geometry);
			KUNIT_EXPECT_EQ(test, result.calls, 0U);
			bio_endio(order ? geometry : failure);
			KUNIT_EXPECT_EQ(test, result.calls, 0U);
			bio_endio(parent);
			KUNIT_EXPECT_EQ(test, result.calls, 1U);
			KUNIT_EXPECT_EQ(test, result.status, real[i]);
			bio_put(parent);
		}
	}
}

static void nfsd_dio_geometry_parent_status_test(struct kunit *test)
{
	static const blk_status_t real[] = {
		BLK_STS_INVAL, BLK_STS_IOERR, BLK_STS_NOSPC,
	};
	unsigned int i, role, order;

	for (i = 0; i < ARRAY_SIZE(real); i++) {
		for (role = 0; role < 2; role++) {
			for (order = 0; order < 2; order++) {
				struct nfsd_dio_chain_result result = {};
				blk_status_t own = BLK_STS_DIOALIGN;
				blk_status_t child_status = real[i];
				struct bio *parent, *child;

				parent = bio_alloc(NULL, 0, REQ_OP_WRITE, GFP_KERNEL);
				KUNIT_ASSERT_NOT_NULL(test, parent);
				child = bio_alloc(NULL, 0, REQ_OP_WRITE, GFP_KERNEL);
				if (!child) {
					bio_put(parent);
					KUNIT_FAIL(test, "parent-status child allocation failed");
					return;
				}
				parent->bi_private = &result;
				parent->bi_end_io = nfsd_dio_chain_complete;
				if (role) {
					own = real[i];
					child_status = BLK_STS_DIOALIGN;
				}
				bio_chain(child, parent);
				if (order)
					bio_endio_status(child, child_status);
				else
					bio_endio_status(parent, own);
				KUNIT_EXPECT_EQ(test, result.calls, 0U);
				if (order)
					bio_endio_status(parent, own);
				else
					bio_endio_status(child, child_status);
				KUNIT_EXPECT_EQ(test, result.calls, 1U);
				KUNIT_EXPECT_EQ(test, result.status, real[i]);
				bio_put(parent);
			}
		}
	}
}

struct nfsd_dio_iomap_thread {
	struct iomap_dio *dio;
	struct completion *start;
	struct completion done;
	int error;
};

static int nfsd_dio_iomap_error_thread(void *data)
{
	struct nfsd_dio_iomap_thread *thread = data;

	wait_for_completion(thread->start);
	iomap_dio_kunit_set_error(thread->dio, thread->error);
	complete(&thread->done);
	return 0;
}

static void nfsd_dio_normalizer_complete(struct kiocb *iocb, long result)
{
	unsigned int *calls = iocb->private;

	(*calls)++;
	(void)result;
}

static void nfsd_dio_geometry_iomap_test(struct kunit *test)
{
	static const int real[] = { -EINVAL, -EIO, -ENOSPC };
	struct kiocb iocb = { .ki_flags = IOCB_DIRECT | IOCB_DIO_GEOMETRY };
	unsigned int completions = 0;
	unsigned int i, order;

	KUNIT_EXPECT_EQ(test, IOCB_DIO_GEOMETRY, 1 << 27);
	KUNIT_EXPECT_EQ(test, iomap_dio_kunit_result(&iocb, -EDIOALIGN),
			-EDIOALIGN);
	KUNIT_EXPECT_EQ(test, iomap_dio_kunit_result(&iocb, LONG_MAX),
			(ssize_t)LONG_MAX);
	/*
	 * NFSD issues a split write's direct middle as an async kiocb that it
	 * waits on, so the flag alone, not a sync kiocb, lets the refusal
	 * through, and the result is not completed here.
	 */
	iocb.ki_complete = nfsd_dio_normalizer_complete;
	iocb.private = &completions;
	KUNIT_EXPECT_EQ(test, iomap_dio_kunit_result(&iocb, -EDIOALIGN),
			-EDIOALIGN);
	KUNIT_EXPECT_EQ(test, iomap_dio_kunit_result(&iocb, LONG_MAX),
			(ssize_t)LONG_MAX);
	KUNIT_EXPECT_EQ(test, completions, 0U);
	iocb.ki_complete = NULL;
	iocb.private = NULL;
	iocb.ki_flags &= ~IOCB_DIO_GEOMETRY;
	KUNIT_EXPECT_EQ(test, iomap_dio_kunit_result(&iocb, -EDIOALIGN),
			-EINVAL);
	for (i = 0; i < ARRAY_SIZE(real); i++) {
		KUNIT_EXPECT_EQ(test, iomap_dio_kunit_result(&iocb, real[i]),
				real[i]);
		for (order = 0; order < 2; order++) {
			struct iomap_dio *dio = iomap_dio_kunit_alloc(&iocb, true);

			KUNIT_ASSERT_NOT_NULL(test, dio);
			iomap_dio_kunit_set_error(dio, order ? real[i] : -EDIOALIGN);
			iomap_dio_kunit_set_error(dio, order ? -EDIOALIGN : real[i]);
			iomap_dio_kunit_set_error(dio, 0);
			KUNIT_EXPECT_EQ(test, iomap_dio_kunit_read_error(dio), real[i]);
			iomap_dio_kunit_free(dio);
		}
	}
	/* Geometry must not replace the existing NOWAIT admission outcomes. */
	iocb.ki_flags |= IOCB_NOWAIT;
	for (i = 0; i < 2; i++) {
		int admission = i ? -EOPNOTSUPP : -EAGAIN;
		struct iomap_dio *dio = iomap_dio_kunit_alloc(&iocb, true);

		KUNIT_ASSERT_NOT_NULL(test, dio);
		iomap_dio_kunit_set_error(dio, admission);
		iomap_dio_kunit_set_error(dio, -EDIOALIGN);
		KUNIT_EXPECT_EQ(test, iomap_dio_kunit_read_error(dio), admission);
		iomap_dio_kunit_set_error(dio, -EIO);
		KUNIT_EXPECT_EQ(test, iomap_dio_kunit_read_error(dio), -EIO);
		iomap_dio_kunit_free(dio);
	}
}

static void nfsd_dio_geometry_iomap_race_test(struct kunit *test)
{
	struct kiocb iocb = {};
	struct completion start;
	struct nfsd_dio_iomap_thread arguments[2];
	struct task_struct *tasks[2];
	struct iomap_dio *dio;
	unsigned int count = 0, i;

	dio = iomap_dio_kunit_alloc(&iocb, true);
	KUNIT_ASSERT_NOT_NULL(test, dio);
	init_completion(&start);
	for (i = 0; i < ARRAY_SIZE(arguments); i++) {
		arguments[i].dio = dio;
		arguments[i].start = &start;
		arguments[i].error = i ? -EIO : -EDIOALIGN;
		init_completion(&arguments[i].done);
		tasks[i] = kthread_run(nfsd_dio_iomap_error_thread,
				       &arguments[i], "nfsd-dio-error-%u", i);
		if (IS_ERR(tasks[i])) {
			KUNIT_FAIL(test, "error worker %u failed: %ld", i,
				   PTR_ERR(tasks[i]));
			break;
		}
		get_task_struct(tasks[i]);
		count++;
	}
	complete_all(&start);
	for (i = 0; i < count; i++) {
		KUNIT_EXPECT_NE(test,
				wait_for_completion_timeout(&arguments[i].done, 5 * HZ), 0UL);
		kthread_stop(tasks[i]);
		put_task_struct(tasks[i]);
	}
	if (count == ARRAY_SIZE(arguments))
		KUNIT_EXPECT_EQ(test, iomap_dio_kunit_read_error(dio), -EIO);
	iomap_dio_kunit_free(dio);
}

#if IS_REACHABLE(CONFIG_BTRFS_FS)
/* CONFIG_KUNIT accessors invoke btrfs_bio_end_io and actual clone cleanup. */
extern void *btrfs_split_kunit_alloc(void (*complete)(blk_status_t, void *),
				     void *data);
extern void btrfs_split_kunit_end_io(void *opaque, bool is_clone,
				     blk_status_t status);
extern void btrfs_split_kunit_free(void *opaque);

static void nfsd_dio_btrfs_complete(blk_status_t status, void *data)
{
	struct nfsd_dio_chain_result *result = data;

	result->calls++;
	result->status = status;
}

static void nfsd_dio_geometry_btrfs_test(struct kunit *test)
{
	static const struct {
		blk_status_t original;
		blk_status_t clone;
		blk_status_t expected;
	} cases[] = {
		{ BLK_STS_DIOALIGN, BLK_STS_IOERR, BLK_STS_IOERR },
		{ BLK_STS_IOERR, BLK_STS_DIOALIGN, BLK_STS_IOERR },
		{ BLK_STS_DIOALIGN, BLK_STS_INVAL, BLK_STS_INVAL },
		{ BLK_STS_INVAL, BLK_STS_DIOALIGN, BLK_STS_INVAL },
		{ BLK_STS_DIOALIGN, BLK_STS_NOSPC, BLK_STS_NOSPC },
		{ BLK_STS_NOSPC, BLK_STS_DIOALIGN, BLK_STS_NOSPC },
		{ BLK_STS_OK, BLK_STS_IOERR, BLK_STS_IOERR },
		{ BLK_STS_IOERR, BLK_STS_NOSPC, BLK_STS_IOERR },
		{ BLK_STS_DIOALIGN, BLK_STS_OK, BLK_STS_DIOALIGN },
		{ BLK_STS_OK, BLK_STS_DIOALIGN, BLK_STS_DIOALIGN },
		{ BLK_STS_DIOALIGN, BLK_STS_DIOALIGN, BLK_STS_DIOALIGN },
		{ BLK_STS_OK, BLK_STS_OK, BLK_STS_OK },
	};
	unsigned int i, order;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		for (order = 0; order < 2; order++) {
			struct nfsd_dio_chain_result result = {};
			blk_status_t first = cases[i].original;
			blk_status_t second = cases[i].clone;
			void *fixture = btrfs_split_kunit_alloc(nfsd_dio_btrfs_complete,
							       &result);

			KUNIT_ASSERT_NOT_NULL(test, fixture);
			if (order) {
				first = cases[i].clone;
				second = cases[i].original;
			}
			btrfs_split_kunit_end_io(fixture, order, first);
			KUNIT_EXPECT_EQ(test, result.calls, 0U);
			btrfs_split_kunit_end_io(fixture, !order, second);
			KUNIT_EXPECT_EQ(test, result.calls, 1U);
			KUNIT_EXPECT_EQ_MSG(test, result.status, cases[i].expected,
					    "case=%u order=%u", i, order);
			btrfs_split_kunit_free(fixture);
		}
	}
}
#endif

struct nfsd_dio_replay_case {
	const char *name;
	ssize_t responses[4];
	unsigned int calls;
	unsigned long count;
	loff_t position;
	int error;
	int fsync_error;
	bool split;
	bool wb_before;
	bool wb_after;
	bool reissue;
	bool fsync;
};

struct nfsd_dio_replay {
	struct kunit *test;
	const struct nfsd_dio_replay_case *scenario;
	struct file *file;
	u8 *source;
	u8 *actual;
	u8 *scratch;
	unsigned long total;
	loff_t start;
	errseq_t since;
	unsigned int calls;
	unsigned int reissues;
	unsigned int fsyncs;
	unsigned long synced;
	int *requested_flags;
	int flags[4];
	loff_t positions[4];
	size_t counts[4];
};

/*
 * Controlled leaf returns exercise actual NFSD/VFS decisions. These bytes
 * model leaf progress; they are not a physical-I/O or drain proof.
 */
static ssize_t nfsd_dio_replay_write(struct kiocb *iocb, struct iov_iter *iter)
{
	struct nfsd_dio_replay *fixture = iocb->ki_filp->private_data;
	unsigned int call = fixture->calls++;
	size_t count = iov_iter_count(iter), copied = 0;
	ssize_t result;
	loff_t offset = iocb->ki_pos - fixture->start;

	if (call >= ARRAY_SIZE(fixture->flags)) {
		KUNIT_FAIL(fixture->test, "unexpected extra write attempt");
		return -EIO;
	}
	fixture->flags[call] = iocb->ki_flags;
	fixture->positions[call] = iocb->ki_pos;
	fixture->counts[call] = count;
	result = fixture->scenario->responses[call];
	if (result == LONG_MAX)
		result = count;
	if (result == -EDIOALIGN)
		copied = min_t(size_t, count, 4096);
	else if (result > 0)
		copied = result;
	if (offset < 0 || (u64)offset > fixture->total ||
	    copied > count || copied > fixture->total - offset) {
		KUNIT_FAIL(fixture->test, "invalid controlled write bounds");
		return -EIO;
	}
	if (copied && copy_from_iter(fixture->actual + offset, copied, iter) != copied) {
		KUNIT_FAIL(fixture->test, "controlled payload capture was short");
		return -EFAULT;
	}
	if (result > 0) {
		iocb->ki_pos += result;
		/* Like a file system, persist a stable write before returning. */
		if (iocb->ki_flags & IOCB_DSYNC) {
			fixture->synced = iocb->ki_pos - fixture->start;
			result = generic_write_sync(iocb, result);
		}
	}
	if (result == -EDIOALIGN && fixture->scenario->wb_before)
		mapping_set_error(iocb->ki_filp->f_mapping, -EIO);
	return result;
}

static int nfsd_dio_replay_fsync(struct file *file, loff_t start, loff_t end,
				 int datasync)
{
	struct nfsd_dio_replay *fixture = file->private_data;

	fixture->fsyncs++;
	KUNIT_EXPECT_EQ(fixture->test, start, fixture->start);
	KUNIT_EXPECT_EQ(fixture->test, end,
			fixture->start + fixture->synced - 1);
	KUNIT_EXPECT_EQ(fixture->test, datasync,
			!(*fixture->requested_flags & IOCB_SYNC));
	if (fixture->scenario->fsync_error)
		return fixture->scenario->fsync_error;
	return filemap_check_wb_err(file->f_mapping, fixture->since);
}

static const struct file_operations nfsd_dio_replay_ops = {
	.write_iter = nfsd_dio_replay_write,
	.fsync = nfsd_dio_replay_fsync,
};

static int nfsd_dio_replay_init_fs_context(struct fs_context *fc)
{
	return init_pseudo(fc, ANON_INODE_FS_MAGIC) ? 0 : -ENOMEM;
}

/* The superblock pins this module until the last fixture file is released. */
static struct file_system_type nfsd_dio_replay_fs_type = {
	.owner = THIS_MODULE,
	.name = "nfsd_dio_kunit",
	.init_fs_context = nfsd_dio_replay_init_fs_context,
	.kill_sb = kill_anon_super,
};

static void nfsd_dio_replay_unmount(void *mnt)
{
	kern_unmount(mnt);
}

/*
 * Give each case its own anonymous inode, and so its own writeback-error
 * cursor, on an internal mount. Unlike anon_inode_create_getfile(), this
 * S_PRIVATE inode leaves creation and access independent of host LSM policy.
 */
static struct file *nfsd_dio_replay_open(struct vfsmount *mnt, void *data)
{
	struct inode *inode = alloc_anon_inode(mnt->mnt_sb);
	struct file *file;

	if (IS_ERR(inode))
		return ERR_CAST(inode);
	file = alloc_file_pseudo(inode, mnt, "nfsd-dio-kunit", O_RDWR,
				 &nfsd_dio_replay_ops);
	if (IS_ERR(file)) {
		iput(inode);
		return file;
	}
	file->private_data = data;
	return file;
}

static void nfsd_dio_replay_fput(void *file)
{
	fput(file);
}

static void nfsd_dio_replay_before(struct kiocb *iocb,
				   const struct iov_iter *saved, void *data)
{
	struct nfsd_dio_replay *fixture = data;
	struct iov_iter copy = *saved;
	size_t count = fixture->scenario->split ? 2 * PAGE_SIZE : fixture->total;
	unsigned int prefix = fixture->scenario->split ? PAGE_SIZE - 128 : 0;

	fixture->reissues++;
	KUNIT_EXPECT_EQ(fixture->test, iocb->ki_pos, fixture->start + prefix);
	KUNIT_EXPECT_EQ(fixture->test, iov_iter_count(saved), count);
	KUNIT_EXPECT_TRUE(fixture->test, iocb->ki_flags & IOCB_DIRECT);
	KUNIT_EXPECT_TRUE(fixture->test, iocb->ki_flags & IOCB_DIO_GEOMETRY);
	KUNIT_EXPECT_EQ(fixture->test, copy_from_iter(fixture->scratch, count, &copy),
			count);
	KUNIT_EXPECT_MEMEQ(fixture->test, fixture->scratch,
			   fixture->source + prefix, count);
	if (fixture->scenario->wb_after)
		mapping_set_error(iocb->ki_filp->f_mapping, -EIO);
}

static void nfsd_dio_geometry_replay_test(struct kunit *test)
{
	static const struct nfsd_dio_replay_case cases[] = {
		{ .name = "real-einval-no-replay", .responses = { -EINVAL },
		  .calls = 1, .error = -EINVAL },
		{ .name = "real-eio-no-replay", .responses = { -EIO },
		  .calls = 1, .error = -EIO },
		{ .name = "real-enospc-no-replay", .responses = { -ENOSPC },
		  .calls = 1, .error = -ENOSPC },
		{ .name = "geometry-identical-full-replay",
		  .responses = { -EDIOALIGN, LONG_MAX }, .calls = 2,
		  .count = 8192, .position = 8192, .reissue = true, .fsync = true },
		{ .name = "positive-short-no-replay", .responses = { 4096 },
		  .calls = 1, .count = 4096, .position = 4096, .fsync = true },
		{ .name = "geometry-buffered-short-once",
		  .responses = { -EDIOALIGN, 4096 }, .calls = 2,
		  .count = 4096, .position = 4096, .reissue = true, .fsync = true },
		{ .name = "geometry-then-real-error-once",
		  .responses = { -EDIOALIGN, -EIO }, .calls = 2,
		  .error = -EIO, .reissue = true },
		/* A WRITE issued whole as direct I/O is persisted by its own write. */
		{ .name = "full-data-fsync-error-no-replay", .responses = { LONG_MAX },
		  .calls = 1, .count = 0, .position = 8192,
		  .error = -EIO, .fsync_error = -EIO, .fsync = true },
		/* A misaligned WRITE is cut at page boundaries. */
		{ .name = "prefix-wb-error-before-replay-decision",
		  .responses = { LONG_MAX, -EDIOALIGN }, .calls = 2,
		  .count = PAGE_SIZE - 128, .position = PAGE_SIZE, .error = -EIO,
		  .split = true, .wb_before = true },
		{ .name = "prefix-wb-error-after-replay-decision",
		  .responses = { LONG_MAX, -EDIOALIGN, LONG_MAX, LONG_MAX },
		  .calls = 4, .count = 3 * PAGE_SIZE,
		  .position = 3 * PAGE_SIZE + 128, .error = -EIO,
		  .split = true, .wb_after = true, .reissue = true, .fsync = true },
	};
	struct vfsmount *mnt;
	unsigned int i;

	mnt = kern_mount(&nfsd_dio_replay_fs_type);
	KUNIT_ASSERT_FALSE(test, IS_ERR(mnt));
	if (kunit_add_action_or_reset(test, nfsd_dio_replay_unmount, mnt))
		return;
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		const struct nfsd_dio_replay_case *scenario = &cases[i];
		struct nfsd_dio_replay *fixture;
		struct svc_rqst *request;
		struct svc_fh *handle;
		struct nfsd_file *nf;
		struct bio_vec vectors[4];
		struct kiocb iocb;
		struct nfsd_dio_kunit_hooks hooks;
		unsigned long count, consumed = 0;
		unsigned int nvecs, v;
		int flags = IOCB_DSYNC;
		int ret;

		kunit_info(test, "%s", scenario->name);
		fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
		request = kunit_kzalloc(test, sizeof(*request), GFP_KERNEL);
		handle = kunit_kzalloc(test, sizeof(*handle), GFP_KERNEL);
		nf = kunit_kzalloc(test, sizeof(*nf), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, fixture);
		KUNIT_ASSERT_NOT_NULL(test, request);
		KUNIT_ASSERT_NOT_NULL(test, handle);
		KUNIT_ASSERT_NOT_NULL(test, nf);
		fixture->test = test;
		fixture->scenario = scenario;
		/* The split's direct middle is 2 pages, at least min_middle_bytes. */
		fixture->total = scenario->split ? 3 * PAGE_SIZE : 8192;
		fixture->start = scenario->split ? 128 : 0;
		fixture->source = kunit_kmalloc(test, fixture->total, GFP_KERNEL);
		fixture->actual = kunit_kzalloc(test, fixture->total, GFP_KERNEL);
		fixture->scratch = kunit_kmalloc(test, fixture->total, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, fixture->source);
		KUNIT_ASSERT_NOT_NULL(test, fixture->actual);
		KUNIT_ASSERT_NOT_NULL(test, fixture->scratch);
		for (v = 0; v < fixture->total; v++)
			fixture->source[v] = (u8)(v * 17U + 3U);
		fixture->file = nfsd_dio_replay_open(mnt, fixture);
		KUNIT_ASSERT_FALSE(test, IS_ERR(fixture->file));
		if (kunit_add_action_or_reset(test, nfsd_dio_replay_fput, fixture->file))
			return;
		fixture->since = READ_ONCE(fixture->file->f_wb_err);
		fixture->synced = scenario->count;
		count = fixture->total;
		nvecs = scenario->split ? 4 : DIV_ROUND_UP(count, PAGE_SIZE);
		for (v = 0; v < nvecs; v++) {
			struct page *page = nfsd_bvec_alloc_page(test);
			size_t length;

			KUNIT_ASSERT_NOT_NULL(test, page);
			if (scenario->split)
				length = v == 0 ? 1000 : v < 3 ? PAGE_SIZE : PAGE_SIZE - 1000;
			else
				length = min_t(size_t, count - consumed, PAGE_SIZE);
			bvec_set_page(&vectors[v], page, length, 0);
			nfsd_bvec_write(page, 0, fixture->source + consumed, length);
			consumed += length;
		}
		KUNIT_ASSERT_EQ(test, consumed, count);
		request->rq_bvec = vectors;
		handle->fh_dentry = fixture->file->f_path.dentry;
		nf->nf_file = fixture->file;
		nf->nf_inode = file_inode(fixture->file);
		nf->nf_dio_mem_align = 4;
		nf->nf_dio_offset_align = 512;
		nf->nf_dio_seg_boundary = NFS_DIO_SEG_BOUNDARY_NONE;
		init_sync_kiocb(&iocb, fixture->file);
		iocb.ki_pos = fixture->start;
		iocb.ki_flags |= flags;
		fixture->requested_flags = &flags;
		hooks.before_reissue = nfsd_dio_replay_before;
		hooks.data = fixture;
		ret = nfsd_direct_write_kunit(request, handle, nf, NULL, nvecs, &count,
					      &iocb, fixture->since, &hooks);
		KUNIT_EXPECT_EQ(test, ret, scenario->error);
		KUNIT_EXPECT_EQ(test, count, scenario->count);
		KUNIT_EXPECT_EQ(test, iocb.ki_pos, scenario->position);
		KUNIT_EXPECT_EQ(test, fixture->calls, scenario->calls);
		KUNIT_EXPECT_EQ(test, fixture->reissues, (unsigned int)scenario->reissue);
		KUNIT_EXPECT_EQ(test, fixture->fsyncs, (unsigned int)scenario->fsync);
		for (v = 0; v < fixture->calls && v < ARRAY_SIZE(fixture->flags); v++) {
			bool direct = scenario->split ? v == 1 : v == 0;

			KUNIT_EXPECT_EQ(test, !!(fixture->flags[v] & IOCB_DIRECT), direct);
			KUNIT_EXPECT_EQ(test, !!(fixture->flags[v] & IOCB_DIO_GEOMETRY), direct);
		}
		if (scenario->reissue) {
			unsigned int direct = scenario->split ? 1 : 0;

			KUNIT_EXPECT_EQ(test, fixture->positions[direct],
					fixture->positions[direct + 1]);
			KUNIT_EXPECT_EQ(test, fixture->counts[direct],
					fixture->counts[direct + 1]);
		}
		if (!scenario->error)
			KUNIT_EXPECT_MEMEQ(test, fixture->actual, fixture->source, count);
		{
			struct iov_iter original;

			iov_iter_bvec(&original, ITER_SOURCE, vectors, nvecs, fixture->total);
			KUNIT_EXPECT_EQ(test,
					copy_from_iter(fixture->scratch, fixture->total, &original),
					(size_t)fixture->total);
			KUNIT_EXPECT_MEMEQ(test, fixture->scratch, fixture->source, fixture->total);
		}
		for (v = 0; v < nvecs; v++)
			KUNIT_EXPECT_EQ(test, page_count(vectors[v].bv_page), 1);
	}
}

/*
 * A stand-in transport for the bounce ops: it lays the payload out
 * page-tiled in test pages, or refuses, and records when done is called
 * against the writes and the fsync the fixture saw.
 */
struct nfsd_bounce_stub {
	struct svc_xprt xprt;
	struct svc_xprt_ops ops;
	struct nfsd_dio_replay *fixture;
	struct kunit *test;
	struct bio_vec *vectors;
	bool refuse;
	unsigned int bounce_calls, done_calls;
	unsigned int tiled, done_nvecs, align, mem_align;
	unsigned int calls_at_done, fsyncs_at_done;
	bool done_bvec_ok;
};

static int nfsd_bounce_stub_payload(struct svc_rqst *rqstp,
				    const struct xdr_buf *payload,
				    unsigned int align, unsigned int mem_align,
				    struct bio_vec *bvec, unsigned int bvec_size)
{
	struct nfsd_bounce_stub *stub = container_of(rqstp->rq_xprt,
						     struct nfsd_bounce_stub, xprt);
	struct nfsd_dio_replay *fixture = stub->fixture;
	unsigned long done = 0;
	unsigned int n, i;

	stub->bounce_calls++;
	stub->align = align;
	KUNIT_EXPECT_PTR_EQ(stub->test, bvec, stub->vectors);
	KUNIT_EXPECT_EQ(stub->test, mem_align, stub->mem_align);
	KUNIT_EXPECT_NOT_NULL(stub->test, payload);
	if (stub->refuse)
		return -ENOSPC;
	n = DIV_ROUND_UP(align + fixture->total, PAGE_SIZE);
	KUNIT_ASSERT_LE(stub->test, n, bvec_size);
	for (i = 0; i < n; i++) {
		struct page *page = nfsd_bvec_alloc_page(stub->test);
		unsigned int off = i ? 0 : align;
		unsigned int len = min_t(unsigned long, PAGE_SIZE - off,
					 fixture->total - done);

		KUNIT_ASSERT_NOT_NULL(stub->test, page);
		nfsd_bvec_write(page, off, fixture->source + done, len);
		bvec_set_page(&bvec[i], page, len, off);
		done += len;
	}
	stub->tiled = n;
	return n;
}

static void nfsd_bounce_stub_done(struct svc_rqst *rqstp, struct bio_vec *bvec,
				  unsigned int nvecs)
{
	struct nfsd_bounce_stub *stub = container_of(rqstp->rq_xprt,
						     struct nfsd_bounce_stub, xprt);

	stub->done_calls++;
	stub->done_nvecs = nvecs;
	stub->done_bvec_ok = bvec == stub->vectors;
	stub->calls_at_done = stub->fixture->calls;
	stub->fsyncs_at_done = stub->fixture->fsyncs;
}

/*
 * nfsd_direct_write() hands a payload the device cannot take to the
 * transport's bounce and must return it exactly once, after every segment
 * is written and before the fsync, on every exit; a refusal leaves the
 * original split.  The payload starts at a 128 byte file offset and is
 * four fragments, the first of which breaks the 512 byte memory alignment.
 * The joint cases have a 4 byte memory alignment and an 8 KiB joint
 * boundary: the first joint is a gap off a 512 byte multiple, and the
 * bounce is asked for the 512 byte offset alignment, which every page
 * joint of its layout must meet.  Refused, the WRITE goes buffered as one
 * segment with the bytes intact.
 */
static void nfsd_dio_bounce_wiring_test(struct kunit *test)
{
	static const struct nfsd_dio_replay_case cases[] = {
		{ .name = "bounce-success", .responses = { LONG_MAX, LONG_MAX, LONG_MAX },
		  .calls = 3, .count = 3 * PAGE_SIZE,
		  .position = 3 * PAGE_SIZE + 128, .split = true, .fsync = true },
		{ .name = "bounce-write-error", .responses = { LONG_MAX, -EIO },
		  .calls = 2, .count = PAGE_SIZE - 128, .position = PAGE_SIZE,
		  .error = -EIO, .split = true },
		{ .name = "bounce-short-write", .responses = { LONG_MAX, PAGE_SIZE },
		  .calls = 2, .count = 2 * PAGE_SIZE - 128,
		  .position = 2 * PAGE_SIZE, .split = true, .fsync = true },
		{ .name = "bounce-refused", .responses = { LONG_MAX },
		  .calls = 1, .count = 3 * PAGE_SIZE,
		  .position = 3 * PAGE_SIZE + 128, .split = true, .fsync = true },
		{ .name = "joint-bounce", .responses = { LONG_MAX, LONG_MAX, LONG_MAX },
		  .calls = 3, .count = 3 * PAGE_SIZE,
		  .position = 3 * PAGE_SIZE + 128, .split = true, .fsync = true },
		{ .name = "joint-refused", .responses = { LONG_MAX },
		  .calls = 1, .count = 3 * PAGE_SIZE,
		  .position = 3 * PAGE_SIZE + 128, .split = true, .fsync = true },
	};
	struct vfsmount *mnt;
	unsigned int i;

	mnt = kern_mount(&nfsd_dio_replay_fs_type);
	KUNIT_ASSERT_FALSE(test, IS_ERR(mnt));
	if (kunit_add_action_or_reset(test, nfsd_dio_replay_unmount, mnt))
		return;
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		const struct nfsd_dio_replay_case *scenario = &cases[i];
		bool joint = !strncmp(scenario->name, "joint-", 6);
		bool refuse = !strcmp(scenario->name, "bounce-refused") ||
			      !strcmp(scenario->name, "joint-refused");
		const unsigned int lens[4] = { 1000, PAGE_SIZE, PAGE_SIZE,
					       PAGE_SIZE - 1000 };
		struct nfsd_bounce_stub *stub;
		struct nfsd_dio_replay *fixture;
		struct svc_rqst *request;
		struct svc_fh *handle;
		struct nfsd_file *nf;
		struct bio_vec vectors[4];
		struct nfsd_dio_kunit_hooks hooks;
		struct xdr_buf payload = {};
		unsigned long count, consumed = 0;
		struct kiocb iocb;
		unsigned int v;
		int flags = IOCB_DSYNC;
		int ret;

		kunit_info(test, "%s", scenario->name);
		stub = kunit_kzalloc(test, sizeof(*stub), GFP_KERNEL);
		fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
		request = kunit_kzalloc(test, sizeof(*request), GFP_KERNEL);
		handle = kunit_kzalloc(test, sizeof(*handle), GFP_KERNEL);
		nf = kunit_kzalloc(test, sizeof(*nf), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, stub);
		KUNIT_ASSERT_NOT_NULL(test, fixture);
		KUNIT_ASSERT_NOT_NULL(test, request);
		KUNIT_ASSERT_NOT_NULL(test, handle);
		KUNIT_ASSERT_NOT_NULL(test, nf);
		fixture->test = test;
		fixture->scenario = scenario;
		fixture->total = 3 * PAGE_SIZE;
		fixture->start = 128;
		fixture->source = kunit_kmalloc(test, fixture->total, GFP_KERNEL);
		fixture->actual = kunit_kzalloc(test, fixture->total, GFP_KERNEL);
		fixture->scratch = kunit_kmalloc(test, fixture->total, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, fixture->source);
		KUNIT_ASSERT_NOT_NULL(test, fixture->actual);
		KUNIT_ASSERT_NOT_NULL(test, fixture->scratch);
		for (v = 0; v < fixture->total; v++)
			fixture->source[v] = (u8)(v * 17U + 3U);
		fixture->file = nfsd_dio_replay_open(mnt, fixture);
		KUNIT_ASSERT_FALSE(test, IS_ERR(fixture->file));
		if (kunit_add_action_or_reset(test, nfsd_dio_replay_fput, fixture->file))
			return;
		fixture->since = READ_ONCE(fixture->file->f_wb_err);
		fixture->synced = scenario->count;
		for (v = 0; v < 4; v++) {
			struct page *page = nfsd_bvec_alloc_page(test);

			KUNIT_ASSERT_NOT_NULL(test, page);
			bvec_set_page(&vectors[v], page, lens[v], 0);
			nfsd_bvec_write(page, 0, fixture->source + consumed, lens[v]);
			consumed += lens[v];
		}
		stub->test = test;
		stub->fixture = fixture;
		stub->vectors = vectors;
		stub->refuse = refuse;
		stub->mem_align = 512;
		stub->ops.xpo_bounce_payload = nfsd_bounce_stub_payload;
		stub->ops.xpo_bounce_done = nfsd_bounce_stub_done;
		stub->xprt.xpt_ops = &stub->ops;
		request->rq_xprt = &stub->xprt;
		request->rq_bvec = vectors;
		request->rq_maxbvecs = ARRAY_SIZE(vectors);
		handle->fh_dentry = fixture->file->f_path.dentry;
		nf->nf_file = fixture->file;
		nf->nf_inode = file_inode(fixture->file);
		nf->nf_dio_mem_align = joint ? 4 : 512;
		nf->nf_dio_offset_align = 512;
		nf->nf_dio_seg_boundary = joint ? 2 * PAGE_SIZE :
					  NFS_DIO_SEG_BOUNDARY_NONE;
		count = fixture->total;
		init_sync_kiocb(&iocb, fixture->file);
		iocb.ki_pos = fixture->start;
		iocb.ki_flags |= flags;
		fixture->requested_flags = &flags;
		hooks.before_reissue = nfsd_dio_replay_before;
		hooks.data = fixture;
		ret = nfsd_direct_write_kunit(request, handle, nf, &payload,
					      ARRAY_SIZE(vectors), &count, &iocb,
					      fixture->since, &hooks);
		KUNIT_EXPECT_EQ(test, ret, scenario->error);
		KUNIT_EXPECT_EQ(test, count, scenario->count);
		KUNIT_EXPECT_EQ(test, iocb.ki_pos, scenario->position);
		KUNIT_EXPECT_EQ(test, fixture->calls, scenario->calls);
		KUNIT_EXPECT_EQ(test, fixture->fsyncs, (unsigned int)scenario->fsync);
		KUNIT_EXPECT_EQ(test, stub->bounce_calls, 1U);
		KUNIT_EXPECT_EQ(test, stub->align, 128U);
		if (refuse) {
			/* Never bounced: no done, the original split, buffered. */
			KUNIT_EXPECT_EQ(test, stub->done_calls, 0U);
			KUNIT_EXPECT_FALSE(test, fixture->flags[0] & IOCB_DIRECT);
			KUNIT_EXPECT_PTR_EQ(test, request->rq_bvec, &vectors[0]);
			KUNIT_EXPECT_EQ(test, vectors[0].bv_len, 1000U);
		} else {
			/*
			 * Returned once with the count it was given, after all
			 * the segments and before the fsync; the page-tiled
			 * copy re-split makes the middle direct.
			 */
			KUNIT_EXPECT_EQ(test, stub->done_calls, 1U);
			KUNIT_EXPECT_EQ(test, stub->done_nvecs, stub->tiled);
			KUNIT_EXPECT_TRUE(test, stub->done_bvec_ok);
			KUNIT_EXPECT_EQ(test, stub->calls_at_done, scenario->calls);
			KUNIT_EXPECT_EQ(test, stub->fsyncs_at_done, 0U);
			KUNIT_EXPECT_TRUE(test, fixture->flags[1] & IOCB_DIRECT);
		}
		if (!scenario->error)
			KUNIT_EXPECT_MEMEQ(test, fixture->actual, fixture->source,
					   count);
	}
}

/*
 * DIO admission is the device's queue limits' call, never a memory page
 * joint's.  The payload is a loaned half page, a 100 byte locked-head
 * sliver copied into the arena, a loaned page and a loaned remainder: two
 * pages at file offset 0, with joints in the middle of a page.  With a
 * 4 byte memory alignment and a 512 byte offset alignment:
 *  - sgl-sliver: no segment boundary (an SGL device) takes the payload in
 *    place, DIRECT and unsplit; it must never be refused or bounced.
 *  - prp-sliver: a 4 KiB boundary (a PRP device's virt_boundary) cannot
 *    take a mid-page joint; the payload is bounced page-tiled once and
 *    then goes direct.
 *  - prp-page-joints: whole pages meet a 4 KiB boundary at every joint and
 *    go direct with no bounce.
 * Every case is byte-exact.
 */
static void nfsd_dio_queue_limit_admission_test(struct kunit *test)
{
	static const struct nfsd_dio_replay_case cases[] = {
		{ .name = "sgl-sliver", .responses = { LONG_MAX },
		  .calls = 1, .count = 2 * PAGE_SIZE, .position = 2 * PAGE_SIZE },
		{ .name = "prp-sliver", .responses = { LONG_MAX },
		  .calls = 1, .count = 2 * PAGE_SIZE, .position = 2 * PAGE_SIZE },
		{ .name = "prp-page-joints", .responses = { LONG_MAX },
		  .calls = 1, .count = 2 * PAGE_SIZE, .position = 2 * PAGE_SIZE },
	};
	struct vfsmount *mnt;
	unsigned int i;

	mnt = kern_mount(&nfsd_dio_replay_fs_type);
	KUNIT_ASSERT_FALSE(test, IS_ERR(mnt));
	if (kunit_add_action_or_reset(test, nfsd_dio_replay_unmount, mnt))
		return;
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		const struct nfsd_dio_replay_case *scenario = &cases[i];
		bool sgl = !strcmp(scenario->name, "sgl-sliver");
		bool pages = !strcmp(scenario->name, "prp-page-joints");
		const unsigned int sliver_lens[4] = { PAGE_SIZE / 2, 100, PAGE_SIZE,
						      PAGE_SIZE / 2 - 100 };
		const unsigned int sliver_offs[4] = { 0, PAGE_SIZE / 2, 0, 0 };
		const unsigned int page_lens[2] = { PAGE_SIZE, PAGE_SIZE };
		const unsigned int page_offs[2] = { 0, 0 };
		const unsigned int *lens = pages ? page_lens : sliver_lens;
		const unsigned int *offs = pages ? page_offs : sliver_offs;
		unsigned int nvecs = pages ? 2 : 4;
		struct nfsd_bounce_stub *stub;
		struct nfsd_dio_replay *fixture;
		struct svc_rqst *request;
		struct svc_fh *handle;
		struct nfsd_file *nf;
		struct bio_vec vectors[4];
		struct nfsd_dio_kunit_hooks hooks;
		struct xdr_buf payload = {};
		unsigned long count, consumed = 0;
		struct kiocb iocb;
		unsigned int v;
		int flags = IOCB_DSYNC;
		int ret;

		kunit_info(test, "%s", scenario->name);
		stub = kunit_kzalloc(test, sizeof(*stub), GFP_KERNEL);
		fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
		request = kunit_kzalloc(test, sizeof(*request), GFP_KERNEL);
		handle = kunit_kzalloc(test, sizeof(*handle), GFP_KERNEL);
		nf = kunit_kzalloc(test, sizeof(*nf), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, stub);
		KUNIT_ASSERT_NOT_NULL(test, fixture);
		KUNIT_ASSERT_NOT_NULL(test, request);
		KUNIT_ASSERT_NOT_NULL(test, handle);
		KUNIT_ASSERT_NOT_NULL(test, nf);
		fixture->test = test;
		fixture->scenario = scenario;
		fixture->total = 2 * PAGE_SIZE;
		fixture->start = 0;
		fixture->source = kunit_kmalloc(test, fixture->total, GFP_KERNEL);
		fixture->actual = kunit_kzalloc(test, fixture->total, GFP_KERNEL);
		fixture->scratch = kunit_kmalloc(test, fixture->total, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, fixture->source);
		KUNIT_ASSERT_NOT_NULL(test, fixture->actual);
		KUNIT_ASSERT_NOT_NULL(test, fixture->scratch);
		for (v = 0; v < fixture->total; v++)
			fixture->source[v] = (u8)(v * 13U + 5U);
		fixture->file = nfsd_dio_replay_open(mnt, fixture);
		KUNIT_ASSERT_FALSE(test, IS_ERR(fixture->file));
		if (kunit_add_action_or_reset(test, nfsd_dio_replay_fput, fixture->file))
			return;
		fixture->since = READ_ONCE(fixture->file->f_wb_err);
		fixture->synced = scenario->count;
		for (v = 0; v < nvecs; v++) {
			struct page *page = nfsd_bvec_alloc_page(test);

			KUNIT_ASSERT_NOT_NULL(test, page);
			bvec_set_page(&vectors[v], page, lens[v], offs[v]);
			nfsd_bvec_write(page, offs[v], fixture->source + consumed,
					lens[v]);
			consumed += lens[v];
		}
		KUNIT_ASSERT_EQ(test, consumed, fixture->total);
		stub->test = test;
		stub->fixture = fixture;
		stub->vectors = vectors;
		stub->mem_align = 4;
		stub->ops.xpo_bounce_payload = nfsd_bounce_stub_payload;
		stub->ops.xpo_bounce_done = nfsd_bounce_stub_done;
		stub->xprt.xpt_ops = &stub->ops;
		request->rq_xprt = &stub->xprt;
		request->rq_bvec = vectors;
		request->rq_maxbvecs = ARRAY_SIZE(vectors);
		handle->fh_dentry = fixture->file->f_path.dentry;
		nf->nf_file = fixture->file;
		nf->nf_inode = file_inode(fixture->file);
		nf->nf_dio_mem_align = 4;
		nf->nf_dio_offset_align = 512;
		nf->nf_dio_seg_boundary = sgl ? NFS_DIO_SEG_BOUNDARY_NONE : SZ_4K;
		count = fixture->total;
		init_sync_kiocb(&iocb, fixture->file);
		iocb.ki_pos = fixture->start;
		iocb.ki_flags |= flags;
		fixture->requested_flags = &flags;
		hooks.before_reissue = nfsd_dio_replay_before;
		hooks.data = fixture;
		ret = nfsd_direct_write_kunit(request, handle, nf, &payload, nvecs,
					      &count, &iocb, fixture->since,
					      &hooks);
		KUNIT_EXPECT_EQ(test, ret, 0);
		KUNIT_EXPECT_EQ(test, count, scenario->count);
		KUNIT_EXPECT_EQ(test, iocb.ki_pos, scenario->position);
		KUNIT_EXPECT_EQ(test, fixture->calls, scenario->calls);
		KUNIT_EXPECT_TRUE(test, fixture->flags[0] & IOCB_DIRECT);
		KUNIT_EXPECT_EQ(test, fixture->counts[0], (size_t)fixture->total);
		if (sgl || pages) {
			/* The queue takes it as it is: no copy, no refusal. */
			KUNIT_EXPECT_EQ(test, stub->bounce_calls, 0U);
			KUNIT_EXPECT_EQ(test, stub->done_calls, 0U);
		} else {
			/* Page-tiled once from offset 0, returned once. */
			KUNIT_EXPECT_EQ(test, stub->bounce_calls, 1U);
			KUNIT_EXPECT_EQ(test, stub->align, 0U);
			KUNIT_EXPECT_EQ(test, stub->tiled, 2U);
			KUNIT_EXPECT_EQ(test, stub->done_calls, 1U);
			KUNIT_EXPECT_EQ(test, stub->done_nvecs, stub->tiled);
		}
		KUNIT_EXPECT_MEMEQ(test, fixture->actual, fixture->source,
				   fixture->total);
	}
}

/*
 * nfsd_direct_read() rounds a READ out to the direct-I/O alignment.  A window
 * whose end passes OFFSET_MAX, including one ending at exactly 2^63 (aligned,
 * but rejected by rw_verify_area()), is refused so the READ goes buffered.
 */
static void nfsd_dio_read_window_past_max_test(struct kunit *test)
{
	const loff_t top = 0x7ffffffffffff000LL;	/* last 4 KiB page */

	/* generic/525: one page read at the last page, clamped to 4095 */
	KUNIT_EXPECT_FALSE(test, nfsd_direct_read_window_fits(top, 4095, 512));
	KUNIT_EXPECT_FALSE(test, nfsd_direct_read_window_fits(top, 4095, 4096));
	/* One byte just below OFFSET_MAX */
	KUNIT_EXPECT_FALSE(test, nfsd_direct_read_window_fits(OFFSET_MAX - 1, 1, 512));
	KUNIT_EXPECT_FALSE(test, nfsd_direct_read_window_fits(OFFSET_MAX - 1, 1, 4096));
	/* An aligned window ending at exactly 2^63 */
	KUNIT_EXPECT_FALSE(test, nfsd_direct_read_window_fits(top, 4096, 4096));
	KUNIT_EXPECT_FALSE(test, nfsd_direct_read_window_fits(top, 3585, 512));
	/* Windows ending at the last aligned boundary below OFFSET_MAX */
	KUNIT_EXPECT_TRUE(test, nfsd_direct_read_window_fits(top, 3584, 512));
	KUNIT_EXPECT_TRUE(test, nfsd_direct_read_window_fits(top - 4096, 4096, 4096));
	KUNIT_EXPECT_TRUE(test, nfsd_direct_read_window_fits(top + 1, 3583, 512));
	/* Rounding up to the same boundary at the larger alignment passes it */
	KUNIT_EXPECT_FALSE(test, nfsd_direct_read_window_fits(top, 3584, 4096));
	/* Ordinary READs are unaffected */
	KUNIT_EXPECT_TRUE(test, nfsd_direct_read_window_fits(0, SZ_1M, 512));
	KUNIT_EXPECT_TRUE(test, nfsd_direct_read_window_fits(0, SZ_1M, 4096));
	KUNIT_EXPECT_TRUE(test, nfsd_direct_read_window_fits(12345, 65536, 512));
	KUNIT_EXPECT_TRUE(test, nfsd_direct_read_window_fits(SZ_1G + 100, 4000, 4096));
	/* Out-of-range input never overflows into a pass */
	KUNIT_EXPECT_FALSE(test, nfsd_direct_read_window_fits(OFFSET_MAX, ULONG_MAX, 512));
	KUNIT_EXPECT_FALSE(test, nfsd_direct_read_window_fits(-1, 1, 512));
}

/* An NFSv3 WRITE record: AUTH_UNIX (empty body), AUTH_NULL, a 32-byte fh */
enum {
	NFSD_PLACE_RPC = 40,		/* xid through the verifier */
	NFSD_PLACE_FH = 32,
	NFSD_PLACE_P = NFSD_PLACE_RPC + 4 + NFSD_PLACE_FH + 20,
	NFSD_PLACE_PAGES = 3,
};

/*
 * Lay out the record as svc_tcp_rx_place() and svc_tcp_rx_publish() do,
 * with pad from the real nfs3svc_rx_target() (or 0 when !@place_it): the
 * record at pad in the pages, the head [pad, PAGE_SIZE), the rest from the
 * next page.  Decode it with the real nfs3svc_decode_writeargs() and check
 * offset, count and data.  Returns pad; *@direct: nfs_dio_split() at
 * mem_align 512 makes the payload one NFS_DIO_DIRECT segment.
 */
static unsigned int nfsd_rx_place_decode(struct kunit *test, u32 offset,
					 u32 count, bool place_it,
					 bool *direct)
{
	unsigned int reclen = NFSD_PLACE_P + round_up(count, XDR_UNIT);
	struct nfsd_bvec_decode_context *ctx;
	struct svc_rx_place place = {};
	struct page *pages[NFSD_PLACE_PAGES];
	struct bio_vec bvec[NFSD_PLACE_PAGES + 1];
	struct WRITE3args *args;
	unsigned int i, pad = 0, done, head_len;
	struct xdr_buf *buf;
	__be32 *w;
	u8 *record, *data, *out;

	record = kunit_kzalloc(test, reclen, GFP_KERNEL);
	out = kunit_kzalloc(test, count, GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	buf = kunit_kzalloc(test, sizeof(*buf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, record);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	w = (__be32 *)record;
	w[0] = cpu_to_be32(0x10203040);
	w[1] = cpu_to_be32(RPC_CALL);
	w[2] = cpu_to_be32(RPC_VERSION);
	w[3] = cpu_to_be32(100003);		/* NFS */
	w[4] = cpu_to_be32(3);
	w[5] = cpu_to_be32(NFSPROC3_WRITE);
	w[6] = cpu_to_be32(RPC_AUTH_UNIX);	/* cred length 0 at 7 */
	w[8] = cpu_to_be32(RPC_AUTH_NULL);	/* verf length 0 at 9 */
	w[10] = cpu_to_be32(NFSD_PLACE_FH);
	memset(&w[11], 0x5a, NFSD_PLACE_FH);
	w[19] = 0;				/* offset3, high word */
	w[20] = cpu_to_be32(offset);
	w[21] = cpu_to_be32(count);
	w[22] = cpu_to_be32(FILE_SYNC);
	w[23] = cpu_to_be32(count);
	data = record + NFSD_PLACE_P;
	for (i = 0; i < count; i++)
		data[i] = (u8)(i * 13 + 5);

	nfs3svc_rx_target(3, NFSPROC3_WRITE, w,
			  min_t(unsigned int, reclen, 512) & ~(XDR_UNIT - 1),
			  &place);
	if (place.payload) {
		KUNIT_EXPECT_EQ(test, place.payload, (u32)NFSD_PLACE_P);
		pad = (place.align - place.payload) & ~PAGE_MASK;
		/* the transport's own guards (svc_tcp_rx_place()) hold */
		KUNIT_EXPECT_TRUE(test, IS_ALIGNED(pad, XDR_UNIT));
		KUNIT_EXPECT_LE(test, pad + place.payload, (u32)PAGE_SIZE);
	}
	if (!place_it)
		pad = 0;
	KUNIT_ASSERT_LE(test, DIV_ROUND_UP(pad + reclen, PAGE_SIZE),
			(unsigned int)NFSD_PLACE_PAGES);
	for (i = 0; i < NFSD_PLACE_PAGES; i++) {
		pages[i] = nfsd_bvec_alloc_page(test);
		KUNIT_ASSERT_NOT_NULL(test, pages[i]);
	}
	for (done = 0; done < reclen; ) {
		unsigned int at = pad + done;
		unsigned int n = min_t(unsigned int, reclen - done,
				       PAGE_SIZE - offset_in_page(at));

		nfsd_bvec_write(pages[at / PAGE_SIZE], offset_in_page(at),
				record + done, n);
		done += n;
	}
	head_len = min_t(unsigned int, reclen, PAGE_SIZE - pad);
	nfsd_bvec_init_buf(buf, page_address(pages[0]) + pad, head_len,
			   reclen - head_len);
	buf->pages = &pages[1];

	nfsd_bvec_decode_context_init(test, ctx, buf);
	args = ctx->args;
	KUNIT_ASSERT_NOT_NULL(test, xdr_inline_decode(&ctx->stream,
						      NFSD_PLACE_RPC));
	KUNIT_ASSERT_TRUE(test, nfsd_bvec_decode_write(ctx));
	KUNIT_EXPECT_EQ(test, args->offset, (u64)offset);
	KUNIT_EXPECT_EQ(test, args->count, count);
	KUNIT_EXPECT_EQ(test, args->data.len, count);
	KUNIT_ASSERT_EQ(test, read_bytes_from_xdr_buf(&args->data, 0, out,
						      count), 0);
	KUNIT_EXPECT_MEMEQ(test, out, data, (size_t)count);

	*direct = false;
	if (count == PAGE_SIZE) {
		const struct nfs_dio_policy policy = {
			.mem_align = 512,
			.offset_align = 512,
		};
		struct nfs_dio_split split = {};
		int nvecs = xdr_buf_to_bvec(bvec, ARRAY_SIZE(bvec),
					    &args->data);

		KUNIT_ASSERT_GT(test, nvecs, 0);
		nfs_dio_split(nfsd_bvec_plain_file(test), &policy,
			      ITER_SOURCE, bvec, nvecs, offset, count, 0,
			      &split);
		*direct = split.nsegs == 1 &&
			  split.disposition == NFS_DIO_DIRECT;
	}
	return pad;
}

/*
 * nfs3svc_rx_target() places only a WRITE whose offset3 and count3 are
 * whole sectors; each layout decodes with the real decoder.  A placed
 * one-page payload at an offset on a file system block (a page, on shmem)
 * is one direct segment at mem_align 512 where the baseline layout (the
 * payload right after the header) is not; at a sector inside a block the
 * split buffers the ends in that block.  Counts and offsets are in
 * PAGE_SIZE terms, so the cases hold at 4, 16 and 64 KiB pages.
 */
static void nfsd_rx_target_place_test(struct kunit *test)
{
	static const struct {
		u32	offset;
		u32	count;
		bool	placed;
	} cases[] = {
		{ 0, PAGE_SIZE, true }, { 512, PAGE_SIZE, true },
		{ PAGE_SIZE, PAGE_SIZE, true }, { 1536, PAGE_SIZE, true },
		{ SZ_1M + 3584, PAGE_SIZE, true },
		{ 1, PAGE_SIZE, false }, { 4, PAGE_SIZE, false },
		{ 100, PAGE_SIZE, false }, { 0, 100, false }, { 0, 256, false },
		{ 512, 4000, false },
	};
	unsigned int i, pad;
	bool direct, tainted = test_taint(TAINT_WARN);

	nfsd_kunit_env_init(test, &nfsd_bvec_test_program);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		kunit_info(test, "offset %u count %u", cases[i].offset,
			   cases[i].count);
		pad = nfsd_rx_place_decode(test, cases[i].offset,
					   cases[i].count, true, &direct);
		KUNIT_EXPECT_EQ(test, pad != 0, cases[i].placed);
		if (!cases[i].placed)
			continue;
		KUNIT_EXPECT_EQ(test, pad,
				(unsigned int)((cases[i].offset - NFSD_PLACE_P) &
					       ~PAGE_MASK));
		KUNIT_EXPECT_EQ(test, direct,
				IS_ALIGNED(cases[i].offset, PAGE_SIZE));
		/* the baseline layout of the same WRITE */
		nfsd_rx_place_decode(test, cases[i].offset, cases[i].count,
				     false, &direct);
		KUNIT_EXPECT_FALSE(test, direct);
	}
	/* NULL @place (the window's lookup), and a non-WRITE: no place */
	{
		__be32 head[24] = {};
		struct svc_rx_place place = {};

		head[10] = cpu_to_be32(NFSD_PLACE_FH);
		head[21] = cpu_to_be32(PAGE_SIZE);
		head[23] = cpu_to_be32(PAGE_SIZE);
		KUNIT_EXPECT_EQ(test, nfs3svc_rx_target(3, NFSPROC3_WRITE,
							head, sizeof(head),
							NULL), 0U);
		nfs3svc_rx_target(3, NFSPROC3_READ, head, sizeof(head),
				  &place);
		KUNIT_EXPECT_EQ(test, place.payload, 0U);
		/* the head ends before the data's length word */
		nfs3svc_rx_target(3, NFSPROC3_WRITE, head, 23 * XDR_UNIT,
				  &place);
		KUNIT_EXPECT_EQ(test, place.payload, 0U);
	}
	/* a WARN from an earlier suite in this boot is not this test's */
	if (!tainted)
		KUNIT_EXPECT_FALSE(test, test_taint(TAINT_WARN));
	else
		kunit_info(test, "TAINT_WARN set at entry: WARN check vacuous");
}

static struct kunit_case nfsd_bvec_test_cases[] = {
	KUNIT_CASE(nfsd_rx_target_place_test),
	KUNIT_CASE(nfsd_bvec_decode_checksum_parity_test),
	KUNIT_CASE(nfsd_bvec_decode_error_test),
	KUNIT_CASE(nfsd_bvec_dio_segments_test),
	KUNIT_CASE(nfsd_bvec_dio_bounce_trigger_test),
	KUNIT_CASE(nfsd_bvec_dio_seg_boundary_test),
	KUNIT_CASE(nfsd_bvec_dio_disposition_test),
	KUNIT_CASE(nfsd_bvec_proc_dispatch_parity_test),
	KUNIT_CASE(nfsd_bvec_nfs3_capability_test),
	KUNIT_CASE(nfsd_dio_geometry_status_test),
	KUNIT_CASE(nfsd_dio_geometry_split_test),
	KUNIT_CASE(nfsd_dio_geometry_chain_test),
	KUNIT_CASE(nfsd_dio_geometry_parent_status_test),
	KUNIT_CASE(nfsd_dio_geometry_iomap_test),
	KUNIT_CASE(nfsd_dio_geometry_iomap_race_test),
	KUNIT_CASE(nfsd_dio_geometry_replay_test),
	KUNIT_CASE(nfsd_dio_bounce_wiring_test),
	KUNIT_CASE(nfsd_dio_queue_limit_admission_test),
	KUNIT_CASE(nfsd_dio_read_window_past_max_test),
#if IS_REACHABLE(CONFIG_BTRFS_FS)
	KUNIT_CASE(nfsd_dio_geometry_btrfs_test),
#endif
	{}
};

static struct kunit_suite nfsd_bvec_test_suite = {
	.name = "nfsd-receive-bvec",
	.suite_init = nfsd_bvec_suite_init,
	.suite_exit = nfsd_bvec_suite_exit,
	.test_cases = nfsd_bvec_test_cases,
};

kunit_test_suite(nfsd_bvec_test_suite);

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_DESCRIPTION("KUnit tests for NFSD immutable receive bvec consumers");
MODULE_LICENSE("GPL");
