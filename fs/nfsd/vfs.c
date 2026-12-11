// SPDX-License-Identifier: GPL-2.0
/*
 * File operations used by nfsd. Some of these have been ripped from
 * other parts of the kernel because they weren't exported, others
 * are partial duplicates with added or changed functionality.
 *
 * Note that several functions dget() the dentry upon which they want
 * to act, most notably those that create directory entries. Response
 * dentry's are dput()'d if necessary in the release callback.
 * So if you notice code paths that apparently fail to dput() the
 * dentry, don't worry--they have been taken care of.
 *
 * Copyright (C) 1995-1999 Olaf Kirch <okir@monad.swb.de>
 * Zerocpy NFS support (C) 2002 Hirokazu Takahashi <taka@valinux.co.jp>
 */

#include <linux/fs.h>
#include <linux/file.h>
#include <linux/splice.h>
#include <linux/falloc.h>
#include <linux/fcntl.h>
#include <linux/namei.h>
#include <linux/delay.h>
#include <linux/fsnotify.h>
#include <linux/posix_acl_xattr.h>
#include <linux/xattr.h>
#include <linux/jhash.h>
#include <linux/pagemap.h>
#include <linux/nfs_dio.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/exportfs.h>
#include <linux/sunrpc/svc_xprt.h>
#include <kunit/visibility.h>
#include <linux/writeback.h>
#include <linux/security.h>
#include <linux/sunrpc/xdr.h>
#include <linux/fileattr.h>

#ifdef CONFIG_NFSD_V4
#include "acl.h"
#include "idmap.h"
#endif /* CONFIG_NFSD_V4 */

#include "nfsd.h"
#include "auth.h"
#include "nfserr.h"
#include "nfs4ctl.h"
#include "netns.h"
#include "stats.h"
#include "vfs.h"
#include "pnfs.h"
#include "filecache.h"
#include <kunit/visibility.h>
#if IS_ENABLED(CONFIG_KUNIT)
#include <linux/export.h>
#endif
#include "trace.h"

#define NFSDDBG_FACILITY		NFSDDBG_FILEOP

bool nfsd_disable_splice_read __read_mostly;
/* Off the page cache LRU by default; NFSD_IO_BUFFERED stays selectable. */
u64 nfsd_io_cache_read __read_mostly = NFSD_IO_DIRECT;
u64 nfsd_io_cache_write __read_mostly = NFSD_IO_DIRECT;
u32 nfsd_direct_misaligned_min_bytes __read_mostly = 8192;
bool nfsd_direct_misaligned_dontcache __read_mostly = true;
/*
 * NFSv3 READ / WRITE run-to-completion, per direction (debugfs rtc_read,
 * rtc_write).  Both default on.
 */
bool nfsd_rtc_read_on __read_mostly = true;
bool nfsd_rtc_write_on __read_mostly = true;

/**
 * nfserrno - Map Linux errnos to NFS errnos
 * @errno: POSIX(-ish) error code to be mapped
 *
 * Returns the appropriate (net-endian) nfserr_* (or nfs_ok if errno is 0). If
 * it's an error we don't expect, log it once and return nfserr_io.
 */
__be32
nfserrno(int errno)
{
	static struct {
		__be32	nfserr;
		int	syserr;
	} nfs_errtbl[] = {
		{ nfs_ok, 0 },
		{ nfserr_perm, -EPERM },
		{ nfserr_noent, -ENOENT },
		{ nfserr_io, -EIO },
		{ nfserr_nxio, -ENXIO },
		{ nfserr_fbig, -E2BIG },
		{ nfserr_stale, -EBADF },
		{ nfserr_acces, -EACCES },
		{ nfserr_exist, -EEXIST },
		{ nfserr_xdev, -EXDEV },
		{ nfserr_nodev, -ENODEV },
		{ nfserr_notdir, -ENOTDIR },
		{ nfserr_isdir, -EISDIR },
		{ nfserr_inval, -EINVAL },
		{ nfserr_fbig, -EFBIG },
		{ nfserr_nospc, -ENOSPC },
		{ nfserr_rofs, -EROFS },
		{ nfserr_mlink, -EMLINK },
		{ nfserr_nametoolong, -ENAMETOOLONG },
		{ nfserr_notempty, -ENOTEMPTY },
		{ nfserr_dquot, -EDQUOT },
		{ nfserr_stale, -ESTALE },
		{ nfserr_jukebox, -ETIMEDOUT },
		{ nfserr_jukebox, -ERESTARTSYS },
		{ nfserr_jukebox, -EAGAIN },
		{ nfserr_jukebox, -EWOULDBLOCK },
		{ nfserr_jukebox, -ENOMEM },
		{ nfserr_io, -ETXTBSY },
		{ nfserr_notsupp, -EOPNOTSUPP },
		{ nfserr_toosmall, -ETOOSMALL },
		{ nfserr_serverfault, -ESERVERFAULT },
		{ nfserr_serverfault, -ENFILE },
		{ nfserr_io, -EREMOTEIO },
		{ nfserr_stale, -EOPENSTALE },
		{ nfserr_io, -EUCLEAN },
		{ nfserr_perm, -ENOKEY },
		{ nfserr_no_grace, -ENOGRACE},
		{ nfserr_io, -EBADMSG },
		{ nfserr_symlink, -ELOOP },
		{ nfserr_wrong_type, -EFTYPE },
	};
	int	i;

	for (i = 0; i < ARRAY_SIZE(nfs_errtbl); i++) {
		if (nfs_errtbl[i].syserr == errno)
			return nfs_errtbl[i].nfserr;
	}
	WARN_ONCE(1, "nfsd: non-standard errno: %d\n", errno);
	return nfserr_io;
}

/*
 * Check if we have crossed a mount point.
 * Returns an nfs error leaving *dpp and *expp unchanged,
 *  or nfs_ok having possibly changed *dpp and *expp
 */
__be32
nfsd_cross_mnt(struct svc_rqst *rqstp, struct dentry **dpp,
	       struct svc_export **expp, int access)
{
	struct svc_export *exp = *expp, *exp2 = NULL;
	struct dentry *dentry = *dpp;
	struct path path = {.mnt = mntget(exp->ex_path.mnt),
			    .dentry = dget(dentry)};
	unsigned int follow_flags = 0;
	int err = 0;
	__be32 nfserr = nfs_ok;

	if (exp->ex_flags & NFSEXP_CROSSMOUNT)
		follow_flags = LOOKUP_AUTOMOUNT;

	err = follow_down(&path, follow_flags);
	if (err < 0)
		goto out;

	if (path.mnt == exp->ex_path.mnt && path.dentry == dentry &&
	    nfsd_mountpoint(dentry, exp) == 2) {
		/* This is only a mountpoint in some other namespace */
		goto out;
	}

	exp2 = rqst_exp_get_by_name(rqstp, &path);
	if (IS_ERR(exp2)) {
		err = PTR_ERR(exp2);
		exp2 = NULL;
		/*
		 * We normally allow NFS clients to continue
		 * "underneath" a mountpoint that is not exported.
		 * The exception is V4ROOT, where no traversal is ever
		 * allowed without an explicit export of the new
		 * directory.
		 */
		if (err == -ENOENT && !(exp->ex_flags & NFSEXP_V4ROOT))
			err = 0;
	} else if (nfsd_v4client(rqstp) ||
		(exp->ex_flags & NFSEXP_CROSSMOUNT) || EX_NOHIDE(exp2)) {
		nfserr = check_nfsd_access(exp2, rqstp, access);
		if (nfserr == nfs_ok) {
			/* successfully crossed mount point */
			/*
			 * This is subtle: path.dentry is *not* on path.mnt
			 * at this point.  The only reason we are safe is that
			 * original mnt is pinned down by exp, so we should
			 * put path *before* putting exp
			 */
			*dpp = path.dentry;
			path.dentry = dentry;
			*expp = exp2;
			exp2 = exp;
		}
	}
out:
	path_put(&path);
	if (exp2)
		exp_put(exp2);
	if (nfserr)
		return nfserr;
	return nfserrno(err);
}

static void follow_to_parent(struct path *path)
{
	struct dentry *dp;

	while (path->dentry == path->mnt->mnt_root && follow_up(path))
		;
	dp = dget_parent(path->dentry);
	dput(path->dentry);
	path->dentry = dp;
}

static __be32 nfsd_lookup_parent(struct svc_rqst *rqstp, struct dentry *dparent,
				 struct svc_export **exp, struct dentry **dentryp,
				 int access)
{
	struct svc_export *exp2;
	struct path path = {.mnt = mntget((*exp)->ex_path.mnt),
			    .dentry = dget(dparent)};
	__be32 nfserr = nfs_ok;

	follow_to_parent(&path);

	exp2 = rqst_exp_parent(rqstp, &path);
	if (PTR_ERR(exp2) == -ENOENT) {
		*dentryp = dget(dparent);
	} else if (IS_ERR(exp2)) {
		nfserr = nfserrno(PTR_ERR(exp2));
	} else {
		nfserr = check_nfsd_access(exp2, rqstp, access);
		if (nfserr != nfs_ok) {
			exp_put(exp2);
		} else {
			*dentryp = dget(path.dentry);
			exp_put(*exp);
			*exp = exp2;
		}
	}
	path_put(&path);
	return nfserr;
}

/*
 * For nfsd purposes, we treat V4ROOT exports as though there was an
 * export at *every* directory.
 * We return:
 * '1' if this dentry *must* be an export point,
 * '2' if it might be, if there is really a mount here, and
 * '0' if there is no chance of an export point here.
 */
int nfsd_mountpoint(struct dentry *dentry, struct svc_export *exp)
{
	if (!d_inode(dentry))
		return 0;
	if (exp->ex_flags & NFSEXP_V4ROOT)
		return 1;
	if (nfsd4_is_junction(dentry))
		return 1;
	if (d_managed(dentry))
		/*
		 * Might only be a mountpoint in a different namespace,
		 * but we need to check.
		 */
		return 2;
	return 0;
}

__be32
nfsd_lookup_dentry(struct svc_rqst *rqstp, struct svc_fh *fhp,
		   const char *name, unsigned int len,
		   struct svc_export **exp_ret, struct dentry **dentry_ret,
		   int access)
{
	struct svc_export	*exp;
	struct dentry		*dparent;
	struct dentry		*dentry;
	int			host_err;

	trace_nfsd_vfs_lookup(rqstp, fhp, name, len);

	dparent = fhp->fh_dentry;
	exp = exp_get(fhp->fh_export);

	/* Lookup the name, but don't follow links */
	if (name_is_dot_dotdot(name, len)) {
		if (len==1)
			dentry = dget(dparent);
		else if (dparent != exp->ex_path.dentry)
			dentry = dget_parent(dparent);
		else if (!EX_NOHIDE(exp) && !nfsd_v4client(rqstp))
			dentry = dget(dparent); /* .. == . just like at / */
		else {
			/* checking mountpoint crossing is very different when stepping up */
			__be32 nfserr = nfsd_lookup_parent(rqstp, dparent,
							   &exp, &dentry, access);

			if (nfserr) {
				exp_put(exp);
				return nfserr;
			}
		}
	} else {
		dentry = lookup_one_unlocked(&nop_mnt_idmap,
					     &QSTR_LEN(name, len), dparent);
		host_err = PTR_ERR(dentry);
		if (IS_ERR(dentry))
			goto out_nfserr;
		if (nfsd_mountpoint(dentry, exp)) {
			__be32 nfserr = nfsd_cross_mnt(rqstp, &dentry, &exp,
						       access);

			if (nfserr) {
				dput(dentry);
				exp_put(exp);
				return nfserr;
			}
		}
	}
	*dentry_ret = dentry;
	*exp_ret = exp;
	return 0;

out_nfserr:
	exp_put(exp);
	return nfserrno(host_err);
}

/**
 * __nfsd_lookup - look up a single path component for nfsd
 *
 * @rqstp:   the request context
 * @fhp:     the file handle of the directory
 * @name:    the component name, or %NULL to look up parent
 * @len:     length of name to examine
 * @resfh:   pointer to pre-initialised filehandle to hold result.
 * @access:  NFSD_MAY_* flags for the fh_verify() of @fhp; adding
 *	     NFSD_MAY_BYPASS_FLAVOR skips the export security flavor checks,
 *	     NFSD_MAY_BYPASS_PORT the export's secure-port check
 *
 * Variant of nfsd_lookup() that takes the fh_verify() access flags.
 * The filehandle and mountpoint crossing rules are documented there.
 */
__be32
__nfsd_lookup(struct svc_rqst *rqstp, struct svc_fh *fhp, const char *name,
	      unsigned int len, struct svc_fh *resfh, int access)
{
	struct svc_export	*exp;
	struct dentry		*dentry;
	bool crossed;
	__be32 err;

	err = fh_verify(rqstp, fhp, S_IFDIR, access);
	if (err)
		return err;
	err = nfsd_lookup_dentry(rqstp, fhp, name, len, &exp, &dentry, access);
	if (err)
		return err;
	/*
	 * Note: we compose the file handle now, but as the
	 * dentry may be negative, it may need to be updated.
	 */
	crossed = exp != fhp->fh_export;
	err = fh_compose(resfh, exp, dentry, fhp);
	if (!err && d_really_is_negative(dentry))
		err = nfserr_noent;
	/*
	 * The crossing checked exp but did not install exp's creds, and
	 * an NFSv4 stateid op uses the new filehandle without fh_verify().
	 */
	if (!err && crossed && nfsd_v4client(rqstp))
		err = nfserrno(nfsd_setuser(rqstp, &rqstp->rq_cred, exp));

	dput(dentry);
	exp_put(exp);
	return err;
}

/**
 * nfsd_maybe_reset_write_verifier - Reset the write verifier after an I/O error
 * @nn: nfsd namespace holding the write verifier
 * @rqstp: RPC transaction context
 * @err: errno reported by the failed operation
 *
 * A write verifier reset tells clients that unstable data the server has
 * already acknowledged might have been lost. Client response is to resend
 * in-flight dirty data.
 *
 * Context: Process context.
 */
void nfsd_maybe_reset_write_verifier(struct nfsd_net *nn,
				     struct svc_rqst *rqstp, int err)
{
	switch (err) {
	case -EAGAIN:
	case -ESTALE:
		/*
		 * Neither of these are the result of a problem with
		 * durable storage, so avoid a write verifier reset.
		 */
		break;
	default:
		nfsd_reset_write_verifier(nn);
		trace_nfsd_writeverf_reset(nn, rqstp, err);
	}
}

/*
 * Commit metadata changes to stable storage.
 */
static int
commit_inode_metadata(struct inode *inode)
{
	const struct export_operations *export_ops = inode->i_sb->s_export_op;

	if (export_ops->commit_metadata)
		return export_ops->commit_metadata(inode);
	return sync_inode_metadata(inode, 1);
}

static int
commit_metadata(struct svc_fh *fhp)
{
	struct inode *inode = d_inode(fhp->fh_dentry);

	if (!EX_ISSYNC(fhp->fh_export))
		return 0;
	return commit_inode_metadata(inode);
}

/*
 * Go over the attributes and take care of the small differences between
 * NFS semantics and what Linux expects.
 */
static void
nfsd_sanitize_attrs(struct inode *inode, struct iattr *iap)
{
	/* Ignore mode updates on symlinks */
	if (S_ISLNK(inode->i_mode))
		iap->ia_valid &= ~ATTR_MODE;

	/* sanitize the mode change */
	if (iap->ia_valid & ATTR_MODE) {
		iap->ia_mode &= S_IALLUGO;
		iap->ia_mode |= (inode->i_mode & ~S_IALLUGO);
	}

	/* Revoke setuid/setgid on chown */
	if (!S_ISDIR(inode->i_mode) &&
	    ((iap->ia_valid & ATTR_UID) || (iap->ia_valid & ATTR_GID))) {
		iap->ia_valid |= ATTR_KILL_PRIV;
		if (iap->ia_valid & ATTR_MODE) {
			/* we're setting mode too, just clear the s*id bits */
			iap->ia_mode &= ~S_ISUID;
			if (iap->ia_mode & S_IXGRP)
				iap->ia_mode &= ~S_ISGID;
		} else {
			/* set ATTR_KILL_* bits and let VFS handle it */
			iap->ia_valid |= ATTR_KILL_SUID;
			iap->ia_valid |=
				setattr_should_drop_sgid(&nop_mnt_idmap, inode);
		}
	}
}

static __be32
nfsd_may_truncate(struct svc_rqst *rqstp, struct svc_fh *fhp,
		  struct iattr *iap)
{
	struct inode *inode = d_inode(fhp->fh_dentry);

	if (iap->ia_size >= i_size_read(inode))
		return nfs_ok;

	return nfsd_permission(&rqstp->rq_cred, fhp->fh_export, fhp->fh_dentry,
			       NFSD_MAY_TRUNC | NFSD_MAY_OWNER_OVERRIDE);
}

static __be32
nfsd_get_write_access(struct svc_fh *fhp)
{
	return nfserrno(get_write_access(d_inode(fhp->fh_dentry)));
}

static int __nfsd_setattr(struct dentry *dentry, struct iattr *iap)
{
	int host_err;

	if (iap->ia_valid & ATTR_SIZE) {
		/*
		 * RFC5661, Section 18.30.4:
		 *   Changing the size of a file with SETATTR indirectly
		 *   changes the time_modify and change attributes.
		 *
		 * (and similar for the older RFCs)
		 */
		struct iattr size_attr = {
			.ia_valid	= ATTR_SIZE | ATTR_CTIME | ATTR_MTIME,
			.ia_size	= iap->ia_size,
		};

		if (iap->ia_size < 0)
			return -EFBIG;

		host_err = notify_change(&nop_mnt_idmap, dentry, &size_attr, NULL);
		if (host_err)
			return host_err;
		iap->ia_valid &= ~ATTR_SIZE;

		/*
		 * Avoid the additional setattr call below if the only other
		 * attribute that the client sends is the mtime, as we update
		 * it as part of the size change above.
		 */
		if ((iap->ia_valid & ~ATTR_MTIME) == 0)
			return 0;
	}

	if ((iap->ia_valid & ~ATTR_DELEG) == 0)
		return 0;

	/*
	 * If ATTR_DELEG is set, then this is an update from a client that
	 * holds a delegation. If this is an update for only the atime, the
	 * ctime should not be changed. If the update contains the mtime
	 * too, then ATTR_CTIME should already be set.
	 */
	if (!(iap->ia_valid & ATTR_DELEG))
		iap->ia_valid |= ATTR_CTIME;

	return notify_change(&nop_mnt_idmap, dentry, iap, NULL);
}

/**
 * nfsd_setattr - Set various file attributes.
 * @rqstp: controlling RPC transaction
 * @fhp: filehandle of target
 * @attr: attributes to set
 * @guardtime: do not act if ctime.tv_sec does not match this timestamp
 *
 * This call may adjust the contents of @attr (in particular, this
 * call may change the bits in the na_iattr.ia_valid field).
 *
 * Returns nfs_ok on success, otherwise an NFS status code is
 * returned. Caller must release @fhp by calling fh_put in either
 * case.
 */
__be32
nfsd_setattr(struct svc_rqst *rqstp, struct svc_fh *fhp,
	     struct nfsd_attrs *attr, const struct timespec64 *guardtime)
{
	struct dentry	*dentry;
	struct inode	*inode;
	struct iattr	*iap = attr->na_iattr;
	int		accmode = NFSD_MAY_SATTR;
	umode_t		ftype = 0;
	__be32		err;
	int		host_err = 0;
	bool		get_write_count;
	bool		size_change = (iap->ia_valid & ATTR_SIZE);
	int		retries;

