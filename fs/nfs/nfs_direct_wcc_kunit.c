// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the attributes of an NFS WRITE reply: the post-op attributes
 * and wcc_data of an O_DIRECT reply (hdr->dreq set) are not applied by
 * nfs_writeback_update_inode(), which only marks the change attribute, ctime,
 * mtime and block count stale, as NFSv4 gets by not asking for them; a
 * buffered reply's attributes are applied as before (RFC 1813 2.6, 3.3.7).
 *
 * Each case calls nfs_writeback_update_inode() on a regular-file inode of a
 * fake superblock whose nfs_server holds no delegation and supports the NFSv3
 * attributes. The reply carries full NFSv3 post-op attributes that differ from
 * the cached ones (another client changed the file), so an applied reply is
 * seen in i_size, the change attribute and mtime.
 */
#include <kunit/test.h>
#include <linux/fs.h>
#include <linux/iversion.h>
#include <linux/module.h>
#include <linux/nfs_fs.h>
#include <linux/nfs_xdr.h>

#include "internal.h"

#define WCC_INO		42
#define WCC_SIZE	8192		/* cached i_size */
#define WCC_SERVER_SIZE	12288		/* the size in the reply */
#define WCC_CHANGE	10		/* cached change attribute */
#define WCC_STALE	(NFS_INO_INVALID_CHANGE | NFS_INO_INVALID_CTIME | \
			 NFS_INO_INVALID_MTIME | NFS_INO_INVALID_BLOCKS)

static const struct timespec64 wcc_t0 = { .tv_sec = 100 };	/* cached */
static const struct timespec64 wcc_t1 = { .tv_sec = 200 };	/* reply */

static int wcc_no_delegation(struct inode *inode, fmode_t type, int flags)
{
	return 0;
}

static const struct nfs_rpc_ops wcc_ops = {
	.version = 3,
	.have_delegation = wcc_no_delegation,
};

/* A regular file of WCC_SIZE bytes, change attribute WCC_CHANGE, times wcc_t0. */
static struct inode *wcc_inode(struct kunit *test)
{
	struct nfs_client *clp = kunit_kzalloc(test, sizeof(*clp), GFP_KERNEL);
	struct nfs_server *server = kunit_kzalloc(test, sizeof(*server), GFP_KERNEL);
	struct super_block *sb = kunit_kzalloc(test, sizeof(*sb), GFP_KERNEL);
	struct nfs_inode *nfsi = kunit_kzalloc(test, sizeof(*nfsi), GFP_KERNEL);
	struct inode *inode;

	KUNIT_ASSERT_NOT_NULL(test, clp);
	KUNIT_ASSERT_NOT_NULL(test, server);
	KUNIT_ASSERT_NOT_NULL(test, sb);
	KUNIT_ASSERT_NOT_NULL(test, nfsi);
	clp->rpc_ops = &wcc_ops;
	server->nfs_client = clp;
	server->fattr_valid = NFS_ATTR_FATTR_V3;
	sb->s_fs_info = server;
	INIT_LIST_HEAD(&nfsi->open_files);
	inode = &nfsi->vfs_inode;
	inode->i_sb = sb;
	inode->i_ino = WCC_INO;
	inode->i_mode = S_IFREG | 0644;
	inode->__i_nlink = 1;
	spin_lock_init(&inode->i_lock);
	inode->i_mapping = &inode->i_data;
	init_rwsem(&inode->i_data.invalidate_lock);
	i_size_write(inode, WCC_SIZE);
	inode_set_iversion_raw(inode, WCC_CHANGE);
	inode_set_mtime_to_ts(inode, wcc_t0);
	inode_set_ctime_to_ts(inode, wcc_t0);
	return inode;
}

/*
 * A WRITE reply for [@offset, @offset + 4096) with full NFSv3 post-op
 * attributes: size WCC_SERVER_SIZE, change attribute @change, times wcc_t1.
 * The header is large: heap, so the frame stays small.
 */
static struct nfs_pgio_header *wcc_reply(struct kunit *test,
					 struct inode *inode, bool direct,
					 u64 offset, u64 change)
{
	struct nfs_pgio_header *hdr = kunit_kzalloc(test, sizeof(*hdr), GFP_KERNEL);
	struct nfs_fattr *fattr;

	KUNIT_ASSERT_NOT_NULL(test, hdr);
	if (direct) {
		hdr->dreq = kunit_kzalloc(test, sizeof(*hdr->dreq), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, hdr->dreq);
	}
	hdr->inode = inode;
	hdr->args.offset = offset;
	hdr->res.count = 4096;
	fattr = &hdr->fattr;
	nfs_fattr_init(fattr);
	fattr->valid = NFS_ATTR_FATTR_V3;
	fattr->mode = S_IFREG | 0644;
	fattr->nlink = 1;
	fattr->fileid = WCC_INO;
	fattr->size = WCC_SERVER_SIZE;
	fattr->du.nfs3.used = WCC_SERVER_SIZE;
	fattr->atime = wcc_t1;
	fattr->mtime = wcc_t1;
	fattr->ctime = wcc_t1;
	fattr->change_attr = change;
	return hdr;
}