	trace_nfsd_vfs_setattr(rqstp, fhp, iap, guardtime);

	if (iap->ia_valid & ATTR_SIZE) {
		accmode |= NFSD_MAY_WRITE|NFSD_MAY_OWNER_OVERRIDE;
		ftype = S_IFREG;
	}

	/*
	 * If utimes(2) and friends are called with times not NULL, we should
	 * not set NFSD_MAY_WRITE bit. Otherwise fh_verify->nfsd_permission
	 * will return EACCES, when the caller's effective UID does not match
	 * the owner of the file, and the caller is not privileged. In this
	 * situation, we should return EPERM(notify_change will return this).
	 */
	if (iap->ia_valid & (ATTR_ATIME | ATTR_MTIME)) {
		accmode |= NFSD_MAY_OWNER_OVERRIDE;
		if (!(iap->ia_valid & (ATTR_ATIME_SET | ATTR_MTIME_SET)))
			accmode |= NFSD_MAY_WRITE;
	}

	/* Callers that do fh_verify should do the fh_want_write: */
	get_write_count = !fhp->fh_dentry;

	/* Get inode */
	err = fh_verify(rqstp, fhp, ftype, accmode);
	if (err)
		return err;
	if (get_write_count) {
		host_err = fh_want_write(fhp);
		if (host_err)
			goto out;
	}

	dentry = fhp->fh_dentry;
	inode = d_inode(dentry);

	nfsd_sanitize_attrs(inode, iap);

	/*
	 * The size case is special, it changes the file in addition to the
	 * attributes, and file systems don't expect it to be mixed with
	 * "random" attribute changes.  We thus split out the size change
	 * into a separate call to ->setattr, and do the rest as a separate
	 * setattr call.
	 */
	if (size_change) {
		err = nfsd_get_write_access(fhp);
		if (err)
			return err;
		/*
		 * Not under inode_lock: the LAYOUTCOMMIT that a client sends
		 * before it returns its layout takes it.
		 */
		err = nfserrno(nfsd_break_layouts(inode, NULL));
		if (err) {
			put_write_access(inode);
			return err;
		}
	}

	inode_lock(inode);
	if (size_change) {
		err = nfsd_may_truncate(rqstp, fhp, iap);
		if (err)
			goto out_unlock;
	}
	err = fh_fill_pre_attrs(fhp);
	if (err)
		goto out_unlock;

	if (guardtime) {
		struct timespec64 ctime = inode_get_ctime(inode);
		if ((u32)guardtime->tv_sec != (u32)ctime.tv_sec ||
		    guardtime->tv_nsec != ctime.tv_nsec) {
			err = nfserr_notsync;
			goto out_fill_attrs;
		}
	}

	for (retries = 1;;) {
		struct iattr attrs;

		/*
		 * notify_change() can alter its iattr argument, making
		 * @iap unsuitable for submission multiple times. Make a
		 * copy for every loop iteration.
		 */
		attrs = *iap;
		host_err = __nfsd_setattr(dentry, &attrs);
		if (host_err != -EAGAIN || !retries--)
			break;
		if (!nfsd_wait_for_delegreturn(rqstp, inode))
			break;
	}
	if (attr->na_seclabel && attr->na_seclabel->len)
		attr->na_labelerr = security_inode_setsecctx(dentry,
			attr->na_seclabel->data, attr->na_seclabel->len);
	if (IS_ENABLED(CONFIG_FS_POSIX_ACL) && attr->na_dpacl) {
		if (!S_ISDIR(inode->i_mode))
			attr->na_dpaclerr = -EINVAL;
		else if (attr->na_dpacl->a_count > 0)
			/* a_count == 0 means delete the ACL. */
			attr->na_dpaclerr = set_posix_acl(&nop_mnt_idmap,
						dentry, ACL_TYPE_DEFAULT,
						attr->na_dpacl);
		else
			attr->na_dpaclerr = set_posix_acl(&nop_mnt_idmap,
						dentry, ACL_TYPE_DEFAULT,
						NULL);
	}
	if (IS_ENABLED(CONFIG_FS_POSIX_ACL) && attr->na_pacl) {
		/*
		 * For any file system that is not ACL_SCOPE_FILE_OBJECT,
		 * a_count == 0 MUST reply nfserr_inval.
		 * For a file system that is ACL_SCOPE_FILE_OBJECT,
		 * a_count == 0 deletes the ACL.
		 * XXX File systems that are ACL_SCOPE_FILE_OBJECT
		 * are not yet supported.
		 */
		if (attr->na_pacl->a_count > 0)
			attr->na_paclerr = set_posix_acl(&nop_mnt_idmap,
							dentry, ACL_TYPE_ACCESS,
							attr->na_pacl);
		else
			attr->na_paclerr = -EINVAL;
	}
out_fill_attrs:
	/*
	 * RFC 1813 Section 3.3.2 does not mandate that an NFS server
	 * returns wcc_data for SETATTR. Some client implementations
	 * depend on receiving wcc_data, however, to sort out partial
	 * updates (eg., the client requested that size and mode be
	 * modified, but the server changed only the file mode).
	 */
	fh_fill_post_attrs(fhp);
out_unlock:
	inode_unlock(inode);
	if (size_change)
		put_write_access(inode);
out:
	if (!host_err && !attr->na_nocommit)
		host_err = commit_metadata(fhp);
	return err != 0 ? err : nfserrno(host_err);
}

#if defined(CONFIG_NFSD_V4)
/*
 * NFS junction information is stored in an extended attribute.
 */
#define NFSD_JUNCTION_XATTR_NAME	XATTR_TRUSTED_PREFIX "junction.nfs"

/**
 * nfsd4_is_junction - Test if an object could be an NFS junction
 *
 * @dentry: object to test
 *
 * Returns 1 if "dentry" appears to contain NFS junction information.
 * Otherwise 0 is returned.
 */
int nfsd4_is_junction(struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);

	if (inode == NULL)
		return 0;
	if (inode->i_mode & S_IXUGO)
		return 0;
	if (!(inode->i_mode & S_ISVTX))
		return 0;
	if (vfs_getxattr(&nop_mnt_idmap, dentry, NFSD_JUNCTION_XATTR_NAME,
			 NULL, 0) <= 0)
		return 0;
	return 1;
}

/**
 * nfsd_clone_file_range - Clone a range of one file into another
 * @src: file the range is cloned from
 * @src_pos: offset in @src where the source range begins
 * @dst: file the range is cloned into
 * @dst_pos: offset in @dst where the destination range begins
 * @count: length of the range, or zero to clone through end-of-file
 * @since: receives @dst's writeback error state, sampled before the clone
 *
 * A caller that has to place the cloned data on durable storage passes
 * @since to nfsd_clone_sync_range() once this call succeeds. Sampling
 * happens here because a writeback error raised by the clone's own
 * dirty pages has to fall inside the sampled interval.
 *
 * Context: Process context.
 * Return: zero on success, or a negative errno
 */
int nfsd_clone_file_range(struct file *src, u64 src_pos, struct file *dst,
			  u64 dst_pos, u64 count, errseq_t *since)
{
	loff_t cloned;
	int ret;

	/* The filesystem breaks the layouts of both files */
	ret = nfsd_break_layouts(file_inode(src),
				 file_inode(dst) != file_inode(src) ?
				 file_inode(dst) : NULL);
	if (ret)
		return ret;

	*since = READ_ONCE(dst->f_wb_err);
	cloned = vfs_clone_file_range(src, src_pos, dst, dst_pos, count, 0);
	if (cloned < 0)
		return cloned;
	if (count && cloned != count)
		return -EINVAL;
	return 0;
}

/**
 * nfsd_clone_sync_range - Commit a cloned range to durable storage
 * @src: file the range was cloned from, whose metadata is committed too
 * @dst: file the range was cloned into
 * @dst_pos: offset in @dst where the cloned range begins
 * @count: length of the range, or zero if the clone ran to end-of-file
 * @since: @dst's writeback error state as sampled by
 *	   nfsd_clone_file_range()
 *
 * Context: Process context.
 * Return: zero on success, or a negative errno
 */
int nfsd_clone_sync_range(struct file *src, struct file *dst, u64 dst_pos,
			  u64 count, errseq_t since)
{
	loff_t dst_end = count ? dst_pos + count - 1 : LLONG_MAX;
	int status;

	status = vfs_fsync_range(dst, dst_pos, dst_end, 0);
	if (!status)
		status = filemap_check_wb_err(dst->f_mapping, since);
	if (!status) {
		/*
		 * A reflink marks extents shared in the source inode too,
		 * so the source's metadata has to reach durable storage
		 * even though its data is untouched.
		 */
		status = commit_inode_metadata(file_inode(src));
	}
	return status;
}

ssize_t nfsd_copy_file_range(struct file *src, u64 src_pos, struct file *dst,
			     u64 dst_pos, u64 count)
{
	ssize_t ret;

	/*
	 * Limit copy to 4MB to prevent indefinitely blocking an nfsd
	 * thread and client rpc slot.  The choice of 4MB is somewhat
	 * arbitrary.  We might instead base this on r/wsize, or make it
	 * tunable, or use a time instead of a byte limit, or implement
	 * asynchronous copy.  In theory a client could also recognize a
	 * limit like this and pipeline multiple COPY requests.
	 */
	count = min_t(u64, count, 1 << 22);
	ret = vfs_copy_file_range(src, src_pos, dst, dst_pos, count, 0);

	if (ret == -EOPNOTSUPP || ret == -EXDEV)
		ret = vfs_copy_file_range(src, src_pos, dst, dst_pos, count,
					  COPY_FILE_SPLICE);
	return ret;
}

__be32 nfsd4_vfs_fallocate(struct svc_rqst *rqstp, struct svc_fh *fhp,
			   struct file *file, loff_t offset, loff_t len,
			   int flags)
{
	int error;

	if (!S_ISREG(file_inode(file)->i_mode))
		return nfserr_inval;

	error = nfsd_break_layouts(file_inode(file), NULL);
	if (!error)
		error = vfs_fallocate(file, flags, offset, len);
	if (!error)
		error = commit_metadata(fhp);

	return nfserrno(error);
}
#endif /* defined(CONFIG_NFSD_V4) */

/**
 * nfsd_access - Check caller's access rights to a file system object
 * @rqstp: RPC transaction context
 * @fhp: target NFS filehandle
 * @maps: tables mapping on-the-wire access bits to NFSD_MAY flags
 * @access: requested access bits on entry, permitted bits on return
 * @supported: optional output of the access bits the server supports
 *
 * Return: nfs_ok on success, otherwise an nfserr status code
 */
__be32 nfsd_access(struct svc_rqst *rqstp, struct svc_fh *fhp,
		   const struct nfsd_access_maps *maps,
		   u32 *access, u32 *supported)
{
	const struct nfsd_access_map *map;
	struct svc_export	*export;
	struct dentry		*dentry;
	u32			query, result = 0, sresult = 0;
	__be32			error;

	error = fh_verify(rqstp, fhp, 0, NFSD_MAY_NOP);
	if (error)
		goto out;

	export = fhp->fh_export;
	dentry = fhp->fh_dentry;

	if (d_is_reg(dentry))
		map = maps->regular;
	else if (d_is_dir(dentry))
		map = maps->directory;
	else
		map = maps->other;

	query = *access;
	for  (; map->access; map++) {
		if (map->access & query) {
			__be32 err2;

			sresult |= map->access;

			err2 = nfsd_permission(&rqstp->rq_cred, export,
					       dentry, map->may);
			switch (err2) {
			case nfs_ok:
				result |= map->access;
				break;
				
			/* the following error codes just mean the access was not allowed,
			 * rather than an error occurred */
			case nfserr_rofs:
			case nfserr_acces:
			case nfserr_perm:
				/* simply don't "or" in the access bit. */
				break;
			default:
				error = err2;
				goto out;
			}
		}
	}
	*access = result;
	if (supported)
		*supported = sresult;

 out:
	return error;
}

int nfsd_open_break_lease(struct inode *inode, int access)
{
	unsigned int mode;

	if (access & NFSD_MAY_NOT_BREAK_LEASE)
		return 0;
	mode = (access & NFSD_MAY_WRITE) ? O_WRONLY : O_RDONLY;
	return break_lease(inode, mode | O_NONBLOCK);
}

static bool nfsd_other_layouts(struct inode *inode)
{
	return nfsd4_layout_holders(inode) & NFSD_LAYOUTS_OTHER;
}

/**
 * nfsd_break_layouts - Recall the layouts of one or two files
 * @inode: file that is about to be modified
 * @inode2: the other file of a COPY or CLONE, or NULL
 *
 * Context: Process context. Sleeps for up to NFSD_LAYOUTRETURN_TIMEOUT.
 *
 * Return: zero if no layout is left, -EWOULDBLOCK while a recall is under
 * way, or -ENOMEM
 */
int nfsd_break_layouts(struct inode *inode, struct inode *inode2)
{
	long timeout = NFSD_LAYOUTRETURN_TIMEOUT;
	unsigned int holders;
	int ret, ret2 = 0;

	holders = nfsd4_layout_holders(inode);
	if (inode2)
		holders |= nfsd4_layout_holders(inode2);
	if (!holders)
		return 0;

	/* Start the recalls without waiting, unlike the filesystem's break */
	ret = break_layout(inode, false);
	if (inode2)
		ret2 = break_layout(inode2, false);
	if (ret != -EWOULDBLOCK && ret2 != -EWOULDBLOCK)
		return ret ? ret : ret2;
	/*
	 * Briefly wait for other clients' layouts if this started their
	 * recall, as for delegations. The client of this request returns its
	 * own only after its I/O through them.
	 */
	if ((holders & NFSD_LAYOUTS_OWN) || !(holders & NFSD_LAYOUTS_IDLE))
		return -EWOULDBLOCK;

	timeout = wait_var_event_timeout(inode, !nfsd_other_layouts(inode),
					 timeout);
	if (inode2 && timeout)
		wait_var_event_timeout(inode2, !nfsd_other_layouts(inode2),
				       timeout);
	ret = break_layout(inode, false);
	if (!ret && inode2)
		ret = break_layout(inode2, false);
	return ret;
}

/*
 * Open an existing file or directory.
 * The may_flags argument indicates the type of open (read/write/lock)
 * and additional flags.
 * N.B. After this call fhp needs an fh_put
 */
static int
__nfsd_open(struct svc_fh *fhp, umode_t type, int may_flags, struct file **filp)
{
	struct path	path;
	struct inode	*inode;
	struct file	*file;
	int		flags = O_RDONLY|O_LARGEFILE;
	int		host_err = -EPERM;

	path.mnt = fhp->fh_export->ex_path.mnt;
	path.dentry = fhp->fh_dentry;
	inode = d_inode(path.dentry);

	if (IS_APPEND(inode) && (may_flags & NFSD_MAY_WRITE))
		goto out;

	if (!inode->i_fop)
		goto out;

	host_err = nfsd_open_break_lease(inode, may_flags);
	if (host_err) /* NOMEM or WOULDBLOCK */
		goto out;

	if (may_flags & NFSD_MAY_WRITE) {
		if (may_flags & NFSD_MAY_READ)
			flags = O_RDWR|O_LARGEFILE;
		else
			flags = O_WRONLY|O_LARGEFILE;
	}

	file = dentry_open(&path, flags, current_cred());
	if (IS_ERR(file)) {
		host_err = PTR_ERR(file);
		goto out;
	}

	host_err = security_file_post_open(file, may_flags);
	if (host_err) {
		fput(file);
		goto out;
	}

	*filp = file;
out:
	return host_err;
}

__be32
nfsd_open(struct svc_rqst *rqstp, struct svc_fh *fhp, umode_t type,
		int may_flags, struct file **filp)
{
	__be32 err;
	int host_err;
	bool retried = false;

	/*
	 * If we get here, then the client has already done an "open",
	 * and (hopefully) checked permission - so allow OWNER_OVERRIDE
	 * in case a chmod has now revoked permission.
	 *
	 * Arguably we should also allow the owner override for
	 * directories, but we never have and it doesn't seem to have
	 * caused anyone a problem.  If we were to change this, note
	 * also that our filldir callbacks would need a variant of
	 * lookup_one_positive_unlocked() that doesn't check permissions.
	 */
	if (type == S_IFREG)
		may_flags |= NFSD_MAY_OWNER_OVERRIDE;
retry:
	err = fh_verify(rqstp, fhp, type, may_flags);
	if (!err) {
		host_err = __nfsd_open(fhp, type, may_flags, filp);
		if (host_err == -EOPENSTALE && !retried) {
			retried = true;
			fh_put(fhp);
			goto retry;
		}
		err = nfserrno(host_err);
	}
	return err;
}

/**
 * nfsd_open_verified - Open a regular file for the filecache
 * @fhp: NFS filehandle of the file to open
 * @type: S_IFMT inode type allowed (0 means any type is allowed)
 * @may_flags: internal permission flags
 * @filp: OUT: open "struct file *"
 *
 * Returns zero on success, or a negative errno value.
 */
int
nfsd_open_verified(struct svc_fh *fhp, umode_t type, int may_flags, struct file **filp)
{
	return __nfsd_open(fhp, type, may_flags, filp);
}

/*
 * Grab and keep cached pages associated with a file in the svc_rqst
 * so that they can be passed to the network sendmsg routines
 * directly. They will be released after the sending has completed.
 *
 * Return values: Number of bytes consumed, or -EIO if there are no
 * remaining pages in rqstp->rq_pages.
 */
static int
nfsd_splice_actor(struct pipe_inode_info *pipe, struct pipe_buffer *buf,
		  struct splice_desc *sd)
{
	struct svc_rqst *rqstp = sd->u.data;
	struct page *page = buf->page;	// may be a compound one
	unsigned offset = buf->offset;
	struct page *last_page;

	last_page = page + (offset + sd->len - 1) / PAGE_SIZE;
	for (page += offset / PAGE_SIZE; page <= last_page; page++) {
		/*
		 * Skip page replacement when extending the contents of the
		 * current page.  But note that we may get two zero_pages in a
		 * row from shmem.
		 */
		if (page == *(rqstp->rq_next_page - 1) &&
		    offset_in_page(rqstp->rq_res.page_base +
				   rqstp->rq_res.page_len))
			continue;
		if (unlikely(!svc_rqst_replace_page(rqstp, page)))
			return -EIO;
	}
	if (rqstp->rq_res.page_len == 0)	// first call
		rqstp->rq_res.page_base = offset % PAGE_SIZE;
	rqstp->rq_res.page_len += sd->len;
	return sd->len;
}

static int nfsd_direct_splice_actor(struct pipe_inode_info *pipe,
				    struct splice_desc *sd)
{
	return __splice_from_pipe(pipe, sd, nfsd_splice_actor);
}

static u32 nfsd_eof_on_read(struct file *file, loff_t offset, ssize_t len,
		size_t expected)
{
	if (expected != 0 && len == 0)
		return 1;
	if (offset+len >= i_size_read(file_inode(file)))
		return 1;
	return 0;
}

static __be32 nfsd_finish_read(struct svc_rqst *rqstp, struct svc_fh *fhp,
			       struct file *file, loff_t offset,
			       unsigned long *count, u32 *eof, ssize_t host_err,
			       u64 storage_start)
{
	nfsd_stats_io_read_storage_add(fhp->fh_export,
				       nfsd_storage_read_bytes() - storage_start);
	if (host_err >= 0) {
		struct nfsd_net *nn = net_generic(SVC_NET(rqstp), nfsd_net_id);

		nfsd_stats_io_read_add(nn, fhp->fh_export, host_err);
		*eof = nfsd_eof_on_read(file, offset, host_err, *count);
		*count = host_err;
		trace_nfsd_read_io_done(rqstp, fhp, offset, *count);
		return 0;
	} else {
		trace_nfsd_read_err(rqstp, fhp, offset, host_err);
		return nfserrno(host_err);
	}
}

/**
 * nfsd_splice_read - Perform a VFS read using a splice pipe
 * @rqstp: RPC transaction context
 * @fhp: file handle of file to be read
 * @file: opened struct file of file to be read
 * @offset: starting byte offset
 * @count: IN: requested number of bytes; OUT: number of bytes read
 * @eof: OUT: set non-zero if operation reached the end of the file
 *
 * Returns nfs_ok on success, otherwise an nfserr stat value is
 * returned.
 */
__be32 nfsd_splice_read(struct svc_rqst *rqstp, struct svc_fh *fhp,
			struct file *file, loff_t offset, unsigned long *count,
			u32 *eof)
{
	u64 storage_start = nfsd_storage_read_bytes();
	ssize_t host_err;

	trace_nfsd_read_splice(rqstp, fhp, offset, *count);
	host_err = vfs_splice_to_actor(file, offset, *count,
				       nfsd_direct_splice_actor, rqstp);
	return nfsd_finish_read(rqstp, fhp, file, offset, count, eof, host_err,
				storage_start);
}

/**
 * nfsd_direct_read_window_fits - Whether a READ's direct-I/O window is legal
 * @offset: starting byte offset of the READ
 * @count: number of bytes requested
 * @align: direct-I/O offset alignment, a power of two
 *
 * nfsd_direct_read() reads [round_down(@offset, @align),
 * round_up(@offset + @count, @align)).  NFSD has already clamped
 * @offset + @count to OFFSET_MAX, but rounding the end up can still pass
 * it: a READ ending in the last alignment unit below 2^63 yields an end of
 * exactly 2^63, which rw_verify_area() rejects with -EINVAL.  That window
 * cannot be shortened either, because a clamped end is unaligned.
 *
 * Return: true when the aligned window ends at or below OFFSET_MAX.
 */
VISIBLE_IF_KUNIT bool nfsd_direct_read_window_fits(loff_t offset,
						   unsigned long count,
						   u32 align)
{
	u64 end;

	if (offset < 0 || !align || !is_power_of_2(align))
		return false;
	if (check_add_overflow((u64)offset, (u64)count, &end))
		return false;
	/* round_up(end, align) <= OFFSET_MAX, computed without overflow */
	return end <= round_down((u64)OFFSET_MAX, align);
}
EXPORT_SYMBOL_IF_KUNIT(nfsd_direct_read_window_fits);

/*
 * The byte range of the client's READ request is expanded on both ends
 * until it meets the underlying file system's direct I/O alignment
 * requirements. After the internal read is complete, the byte range of
 * the NFS READ payload is reduced to the byte range that was originally
 * requested.
 *
 * Note that a direct read can be done only when the xdr_buf containing
 * the NFS READ reply does not already have contents in its .pages array.
 * Direct I/O alignment can be restrictive, and with .page_len zero the
 * read buffer starts on a page boundary.
 */
static u64 nfsd_direct_read_prep(struct svc_rqst *rqstp, struct svc_fh *fhp,
				 struct nfsd_file *nf, loff_t offset,
				 unsigned long count, struct page **page,
				 struct kiocb *kiocb, struct iov_iter *iter)
{
	u64 dio_start, dio_end;
	unsigned long v, total;
	size_t len;

	init_sync_kiocb(kiocb, nf->nf_file);
	kiocb->ki_flags |= IOCB_DIRECT;

	/* Read a properly-aligned region of bytes into rq_bvec */
	dio_start = round_down(offset, nf->nf_dio_read_offset_align);
	dio_end = round_up((u64)offset + count, nf->nf_dio_read_offset_align);

	kiocb->ki_pos = dio_start;

	/*
	 * A confined READ reads into region pages, in its own reply slots;
	 * nfsd_direct_read_ok() checked the aligned span fits what is left.
	 * The region fills the slots from rq_next_page, so start it at @page.
	 */
	rqstp->rq_next_page = page;
	WARN_ON_ONCE(svc_rqst_rx_region_held(rqstp) &&
		     !svc_rqst_rx_region_fill(rqstp,
				DIV_ROUND_UP(dio_end - dio_start, PAGE_SIZE)));

	v = 0;
	total = dio_end - dio_start;
	while (total && v < rqstp->rq_maxpages && page < rqstp->rq_page_end) {
		len = min_t(size_t, total, PAGE_SIZE);
		bvec_set_page(&rqstp->rq_bvec[v], *page, len, 0);

		total -= len;
		++page;
		++v;
	}
	rqstp->rq_next_page = page;

	trace_nfsd_read_direct(rqstp, fhp, offset, count - total);
	iov_iter_bvec(iter, ITER_DEST, rqstp->rq_bvec, v,
		      dio_end - dio_start - total);
	return dio_start;
}

static __be32 nfsd_direct_read_end(struct svc_rqst *rqstp, struct svc_fh *fhp,
				   struct nfsd_file *nf, loff_t offset,
				   u64 dio_start, unsigned long *count,
				   u32 *eof, ssize_t host_err,
				   u64 storage_start)
{
	if (host_err >= 0) {
		unsigned int pad = offset - dio_start;

		/* Compute the count of bytes to be returned */
		if (host_err > pad + *count)
			host_err = *count;
		else if (host_err > pad)
			host_err -= pad;
		else
			host_err = 0;

		/* The returned payload starts after the pad */
		if (host_err)
			rqstp->rq_res.page_base = pad;
	} else if (unlikely(host_err == -EINVAL)) {
		struct inode *inode = d_inode(fhp->fh_dentry);

		pr_info_ratelimited("nfsd: Direct I/O alignment failure on %s/%llu\n",
				    inode->i_sb->s_id, inode->i_ino);
		host_err = -ESERVERFAULT;
	}

	return nfsd_finish_read(rqstp, fhp, nf->nf_file, offset, count,
				eof, host_err, storage_start);
}

/*
 * The rtc fast paths submit async IOCB_NOWAIT direct I/O, which fails
 * -EAGAIN while the superblock has no DIO completion workqueue and never
 * creates one; the sync thread path does not need one either.  So the
 * thread path creates it, where it may sleep, and the fast paths miss
 * until it exists.  An allocation failure leaves it to the next call.
 */
static void nfsd_dio_done_wq_init(struct file *file)
{
	struct super_block *sb = file_inode(file)->i_sb;

	if (unlikely(!READ_ONCE(sb->s_dio_done_wq)))
		sb_init_dio_done_wq(sb);
}

static noinline_for_stack __be32
nfsd_direct_read(struct svc_rqst *rqstp, struct svc_fh *fhp,
		 struct nfsd_file *nf, loff_t offset, unsigned long *count,
		 struct page **page, u32 *eof, u64 storage_start)
{
	struct iov_iter iter;
	struct kiocb kiocb;
	ssize_t host_err;
	u64 dio_start;

	nfsd_dio_done_wq_init(nf->nf_file);
	dio_start = nfsd_direct_read_prep(rqstp, fhp, nf, offset, *count, page,
					  &kiocb, &iter);
	host_err = vfs_iocb_iter_read(nf->nf_file, &kiocb, &iter);
	return nfsd_direct_read_end(rqstp, fhp, nf, offset, dio_start, count,
				    eof, host_err, storage_start);
}

/*
 * Region pages a held READ may use: those not used yet, less one for each
 * non-empty READ of the COMPOUND still to run (§2.4).
 */
static unsigned int nfsd_rx_region_left(const struct svc_rqst *rqstp)
{
	unsigned int keep = rqstp->rq_rx_region_used + rqstp->rq_rx_region_reads;

	return rqstp->rq_rx_region_count > keep ?
	       rqstp->rq_rx_region_count - keep : 0;
}

static bool nfsd_direct_read_ok(struct svc_rqst *rqstp, struct svc_fh *fhp,
				struct nfsd_file *nf, loff_t offset,
				unsigned long count, struct page **page,
				bool dio_ok)
{
	u32 offset_align = nf->nf_dio_read_offset_align;
	u64 dio_len;

	/* When dio_read_offset_align is zero, dio is not supported */
	if (!offset_align) {
		trace_nfsd_read_dio_no_alignment(rqstp, fhp, offset, count,
						 offset_align);
		return false;
	}
	/* Not worth rounding a READ this small out to whole alignment units */
	if (count < offset_align) {
		trace_nfsd_read_dio_too_small(rqstp, fhp, offset, count,
					      offset_align);
		return false;
	}
	/* The rounded-out window would end past OFFSET_MAX: read buffered */
	if (!nfsd_direct_read_window_fits(offset, count, offset_align)) {
		trace_nfsd_read_dio_past_max(rqstp, fhp, offset, count,
					     offset_align);
		return false;
	}
	if (rqstp->rq_res.page_len) {
		trace_nfsd_read_dio_pages_in_use(rqstp, fhp, offset, count,
						 offset_align);
		return false;
	}
	if (!dio_ok)
		return false;
	/* An alignment above PAGE_SIZE can round the range past rq_page_end */
	dio_len = round_up((u64)offset + count, offset_align) -
		  round_down(offset, offset_align);
	if ((s64)dio_len > (s64)PAGE_SIZE * (rqstp->rq_page_end - page)) {
		trace_nfsd_read_dio_range_too_large(rqstp, fhp, offset, count,
						    offset_align);
		return false;
	}
	/* Held: the span must fit the region pages this READ may use (§2.4) */
	if (svc_rqst_rx_region_held(rqstp) &&
	    DIV_ROUND_UP(dio_len, PAGE_SIZE) > nfsd_rx_region_left(rqstp)) {
		trace_nfsd_read_dio_range_too_large(rqstp, fhp, offset, count,
						    offset_align);
		return false;
	}
	return true;
}

/* Filesystems without direct I/O, already warned about, by device. */
static DEFINE_XARRAY(nfsd_rx_region_warned);

/*
 * A held READ, clamped to the region pages it may use (§2.4): read direct
 * where nfsd_direct_read_ok() allows, else buffered into those pages (§3).
 * Returns nfserr_resource when no page is left for it, else nfs_ok, and
 * true in *@direct when the caller reads direct.  A file without direct
 * I/O is warned about once per filesystem.
 */
static __be32 nfsd_rx_region_read(struct svc_rqst *rqstp, struct svc_fh *fhp,
				  struct nfsd_file *nf, loff_t offset,
				  unsigned long *count, struct page **page,
				  unsigned int base, bool dio_ok, bool *direct)
{
	unsigned long key = fhp->fh_dentry->d_sb->s_dev;
	unsigned int first, left;
	unsigned long room;

	*direct = false;
	if (!*count)
		return nfs_ok;
	if (rqstp->rq_rx_region_reads)
		rqstp->rq_rx_region_reads--;
	left = nfsd_rx_region_left(rqstp);
	first = base && test_bit(page - rqstp->rq_respages,
				 rqstp->rq_rx_region_map);
	if (!left && !first)
		return nfserr_resource;
	room = (unsigned long)(left + first) * PAGE_SIZE - base;
	*count = min(*count, room);
	if (nfsd_direct_read_ok(rqstp, fhp, nf, offset, *count, page, dio_ok)) {
		*direct = true;
		return nfs_ok;
	}
	if (!nf->nf_dio_read_offset_align &&
	    !xa_load(&nfsd_rx_region_warned, key) &&
	    !xa_insert(&nfsd_rx_region_warned, key, xa_mk_value(1), GFP_KERNEL))
		pr_warn("nfsd: %s: no direct I/O, READs are copied into the region\n",
			fhp->fh_dentry->d_sb->s_id);
	rqstp->rq_next_page = page;
	WARN_ON_ONCE(!svc_rqst_rx_region_fill(rqstp,
				DIV_ROUND_UP(base + *count, PAGE_SIZE)));
	return nfs_ok;
}

/**
 * nfsd_read_io_mode - effective NFS READ I/O mode for an export
 * @exp: export being accessed
 *
 * An export without an explicit read_io= setting follows the global
 * nfsd_io_cache_read knob.
 *
 * Returns one of NFSD_IO_BUFFERED, NFSD_IO_DONTCACHE, or NFSD_IO_DIRECT.
 */
int nfsd_read_io_mode(struct svc_export *exp)
{
	if (exp->ex_read_io == NFSD_IO_DEFAULT)
		return nfsd_io_cache_read;
	return exp->ex_read_io;
}

/**
 * nfsd_write_io_mode - effective NFS WRITE I/O mode for an export
 * @exp: export being accessed
 *
 * An export without an explicit write_io= setting follows the global
 * nfsd_io_cache_write knob.
 *
 * Returns one of NFSD_IO_BUFFERED, NFSD_IO_DONTCACHE, or NFSD_IO_DIRECT.
 */
int nfsd_write_io_mode(struct svc_export *exp)
{
	if (exp->ex_write_io == NFSD_IO_DEFAULT)
		return nfsd_io_cache_write;
	return exp->ex_write_io;
}

/**
 * nfsd_iter_read - Perform a VFS read using an iterator
 * @rqstp: RPC transaction context
 * @fhp: file handle of file to be read
 * @nf: opened struct nfsd_file of file to be read
 * @offset: starting byte offset
 * @count: IN: requested number of bytes; OUT: number of bytes read
 * @eof: OUT: set non-zero if operation reached the end of the file
 * @dio_ok: false forces a buffered read even when the export selects
 *	    direct I/O
 *
 * Some filesystems or situations cannot use nfsd_splice_read. This
 * function is the slightly less-performant fallback for those cases.
 * File data lands in @rqstp->rq_res.pages at offset .page_base +
 * .page_len. On return, @rqstp->rq_next_page points past the last page
 * offered to the read.
 *
 * A direct read leaves its alignment pad at the front of the pages and
 * records the pad length in @rqstp->rq_res.page_base. A caller whose
 * reply-space accounting ignores page_base passes @dio_ok false when more
 * XDR items follow the payload in the pages.
 *
 * Returns nfs_ok on success, otherwise an nfserr stat value is
 * returned.
 */
__be32 nfsd_iter_read(struct svc_rqst *rqstp, struct svc_fh *fhp,
		      struct nfsd_file *nf, loff_t offset, unsigned long *count,
		      u32 *eof, bool dio_ok)
{
	struct xdr_buf *buf = &rqstp->rq_res;
	unsigned int next = buf->page_base + buf->page_len;
	struct page **page = buf->pages + (next >> PAGE_SHIFT);
	unsigned int base = next & ~PAGE_MASK;
	struct file *file = nf->nf_file;
	u64 storage_start = nfsd_storage_read_bytes();
	bool held = svc_rqst_rx_region_held(rqstp);
	unsigned long v, total;
	struct iov_iter iter;
	struct kiocb kiocb;
	ssize_t host_err;
	size_t len;

	init_sync_kiocb(&kiocb, file);

	/*
	 * A READ confined to region pages is served by direct I/O whatever
	 * the export's read I/O mode says (D6), wherever nfsd_direct_read_ok()
	 * allows it: not below the alignment (Q-F), not after earlier page data,
	 * for NFSv4 only as the COMPOUND's last op (@dio_ok), and only within
	 * its region pages; else it is read buffered into them.
	 */
	if (held) {
		bool direct;
		__be32 err = nfsd_rx_region_read(rqstp, fhp, nf, offset, count,
						 page, base, dio_ok, &direct);

		if (err)
			return err;
		if (direct)
			return nfsd_direct_read(rqstp, fhp, nf, offset,
						count, page, eof,
						storage_start);
	}

	switch (nfsd_read_io_mode(fhp->fh_export)) {
	case NFSD_IO_BUFFERED:
		break;
	case NFSD_IO_DIRECT:
		if (!held && nfsd_direct_read_ok(rqstp, fhp, nf, offset, *count,
					page, dio_ok))
			return nfsd_direct_read(rqstp, fhp, nf, offset,
						count, page, eof,
						storage_start);
		fallthrough;
	case NFSD_IO_DONTCACHE:
		if (file->f_op->fop_flags & FOP_DONTCACHE)
			kiocb.ki_flags = IOCB_DONTCACHE;
		break;
	}

	kiocb.ki_pos = offset;

	v = 0;
	total = *count;
	while (total && v < rqstp->rq_maxpages && page < rqstp->rq_page_end) {
		len = min_t(size_t, total, PAGE_SIZE - base);
		bvec_set_page(&rqstp->rq_bvec[v], *page, len, base);

		total -= len;
		++page;
		++v;
		base = 0;
	}
	rqstp->rq_next_page = page;

	trace_nfsd_read_vector(rqstp, fhp, offset, *count - total,
			       kiocb.ki_flags);
	trace_nfsd_read_dontcache(rqstp, fhp, offset, *count - total,
				  kiocb.ki_flags);
	iov_iter_bvec(&iter, ITER_DEST, rqstp->rq_bvec, v, *count - total);
	host_err = vfs_iocb_iter_read(file, &kiocb, &iter);
	return nfsd_finish_read(rqstp, fhp, file, offset, count, eof, host_err,
				storage_start);
}

/*
 * Gathered writes: If another process is currently writing to the file,
 * there's a high chance this is another nfsd (triggered by a bulk write
 * from a client's biod). Rather than syncing the file with each write
 * request, we sleep for 10 msec.
 *
 * I don't know if this roughly approximates C. Juszak's idea of
 * gathered writes, but it's a nice and simple solution (IMHO), and it
 * seems to work:-)
 *
 * Note: we do this only in the NFSv2 case, since v3 and higher have a
 * better tool (separate unstable writes and commits) for solving this
 * problem.
 */
static int wait_for_concurrent_writes(struct file *file)
{
	struct inode *inode = file_inode(file);
	static ino_t last_ino;
	static dev_t last_dev;
	int err = 0;

	if (atomic_read(&inode->i_writecount) > 1
	    || (last_ino == inode->i_ino && last_dev == inode->i_sb->s_dev)) {
		dprintk("nfsd: write defer %d\n", task_pid_nr(current));
		msleep(10);
		dprintk("nfsd: write resume %d\n", task_pid_nr(current));
	}

	if (inode_state_read_once(inode) & I_DIRTY) {
		dprintk("nfsd: write sync %d\n", task_pid_nr(current));
		err = vfs_fsync(file, 0);
	}
	last_ino = inode->i_ino;
	last_dev = inode->i_sb->s_dev;
	return err;
}