static void expect_mtime(struct kunit *test, struct inode *inode,
			 const struct timespec64 *want)
{
	struct timespec64 mtime = inode_get_mtime(inode);

	KUNIT_EXPECT_TRUE(test, timespec64_equal(&mtime, want));
}

/*
 * (a) O_DIRECT replies below EOF: nothing of the reply is applied and the
 * inode is marked stale; the second reply takes the lockless no-op path.
 */
static void direct_reply_attrs_not_applied_test(struct kunit *test)
{
	struct inode *inode = wcc_inode(test);

	nfs_writeback_update_inode(wcc_reply(test, inode, true, 0, WCC_CHANGE + 1));
	KUNIT_EXPECT_EQ(test, i_size_read(inode), (loff_t)WCC_SIZE);
	KUNIT_EXPECT_EQ(test, inode_peek_iversion_raw(inode), (u64)WCC_CHANGE);
	expect_mtime(test, inode, &wcc_t0);
	KUNIT_EXPECT_EQ(test, NFS_I(inode)->cache_validity & WCC_STALE,
			(unsigned long)WCC_STALE);

	nfs_writeback_update_inode(wcc_reply(test, inode, true, 0, WCC_CHANGE + 2));
	KUNIT_EXPECT_EQ(test, i_size_read(inode), (loff_t)WCC_SIZE);
	KUNIT_EXPECT_EQ(test, inode_peek_iversion_raw(inode), (u64)WCC_CHANGE);
	expect_mtime(test, inode, &wcc_t0);
	KUNIT_EXPECT_EQ(test, NFS_I(inode)->cache_validity & WCC_STALE,
			(unsigned long)WCC_STALE);
}

/* (b) A buffered (no dreq) reply's post-op and wcc attributes are applied. */
static void buffered_reply_attrs_applied_test(struct kunit *test)
{
	struct inode *inode = wcc_inode(test);

	nfs_writeback_update_inode(wcc_reply(test, inode, false, 0, WCC_CHANGE + 1));
	KUNIT_EXPECT_EQ(test, i_size_read(inode), (loff_t)WCC_SERVER_SIZE);
	KUNIT_EXPECT_EQ(test, inode_peek_iversion_raw(inode), (u64)(WCC_CHANGE + 1));
	expect_mtime(test, inode, &wcc_t1);
	KUNIT_EXPECT_EQ(test, NFS_I(inode)->cache_validity & WCC_STALE, 0UL);
}

/*
 * (c) An extending O_DIRECT reply: i_size covers the written range
 * (nfs_writeback_check_extend()); the rest of the reply is not applied.
 */
static void direct_reply_extends_size_only_test(struct kunit *test)
{
	struct inode *inode = wcc_inode(test);

	nfs_writeback_update_inode(wcc_reply(test, inode, true, WCC_SIZE,
					     WCC_CHANGE + 1));
	KUNIT_EXPECT_EQ(test, i_size_read(inode), (loff_t)(WCC_SIZE + 4096));
	KUNIT_EXPECT_EQ(test, inode_peek_iversion_raw(inode), (u64)WCC_CHANGE);
	expect_mtime(test, inode, &wcc_t0);
	KUNIT_EXPECT_EQ(test, NFS_I(inode)->cache_validity & WCC_STALE,
			(unsigned long)WCC_STALE);
}

static struct kunit_case nfs_direct_wcc_cases[] = {
	KUNIT_CASE(direct_reply_attrs_not_applied_test),
	KUNIT_CASE(buffered_reply_attrs_applied_test),
	KUNIT_CASE(direct_reply_extends_size_only_test),
	{}
};

static struct kunit_suite nfs_direct_wcc_suite = {
	.name = "nfs-direct-write-wcc",
	.test_cases = nfs_direct_wcc_cases,
};

kunit_test_suite(nfs_direct_wcc_suite);

MODULE_DESCRIPTION("KUnit tests: attributes of an NFS O_DIRECT WRITE reply");
MODULE_LICENSE("GPL");