/* Report nfs_dio_split()'s decision on a WRITE: one event per outcome */
static void nfsd_trace_write_dio(struct svc_rqst *rqstp, struct svc_fh *fhp,
				 loff_t offset, unsigned long total,
				 const struct nfs_dio_policy *policy,
				 const struct nfs_dio_split *split)
{
	u32 oa = policy->offset_align, ma = policy->mem_align;

	switch (split->disposition) {
	case NFS_DIO_DIRECT:
		trace_nfsd_write_dio_direct(rqstp, fhp, offset, total, oa, ma,
					    split->mem_offset, split->prefix,
					    split->middle, split->suffix);
		break;
	case NFS_DIO_NO_ALIGNMENT:
		trace_nfsd_write_dio_no_alignment(rqstp, fhp, offset, total,
						  oa, ma, split->mem_offset,
						  split->prefix, split->middle,
						  split->suffix);
		break;
	case NFS_DIO_TOO_SMALL:
		trace_nfsd_write_dio_too_small(rqstp, fhp, offset, total, oa,
					       ma, split->mem_offset,
					       split->prefix, split->middle,
					       split->suffix);
		break;
	case NFS_DIO_NO_MIDDLE:
		trace_nfsd_write_dio_no_middle(rqstp, fhp, offset, total, oa,
					       ma, split->mem_offset,
					       split->prefix, split->middle,
					       split->suffix);
		break;
	case NFS_DIO_MEM_MISALIGNED:
		trace_nfsd_write_dio_mem_misaligned(rqstp, fhp, offset, total,
						    oa, ma, split->mem_offset,
						    split->prefix,
						    split->middle,
						    split->suffix);
		break;
	case NFS_DIO_GAP_MISALIGNED:
		trace_nfsd_write_dio_gap_misaligned(rqstp, fhp, offset, total,
						    oa, ma, split->mem_offset,
						    split->prefix,
						    split->middle,
						    split->suffix);
		break;
	}
}

static unsigned int
nfsd_write_dio_iters_init(struct svc_rqst *rqstp, struct svc_fh *fhp,
			  struct nfsd_file *nf, struct bio_vec *bvec,
			  unsigned int nvecs, struct kiocb *iocb,
			  unsigned long total, struct nfs_dio_split *split)
{
	struct nfs_dio_policy policy = {
		.mem_align = nf->nf_dio_mem_align,
		.offset_align = nf->nf_dio_offset_align,
		.seg_boundary = nf->nf_dio_seg_boundary,
		.min_middle_bytes = nfsd_direct_misaligned_min_bytes,
		.dontcache = nfsd_direct_misaligned_dontcache,
	};

	nfs_dio_split(nf->nf_file, &policy, ITER_SOURCE, bvec, nvecs,
		      iocb->ki_pos, total, iocb->ki_flags, split);
	nfsd_trace_write_dio(rqstp, fhp, iocb->ki_pos, total, &policy, split);
	return split->nsegs;
}

/*
 * XFS holds the IOLOCK across a synchronous direct write, device time
 * included, and the buffered ends of the WRITEs around it wait for that lock
 * exclusively.  Issued as an async kiocb, the middle lets go of the lock once
 * it is submitted; nfsd then waits for its completion outside the file
 * system.  The WRITE's segments still run one after the other.
 */
struct nfsd_dio_wait {
	struct kiocb		iocb;
	struct completion	done;
	long			res;
};

static void nfsd_dio_wait_complete(struct kiocb *iocb, long res)
{
	struct nfsd_dio_wait *w = container_of(iocb, struct nfsd_dio_wait, iocb);

	/* vfs_iocb_iter_write() leaves this to completion when queued */
	kiocb_end_write(iocb);
	w->res = res;
	complete(&w->done);
}

static ssize_t nfsd_dio_write_async(struct file *file, struct kiocb *kiocb,
				    struct iov_iter *iter)
{
	struct nfsd_dio_wait w;
	ssize_t ret;

	w.iocb = *kiocb;
	w.iocb.ki_complete = nfsd_dio_wait_complete;
	init_completion(&w.done);
	ret = vfs_iocb_iter_write(file, &w.iocb, iter);
	if (ret == -EIOCBQUEUED) {
		wait_for_completion(&w.done);
		ret = w.res;
		/* vfs_iocb_iter_write() notifies only a write it completed */
		if (ret > 0)
			fsnotify_modify(file);
	}
	/* the file system advanced w.iocb.ki_pos by what it wrote */
	kiocb->ki_pos = w.iocb.ki_pos;
	return ret;
}

static noinline_for_stack int
nfsd_direct_write(struct svc_rqst *rqstp, struct svc_fh *fhp,
		  struct nfsd_file *nf, const struct xdr_buf *payload,
		  unsigned int nvecs, unsigned long *cnt, struct kiocb *kiocb,
#if IS_ENABLED(CONFIG_KUNIT)
		  errseq_t since, const struct nfsd_dio_kunit_hooks *hooks)
#else
		  errseq_t since)
#endif
{
	struct nfs_dio_split split;
	struct file *file = nf->nf_file;
	loff_t start = kiocb->ki_pos;
	unsigned int nsegs, i;
	int sync_flags;
	ssize_t host_err = 0;
	size_t expected;
	int bounced = 0;

	nfsd_dio_done_wq_init(file);
	nsegs = nfsd_write_dio_iters_init(rqstp, fhp, nf, rqstp->rq_bvec,
					  nvecs, kiocb, *cnt, &split);
	/*
	 * Loaned payload fragments the device cannot take are laid out
	 * page-tiled once (in the fixed receive region when the record holds
	 * its credit) and written direct, rather than the whole WRITE going
	 * buffered.  The layout is held to the alignment its joints need
	 * (nfsd_write_dio_bounce_align()).  The bounce never waits; a
	 * refusal leaves the payload as it was and the original split.
	 */
	if (payload &&
	    nfsd_write_dio_bounce_helps(split.disposition,
					nf->nf_dio_mem_align,
					nf->nf_dio_offset_align,
					nf->nf_dio_seg_boundary)) {
		bounced = svc_rqst_bounce_payload(rqstp, payload,
				offset_in_page(kiocb->ki_pos),
				nfsd_write_dio_bounce_align(nf->nf_dio_mem_align,
							    nf->nf_dio_offset_align,
							    nf->nf_dio_seg_boundary),
				rqstp->rq_bvec, rqstp->rq_maxbvecs);
		if (bounced > 0)
			nsegs = nfsd_write_dio_iters_init(rqstp, fhp, nf,
							  rqstp->rq_bvec,
							  bounced, kiocb,
							  *cnt, &split);
		else
			bounced = 0;
	}

	/*
	 * Sync a split WRITE once, after its last segment, instead of after
	 * each segment that carries IOCB_DSYNC. A single segment keeps the
	 * flag so a direct overwrite can complete with FUA instead of a cache
	 * flush. The sync writes back the buffered DONTCACHE segments, so
	 * they do not kick DONTCACHE writeback.
	 */
	sync_flags = nfs_dio_sync_flags(&split, kiocb->ki_flags);

	*cnt = 0;
	for (i = 0; i < nsegs; i++) {
		struct nfs_dio_seg *seg = &split.segs[i];
		struct iov_iter saved_iter = seg->iter;
		loff_t saved_pos = kiocb->ki_pos;

		kiocb->ki_flags = nfs_dio_dontcache_flags(seg->flags & ~sync_flags,
							  sync_flags);
		if ((kiocb->ki_flags & IOCB_DIRECT) && is_sync_kiocb(kiocb) &&
		    !(kiocb->ki_flags & (IOCB_APPEND | IOCB_ATOMIC | IOCB_NOWAIT)) &&
		    !(file->f_flags & O_APPEND))
			kiocb->ki_flags |= IOCB_DIO_GEOMETRY;
		trace_nfsd_write_direct(rqstp, fhp, kiocb->ki_pos,
					seg->iter.count, kiocb->ki_flags);
		trace_nfsd_write_dontcache(rqstp, fhp, kiocb->ki_pos,
					   seg->iter.count, kiocb->ki_flags);
		trace_nfsd_write_vector(rqstp, fhp, kiocb->ki_pos,
					seg->iter.count, kiocb->ki_flags);

		expected = iov_iter_count(&seg->iter);
		/*
		 * Issue direct segments async so that XFS drops its IOLOCK
		 * while the I/O is in flight.  A segment that starts or ends
		 * mid-page stays synchronous, which keeps a buffered write to
		 * that page out until the I/O completes.  So does one that
		 * ends beyond EOF, whose completion moves i_size, see
		 * nfs_dio_write_extends_eof().
		 */
		if ((kiocb->ki_flags & IOCB_DIRECT) &&
		    !nfs_dio_write_shares_page(kiocb->ki_pos, expected) &&
		    !nfs_dio_write_extends_eof(file, kiocb->ki_pos, expected))
			host_err = nfsd_dio_write_async(file, kiocb, &seg->iter);
		else
			host_err = vfs_iocb_iter_write(file, kiocb, &seg->iter);
		if (unlikely(host_err == -EDIOALIGN &&
			     (kiocb->ki_flags & IOCB_DIO_GEOMETRY))) {
			/*
			 * The lower device rejected this segment's bvec
			 * geometry: write it buffered instead.  Its only
			 * edges inside a page are the ends of the WRITE,
			 * which the page cache briefly keeps for subsequent
			 * WRITEs as it does a buffered end's.  The drained
			 * attempt may have written earlier split bios.
			 */
			if (WARN_ON_ONCE(kiocb->ki_pos != saved_pos) ||
			    !is_sync_kiocb(kiocb) ||
			    !(kiocb->ki_flags & IOCB_DIRECT) ||
			    (kiocb->ki_flags & (IOCB_APPEND | IOCB_ATOMIC | IOCB_NOWAIT)) ||
			    (file->f_flags & O_APPEND)) {
				host_err = -EINVAL;
				break;
			}
			host_err = filemap_check_wb_err(file->f_mapping, since);
			if (host_err)
				break;
#if IS_ENABLED(CONFIG_KUNIT)
			if (hooks && hooks->before_reissue)
				hooks->before_reissue(kiocb, &saved_iter, hooks->data);
#endif
			seg->iter = saved_iter;
			kiocb->ki_flags &= ~(IOCB_DIRECT | IOCB_DONTCACHE |
					     IOCB_DONTCACHE_DELAYED |
					     IOCB_DONTCACHE_NOKICK |
					     IOCB_DIO_GEOMETRY);
			if (split.dontcache)
				kiocb->ki_flags = nfs_dio_dontcache_flags(
					kiocb->ki_flags | IOCB_DONTCACHE,
					sync_flags);
			trace_nfsd_write_dontcache(rqstp, fhp, kiocb->ki_pos,
						   expected, kiocb->ki_flags);
			trace_nfsd_write_vector(rqstp, fhp, kiocb->ki_pos,
						expected, kiocb->ki_flags);
			host_err = vfs_iocb_iter_write(file, kiocb, &seg->iter);
		}
		if (host_err == -EDIOALIGN)
			host_err = -EINVAL;
		if (host_err < 0)
			break;
		*cnt += host_err;
		if (host_err < (ssize_t)expected)
			break;	/* partial write */
	}

	/*
	 * Every segment was written synchronously, so the device (or the page
	 * cache) has the data: return the bounce before the fsync.
	 */
	if (bounced)
		svc_rqst_bounce_done(rqstp, rqstp->rq_bvec, bounced);

	if (host_err >= 0 && sync_flags && *cnt)
		host_err = vfs_fsync_range(file, start, start + *cnt - 1,
					   !(sync_flags & IOCB_SYNC));

	return host_err < 0 ? host_err : 0;
}

#if IS_ENABLED(CONFIG_KUNIT)
int nfsd_direct_write_kunit(struct svc_rqst *rqstp, struct svc_fh *fhp,
			    struct nfsd_file *nf, const struct xdr_buf *payload,
			    unsigned int nvecs,
			    unsigned long *cnt, struct kiocb *kiocb, errseq_t since,
			    const struct nfsd_dio_kunit_hooks *hooks)
{
	return nfsd_direct_write(rqstp, fhp, nf, payload, nvecs, cnt, kiocb,
				 since, hooks);
}
EXPORT_SYMBOL_IF_KUNIT(nfsd_direct_write_kunit);
#endif

/**
 * nfsd_vfs_write - write data to an already-open file
 * @rqstp: RPC execution context
 * @fhp: File handle of file to write into
 * @nf: An open file matching @fhp
 * @offset: Byte offset of start
 * @payload: xdr_buf containing the write payload
 * @cnt: IN: number of bytes to write, OUT: number of bytes actually written
 * @iocb_flags: VFS IOCB_* flags expressing the requested write stability
 * @verf: NFS WRITE verifier
 *
 * Upon return, caller must invoke fh_put on @fhp.
 *
 * Return values:
 *   An nfsstat value in network byte order.
 */
__be32
nfsd_vfs_write(struct svc_rqst *rqstp, struct svc_fh *fhp,
	       struct nfsd_file *nf, loff_t offset,
	       const struct xdr_buf *payload, unsigned long *cnt,
	       int iocb_flags, __be32 *verf)
{
	struct nfsd_net		*nn = net_generic(SVC_NET(rqstp), nfsd_net_id);
	struct file		*file = nf->nf_file;
	struct super_block	*sb = file_inode(file)->i_sb;
	struct kiocb		kiocb;
	struct svc_export	*exp;
	struct iov_iter		iter;
	errseq_t		since;
	__be32			nfserr;
	int			host_err;
	unsigned long		exp_op_flags = 0;
	unsigned int		pflags = current->flags;
	bool			restore_flags = false;
	int			nvecs;
	int			sync;

	trace_nfsd_write_opened(rqstp, fhp, offset, *cnt);

	if (sb->s_export_op)
		exp_op_flags = sb->s_export_op->flags;

	if (test_bit(RQ_LOCAL, &rqstp->rq_flags) &&
	    !(exp_op_flags & EXPORT_OP_REMOTE_FS)) {
		/*
		 * We want throttling in balance_dirty_pages()
		 * and shrink_inactive_list() to only consider
		 * the backingdev we are writing to, so that nfs to
		 * localhost doesn't cause nfsd to lock up due to all
		 * the client's dirty pages or its congested queue.
		 */
		current->flags |= PF_LOCAL_THROTTLE;
		restore_flags = true;
	}

	exp = fhp->fh_export;

	if (!EX_ISSYNC(exp))
		iocb_flags = 0;
	init_sync_kiocb(&kiocb, file);
	kiocb.ki_pos = offset;
	/*
	 * c/mtime stay in core (I_DIRTY_TIME) where the file system honors
	 * IOCB_LAZYTIME; FILE_SYNC and COMMIT persist them via sync_lazytime.
	 * A gathered (NFSv2) stable WRITE syncs only on I_DIRTY, so it keeps
	 * logging them.
	 */
	if (likely(!fhp->fh_use_wgather))
		kiocb.ki_flags |= iocb_flags | IOCB_LAZYTIME;

	nvecs = xdr_buf_to_bvec(rqstp->rq_bvec, rqstp->rq_maxbvecs, payload);
	if (nvecs < 0) {
		host_err = nvecs;
		goto out_nfserr;
	}

	host_err = nfsd_break_layouts(file_inode(file), NULL);
	if (host_err)
		goto out_nfserr;

	since = READ_ONCE(file->f_wb_err);
	if (verf)
		nfsd_copy_write_verifier(verf, nn);

	switch (nfsd_write_io_mode(exp)) {
	case NFSD_IO_DIRECT:
		host_err = nfsd_direct_write(rqstp, fhp, nf, payload, nvecs,
					     cnt, &kiocb,
#if IS_ENABLED(CONFIG_KUNIT)
					     since, NULL);
#else
					     since);
#endif
		break;
	case NFSD_IO_DONTCACHE:
		if (file->f_op->fop_flags & FOP_DONTCACHE)
			kiocb.ki_flags |= IOCB_DONTCACHE;
		fallthrough;
	case NFSD_IO_BUFFERED:
		/*
		 * Copy into the page cache without waiting for storage,
		 * return the request's receive buffers, then make the
		 * written range stable if the client asked for that.
		 */
		sync = kiocb.ki_flags & (IOCB_DSYNC | IOCB_SYNC);
		kiocb.ki_flags = nfs_dio_dontcache_flags(
			kiocb.ki_flags & ~(IOCB_DSYNC | IOCB_SYNC), sync);
		trace_nfsd_write_dontcache(rqstp, fhp, offset, *cnt,
					   kiocb.ki_flags | sync);
		trace_nfsd_write_vector(rqstp, fhp, offset, *cnt,
					kiocb.ki_flags | sync);
		iov_iter_bvec(&iter, ITER_SOURCE, rqstp->rq_bvec, nvecs, *cnt);
		host_err = vfs_iocb_iter_write(file, &kiocb, &iter);
		if (host_err < 0)
			break;
		*cnt = host_err;
		if (!test_bit(RQ_PAYLOAD_SHARED, &rqstp->rq_flags))
			svc_rqst_release_payload(rqstp);
		if (sync && *cnt)
			host_err = vfs_fsync_range(file, offset,
						   offset + *cnt - 1,
						   !(sync & IOCB_SYNC));
		break;
	}
	if (host_err < 0) {
		nfsd_maybe_reset_write_verifier(nn, rqstp, host_err);
		goto out_nfserr;
	}
	nfsd_stats_io_write_add(nn, exp, *cnt);
	fsnotify_modify(file);
	host_err = filemap_check_wb_err(file->f_mapping, since);
	if (host_err < 0) {
		nfsd_maybe_reset_write_verifier(nn, rqstp, host_err);
		goto out_nfserr;
	}

	if (iocb_flags && fhp->fh_use_wgather) {
		host_err = wait_for_concurrent_writes(file);
		if (host_err < 0)
			nfsd_maybe_reset_write_verifier(nn, rqstp, host_err);
	}

out_nfserr:
	if (host_err >= 0) {
		trace_nfsd_write_io_done(rqstp, fhp, offset, *cnt);
		nfserr = nfs_ok;
	} else {
		trace_nfsd_write_err(rqstp, fhp, offset, host_err);
		nfserr = nfserrno(host_err);
	}
	if (restore_flags)
		current_restore_flags(pflags, PF_LOCAL_THROTTLE);
	return nfserr;
}

/**
 * nfsd_read_splice_ok - check if spliced reading is supported
 * @rqstp: RPC transaction context
 *
 * Return values:
 *   %true: nfsd_splice_read() may be used
 *   %false: nfsd_splice_read() must not be used
 *
 * NFS READ normally uses splice to send data in-place. However the
 * data in cache can change after the reply's MIC is computed but
 * before the RPC reply is sent. To prevent the client from
 * rejecting the server-computed MIC in this somewhat rare case, do
 * not use splice with the GSS integrity and privacy services.
 */
bool nfsd_read_splice_ok(struct svc_rqst *rqstp)
{
	if (nfsd_disable_splice_read)
		return false;
	switch (svc_auth_flavor(rqstp)) {
	case RPC_AUTH_GSS_KRB5I:
	case RPC_AUTH_GSS_KRB5P:
		return false;
	}
	return true;
}

/**
 * nfsd_read - Read data from a file
 * @rqstp: RPC transaction context
 * @fhp: file handle of file to be read
 * @offset: starting byte offset
 * @count: IN: requested number of bytes; OUT: number of bytes read
 * @eof: OUT: set non-zero if operation reached the end of the file
 *
 * The caller must verify that there is enough space in @rqstp.rq_res
 * to perform this operation.
 *
 * N.B. After this call fhp needs an fh_put
 *
 * Returns nfs_ok on success, otherwise an nfserr stat value is
 * returned.
 */
__be32 nfsd_read(struct svc_rqst *rqstp, struct svc_fh *fhp,
		 loff_t offset, unsigned long *count, u32 *eof)
{
	struct nfsd_file	*nf;
	struct file *file;
	__be32 err;

	trace_nfsd_read_start(rqstp, fhp, offset, *count);
	err = nfsd_file_acquire_gc(rqstp, fhp, NFSD_MAY_READ, &nf);
	if (err)
		return err;

	file = nf->nf_file;
	if (file->f_op->splice_read && nfsd_read_splice_ok(rqstp) &&
	    nfsd_read_io_mode(fhp->fh_export) == NFSD_IO_BUFFERED &&
	    !svc_rqst_rx_region_held(rqstp))
		err = nfsd_splice_read(rqstp, fhp, file, offset, count, eof);
	else
		err = nfsd_iter_read(rqstp, fhp, nf, offset, count, eof,
				     true);

	nfsd_file_put(nf);
	trace_nfsd_read_done(rqstp, fhp, offset, *count);
	return err;
}

/**
 * nfsd_write - open a file and write data to it
 * @rqstp: RPC execution context
 * @fhp: File handle of file to write into; nfsd_write() may modify it
 * @offset: Byte offset of start
 * @payload: xdr_buf containing the write payload
 * @cnt: IN: number of bytes to write, OUT: number of bytes actually written
 * @iocb_flags: VFS IOCB_* flags expressing the requested write stability
 * @verf: NFS WRITE verifier
 *
 * Upon return, caller must invoke fh_put on @fhp.
 *
 * Return values:
 *   An nfsstat value in network byte order.
 */
__be32
nfsd_write(struct svc_rqst *rqstp, struct svc_fh *fhp, loff_t offset,
	   const struct xdr_buf *payload, unsigned long *cnt,
	   int iocb_flags, __be32 *verf)
{
	struct nfsd_file *nf;
	__be32 err;

	trace_nfsd_write_start(rqstp, fhp, offset, *cnt);

	err = nfsd_file_acquire_gc(rqstp, fhp, NFSD_MAY_WRITE, &nf);
	if (err)
		goto out;

	err = nfsd_vfs_write(rqstp, fhp, nf, offset, payload, cnt,
			     iocb_flags, verf);
	nfsd_file_put(nf);
out:
	trace_nfsd_write_done(rqstp, fhp, offset, *cnt);
	return err;
}

/**
 * nfsd_commit - Commit pending writes to stable storage
 * @rqstp: RPC request being processed
 * @fhp: NFS filehandle
 * @nf: target file
 * @offset: raw offset from beginning of file
 * @count: raw count of bytes to sync
 * @verf: filled in with the server's current write verifier
 *
 * Note: we guarantee that data that lies within the range specified
 * by the 'offset' and 'count' parameters will be synced. The server
 * is permitted to sync data that lies outside this range at the
 * same time.
 *
 * Unfortunately we cannot lock the file to make sure we return full WCC
 * data to the client, as locking happens lower down in the filesystem.
 *
 * Return values:
 *   An nfsstat value in network byte order.
 */
__be32
nfsd_commit(struct svc_rqst *rqstp, struct svc_fh *fhp, struct nfsd_file *nf,
	    u64 offset, u32 count, __be32 *verf)
{
	__be32			err = nfs_ok;
	u64			maxbytes;
	loff_t			start, end;
	struct nfsd_net		*nn;

	trace_nfsd_commit_start(rqstp, fhp, offset, count);

	/*
	 * Convert the client-provided (offset, count) range to a
	 * (start, end) range. If the client-provided range falls
	 * outside the maximum file size of the underlying FS,
	 * clamp the sync range appropriately.
	 */
	start = 0;
	end = LLONG_MAX;
	maxbytes = (u64)fhp->fh_dentry->d_sb->s_maxbytes;
	if (offset < maxbytes) {
		start = offset;
		if (count && (offset + count - 1 < maxbytes))
			end = offset + count - 1;
	}

	nn = net_generic(nf->nf_net, nfsd_net_id);
	if (EX_ISSYNC(fhp->fh_export)) {
		errseq_t since = READ_ONCE(nf->nf_file->f_wb_err);
		int err2;

		err2 = vfs_fsync_range(nf->nf_file, start, end, 0);
		switch (err2) {
		case 0:
			nfsd_copy_write_verifier(verf, nn);
			err2 = filemap_check_wb_err(nf->nf_file->f_mapping,
						    since);
			if (err2 < 0)
				nfsd_maybe_reset_write_verifier(nn, rqstp, err2);
			err = nfserrno(err2);
			break;
		case -EINVAL:
			err = nfserr_notsupp;
			break;
		default:
			nfsd_maybe_reset_write_verifier(nn, rqstp, err2);
			err = nfserrno(err2);
		}
	} else
		nfsd_copy_write_verifier(verf, nn);

	trace_nfsd_commit_done(rqstp, fhp, offset, count);
	return err;
}

/**
 * nfsd_create_setattr - Set a created file's attributes
 * @rqstp: RPC transaction being executed
 * @fhp: NFS filehandle of parent directory
 * @resfhp: NFS filehandle of new object
 * @attrs: requested attributes of new object
 *
 * Usually called with the parent directory locked. Nothing is committed
 * to stable storage here; the caller must call nfsd_create_commit() after
 * dropping the parent directory lock.
 *
 * Returns nfs_ok on success, or an nfsstat in network byte order.
 */
__be32
nfsd_create_setattr(struct svc_rqst *rqstp, struct svc_fh *fhp,
		    struct svc_fh *resfhp, struct nfsd_attrs *attrs)
{
	struct iattr *iap = attrs->na_iattr;

	/*
	 * Mode has already been set by file creation.
	 */
	iap->ia_valid &= ~ATTR_MODE;

	/*
	 * Setting uid/gid works only for root.  Irix appears to
	 * send along the gid on create when it tries to implement
	 * setgid directories via NFS:
	 */
	if (!uid_eq(current_fsuid(), GLOBAL_ROOT_UID))
		iap->ia_valid &= ~(ATTR_UID|ATTR_GID);

	if (!nfsd_attrs_valid(attrs))
		return nfs_ok;
	attrs->na_nocommit = true;
	return nfsd_setattr(rqstp, resfhp, attrs, NULL);
}

/**
 * nfsd_create_commit - Commit a created object and its parent directory
 * @fhp: NFS filehandle of parent directory
 * @resfhp: NFS filehandle of new object
 *
 * Called after the parent directory lock has been dropped, so that
 * device I/O does not serialize other operations in that directory.
 *
 * Returns nfs_ok on success, or an nfsstat in network byte order.
 */
__be32
nfsd_create_commit(struct svc_fh *fhp, struct svc_fh *resfhp)
{
	__be32 status;

	/*
	 * Callers expect new file metadata to be committed even
	 * if the attributes have not changed.
	 */
	status = nfserrno(commit_metadata(resfhp));

	/*
	 * Transactional filesystems had a chance to commit changes
	 * for both parent and child simultaneously making the
	 * following commit_metadata a noop in many cases.
	 */
	if (!status)
		status = nfserrno(commit_metadata(fhp));

	/*
	 * Update the new filehandle to pick up the new attributes.
	 */
	if (!status)
		status = fh_update(resfhp);

	return status;
}

/* HPUX client sometimes creates a file in mode 000, and sets size to 0.
 * setting size to 0 may fail for some specific file systems by the permission
 * checking which requires WRITE permission but the mode is 000.
 * we ignore the resizing(to 0) on the just new created file, since the size is
 * 0 after file created.
 *
 * call this only after vfs_create() is called.
 * */
static void
nfsd_check_ignore_resizing(struct iattr *iap)
{
	if ((iap->ia_valid & ATTR_SIZE) && (iap->ia_size == 0))
		iap->ia_valid &= ~ATTR_SIZE;
}

/* The parent directory should already be locked - we will unlock */
__be32
nfsd_create_locked(struct svc_rqst *rqstp, struct svc_fh *fhp,
		   struct nfsd_attrs *attrs,
		   int type, dev_t rdev, struct svc_fh *resfhp)
{
	struct dentry	*dentry, *dchild;
	struct inode	*dirp;
	struct iattr	*iap = attrs->na_iattr;
	__be32		err;
	int		host_err = 0;

	dentry = fhp->fh_dentry;
	dirp = d_inode(dentry);

	dchild = dget(resfhp->fh_dentry);
	err = nfsd_permission(&rqstp->rq_cred, fhp->fh_export, dentry,
			      NFSD_MAY_CREATE);
	if (err)
		goto out;

	if (!(iap->ia_valid & ATTR_MODE))
		iap->ia_mode = 0;
	iap->ia_mode = (iap->ia_mode & S_IALLUGO) | type;

	if (!IS_POSIXACL(dirp))
		iap->ia_mode &= ~current_umask();

	err = 0;
	switch (type) {
	case S_IFREG:
		host_err = vfs_create(&nop_mnt_idmap, dchild, iap->ia_mode, NULL);
		if (!host_err)
			nfsd_check_ignore_resizing(iap);
		break;
	case S_IFDIR:
		dchild = vfs_mkdir(&nop_mnt_idmap, dirp, dchild, iap->ia_mode, NULL);
		if (IS_ERR(dchild)) {
			host_err = PTR_ERR(dchild);
		} else if (d_is_negative(dchild)) {
			err = nfserr_serverfault;
			goto out;
		} else if (unlikely(dchild != resfhp->fh_dentry)) {
			dput(resfhp->fh_dentry);
			resfhp->fh_dentry = dget(dchild);
		}
		break;
	case S_IFCHR:
	case S_IFBLK:
	case S_IFIFO:
	case S_IFSOCK:
		host_err = vfs_mknod(&nop_mnt_idmap, dirp, dchild,
				     iap->ia_mode, rdev, NULL);
		break;
	default:
		printk(KERN_WARNING "nfsd: bad file type %o in nfsd_create\n",
		       type);
		host_err = -EINVAL;
	}
	if (host_err < 0)
		goto out_nfserr;

	err = nfsd_create_setattr(rqstp, fhp, resfhp, attrs);

out:
	if (!err)
		fh_fill_post_attrs(fhp);
	end_creating(dchild);
	if (!err)
		err = nfsd_create_commit(fhp, resfhp);
	return err;

out_nfserr:
	err = nfserrno(host_err);
	goto out;
}

/*
 * Create a filesystem object (regular, directory, special).
 * Note that the parent directory is left locked.
 *
 * N.B. Every call to nfsd_create needs an fh_put for _both_ fhp and resfhp
 */
__be32
nfsd_create(struct svc_rqst *rqstp, struct svc_fh *fhp,
	    char *fname, int flen, struct nfsd_attrs *attrs,
	    int type, dev_t rdev, struct svc_fh *resfhp)
{
	struct dentry	*dentry, *dchild = NULL;
	__be32		err;
	int		host_err;

	trace_nfsd_vfs_create(rqstp, fhp, type, fname, flen);

	if (name_is_dot_dotdot(fname, flen))
		return nfserr_exist;

	err = fh_verify(rqstp, fhp, S_IFDIR, NFSD_MAY_NOP);
	if (err)
		return err;

	dentry = fhp->fh_dentry;

	host_err = fh_want_write(fhp);
	if (host_err)
		return nfserrno(host_err);

	dchild = start_creating(&nop_mnt_idmap, dentry, &QSTR_LEN(fname, flen));
	host_err = PTR_ERR(dchild);
	if (IS_ERR(dchild))
		return nfserrno(host_err);

	err = fh_compose(resfhp, fhp->fh_export, dchild, fhp);
	if (err)
		goto out_unlock;
	err = fh_fill_pre_attrs(fhp);
	if (err != nfs_ok)
		goto out_unlock;
	err = nfsd_create_locked(rqstp, fhp, attrs, type, rdev, resfhp);
	/* nfsd_create_locked() unlocked the parent */
	dput(dchild);
	return err;

out_unlock:
	end_creating(dchild);
	return err;
}

/*
 * Read a symlink. On entry, *lenp must contain the maximum path length that
 * fits into the buffer. On return, it contains the true length.
 * N.B. After this call fhp needs an fh_put
 */
__be32
nfsd_readlink(struct svc_rqst *rqstp, struct svc_fh *fhp, char *buf, int *lenp)
{
	__be32		err;
	const char *link;
	struct path path;
	DEFINE_DELAYED_CALL(done);
	int len;

	err = fh_verify(rqstp, fhp, S_IFLNK, NFSD_MAY_NOP);
	if (unlikely(err))
		return err;

	path.mnt = fhp->fh_export->ex_path.mnt;
	path.dentry = fhp->fh_dentry;

	if (unlikely(!d_is_symlink(path.dentry)))
		return nfserr_inval;

	touch_atime(&path);

	link = vfs_get_link(path.dentry, &done);
	if (IS_ERR(link))
		return nfserrno(PTR_ERR(link));

	len = strlen(link);
	if (len < *lenp)
		*lenp = len;
	memcpy(buf, link, *lenp);
	do_delayed_call(&done);
	return 0;
}

/**
 * nfsd_symlink_target - Copy a SYMLINK target out of the receive buffer
 * @to: subsegment of the receive buffer that holds the target pathname
 *
 * Return: a NUL-terminated pathname the caller frees with kfree(),
 * or an ERR_PTR holding a negative errno.
 */
char *nfsd_symlink_target(const struct xdr_buf *to)
{
	char *result;

	result = kmalloc(to->len + 1, GFP_KERNEL);
	if (!result)
		return ERR_PTR(-ESERVERFAULT);
	/* The target can span the receive buffer's head, pages, and tail */
	if (read_bytes_from_xdr_buf(to, 0, result, to->len)) {
		kfree(result);
		return ERR_PTR(-ESERVERFAULT);
	}
	result[to->len] = '\0';

	/* The VFS rejects a pathname that contains a NUL byte */
	if (strlen(result) != to->len) {
		kfree(result);
		return ERR_PTR(-EINVAL);
	}
	return result;
}

/**
 * nfsd_symlink - Create a symlink and look up its inode
 * @rqstp: RPC transaction being executed
 * @fhp: NFS filehandle of parent directory
 * @fname: filename of the new symlink
 * @flen: length of @fname
 * @path: content of the new symlink (NUL-terminated)
 * @attrs: requested attributes of new object
 * @resfhp: NFS filehandle of new object
 *
 * N.B. After this call _both_ fhp and resfhp need an fh_put
 *
 * Returns nfs_ok on success, or an nfsstat in network byte order.
 */
__be32
nfsd_symlink(struct svc_rqst *rqstp, struct svc_fh *fhp,
	     char *fname, int flen,
	     char *path, struct nfsd_attrs *attrs,
	     struct svc_fh *resfhp)
{
	struct dentry	*dentry, *dnew;
	__be32		err, cerr;
	int		host_err;

	trace_nfsd_vfs_symlink(rqstp, fhp, fname, flen, path);

	err = nfserr_noent;
	if (!flen || path[0] == '\0')
		goto out;
	err = nfserr_exist;
	if (name_is_dot_dotdot(fname, flen))
		goto out;

	err = fh_verify(rqstp, fhp, S_IFDIR, NFSD_MAY_CREATE);
	if (err)
		goto out;

	host_err = fh_want_write(fhp);
	if (host_err) {
		err = nfserrno(host_err);
		goto out;
	}

	dentry = fhp->fh_dentry;
	dnew = start_creating(&nop_mnt_idmap, dentry, &QSTR_LEN(fname, flen));
	if (IS_ERR(dnew)) {
		err = nfserrno(PTR_ERR(dnew));
		goto out_drop_write;
	}
	err = fh_fill_pre_attrs(fhp);
	if (err != nfs_ok)
		goto out_unlock;
	host_err = vfs_symlink(&nop_mnt_idmap, d_inode(dentry), dnew, path, NULL);
	err = nfserrno(host_err);
	cerr = fh_compose(resfhp, fhp->fh_export, dnew, fhp);
	if (!err)
		nfsd_create_setattr(rqstp, fhp, resfhp, attrs);
	fh_fill_post_attrs(fhp);
out_unlock:
	end_creating(dnew);
	if (!err && !cerr)
		nfsd_create_commit(fhp, resfhp);
	if (!err)
		err = nfserrno(commit_metadata(fhp));
	if (!err)
		err = cerr;
out_drop_write:
	fh_drop_write(fhp);
out:
	return err;
}

/**
 * nfsd_link - create a link
 * @rqstp: RPC transaction context
 * @ffhp: the file handle of the directory where the new link is to be created
 * @name: the filename of the new link
 * @len: the length of @name in octets
 * @tfhp: the file handle of an existing file object
 *
 * After this call _both_ ffhp and tfhp need an fh_put.
 *
 * Returns a generic NFS status code in network byte-order.
 */
__be32
nfsd_link(struct svc_rqst *rqstp, struct svc_fh *ffhp,
				char *name, int len, struct svc_fh *tfhp)
{
	struct dentry	*ddir, *dnew, *dold;
	struct inode	*dirp;
	int		type;
	__be32		err;
	int		host_err;

	trace_nfsd_vfs_link(rqstp, ffhp, tfhp, name, len);

	/*
	 * Verify @ffhp last so that the credentials of its export are in
	 * effect for vfs_link() and after return.
	 */
	err = fh_verify(rqstp, tfhp, 0, NFSD_MAY_NOP);
	if (err)
		goto out;
	err = fh_verify(rqstp, ffhp, S_IFDIR, NFSD_MAY_CREATE);
	if (err)
		goto out;
	err = nfserr_isdir;
	if (d_is_dir(tfhp->fh_dentry))
		goto out;
	err = nfserr_perm;
	if (!len)
		goto out;
	err = nfserr_exist;
	if (name_is_dot_dotdot(name, len))
		goto out;

	err = nfs_ok;
	type = d_inode(tfhp->fh_dentry)->i_mode & S_IFMT;
	host_err = fh_want_write(tfhp);
	if (host_err)
		goto out;

	ddir = ffhp->fh_dentry;
	dirp = d_inode(ddir);
	dnew = start_creating(&nop_mnt_idmap, ddir, &QSTR_LEN(name, len));

	if (IS_ERR(dnew)) {
		host_err = PTR_ERR(dnew);
		goto out_drop_write;
	}

	dold = tfhp->fh_dentry;

	err = nfserr_noent;
	if (d_really_is_negative(dold))
		goto out_unlock;
	err = fh_fill_pre_attrs(ffhp);
	if (err != nfs_ok)
		goto out_unlock;
	host_err = vfs_link(dold, &nop_mnt_idmap, dirp, dnew, NULL);
	fh_fill_post_attrs(ffhp);
out_unlock:
	end_creating(dnew);
	if (!host_err) {
		host_err = commit_metadata(ffhp);
		if (!host_err)
			host_err = commit_metadata(tfhp);
	}

out_drop_write:
	fh_drop_write(tfhp);
	if (host_err == -EBUSY) {
		/*
		 * See RFC 8881 Section 18.9.4 para 1-2: NFSv4 LINK
		 * wants a status unique to the object type.
		 */
		if (type != S_IFDIR)
			err = nfserr_file_open;
		else
			err = nfserr_acces;
	}
out:
	return err != nfs_ok ? err : nfserrno(host_err);
}

static void
nfsd_close_cached_files(struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);

	if (inode && S_ISREG(inode->i_mode))
		nfsd_file_close_inode_sync(inode);
}

static bool
nfsd_has_cached_files(struct dentry *dentry)
{
	bool		ret = false;
	struct inode *inode = d_inode(dentry);

	if (inode && S_ISREG(inode->i_mode))
		ret = nfsd_file_is_cached(inode);
	return ret;
}

/**
 * nfsd_rename - rename a directory entry
 * @rqstp: RPC transaction context
 * @ffhp: the file handle of parent directory containing the entry to be renamed
 * @fname: the filename of directory entry to be renamed
 * @flen: the length of @fname in octets
 * @tfhp: the file handle of parent directory to contain the renamed entry
 * @tname: the filename of the new entry
 * @tlen: the length of @tlen in octets
 *
 * After this call _both_ ffhp and tfhp need an fh_put.
 *
 * Returns a generic NFS status code in network byte-order.
 */
__be32
nfsd_rename(struct svc_rqst *rqstp, struct svc_fh *ffhp, char *fname, int flen,
			    struct svc_fh *tfhp, char *tname, int tlen)
{
	struct dentry	*fdentry, *tdentry;
	int		type = S_IFDIR;
	struct renamedata rd = {};
	__be32		err;
	int		host_err;
	struct dentry	*close_cached;

	trace_nfsd_vfs_rename(rqstp, ffhp, tfhp, fname, flen, tname, tlen);

	err = fh_verify(rqstp, ffhp, S_IFDIR, NFSD_MAY_REMOVE);
	if (err)
		goto out;
	err = fh_verify(rqstp, tfhp, S_IFDIR, NFSD_MAY_CREATE);
	if (err)
		goto out;

	fdentry = ffhp->fh_dentry;

	tdentry = tfhp->fh_dentry;

	err = nfserr_perm;
	if (!flen || name_is_dot_dotdot(fname, flen) ||
	    !tlen || name_is_dot_dotdot(tname, tlen))
		goto out;

	err = nfserr_xdev;
	if (ffhp->fh_export->ex_path.mnt != tfhp->fh_export->ex_path.mnt)
		goto out;
	if (ffhp->fh_export->ex_path.dentry != tfhp->fh_export->ex_path.dentry)
		goto out;

retry:
	close_cached = NULL;
	host_err = fh_want_write(ffhp);
	if (host_err) {
		err = nfserrno(host_err);
		goto out;
	}

	rd.mnt_idmap	= &nop_mnt_idmap;
	rd.old_parent	= fdentry;
	rd.new_parent	= tdentry;

	host_err = start_renaming(&rd, 0, &QSTR_LEN(fname, flen),
				  &QSTR_LEN(tname, tlen));

	if (host_err) {
		err = nfserrno(host_err);
		goto out_want_write;
	}
	err = fh_fill_pre_attrs(ffhp);
	if (err != nfs_ok)
		goto out_unlock;
	err = fh_fill_pre_attrs(tfhp);
	if (err != nfs_ok)
		goto out_unlock;

	type = d_inode(rd.old_dentry)->i_mode & S_IFMT;

	if (d_inode(rd.new_dentry))
		type = d_inode(rd.new_dentry)->i_mode & S_IFMT;

	if ((rd.new_dentry->d_sb->s_export_op->flags & EXPORT_OP_CLOSE_BEFORE_UNLINK) &&
	    nfsd_has_cached_files(rd.new_dentry)) {
		close_cached = dget(rd.new_dentry);
		goto out_unlock;
	} else {
		int retries;

		for (retries = 1;;) {
			host_err = vfs_rename(&rd);
			if (host_err != -EAGAIN || !retries--)
				break;
			if (!nfsd_wait_for_delegreturn(rqstp, d_inode(rd.old_dentry)))
				break;
		}
	}
	fh_fill_post_attrs(ffhp);
	fh_fill_post_attrs(tfhp);
	end_renaming(&rd);
	if (!host_err) {
		host_err = commit_metadata(tfhp);
		if (!host_err)
			host_err = commit_metadata(ffhp);
	}
	if (host_err == -EBUSY) {
		/*
		 * See RFC 8881 Section 18.26.4 para 1-3: NFSv4 RENAME
		 * wants a status unique to the object type.
		 */
		if (type != S_IFDIR)
			err = nfserr_file_open;
		else
			err = nfserr_acces;
	} else {
		err = nfserrno(host_err);
	}
	goto out_want_write;

out_unlock:
	end_renaming(&rd);
out_want_write:
	fh_drop_write(ffhp);

	/*
	 * If the target dentry has cached open files, then we need to
	 * try to close them prior to doing the rename.  Final fput
	 * shouldn't be done with locks held however, so we delay it
	 * until this point and then reattempt the whole shebang.
	 */
	if (close_cached) {
		nfsd_close_cached_files(close_cached);
		dput(close_cached);
		goto retry;
	}
out:
	return err;
}

/**
 * nfsd_unlink - remove a directory entry
 * @rqstp: RPC transaction context
 * @fhp: the file handle of the parent directory to be modified
 * @type: enforced file type of the object to be removed
 * @fname: the name of directory entry to be removed
 * @flen: length of @fname in octets
 *
 * After this call fhp needs an fh_put.
 *
 * Returns a generic NFS status code in network byte-order.
 */
__be32
nfsd_unlink(struct svc_rqst *rqstp, struct svc_fh *fhp, int type,
				char *fname, int flen)
{
	struct dentry	*dentry, *rdentry;
	struct inode	*dirp;
	struct inode	*rinode = NULL;
	__be32		err;
	int		host_err;

	trace_nfsd_vfs_unlink(rqstp, fhp, fname, flen);

	err = nfserr_acces;
	if (!flen || name_is_dot_dotdot(fname, flen))
		goto out;
	err = fh_verify(rqstp, fhp, S_IFDIR, NFSD_MAY_REMOVE);
	if (err)
		goto out;

	host_err = fh_want_write(fhp);
	if (host_err)
		goto out_nfserr;

	dentry = fhp->fh_dentry;
	dirp = d_inode(dentry);

	rdentry = start_removing(&nop_mnt_idmap, dentry, &QSTR_LEN(fname, flen));

	host_err = PTR_ERR(rdentry);
	if (IS_ERR(rdentry))
		goto out_drop_write;

	err = fh_fill_pre_attrs(fhp);
	if (err != nfs_ok)
		goto out_unlock;

	rinode = d_inode(rdentry);
	/* Prevent truncation until after locks dropped */
	ihold(rinode);

	if (!type)
		type = d_inode(rdentry)->i_mode & S_IFMT;

	if (type != S_IFDIR) {
		int retries;

		if (rdentry->d_sb->s_export_op->flags & EXPORT_OP_CLOSE_BEFORE_UNLINK)
			nfsd_close_cached_files(rdentry);

		for (retries = 1;;) {
			host_err = vfs_unlink(&nop_mnt_idmap, dirp, rdentry, NULL);
			if (host_err != -EAGAIN || !retries--)
				break;
			if (!nfsd_wait_for_delegreturn(rqstp, rinode))
				break;
		}
	} else {
		host_err = vfs_rmdir(&nop_mnt_idmap, dirp, rdentry, NULL);
	}
	fh_fill_post_attrs(fhp);

out_unlock:
	end_removing(rdentry);
	if (!err && !host_err)
		host_err = commit_metadata(fhp);
	iput(rinode);    /* truncate the inode here */

out_drop_write:
	fh_drop_write(fhp);
out_nfserr:
	if (host_err == -EBUSY) {
		/*
		 * See RFC 8881 Section 18.25.4 para 4: NFSv4 REMOVE
		 * wants a status unique to the object type.
		 */
		if (type != S_IFDIR)
			err = nfserr_file_open;
		else
			err = nfserr_acces;
	}
out:
	return err != nfs_ok ? err : nfserrno(host_err);
}

/*
 * We do this buffering because we must not call back into the file
 * system's ->lookup() method from the filldir callback. That may well
 * deadlock a number of file systems.
 *
 * This is based heavily on the implementation of same in XFS.
 */
static bool nfsd_buffered_filldir(struct dir_context *ctx, const char *name,
				 int namlen, loff_t offset, u64 ino,
				 unsigned int d_type)
{
	struct nfsd_readdir_iter *iter =
		container_of(ctx, struct nfsd_readdir_iter, ctx);
	struct buffered_dirent *de = (void *)(iter->page + iter->used);
	unsigned int reclen;

	reclen = ALIGN(sizeof(struct buffered_dirent) + namlen, sizeof(u64));
	if (iter->used + reclen > PAGE_SIZE) {
		iter->full = 1;
		return false;
	}

	de->namlen = namlen;
	de->offset = offset;
	de->ino = ino;
	de->d_type = d_type;
	memcpy(de->name, name, namlen);
	iter->used += reclen;

	return true;
}

/*
 * Read the next batch of entries.  Returns false at end of directory
 * (@iter->eof set) or on a filesystem error (@iter->host_err set).
 */
static bool nfsd_readdir_fill(struct nfsd_readdir_iter *iter)
{
	/* Between batches the resume cookie advances past the last. */
	if (iter->batched)
		iter->offset = vfs_llseek(iter->file, 0, SEEK_CUR);

	iter->used = 0;
	iter->full = 0;
	iter->host_err = iterate_dir(iter->file, &iter->ctx);
	if (iter->full)
		iter->host_err = 0;
	if (iter->host_err < 0)
		return false;
	if (!iter->used) {
		iter->eof = true;
		return false;
	}
	iter->batched = true;
	iter->pos = iter->page;
	iter->remaining = iter->used;
	return true;
}

/**
 * nfsd_readdir_open - open a directory for streaming readdir
 * @rqstp: RPC transaction context
 * @fhp: NFS file handle of directory to be read
 * @offsetp: seek offset at which to resume reading
 * @iter: OUT: directory reader to initialize
 *
 * On success the directory is open and positioned at @offsetp, the
 * first batch of entries has been read, and @iter is ready for
 * nfsd_readdir_next().  The caller must release @iter with
 * nfsd_readdir_close() once done, including on error paths that
 * follow a successful open.
 *
 * Return: nfs_ok on success, otherwise an nfsstat code, including the
 * error from reading the first batch.  On error @iter is left safe to
 * pass to nfsd_readdir_close().
 */
__be32 nfsd_readdir_open(struct svc_rqst *rqstp, struct svc_fh *fhp,
			 loff_t *offsetp, struct nfsd_readdir_iter *iter)
{
	struct file *file;
	loff_t offset = *offsetp;
	__be32 err;

	memset(iter, 0, sizeof(*iter));
	iter->ctx.actor = nfsd_buffered_filldir;

	err = nfsd_open(rqstp, fhp, S_IFDIR, NFSD_MAY_READ, &file);
	if (err)
		return err;

	if (fhp->fh_64bit_cookies)
		file->f_mode |= FMODE_64BITHASH;
	else
		file->f_mode |= FMODE_32BITHASH;

	offset = vfs_llseek(file, offset, SEEK_SET);
	if (offset < 0) {
		err = nfserrno((int)offset);
		goto out_close;
	}

	iter->page = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!iter->page) {
		err = nfserrno(-ENOMEM);
		goto out_close;
	}

	iter->file = file;
	iter->fhp = fhp;
	iter->offset = offset;

	/*
	 * The first batch is read here so a filesystem error surfaces
	 * in the reply status.  Once the encoder has committed nfs_ok,
	 * an error can only be reported as a short list.
	 */
	if (!nfsd_readdir_fill(iter) && iter->host_err) {
		err = nfserrno(iter->host_err);
		nfsd_readdir_close(iter);
		return err;
	}
	return nfs_ok;

out_close:
	nfsd_filp_close(file);
	return err;
}

/**
 * nfsd_readdir_next - yield the next buffered directory entry
 * @iter: directory reader initialized by nfsd_readdir_open()
 *
 * Refill from the filesystem as needed and return the next entry.  The
 * returned pointer is valid until the following nfsd_readdir_next() or
 * nfsd_readdir_close() call.
 *
 * Return: the next entry, or NULL at end of directory or on a host
 * error.  On NULL, @iter->eof marks a clean end and @iter->host_err a
 * filesystem error; @iter->offset holds the resume cookie either way.
 */
struct buffered_dirent *nfsd_readdir_next(struct nfsd_readdir_iter *iter)
{
	struct buffered_dirent *de;
	unsigned int reclen;

	if (iter->eof || iter->host_err)
		return NULL;
	if (iter->remaining <= 0 && !nfsd_readdir_fill(iter))
		return NULL;

	de = (struct buffered_dirent *)iter->pos;
	iter->offset = de->offset;
	reclen = ALIGN(sizeof(*de) + de->namlen, sizeof(u64));
	iter->pos += reclen;
	iter->remaining -= reclen;
	return de;
}

/**
 * nfsd_readdir_close - release a directory reader
 * @iter: directory reader to release
 *
 * Safe to call on an @iter that nfsd_readdir_open() left initialized,
 * whether the open succeeded or failed, and safe to call more than once.
 */
void nfsd_readdir_close(struct nfsd_readdir_iter *iter)
{
	if (iter->file) {
		nfsd_filp_close(iter->file);
		iter->file = NULL;
	}
	kfree(iter->page);
	iter->page = NULL;
}

/**
 * nfsd_readdir - Read entries from a directory
 * @rqstp: RPC transaction context
 * @fhp: NFS file handle of directory to be read
 * @offsetp: OUT: seek offset of final entry that was read
 * @cdp: OUT: an eof error value
 * @func: entry filler actor
 *
 * This implementation ignores the NFSv3/4 verifier cookie.
 *
 * NB: normal system calls hold file->f_pos_lock when calling
 * ->iterate_shared and ->llseek, but nfsd_readdir() does not.
 * Because the struct file acquired here is not visible to other
 * threads, it's internal state does not need mutex protection.
 *
 * Returns nfs_ok on success, otherwise an nfsstat code is
 * returned.
 */
__be32
nfsd_readdir(struct svc_rqst *rqstp, struct svc_fh *fhp, loff_t *offsetp,
	     struct readdir_cd *cdp, nfsd_filldir_t func)
{
	struct nfsd_readdir_iter iter;
	struct buffered_dirent *de;
	__be32 err;

	err = nfsd_readdir_open(rqstp, fhp, offsetp, &iter);
	if (err)
		return err;

	while ((de = nfsd_readdir_next(&iter)) != NULL) {
		if (func(cdp, de->name, de->namlen, de->offset, de->ino,
			 de->d_type))
			break;
		if (cdp->err != nfs_ok)
			break;
		trace_nfsd_dirent(fhp, de->ino, de->name, de->namlen);
	}
	if (!de)
		cdp->err = nfserr_eof; /* clean end, or reported in host_err */
	*offsetp = iter.offset;

	nfsd_readdir_close(&iter);

	if (iter.host_err)
		return nfserrno(iter.host_err);
	if (cdp->err == nfserr_eof || cdp->err == nfserr_toosmall)
		return nfs_ok; /* can still be found in ->err */
	return cdp->err;
}

/**
 * nfsd_filp_close: close a file synchronously
 * @fp: the file to close
 *
 * nfsd_filp_close() is similar in behaviour to filp_close().
 * The difference is that if this is the final close on the
 * file, the that finalisation happens immediately, rather then
 * being handed over to a work_queue, as it the case for
 * filp_close().
 * When a user-space process closes a file (even when using
 * filp_close() the finalisation happens before returning to
 * userspace, so it is effectively synchronous.  When a kernel thread
 * uses file_close(), on the other hand, the handling is completely
 * asynchronous.  This means that any cost imposed by that finalisation
 * is not imposed on the nfsd thread, and nfsd could potentually
 * close files more quickly than the work queue finalises the close,
 * which would lead to unbounded growth in the queue.
 *
 * In some contexts is it not safe to synchronously wait for
 * close finalisation (see comment for __fput_sync()), but nfsd
 * does not match those contexts.  In partcilarly it does not, at the
 * time that this function is called, hold and locks and no finalisation
 * of any file, socket, or device driver would have any cause to wait
 * for nfsd to make progress.
 */
void nfsd_filp_close(struct file *fp)
{
	get_file(fp);
	filp_close(fp, NULL);
	__fput_sync(fp);
}

/*
 * Get file system stats
 * N.B. After this call fhp needs an fh_put
 */
__be32
nfsd_statfs(struct svc_rqst *rqstp, struct svc_fh *fhp, struct kstatfs *stat, int access)
{
	__be32 err;

	trace_nfsd_vfs_statfs(rqstp, fhp);

	err = fh_verify(rqstp, fhp, 0, NFSD_MAY_NOP | access);
	if (!err) {
		struct path path = {
			.mnt	= fhp->fh_export->ex_path.mnt,
			.dentry	= fhp->fh_dentry,
		};
		if (vfs_statfs(&path, stat))
			err = nfserr_io;
	}
	return err;
}

static int exp_rdonly(struct svc_cred *cred, struct svc_export *exp)
{
	return nfsexp_flags(cred, exp) & NFSEXP_READONLY;
}

#ifdef CONFIG_NFSD_V4
/*
 * Helper function to translate error numbers. In the case of xattr operations,
 * some error codes need to be translated outside of the standard translations.
 *
 * ENODATA needs to be translated to nfserr_noxattr.
 * E2BIG to nfserr_xattr2big.
 *
 * Additionally, vfs_listxattr can return -ERANGE. This means that the
 * file has too many extended attributes to retrieve inside an
 * XATTR_LIST_MAX sized buffer. This is a bug in the xattr implementation:
 * filesystems will allow the adding of extended attributes until they hit
 * their own internal limit. This limit may be larger than XATTR_LIST_MAX.
 * So, at that point, the attributes are present and valid, but can't
 * be retrieved using listxattr, since the upper level xattr code enforces
 * the XATTR_LIST_MAX limit.
 *
 * This bug means that we need to deal with listxattr returning -ERANGE. The
 * best mapping is to return TOOSMALL.
 */
static __be32
nfsd_xattr_errno(int err)
{
	switch (err) {
	case -ENODATA:
		return nfserr_noxattr;
	case -E2BIG:
		return nfserr_xattr2big;
	case -ERANGE:
		return nfserr_toosmall;
	}
	return nfserrno(err);
}

/*
 * Retrieve the specified user extended attribute. To avoid always
 * having to allocate the maximum size (since we are not getting
 * a maximum size from the RPC), do a probe + alloc. Hold a reader
 * lock on i_rwsem to prevent the extended attribute from changing
 * size while we're doing this.
 */
__be32
nfsd_getxattr(struct svc_rqst *rqstp, struct svc_fh *fhp, char *name,
	      void **bufp, int *lenp)
{
	ssize_t len;
	__be32 err;
	char *buf;
	struct inode *inode;
	struct dentry *dentry;

	err = fh_verify(rqstp, fhp, 0, NFSD_MAY_READ);
	if (err)
		return err;

	err = nfs_ok;
	dentry = fhp->fh_dentry;
	inode = d_inode(dentry);

	inode_lock_shared(inode);

	len = vfs_getxattr(&nop_mnt_idmap, dentry, name, NULL, 0);

	/*
	 * Zero-length attribute, just return.
	 */
	if (len == 0) {
		*bufp = NULL;
		*lenp = 0;
		goto out;
	}

	if (len < 0) {
		err = nfsd_xattr_errno(len);
		goto out;
	}

	if (len > *lenp) {
		err = nfserr_toosmall;
		goto out;
	}

	buf = kvmalloc(len, GFP_KERNEL);
	if (buf == NULL) {
		err = nfserr_jukebox;
		goto out;
	}

	len = vfs_getxattr(&nop_mnt_idmap, dentry, name, buf, len);
	if (len <= 0) {
		kvfree(buf);
		buf = NULL;
		err = nfsd_xattr_errno(len);
	}

	*lenp = len;
	*bufp = buf;

out:
	inode_unlock_shared(inode);

	return err;
}

/*
 * Retrieve the xattr names. Since we can't know how many are
 * user extended attributes, we must get all attributes here,
 * and have the XDR encode filter out the "user." ones.
 *
 * While this could always just allocate an XATTR_LIST_MAX
 * buffer, that's a waste, so do a probe + allocate. To
 * avoid any changes between the probe and allocate, wrap
 * this in inode_lock.
 */
__be32
nfsd_listxattr(struct svc_rqst *rqstp, struct svc_fh *fhp, char **bufp,
	       int *lenp)
{
	ssize_t len;
	__be32 err;
	char *buf;
	struct inode *inode;
	struct dentry *dentry;

	err = fh_verify(rqstp, fhp, 0, NFSD_MAY_READ);
	if (err)
		return err;

	dentry = fhp->fh_dentry;
	inode = d_inode(dentry);
	*lenp = 0;

	inode_lock_shared(inode);

	len = vfs_listxattr(dentry, NULL, 0);
	if (len <= 0) {
		err = nfsd_xattr_errno(len);
		goto out;
	}

	if (len > XATTR_LIST_MAX) {
		err = nfserr_xattr2big;
		goto out;
	}

	buf = kvmalloc(len, GFP_KERNEL);
	if (buf == NULL) {
		err = nfserr_jukebox;
		goto out;
	}

	len = vfs_listxattr(dentry, buf, len);
	if (len <= 0) {
		kvfree(buf);
		err = nfsd_xattr_errno(len);
		goto out;
	}

	*lenp = len;
	*bufp = buf;

	err = nfs_ok;
out:
	inode_unlock_shared(inode);

	return err;
}

/**
 * nfsd_removexattr - Remove an extended attribute
 * @rqstp: RPC transaction being executed
 * @fhp: NFS filehandle of object with xattr to remove
 * @name: name of xattr to remove (NUL-terminate)
 *
 * Pass in a NULL pointer for delegated_inode, and let the client deal
 * with NFS4ERR_DELAY (same as with e.g. setattr and remove).
 *
 * Returns nfs_ok on success, or an nfsstat in network byte order.
 */
__be32
nfsd_removexattr(struct svc_rqst *rqstp, struct svc_fh *fhp, char *name)
{
	__be32 err;
	int ret;

	err = fh_verify(rqstp, fhp, 0, NFSD_MAY_WRITE);
	if (err)
		return err;

	ret = fh_want_write(fhp);
	if (ret)
		return nfserrno(ret);

	inode_lock(fhp->fh_dentry->d_inode);
	err = fh_fill_pre_attrs(fhp);
	if (err != nfs_ok)
		goto out_unlock;
	ret = __vfs_removexattr_locked(&nop_mnt_idmap, fhp->fh_dentry,
				       name, NULL);
	err = nfsd_xattr_errno(ret);
	fh_fill_post_attrs(fhp);
out_unlock:
	inode_unlock(fhp->fh_dentry->d_inode);
	fh_drop_write(fhp);

	return err;
}

__be32
nfsd_setxattr(struct svc_rqst *rqstp, struct svc_fh *fhp, char *name,
	      void *buf, u32 len, u32 flags)
{
	__be32 err;
	int ret;

	err = fh_verify(rqstp, fhp, 0, NFSD_MAY_WRITE);
	if (err)
		return err;

	ret = fh_want_write(fhp);
	if (ret)
		return nfserrno(ret);
	inode_lock(fhp->fh_dentry->d_inode);
	err = fh_fill_pre_attrs(fhp);
	if (err != nfs_ok)
		goto out_unlock;
	ret = __vfs_setxattr_locked(&nop_mnt_idmap, fhp->fh_dentry,
				    name, buf, len, flags, NULL);
	fh_fill_post_attrs(fhp);
	err = nfsd_xattr_errno(ret);
out_unlock:
	inode_unlock(fhp->fh_dentry->d_inode);
	fh_drop_write(fhp);
	return err;
}
#endif

/*
 * Check for a user's access permissions to this inode.
 */
__be32
nfsd_permission(struct svc_cred *cred, struct svc_export *exp,
		struct dentry *dentry, int acc)
{
	struct inode	*inode = d_inode(dentry);
	int		err;

	if ((acc & NFSD_MAY_MASK) == NFSD_MAY_NOP)
		return 0;
#if 0
	dprintk("nfsd: permission 0x%x%s%s%s%s%s%s%s mode 0%o%s%s%s\n",
		acc,
		(acc & NFSD_MAY_READ)?	" read"  : "",
		(acc & NFSD_MAY_WRITE)?	" write" : "",
		(acc & NFSD_MAY_EXEC)?	" exec"  : "",
		(acc & NFSD_MAY_SATTR)?	" sattr" : "",
		(acc & NFSD_MAY_TRUNC)?	" trunc" : "",
		(acc & NFSD_MAY_NLM)?	" nlm"  : "",
		(acc & NFSD_MAY_OWNER_OVERRIDE)? " owneroverride" : "",
		inode->i_mode,
		IS_IMMUTABLE(inode)?	" immut" : "",
		IS_APPEND(inode)?	" append" : "",
		__mnt_is_readonly(exp->ex_path.mnt)?	" ro" : "");
	dprintk("      owner %d/%d user %d/%d\n",
		inode->i_uid, inode->i_gid, current_fsuid(), current_fsgid());
#endif

	/* Normally we reject any write/sattr etc access on a read-only file
	 * system.  But if it is IRIX doing check on write-access for a 
	 * device special file, we ignore rofs.
	 */
	if (!(acc & NFSD_MAY_LOCAL_ACCESS))
		if (acc & (NFSD_MAY_WRITE | NFSD_MAY_SATTR | NFSD_MAY_TRUNC)) {
			if (exp_rdonly(cred, exp) ||
			    __mnt_is_readonly(exp->ex_path.mnt))
				return nfserr_rofs;
			if (/* (acc & NFSD_MAY_WRITE) && */ IS_IMMUTABLE(inode))
				return nfserr_perm;
		}
	if ((acc & NFSD_MAY_TRUNC) && IS_APPEND(inode))
		return nfserr_perm;

	/*
	 * The file owner always gets access permission for accesses that
	 * would normally be checked at open time. This is to make
	 * file access work even when the client has done a fchmod(fd, 0).
	 *
	 * However, `cp foo bar' should fail nevertheless when bar is
	 * readonly. A sensible way to do this might be to reject all
	 * attempts to truncate a read-only file, because a creat() call
	 * always implies file truncation.
	 * ... but this isn't really fair.  A process may reasonably call
	 * ftruncate on an open file descriptor on a file with perm 000.
	 * We must trust the client to do permission checking - using "ACCESS"
	 * with NFSv3.
	 */
	if ((acc & NFSD_MAY_OWNER_OVERRIDE) &&
	    uid_eq(inode->i_uid, current_fsuid()))
		return 0;

	/* This assumes  NFSD_MAY_{READ,WRITE,EXEC} == MAY_{READ,WRITE,EXEC} */
	err = inode_permission(&nop_mnt_idmap, inode,
			       acc & (MAY_READ | MAY_WRITE | MAY_EXEC));

	/* Allow read access to binaries even when mode 111 */
	if (err == -EACCES && S_ISREG(inode->i_mode) &&
	     (((acc & NFSD_MAY_MASK) == NFSD_MAY_READ) &&
	      (acc & (NFSD_MAY_OWNER_OVERRIDE | NFSD_MAY_READ_IF_EXEC))))
		err = inode_permission(&nop_mnt_idmap, inode, MAY_EXEC);

	return err? nfserrno(err) : 0;
}

/**
 * nfsd_get_case_info - get case sensitivity info for a dentry
 * @dentry: dentry to query
 * @case_insensitive: set to true if name comparison ignores case
 * @case_preserving: set to true if case is preserved on disk
 *
 * On casefold-capable filesystems the flag lives on the directory,
 * not on its entries, so for a non-directory @dentry the parent is
 * queried instead. A directory (including an export root, whose
 * parent lies outside the export) is queried as-is so its own
 * contents' lookup behavior is reported. NFSD advertises
 * fattr4_homogeneous as FALSE, so per-directory answers may differ
 * within an export.
 *
 * The probe runs with kernel credentials. case_insensitive and
 * case_preserving describe the directory's structural lookup
 * behavior, not the caller's identity; running under the calling
 * client's mapped credentials would let per-client MAC policy on
 * the parent directory turn this query into NFS4ERR_ACCESS even
 * though the underlying property is the same for every client.
 *
 * When the filesystem does not expose case-folding state (no
 * ->fileattr_get, or the callback returns -EOPNOTSUPP /
 * -ENOIOCTLCMD / -ENOTTY / -EINVAL), the outputs are filled with
 * POSIX defaults (case-sensitive, case-preserving) on the premise
 * that a filesystem with case-folding support wires up
 * fileattr_get.
 *
 * Return: 0 with outputs filled, -EOPNOTSUPP with outputs filled
 *         to POSIX defaults, or a negative errno (e.g., -EIO,
 *         -ESTALE, -ENOMEM) with outputs unmodified.
 */
int
nfsd_get_case_info(struct dentry *dentry, bool *case_insensitive,
		   bool *case_preserving)
{
	struct file_kattr fa = {};
	const struct cred *saved;
	struct cred *probe;
	struct dentry *cd;
	bool put = false;
	int err;

	if (d_is_dir(dentry)) {
		cd = dentry;
	} else {
		cd = dget_parent(dentry);
		put = true;
	}

	probe = prepare_kernel_cred(&init_task);
	if (!probe) {
		err = -ENOMEM;
		goto out;
	}
	saved = override_creds(probe);

	err = vfs_fileattr_get(cd, &fa);

	put_cred(revert_creds(saved));
out:
	if (put)
		dput(cd);
	switch (err) {
	case 0:
		*case_insensitive = fa.fsx_xflags & FS_XFLAG_CASEFOLD;
		*case_preserving =
			!(fa.fsx_xflags & FS_XFLAG_CASENONPRESERVING);
		return 0;
	case -EINVAL:
	case -ENOTTY:
	case -ENOIOCTLCMD:
	case -EOPNOTSUPP:
		/*
		 * Filesystem does not expose case state.
		 * Report POSIX defaults.
		 */
		*case_insensitive = false;
		*case_preserving = true;
		return -EOPNOTSUPP;
	default:
		return err;
	}
}

/*
 * Run-to-completion NFSv3 READ.  On an rtc work item (RQ_RTC_TRY) the READ
 * is the thread path's direct read (nfsd_read() -> nfsd_iter_read() ->
 * nfsd_direct_read() with io_cache_read direct), split at the I/O: the
 * file comes from the file cache by lookup only and the read is submitted
 * IOCB_NOWAIT.  Anything the thread path would do differently, or that
 * would block, is a miss: the received call reruns on a thread.
 */
static void nfsd_rtc_read_complete(struct kiocb *kiocb, long ret)
{
	struct nfsd_rtc_ctx *c = container_of(kiocb, struct nfsd_rtc_ctx,
					      kiocb);

	/* Any context (bio completion): record and queue only. */
	c->res = ret;
	svc_rtc_complete(c->rqstp);
}

/*
 * Put the file a run-to-completion READ looked up, unless the fh
 * borrow lent it (fh_file_lent): that one stays the slot's.
 */
static void nfsd_rtc_file_put(struct svc_fh *fhp, struct nfsd_file *nf)
{
	if (fhp->fh_file_lent) {
		fhp->fh_file_lent = false;
		return;
	}
	nfsd_file_put(nf);
}

/**
 * nfsd_rtc_io_ok - May an rtc attempt do this READ or WRITE's I/O
 * @rqstp: the attempt
 * @write: a WRITE (else a READ)
 *
 * The one gate for NFSv3 (nfsd_rtc_read(), nfsd_rtc_write()) and NFSv4
 * (nfsd4_rtc_io_check()).  Misses with the reason when it may not.
 */
bool nfsd_rtc_io_ok(struct svc_rqst *rqstp, bool write)
{
	enum svc_rtc_reason why;

	/* Switched off after the peek: from this op, it runs on a thread. */
	if (write ? !READ_ONCE(nfsd_rtc_write_on) : !READ_ONCE(nfsd_rtc_read_on))
		why = SVC_RTC_FB_DIR_OFF;
	/* A buffered READ can block in the page cache: never on the work item. */
	else if (!write && READ_ONCE(nfsd_io_cache_read) != NFSD_IO_DIRECT)
		why = SVC_RTC_FB_READ_MODE;
	/* nfsd_vfs_write() would not take nfsd_direct_write(), or throttles. */
	else if (write && (READ_ONCE(nfsd_io_cache_write) != NFSD_IO_DIRECT ||
			   test_bit(RQ_LOCAL, &rqstp->rq_flags)))
		why = SVC_RTC_FB_WRITE_MODE;
	else
		return true;
	svc_rtc_miss(rqstp, why);
	return false;
}

/**
 * nfsd_rtc_read - Start an NFS READ on an rtc work item
 * @rqstp: pool rqst with RQ_RTC_TRY set
 * @fhp: file handle of file to be read
 * @offset: starting byte offset
 * @count: IN: requested number of bytes; OUT: number of bytes read
 * @eof: OUT: set non-zero if operation reached the end of the file
 *
 * Returns the READ status when the read finished at submit.  With
 * RQ_RTC_ASYNC set the status comes from nfsd_rtc_read_finish(); with
 * RQ_RTC_MISS set the return value is meaningless and a thread reruns
 * the call.
 */
__be32 nfsd_rtc_read(struct svc_rqst *rqstp, struct svc_fh *fhp,
		     loff_t offset, unsigned long *count, u32 *eof)
{
	struct nfsd_file *nf;
	__be32 err;

	if (!nfsd_rtc_io_ok(rqstp, false))
		return nfs_ok;

	err = nfsd_file_lookup_cached(rqstp, fhp, NFSD_MAY_READ, &nf);
	if (err != nfs_ok || !nf) {
		/* Errors, and their logging, stay on the thread path. */
		svc_rtc_miss(rqstp, SVC_RTC_FB_FILE_MISS);
		return nfs_ok;
	}
	return nfsd_rtc_read_file(rqstp, fhp, nf, offset, count, eof);
}

/**
 * nfsd_rtc_read_file - nfsd_rtc_read() once the file-cache lookup hit
 * @rqstp: pool rqst with RQ_RTC_TRY set
 * @fhp: verified file handle of file to be read
 * @nf: referenced file from nfsd_file_lookup_cached(); consumed
 * @offset: starting byte offset
 * @count: IN: requested number of bytes; OUT: number of bytes read
 * @eof: OUT: set non-zero if operation reached the end of the file
 *
 * Return values: as nfsd_rtc_read().
 */
__be32 nfsd_rtc_read_file(struct svc_rqst *rqstp, struct svc_fh *fhp,
			  struct nfsd_file *nf, loff_t offset,
			  unsigned long *count, u32 *eof)
{
	struct nfsd_rtc_ctx *c = rqstp->rq_rtc_priv;
	struct file *file = nf->nf_file;
	struct iov_iter iter;
	ssize_t host_err;
	__be32 err;

	/*
	 * The thread path splices a buffered-mode READ, and reads direct
	 * only a confined READ or one whose export reads direct; an NFSv3
	 * READ is never followed by another operation, so it is always the
	 * last (dio_ok).
	 */
	if ((file->f_op->splice_read && nfsd_read_splice_ok(rqstp) &&
	     nfsd_read_io_mode(fhp->fh_export) == NFSD_IO_BUFFERED &&
	     !svc_rqst_rx_region_held(rqstp)) ||
	    (!svc_rqst_rx_region_held(rqstp) &&
	     nfsd_read_io_mode(fhp->fh_export) != NFSD_IO_DIRECT) ||
	    !(file->f_mode & FMODE_NOWAIT) ||
	    !nfsd_direct_read_ok(rqstp, fhp, nf, offset, *count,
				 rqstp->rq_res.pages +
				 (rqstp->rq_res.page_len >> PAGE_SHIFT), true)) {
		nfsd_rtc_file_put(fhp, nf);
		svc_rtc_miss(rqstp, SVC_RTC_FB_UNALIGNED);
		return nfs_ok;
	}

	if (unlikely(!READ_ONCE(file_inode(file)->i_sb->s_dio_done_wq))) {
		nfsd_rtc_file_put(fhp, nf);
		svc_rtc_miss(rqstp, SVC_RTC_FB_NO_DIO_WQ);
		return nfs_ok;
	}

	c->nf = nf;
	c->offset = offset;
	c->storage_start = nfsd_storage_read_bytes();
	c->dio_start = nfsd_direct_read_prep(rqstp, fhp, nf, offset, *count,
					     rqstp->rq_res.pages +
					     (rqstp->rq_res.page_len >> PAGE_SHIFT),
					     &c->kiocb, &iter);
	c->kiocb.ki_flags |= IOCB_NOWAIT;
	c->kiocb.ki_complete = nfsd_rtc_read_complete;
	/* Before submit: the completion may run before it returns. */
	set_bit(RQ_RTC_ASYNC, &rqstp->rq_flags);
	host_err = vfs_iocb_iter_read(file, &c->kiocb, &iter);
	if (host_err == -EIOCBQUEUED)
		return nfs_ok;
	clear_bit(RQ_RTC_ASYNC, &rqstp->rq_flags);
	c->nf = NULL;
	if (host_err < 0) {
		/*
		 * Any error of the NOWAIT attempt reruns on a thread, which
		 * owns the error reply: -EAGAIN, and errors that exist only
		 * because of IOCB_NOWAIT (-EOPNOTSUPP on a !bdev_nowait()
		 * stack).  A read has no side effect to undo.
		 */
		nfsd_rtc_file_put(fhp, nf);
		svc_rtc_miss(rqstp, host_err == -EAGAIN ?
				    SVC_RTC_FB_EAGAIN_SUBMIT :
				    SVC_RTC_FB_NOWAIT_ERR);
		return nfs_ok;
	}
	/* Served here: count and trace it once (a miss reruns on a thread). */
	if (rqstp->rq_vers != 4)
		nfsd_file_count_cached(rqstp, nf, NFSD_MAY_READ);
	trace_nfsd_read_start(rqstp, fhp, offset, *count);
	err = nfsd_direct_read_end(rqstp, fhp, nf, offset, c->dio_start,
				   count, eof, host_err, c->storage_start);
	nfsd_rtc_file_put(fhp, nf);
	trace_nfsd_read_done(rqstp, fhp, offset, *count);
	return err;
}
EXPORT_SYMBOL_IF_KUNIT(nfsd_rtc_read_file);

/**
 * nfsd_rtc_read_finish - Finish an RQ_RTC_ASYNC READ after its completion
 * @rqstp: pool rqst, on its connection's work item
 * @fhp: file handle of file read
 * @count: IN: requested number of bytes; OUT: number of bytes read
 * @eof: OUT: set non-zero if operation reached the end of the file
 * @status: OUT: the READ status
 *
 * Returns -EAGAIN when the read must rerun on a thread, otherwise 0.
 */
int nfsd_rtc_read_finish(struct svc_rqst *rqstp, struct svc_fh *fhp,
			 unsigned long *count, u32 *eof, __be32 *status)
{
	struct nfsd_rtc_ctx *c = rqstp->rq_rtc_priv;
	struct nfsd_file *nf = c->nf;

	c->nf = NULL;
	if (c->res < 0) {
		/* As at submit; svc_rtc_run_completions() counts -EAGAIN. */
		nfsd_rtc_file_put(fhp, nf);
		if (c->res != -EAGAIN)
			svc_rtc_miss(rqstp, SVC_RTC_FB_NOWAIT_ERR);
		return -EAGAIN;
	}
	if (rqstp->rq_vers != 4)
		nfsd_file_count_cached(rqstp, nf, NFSD_MAY_READ);
	trace_nfsd_read_start(rqstp, fhp, c->offset, *count);
	*status = nfsd_direct_read_end(rqstp, fhp, nf, c->offset,
				       c->dio_start, count, eof, c->res,
				       c->storage_start);
	nfsd_rtc_file_put(fhp, nf);
	trace_nfsd_read_done(rqstp, fhp, c->offset, *count);
	return 0;
}

/*
 * Run-to-completion NFSv3 WRITE.  The thread path's WRITE with
 * io_cache_write direct (nfsd_write() -> nfsd_vfs_write() ->
 * nfsd_direct_write()) when nfs_dio_split() leaves exactly one direct
 * segment: then nfsd_direct_write() is one vfs_iocb_iter_write() with the
 * client's stability flags on the kiocb and no fsync of its own.  That one
 * write is submitted IOCB_NOWAIT with ki_complete set.  Only a whole
 * write is served on the work item.  Any other outcome of the NOWAIT
 * attempt, at submit or at completion (-EAGAIN; errors that exist only
 * because of IOCB_NOWAIT or the async kiocb, such as -EOPNOTSUPP from a
 * !bdev_nowait() stack, -EINVAL from a geometry the thread path would
 * rewrite buffered, or -EIO from a split bio; a short write), reruns on
 * a thread with no verifier reset and no reply: the rerun writes the
 * same bytes at the same offset and owns the definitive status.  Freeze
 * protection is a trylock (a frozen superblock is a miss, not a sleep).
 * Everything nfsd_vfs_write() would do differently is a miss: a WRITE
 * that would bounce or split, gathered writes, a local (loopback) client,
 * io_cache_write not direct.
 */

/*
 * Runs on every miss, with the attempt's result @res.  The rerun on a
 * thread samples file->f_wb_err afresh.  A stable attempt's
 * generic_write_sync() advanced it past any writeback error recorded since
 * @c->since, so the rerun cannot see that error: reset the verifier here,
 * as nfsd_rtc_write_end() would have (without a sync the rerun sees the
 * error too, and its second reset is harmless).  A stable attempt's sync
 * can also fail without a writeback error (a log force or cache flush
 * error) and the rerun then succeed: reset for that too, as
 * nfsd_vfs_write() does for any error.  -EAGAIN, -EOPNOTSUPP and -EINVAL
 * are IOCB_NOWAIT artifacts, not a failed sync.
 */
static void nfsd_rtc_write_miss_err(struct svc_rqst *rqstp,
				    struct file *file, long res)
{
	struct nfsd_rtc_ctx *c = rqstp->rq_rtc_priv;
	int err = filemap_check_wb_err(file->f_mapping, c->since);

	if (!err && res < 0 &&
	    (c->kiocb.ki_flags & (IOCB_DSYNC | IOCB_SYNC)) &&
	    res != -EOPNOTSUPP && res != -EINVAL)
		err = res;
	if (err)
		nfsd_maybe_reset_write_verifier(net_generic(SVC_NET(rqstp),
							    nfsd_net_id),
						rqstp, err);
}

/*
 * What nfsd_vfs_write() does after a nfsd_direct_write() that wrote all
 * of a one-segment WRITE.  Only a whole write is served here: everything
 * else reruns on a thread, which owns the error and verifier handling
 * except a writeback error recorded before it or a failed stable sync
 * (nfsd_rtc_write_miss_err()).
 */
static __be32 nfsd_rtc_write_end(struct svc_rqst *rqstp, struct svc_fh *fhp,
				 struct nfsd_file *nf, unsigned long *cnt)
{
	struct nfsd_net *nn = net_generic(SVC_NET(rqstp), nfsd_net_id);
	struct nfsd_rtc_ctx *c = rqstp->rq_rtc_priv;
	struct file *file = nf->nf_file;
	struct nfs_dio_policy policy = {
		.mem_align = nf->nf_dio_mem_align,
		.offset_align = nf->nf_dio_offset_align,
	};
	struct nfs_dio_split split = {
		.disposition = NFS_DIO_DIRECT,
		.prefix = c->dio_prefix,
		.middle = c->dio_middle,
		.suffix = c->dio_suffix,
		.mem_offset = c->dio_mem_offset,
	};
	loff_t offset = c->offset;
	ssize_t host_err;
	__be32 nfserr;

	/*
	 * Served here: count it and emit the thread path's traces for it
	 * once (a miss emits none; its rerun on a thread emits them).
	 */
	/* NFSv4's file came from its stateid, which the thread path counts not. */
	if (rqstp->rq_vers != 4)
		nfsd_file_count_cached(rqstp, nf, NFSD_MAY_WRITE);
	trace_nfsd_write_start(rqstp, fhp, offset, c->cnt);
	trace_nfsd_write_opened(rqstp, fhp, offset, c->cnt);
	nfsd_trace_write_dio(rqstp, fhp, offset, c->cnt, &policy, &split);
	trace_nfsd_write_direct(rqstp, fhp, offset, c->cnt, c->kiocb.ki_flags);

	*cnt = c->cnt;
	nfsd_stats_io_write_add(nn, fhp->fh_export, *cnt);
	/* nfsd_vfs_write()'s; vfs_iocb_iter_write()'s came with the write. */
	fsnotify_modify(file);
	host_err = filemap_check_wb_err(file->f_mapping, c->since);
	if (host_err >= 0) {
		trace_nfsd_write_io_done(rqstp, fhp, offset, *cnt);
		nfserr = nfs_ok;
	} else {
		nfsd_maybe_reset_write_verifier(nn, rqstp, host_err);
		trace_nfsd_write_err(rqstp, fhp, offset, host_err);
		nfserr = nfserrno(host_err);
		switch (host_err) {
		case -EIO:
		case -EBADF:
		case -EOPENSTALE:
			pr_err_ratelimited("nfsd: underlying filesystem "
					"returned write error %d "
					"for file %pD2\n",
					(int)host_err, file);
		}
	}
	trace_nfsd_write_done(rqstp, fhp, offset, *cnt);
	return nfserr;
}

/*
 * vfs_iocb_iter_write() for the work item.  Freeze protection is taken
 * with sb_start_write_trylock(), as io_uring's IOCB_NOWAIT writes take
 * it: a frozen (or freezing) superblock is a miss before any side effect
 * instead of a sleep in sb_start_write() that would stall every reply on
 * the connection.  @frozen says which.
 */
static ssize_t nfsd_rtc_iocb_iter_write(struct file *file, struct kiocb *iocb,
					struct iov_iter *iter, bool *frozen)
{
	struct super_block *sb = file_inode(file)->i_sb;
	size_t count = iov_iter_count(iter);
	ssize_t ret;

	*frozen = false;
	if (!file->f_op->write_iter)
		return -EINVAL;
	if (!(file->f_mode & FMODE_WRITE))
		return -EBADF;
	if (!(file->f_mode & FMODE_CAN_WRITE))
		return -EINVAL;
	ret = rw_verify_area(WRITE, file, &iocb->ki_pos, iov_iter_count(iter));
	if (ret < 0)
		return ret;
	if (!sb_start_write_trylock(sb)) {
		*frozen = true;
		return -EAGAIN;
	}
	/* As kiocb_start_write(): an async completion inherits it. */
	__sb_writers_release(sb, SB_FREEZE_WRITE);
	ret = file->f_op->write_iter(iocb, iter);
	if (ret != -EIOCBQUEUED)
		kiocb_end_write(iocb);
	/* Only a whole write is served; a miss's thread rerun notifies. */
	if (ret == count)
		fsnotify_modify(file);
	return ret;
}

/**
 * nfsd_rtc_write - Start an NFS WRITE on an rtc work item
 * @rqstp: pool rqst with RQ_RTC_TRY set
 * @fhp: file handle of file to write into
 * @offset: byte offset of start
 * @payload: xdr_buf containing the write payload
 * @cnt: IN: number of bytes to write, OUT: number of bytes written
 * @iocb_flags: IOCB_* flags expressing the requested write stability
 * @verf: NFS WRITE verifier
 *
 * Return values: as nfsd_rtc_read().
 */
__be32 nfsd_rtc_write(struct svc_rqst *rqstp, struct svc_fh *fhp,
		      loff_t offset, const struct xdr_buf *payload,
		      unsigned long *cnt, int iocb_flags, __be32 *verf)
{
	struct nfsd_file *nf;
	__be32 err;

	if (!nfsd_rtc_io_ok(rqstp, true))
		return nfs_ok;
	err = nfsd_file_lookup_cached(rqstp, fhp, NFSD_MAY_WRITE, &nf);
	if (err != nfs_ok || !nf) {
		svc_rtc_miss(rqstp, SVC_RTC_FB_FILE_MISS);
		return nfs_ok;
	}
	return nfsd_rtc_write_file(rqstp, fhp, nf, offset, payload, cnt,
				   iocb_flags, verf);
}

/**
 * nfsd_rtc_write_file - nfsd_rtc_write() once the file-cache lookup hit
 * @rqstp: pool rqst with RQ_RTC_TRY set
 * @fhp: verified file handle of file to write into
 * @nf: referenced file from nfsd_file_lookup_cached(); consumed
 * @offset: byte offset of start
 * @payload: xdr_buf containing the write payload
 * @cnt: IN: number of bytes to write, OUT: number of bytes written
 * @iocb_flags: IOCB_* flags expressing the requested write stability
 * @verf: NFS WRITE verifier
 *
 * Return values: as nfsd_rtc_read().
 */
__be32 nfsd_rtc_write_file(struct svc_rqst *rqstp, struct svc_fh *fhp,
			   struct nfsd_file *nf, loff_t offset,
			   const struct xdr_buf *payload,
			   unsigned long *cnt, int iocb_flags, __be32 *verf)
{
	struct nfsd_net *nn = net_generic(SVC_NET(rqstp), nfsd_net_id);
	struct nfsd_rtc_ctx *c = rqstp->rq_rtc_priv;
	struct file *file = nf->nf_file;
	struct nfs_dio_policy policy = {
		.mem_align = nf->nf_dio_mem_align,
		.offset_align = nf->nf_dio_offset_align,
		.seg_boundary = nf->nf_dio_seg_boundary,
		.min_middle_bytes = nfsd_direct_misaligned_min_bytes,
		.dontcache = nfsd_direct_misaligned_dontcache,
	};
	struct nfs_dio_split split;
	struct nfs_dio_seg *seg;
	ssize_t host_err;
	__be32 nfserr;
	bool frozen;
	int nvecs;

	/* Gathered writes wait for concurrent writers instead of syncing. */
	if (fhp->fh_use_wgather) {
		nfsd_file_put(nf);
		svc_rtc_miss(rqstp, SVC_RTC_FB_WRITE_MODE);
		return nfs_ok;
	}
	/* nfsd_vfs_write()'s kiocb, as the thread path builds it. */
	if (!EX_ISSYNC(fhp->fh_export))
		iocb_flags = 0;
	init_sync_kiocb(&c->kiocb, file);
	c->kiocb.ki_pos = offset;
	/* Never a gathered WRITE here: nfsd_vfs_write()'s IOCB_LAZYTIME. */
	c->kiocb.ki_flags |= iocb_flags | IOCB_LAZYTIME;
	/*
	 * A stable WRITE (DATA_SYNC or FILE_SYNC on a sync export, or a sync
	 * inode) keeps IOCB_DSYNC/IOCB_SYNC on the one direct kiocb, as
	 * nfsd_direct_write()'s single segment does.  It parks until
	 * ki_complete: iomap calls that after the FUA write ended or after
	 * generic_write_sync() ran on s_dio_done_wq, never before (a file
	 * system that returns the whole write from ->write_iter() synced
	 * it there), so the reply is encoded after the data (FILE_SYNC:
	 * and the metadata) is stable.  A sync failure completes with the
	 * error and reruns on a thread, which resets the verifier first
	 * (nfsd_rtc_write_miss_err()).
	 */

	nvecs = xdr_buf_to_bvec(rqstp->rq_bvec, rqstp->rq_maxbvecs, payload);
	if (nvecs <= 0 || !*cnt || !(file->f_mode & FMODE_NOWAIT) ||
	    (file->f_flags & O_APPEND))
		goto out_unaligned;
	/*
	 * One direct segment and no stability flags held back for an fsync:
	 * no edges, no bounce, no buffered part, no vfs_fsync_range().
	 */
	/*
	 * nfsd_write_dio_iters_init()'s split, untraced: its trace event is
	 * emitted by nfsd_rtc_write_end() on a hit, and by the thread
	 * rerun's own split on a miss, so that each WRITE traces it once.
	 */
	nfs_dio_split(file, &policy, ITER_SOURCE, rqstp->rq_bvec, nvecs,
		      c->kiocb.ki_pos, *cnt, c->kiocb.ki_flags, &split);
	seg = &split.segs[0];
	if (split.disposition != NFS_DIO_DIRECT || split.nsegs != 1 ||
	    nfsd_write_dio_bounce_helps(split.disposition,
					nf->nf_dio_mem_align,
					nf->nf_dio_offset_align,
					nf->nf_dio_seg_boundary) ||
	    !(seg->flags & IOCB_DIRECT) ||
	    nfs_dio_sync_flags(&split, c->kiocb.ki_flags) ||
	    iov_iter_count(&seg->iter) != *cnt)
		goto out_unaligned;
	if (unlikely(!READ_ONCE(file_inode(file)->i_sb->s_dio_done_wq))) {
		nfsd_file_put(nf);
		svc_rtc_miss(rqstp, SVC_RTC_FB_NO_DIO_WQ);
		return nfs_ok;
	}
	/*
	 * A write to this file already needed block allocation (-EAGAIN
	 * under IOCB_NOWAIT). While the file still has holes, the next
	 * one likely does too: skip the NOWAIT try and the rerun, and go
	 * straight to the thread. A write that extends i_size usually needs
	 * allocation, so it skips without asking the fs. Otherwise the fs's
	 * own block count, in 512-byte sectors (XFS leaves inode->i_blocks at
	 * 0), decides. On XFS it can only overcount, which clears the hint
	 * early and costs one -EAGAIN; another fs may undercount and stay on
	 * the thread path. A non-allocation -EAGAIN on a permanently sparse
	 * file likewise keeps it there until file-cache eviction (residual),
	 * and so does an appender to a file with blocks preallocated past EOF
	 * (extent-size hint, fallocate(KEEP_SIZE)), whose appends XFS serves
	 * NOWAIT between allocation boundaries (residual).
	 */
	if (unlikely(READ_ONCE(nf->nf_rtc_alloc))) {
		struct kstat st;

		if (offset + *cnt > i_size_read(file_inode(file)) ||
		    (!vfs_getattr_nosec(&file->f_path, &st,
					STATX_BLOCKS | STATX_SIZE,
					AT_STATX_DONT_SYNC) &&
		     st.blocks < DIV_ROUND_UP(round_up(st.size,
						       i_blocksize(file_inode(file))),
					      512))) {
			nfsd_file_put(nf);
			svc_rtc_miss(rqstp, SVC_RTC_FB_ALLOCATING);
			return nfs_ok;
		}
		WRITE_ONCE(nf->nf_rtc_alloc, false);
	}

	c->nf = nf;
	c->offset = offset;
	c->cnt = *cnt;
	c->since = READ_ONCE(file->f_wb_err);
	c->dio_prefix = split.prefix;
	c->dio_middle = split.middle;
	c->dio_suffix = split.suffix;
	c->dio_mem_offset = split.mem_offset;
	if (verf)
		nfsd_copy_write_verifier(verf, nn);
	/* seg->flags carries the stable WRITE's IOCB_DSYNC/IOCB_SYNC. */
	c->kiocb.ki_flags = seg->flags | IOCB_NOWAIT;
	c->kiocb.ki_complete = nfsd_rtc_read_complete;
	/* Before submit: the completion may run before it returns. */
	set_bit(RQ_RTC_ASYNC, &rqstp->rq_flags);
	host_err = nfsd_rtc_iocb_iter_write(file, &c->kiocb, &seg->iter,
					    &frozen);
	if (host_err == -EIOCBQUEUED)
		return nfs_ok;
	clear_bit(RQ_RTC_ASYNC, &rqstp->rq_flags);
	c->nf = NULL;
	if (host_err != (ssize_t)*cnt) {
		/*
		 * Anything but the whole write is a miss: -EAGAIN, and any
		 * error that exists only because of IOCB_NOWAIT or the async
		 * kiocb (-EOPNOTSUPP from a !bdev_nowait() stack, -EINVAL
		 * where the thread path would take IOCB_DIO_GEOMETRY's
		 * buffered rewrite, -EIO from a split bio), a failed sync of
		 * a stable WRITE, or a short write.  No reply here: the thread
		 * rerun rewrites the same bytes at the same offset and gives
		 * the definitive status.
		 */
		nfsd_rtc_write_miss_err(rqstp, file, host_err);
		if (host_err == -EAGAIN && !frozen &&
		    !READ_ONCE(nf->nf_rtc_alloc))
			WRITE_ONCE(nf->nf_rtc_alloc, true);
		nfsd_file_put(nf);
		svc_rtc_miss(rqstp, frozen ? SVC_RTC_FB_SB_FROZEN :
				    host_err == -EAGAIN ?
				    SVC_RTC_FB_EAGAIN_SUBMIT :
				    SVC_RTC_FB_NOWAIT_ERR);
		return nfs_ok;
	}
	nfserr = nfsd_rtc_write_end(rqstp, fhp, nf, cnt);
	nfsd_file_put(nf);
	return nfserr;

out_unaligned:
	nfsd_file_put(nf);
	svc_rtc_miss(rqstp, SVC_RTC_FB_UNALIGNED);
	return nfs_ok;
}
EXPORT_SYMBOL_IF_KUNIT(nfsd_rtc_write_file);

/**
 * nfsd_rtc_write_finish - Finish an RQ_RTC_ASYNC WRITE after its completion
 * @rqstp: pool rqst, on its connection's work item
 * @fhp: file handle of file written
 * @cnt: OUT: number of bytes written
 * @status: OUT: the WRITE status
 *
 * Returns -EAGAIN when the write must rerun on a thread, otherwise 0.
 */
int nfsd_rtc_write_finish(struct svc_rqst *rqstp, struct svc_fh *fhp,
			  unsigned long *cnt, __be32 *status)
{
	struct nfsd_rtc_ctx *c = rqstp->rq_rtc_priv;
	struct nfsd_file *nf = c->nf;

	c->nf = NULL;
	/* nfsd_rtc_iocb_iter_write() left the freeze protection to here. */
	kiocb_end_write(&c->kiocb);
	if (c->res != (long)c->cnt) {
		/* As at submit: any error or a short write reruns. */
		nfsd_rtc_write_miss_err(rqstp, nf->nf_file, c->res);
		if (c->res == -EAGAIN && !READ_ONCE(nf->nf_rtc_alloc))
			WRITE_ONCE(nf->nf_rtc_alloc, true);
		nfsd_file_put(nf);
		/* svc_rtc_run_completions() counts -EAGAIN itself. */
		if (c->res != -EAGAIN)
			svc_rtc_miss(rqstp, SVC_RTC_FB_NOWAIT_ERR);
		return -EAGAIN;
	}
	/* vfs_iocb_iter_write()'s fsnotify, for a write that went async. */
	fsnotify_modify(nf->nf_file);
	*status = nfsd_rtc_write_end(rqstp, fhp, nf, cnt);
	nfsd_file_put(nf);
	return 0;
}
