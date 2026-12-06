/* SPDX-License-Identifier: GPL-2.0 */
/*
 * NFS internal definitions
 */

#include "nfs4_fs.h"
#include <linux/fs_context.h>
#include <linux/security.h>
#include <linux/compiler_attributes.h>
#include <linux/crc32.h>
#include <linux/sunrpc/addr.h>
#include <linux/nfs_page.h>
#include <linux/nfslocalio.h>
#include <linux/nfs_dio.h>
#include <linux/wait_bit.h>

#define NFS_SB_MASK (SB_RDONLY|SB_NOSUID|SB_NODEV|SB_NOEXEC|SB_SYNCHRONOUS)

extern const struct export_operations nfs_export_ops;

struct nfs_string;
struct nfs_pageio_descriptor;

static inline void nfs_attr_check_mountpoint(struct super_block *parent, struct nfs_fattr *fattr)
{
	if (!nfs_fsid_equal(&NFS_SB(parent)->fsid, &fattr->fsid))
		fattr->valid |= NFS_ATTR_FATTR_MOUNTPOINT;
}

static inline int nfs_attr_use_mounted_on_fileid(struct nfs_fattr *fattr)
{
	if (((fattr->valid & NFS_ATTR_FATTR_MOUNTED_ON_FILEID) == 0) ||
	    (((fattr->valid & NFS_ATTR_FATTR_MOUNTPOINT) == 0) &&
	     ((fattr->valid & NFS_ATTR_FATTR_V4_REFERRAL) == 0)))
		return 0;
	return 1;
}

static inline bool nfs_lookup_is_soft_revalidate(const struct dentry *dentry)
{
	if (!(NFS_SB(dentry->d_sb)->flags & NFS_MOUNT_SOFTREVAL))
		return false;
	if (!d_is_positive(dentry) || !NFS_FH(d_inode(dentry))->size)
		return false;
	return true;
}

/*
 * ->d_fsdata holds NFS_FSDATA_BLOCKED or NFS_FSDATA_BLOCKED_SHARED while a
 * removal of the dentry's name is in flight: the first when the remover
 * holds the parent's i_rwsem exclusive, the second when it holds it shared,
 * and the second until the VFS ends the removal, after any delete event for
 * it (see nfs_unlink_shared_done()).
 * ->d_revalidate() waits for either to clear.  The two differ in what the
 * dentry is to the removal.
 *
 * Under an exclusive parent no resolver of the name can make a new dentry
 * for it, so a victim that gets unhashed is harmless.  (That holds while
 * the VFS calls d_alloc_parallel() under the parent's i_rwsem, as it does
 * today; a VFS that allocates in-lookup dentries before taking i_rwsem
 * would end it.  nfs_call_unlink() calls it without i_rwsem, for a
 * silly-renamed name, but the dentry it makes there is never hashed, and
 * goes once its REMOVE is done.)  Under a shared parent the hashed dentry
 * is what every resolver of the name is handed - d_alloc_parallel() looks
 * in the hash before it creates in-lookup state - and so it is what routes
 * a lookup or open of the name through ->d_revalidate(), where a resolver
 * that consults it after the sentinel is stored waits.  Unhash it, and a
 * lookup or open of the name allocates a fresh dentry, finds no removal in
 * flight and can reach the server ahead of the REMOVE: an open then gets
 * the file being removed, which the REMOVE goes on to delete while this
 * client holds it open, without the silly-rename that would otherwise have
 * kept it.  Such a dentry is the removal's anchor.  A path in the client
 * that unhashes a dentry it does not own, or that reaches one without
 * ->d_revalidate(), has to leave an anchor hashed or wait for its sentinel
 * to clear.
 *
 * The shared sentinel is stored in nfs_unlink_shared() and cleared in
 * nfs_unlink_shared_done(), which the VFS calls while it still holds the
 * parent shared, so it is stored and cleared within one shared hold of the
 * parent and is never present while the parent is held exclusive.  That
 * is why the WARN_ON()s in nfs_unlink() and nfs_rename(), made with the
 * parent exclusive, still compare against NFS_FSDATA_BLOCKED alone, and
 * why block_revalidate(), which both call, warns if it finds
 * NFS_FSDATA_BLOCKED_SHARED.  Those WARN_ON()s are the only bare compares
 * against a sentinel; every other test uses the helpers below.
 */
static inline bool nfs_fsdata_blocked(const void *fsdata)
{
	return fsdata == NFS_FSDATA_BLOCKED ||
	       fsdata == NFS_FSDATA_BLOCKED_SHARED;
}

static inline bool nfs_fsdata_blocked_shared(const void *fsdata)
{
	return fsdata == NFS_FSDATA_BLOCKED_SHARED;
}

/*
 * Is a removal of this name in flight?  The caller holds ->d_lock, which
 * the sentinels are stored under but not cleared under:
 * unblock_revalidate() clears them without it, hence READ_ONCE().
 */
static inline bool nfs_dentry_is_blocked(struct dentry *dentry)
{
	lockdep_assert_held(&dentry->d_lock);
	return nfs_fsdata_blocked(READ_ONCE(dentry->d_fsdata));
}

/*
 * Does a removal made under a shared parent anchor on this dentry?  The
 * caller holds ->d_lock; READ_ONCE() as in nfs_dentry_is_blocked().
 */
static inline bool nfs_dentry_is_shared_anchor(struct dentry *dentry)
{
	lockdep_assert_held(&dentry->d_lock);
	return nfs_fsdata_blocked_shared(READ_ONCE(dentry->d_fsdata));
}

/**
 * nfs_d_drop_unless_anchored - unhash a dentry unless a removal anchors on it
 * @dentry: dentry to unhash
 *
 * As d_drop(), except that a dentry carrying NFS_FSDATA_BLOCKED_SHARED is
 * left hashed: a removal of its name is in flight under a shared parent,
 * and unhashing the dentry would let a lookup or open of the same name
 * overtake the REMOVE.  The test and the unhash are one ->d_lock section,
 * and ->d_lock is the lock the sentinel is stored under.  The sentinel is
 * all that is consulted - not the parent's lock and not its operations
 * table - and a further condition, if one is ever added here, has to come
 * after that test, not in front of it.
 *
 * The callers hold a reference to the dentry and no lock on the parent.
 * The remover anchors only on a dentry that nobody else holds, so they can
 * meet an anchor only if that reference was taken after the sentinel was
 * stored, by a path that did not then consult ->d_revalidate(), which would
 * have waited.  An RCU-walk that consulted ->d_revalidate() before the
 * sentinel was stored is not such a path: the store is followed, in the
 * same ->d_lock section, by write_seqcount_invalidate(), so the walk's
 * ->d_seq recheck in legitimize_path() fails and it retries in ref-walk,
 * where ->d_revalidate() waits.  An open by file handle is such a path:
 * its reference comes from d_obtain_alias().
 *
 * The sentinel is cleared without ->d_lock, so the test can still see it
 * for an instant after the REMOVE has completed and leave hashed a dentry
 * that would otherwise have been dropped.  That direction is safe: the
 * remover's own d_delete() normally unhashes the dentry, and an open by
 * path that returns -EOPENSTALE is retried by the VFS, first in ref-walk
 * if it was begun in RCU-walk and, if it fails again, with LOOKUP_REVAL,
 * whose ->d_revalidate() asks the server.
 */
static inline void nfs_d_drop_unless_anchored(struct dentry *dentry)
{
	spin_lock(&dentry->d_lock);
	if (!nfs_dentry_is_shared_anchor(dentry))
		__d_drop(dentry);
	spin_unlock(&dentry->d_lock);
}

/*
 * readdir holds the directory shared, so a listing can run beside a removal
 * made under a shared parent, and the server can build the listing before
 * the REMOVE while the client decodes it after.  Once the removal is done
 * its anchor no longer stands in the way - the remover's d_delete() leaves
 * the dentry unhashed or negative - and priming the dcache from such a
 * listing would put the removed name back, as a positive dentry with a
 * valid verifier.
 *
 * So a remover counts itself in ->shared_removals from before it sends its
 * REMOVE until the reply is in, and then advances ->shared_removal_seq,
 * before anything it does can unhash the anchor.  readdir samples the
 * sequence before it sends the READDIR, and makes no new dentry from the
 * listing while a removal is counted or once the sequence has moved.  A
 * listing whose sample is the advanced value was sent after the server had
 * answered the REMOVE.  The count makes priming stand aside even if the
 * anchor were to be lost while the REMOVE is in flight.  A dentry that
 * priming finds hashed is left to the test in nfs_prime_dcache(), which
 * leaves it alone while it is anchored and once it has been unhashed;
 * one that the removal left negative is dropped there, and its name
 * then gets no new dentry from such a listing either.
 *
 * Both fields change under the directory's ->i_lock, and the test reads
 * them under it.  The sample is taken without the lock.
 */
static inline unsigned long nfs_dir_shared_removal_seq(struct inode *dir)
{
	return READ_ONCE(NFS_I(dir)->shared_removal_seq);
}

/*
 * Has a removal under a shared parent been in flight in @dir since @seq was
 * sampled, or is one in flight now?
 */
static inline bool nfs_dir_shared_removal_since(struct inode *dir,
						unsigned long seq)
{
	struct nfs_inode *nfsi = NFS_I(dir);
	bool since;

	spin_lock(&dir->i_lock);
	since = nfsi->shared_removals || nfsi->shared_removal_seq != seq;
	spin_unlock(&dir->i_lock);
	return since;
}

static inline void nfs_dir_start_shared_removal(struct inode *dir)
{
	spin_lock(&dir->i_lock);
	NFS_I(dir)->shared_removals++;
	spin_unlock(&dir->i_lock);
}

static inline void nfs_dir_end_shared_removal(struct inode *dir)
{
	struct nfs_inode *nfsi = NFS_I(dir);

	spin_lock(&dir->i_lock);
	nfsi->shared_removals--;
	WRITE_ONCE(nfsi->shared_removal_seq, nfsi->shared_removal_seq + 1);
	spin_unlock(&dir->i_lock);
}

static inline fmode_t flags_to_mode(int flags)
{
	fmode_t res = (__force fmode_t)flags & FMODE_EXEC;
	if ((flags & O_ACCMODE) != O_WRONLY)
		res |= FMODE_READ;
	if ((flags & O_ACCMODE) != O_RDONLY)
		res |= FMODE_WRITE;
	return res;
}

/*
 * Note: RFC 1813 doesn't limit the number of auth flavors that
 * a server can return, so make something up.
 */
#define NFS_MAX_SECFLAVORS	(12)

/*
 * Value used if the user did not specify a port value.
 */
#define NFS_UNSPEC_PORT		(-1)

#define NFS_UNSPEC_RETRANS	(UINT_MAX)
#define NFS_UNSPEC_TIMEO	(UINT_MAX)

#define NFS_MAX_CONNECTIONS 128

/*
 * Server addresses of one NFSv3 mount: addr= and up to NFS_MAX_TRUNK_ADDRS - 1
 * trunkaddr= options.  The unique-address accounting and the grow sampler are
 * sized by NFS_MAX_TRANSPORTS.
 */
#define NFS_MAX_TRUNK_ADDRS 8
static_assert(NFS_MAX_TRUNK_ADDRS <= NFS_MAX_TRANSPORTS);

/*
 * Number of transports to open to a pNFS data server.
 *
 * The dataserver_nconnect module parameter overrides the value inherited
 * from the MDS mount when it is set; otherwise the MDS value is inherited.
 * Both inputs are already bounded by NFS_MAX_CONNECTIONS - the mount option
 * by fs_context.c, the module parameter by its own setter - so there is
 * nothing left to clamp here.
 */
static inline unsigned int nfs_ds_nconnect(const struct nfs_client *mds_clp,
					   unsigned int ds_nconnect)
{
	if (ds_nconnect)
		return ds_nconnect;
	if (mds_clp->cl_nconnect > 1)
		return mds_clp->cl_nconnect;
	return 0;
}

struct nfs_client_initdata {
	unsigned long init_flags;
	const char *hostname;			/* Hostname of the server */
	const struct sockaddr_storage *addr;	/* Address of the server */
	const char *nodename;			/* Hostname of the client */
	const char *ip_addr;			/* IP address of the client */
	size_t addrlen;
	struct nfs_subversion *nfs_mod;
	int proto;
	u32 minorversion;
	unsigned int nconnect;
	unsigned int max_connect;
	const struct sockaddr_storage *trunk;	/* trunkaddr= set, NFSv3 only */
	unsigned int ntrunk;
	struct net *net;
	const struct rpc_timeout *timeparms;
	const struct cred *cred;
	struct xprtsec_parms xprtsec;
	unsigned long connect_timeout;
	unsigned long reconnect_timeout;
	rpc_authflavor_t authflavor;		/* Auth flavor to use for DS connection */
};

/*
 * In-kernel mount arguments
 */
struct nfs_fs_context {
	bool			internal;
	bool			skip_reconfig_option_check;
	bool			need_mount;
	bool			sloppy;
	unsigned int		flags;		/* NFS{,4}_MOUNT_* flags */
	unsigned int		rsize, wsize;
	unsigned int		timeo, retrans;
	unsigned int		acregmin, acregmax;
	unsigned int		acdirmin, acdirmax;
	unsigned int		namlen;
	unsigned int		options;
	unsigned int		bsize;
	struct nfs_auth_info	auth_info;
	rpc_authflavor_t	selected_flavor;
	struct xprtsec_parms	xprtsec;
	char			*client_address;
	unsigned int		version;
	unsigned int		minorversion;
	char			*fscache_uniq;
	unsigned short		protofamily;
	unsigned short		mountfamily;
	bool			has_sec_mnt_opts;
	int			lock_status;

	struct {
		union {
			struct sockaddr	address;
			struct sockaddr_storage	_address;
		};
		size_t			addrlen;
		char			*hostname;
		u32			version;
		int			port;
		unsigned short		protocol;
	} mount_server;

	struct {
		union {
			struct sockaddr	address;
			struct sockaddr_storage	_address;
		};
		size_t			addrlen;
		char			*hostname;
		char			*export_path;
		int			port;
		unsigned short		protocol;
		unsigned short		nconnect;
		unsigned short		max_connect;
		unsigned short		export_path_len;
		/* trunkaddr= in written order, after addr= (address 0) */
		struct sockaddr_storage	trunk[NFS_MAX_TRUNK_ADDRS - 1];
		unsigned char		ntrunk;
	} nfs_server;

	struct nfs_fh		*mntfh;
	struct nfs_server	*server;
	struct nfs_subversion	*nfs_mod;

	/* Information for a cloned mount. */
	struct nfs_clone_mount {
		struct super_block	*sb;
		struct dentry		*dentry;
		struct nfs_fattr	*fattr;
	} clone_data;
};

enum nfs_lock_status {
	NFS_LOCK_NOT_SET	= 0,
	NFS_LOCK_LOCK		= 1,
	NFS_LOCK_NOLOCK		= 2,
};

#define nfs_errorf(fc, fmt, ...) ((fc)->log.log ?		\
	errorf(fc, fmt, ## __VA_ARGS__) :			\
	({ dprintk(fmt "\n", ## __VA_ARGS__); }))

#define nfs_ferrorf(fc, fac, fmt, ...) ((fc)->log.log ?		\
	errorf(fc, fmt, ## __VA_ARGS__) :			\
	({ dfprintk(fac, fmt "\n", ## __VA_ARGS__); }))

#define nfs_invalf(fc, fmt, ...) ((fc)->log.log ?		\
	invalf(fc, fmt, ## __VA_ARGS__) :			\
	({ dprintk(fmt "\n", ## __VA_ARGS__);  -EINVAL; }))

#define nfs_finvalf(fc, fac, fmt, ...) ((fc)->log.log ?		\
	invalf(fc, fmt, ## __VA_ARGS__) :			\
	({ dfprintk(fac, fmt "\n", ## __VA_ARGS__);  -EINVAL; }))

#define nfs_warnf(fc, fmt, ...) ((fc)->log.log ?		\
	warnf(fc, fmt, ## __VA_ARGS__) :			\
	({ dprintk(fmt "\n", ## __VA_ARGS__); }))

#define nfs_fwarnf(fc, fac, fmt, ...) ((fc)->log.log ?		\
	warnf(fc, fmt, ## __VA_ARGS__) :			\
	({ dfprintk(fac, fmt "\n", ## __VA_ARGS__); }))

static inline struct nfs_fs_context *nfs_fc2context(const struct fs_context *fc)
{
	return fc->fs_private;
}

/* mount_clnt.c */
struct nfs_mount_request {
	struct sockaddr_storage	*sap;
	size_t			salen;
	char			*hostname;
	char			*dirpath;
	u32			version;
	unsigned short		protocol;
	struct nfs_fh		*fh;
	int			noresvport;
	unsigned int		*auth_flav_len;
	rpc_authflavor_t	*auth_flavs;
	struct net		*net;
};

extern int nfs_mount(struct nfs_mount_request *info, int timeo, int retrans);

/* client.c */
extern const struct rpc_program nfs_program;
extern void nfs_clients_init(struct net *net);
extern void nfs_clients_exit(struct net *net);
extern struct nfs_client *nfs_alloc_client(const struct nfs_client_initdata *);
extern unsigned int nfs_client_max_connect(const struct nfs_client *clp);
extern int nfs_client_trunk_room(struct nfs_client *clp,
				 const struct sockaddr *sap);
void nfs_client_start_grow(struct nfs_client *clp);
/*
 * The server address of transport @i of @clp: address i % k of the k-address
 * set, address 0 being cl_addr and address a > 0 cl_trunk[a - 1].
 */
static inline struct sockaddr *nfs_trunk_member(struct nfs_client *clp,
						unsigned int i)
{
	unsigned int a = i % (clp->cl_ntrunk + 1);

	return a ? (struct sockaddr *)&clp->cl_trunk[a - 1] :
		   (struct sockaddr *)&clp->cl_addr;
}
#if IS_ENABLED(CONFIG_KUNIT)
void nfs_server_discover_trunking(struct nfs_server *server, struct nfs_fh *mntfh);
bool nfs_trunk_same_set(const struct nfs_client *clp,
			const struct nfs_client_initdata *data);
bool nfs_client_addr_match(const struct nfs_client *clp,
			   const struct nfs_client_initdata *data);
int nfs_compare_remount_data(struct nfs_server *nfss, struct nfs_fs_context *ctx);
int nfs_validate_trunk_addrs(struct fs_context *fc, struct nfs_fs_context *ctx);
int nfs_request_mount(struct fs_context *fc, struct nfs_fh *root_fh,
		      rpc_authflavor_t *server_authlist,
		      unsigned int *server_authlist_len);
#endif
int nfs_create_rpc_client(struct nfs_client *, const struct nfs_client_initdata *, rpc_authflavor_t);
struct nfs_client *nfs_get_client(const struct nfs_client_initdata *);
int nfs_probe_server(struct nfs_server *, struct nfs_fh *);
void nfs_server_insert_lists(struct nfs_server *);
void nfs_server_remove_lists(struct nfs_server *);
void nfs_init_timeout_values(struct rpc_timeout *to, int proto, int timeo, int retrans);
int nfs_init_server_rpcclient(struct nfs_server *, const struct rpc_timeout *t,
		rpc_authflavor_t);
struct nfs_server *nfs_alloc_server(void);
void nfs_server_copy_userdata(struct nfs_server *, struct nfs_server *);

/*
 * Tell the VFS whether this server can make one directory entry of two names
 * that differ as byte strings.  NFS installs no ->d_hash or ->d_compare, so
 * the dcache compares names byte for byte, while a server that is
 * case-insensitive, or does not preserve case, makes "foo" and "FOO" one
 * entry.  On such a server SB_I_NAMES_COLLIDE keeps the parent of an O_CREAT
 * open locked exclusive; see atomic_open_create_shared() in fs/namei.c.
 *
 * server->caps is derived again on every probe of the server: at mount, at
 * remount, on migration, and when a later mount reuses this superblock
 * (nfs4_proc_get_root()).  So this is called wherever the case bits of
 * server->caps are written, once they have their final value, and when the
 * superblock is set up, because the first probe runs before it exists.  The
 * value is what the probed file handle reported, normally the mount root's;
 * the homogeneous attribute is not fetched, so a server whose answer differs
 * below the root is described by the root.  Migration runs the probe from
 * the state manager without ->s_umount, so the update is atomic, and it is
 * made only when the value changes.  Two probes of one server at once can
 * leave the bit as the earlier of them derived it; that needs the server's
 * answer to change between them, and server->caps has the same race.
 */
static inline void nfs_server_publish_name_caps(struct nfs_server *server)
{
	struct super_block *sb = server->super;
	unsigned long bits = 0;

	if (!sb)
		return;
	if (READ_ONCE(server->caps) & (NFS_CAP_CASE_INSENSITIVE |
				       NFS_CAP_CASE_NONPRESERVING))
		bits = SB_I_NAMES_COLLIDE;
	if ((READ_ONCE(sb->s_iflags) & SB_I_NAMES_COLLIDE) != bits)
		set_mask_bits(&sb->s_iflags, SB_I_NAMES_COLLIDE, bits);
}

extern void nfs_put_client(struct nfs_client *);
extern void nfs_free_client(struct nfs_client *);
void nfs_cb_idr_remove(struct nfs_client *clp);
extern struct nfs_client *nfs4_find_client_ident(struct net *, int);
extern struct nfs_client *
nfs4_find_client_sessionid(struct net *, const struct sockaddr *,
				struct nfs4_sessionid *, u32);
extern struct nfs_server *nfs_create_server(struct fs_context *);
extern void nfs_server_set_init_caps(struct nfs_server *);
extern struct nfs_server *nfs4_create_server(struct fs_context *);
extern struct nfs_server *nfs4_create_referral_server(struct fs_context *);
extern int nfs4_update_server(struct nfs_server *server, const char *hostname,
					struct sockaddr_storage *sap, size_t salen,
					struct net *net);
extern void nfs_free_server(struct nfs_server *server);
extern struct nfs_server *nfs_clone_server(struct nfs_server *,
					   struct nfs_fh *,
					   struct nfs_fattr *,
					   rpc_authflavor_t);
extern bool nfs_client_init_is_complete(const struct nfs_client *clp);
extern int nfs_client_init_status(const struct nfs_client *clp);
extern int nfs_wait_client_init_complete(const struct nfs_client *clp);
extern void nfs_mark_client_ready(struct nfs_client *clp, int state);
extern struct nfs_client *nfs4_set_ds_client(struct nfs_server *mds_srv,
					     const struct sockaddr_storage *ds_addr,
					     int ds_addrlen, int ds_proto,
					     unsigned int ds_timeo,
					     unsigned int ds_retrans,
					     unsigned int ds_nconnect,
					     u32 minor_version,
					     bool tightly_coupled);
extern struct rpc_clnt *nfs4_find_or_create_ds_client(struct nfs_client *,
						struct inode *);
extern void nfs4_session_limit_rwsize(struct nfs_server *server);
extern void nfs4_session_limit_xasize(struct nfs_server *server);
extern struct nfs_client *nfs3_set_ds_client(struct nfs_server *mds_srv,
			const struct sockaddr_storage *ds_addr, int ds_addrlen,
			int ds_proto, unsigned int ds_timeo,
			unsigned int ds_retrans, unsigned int ds_nconnect);
#ifdef CONFIG_PROC_FS
extern int __init nfs_fs_proc_init(void);
extern void nfs_fs_proc_exit(void);
extern int nfs_fs_proc_net_init(struct net *net);
extern void nfs_fs_proc_net_exit(struct net *net);
#else
static inline int nfs_fs_proc_net_init(struct net *net)
{
	return 0;
}
static inline void nfs_fs_proc_net_exit(struct net *net)
{
}
static inline int nfs_fs_proc_init(void)
{
	return 0;
}
static inline void nfs_fs_proc_exit(void)
{
}
#endif

/* callback_xdr.c */
extern const struct svc_version nfs4_callback_version1;
extern const struct svc_version nfs4_callback_version4;

/* fs_context.c */
extern struct file_system_type nfs_fs_type;

/* pagelist.c */
extern int __init nfs_init_nfspagecache(void);
extern void nfs_destroy_nfspagecache(void);
extern int __init nfs_init_readpagecache(void);
extern void nfs_destroy_readpagecache(void);
extern int __init nfs_init_writepagecache(void);
extern void nfs_destroy_writepagecache(void);

extern int __init nfs_init_directcache(void);
extern void nfs_destroy_directcache(void);
extern void nfs_pgheader_init(struct nfs_pageio_descriptor *desc,
			      struct nfs_pgio_header *hdr,
			      void (*release)(struct nfs_pgio_header *hdr));
void nfs_set_pgio_error(struct nfs_pgio_header *hdr, int error, loff_t pos);
int nfs_iocounter_wait(struct nfs_lock_context *l_ctx);

extern const struct nfs_pageio_ops nfs_pgio_rw_ops;
struct nfs_pgio_header *nfs_pgio_header_alloc(struct nfs_pageio_descriptor *);
void nfs_pgio_header_free(struct nfs_pgio_header *);
int nfs_generic_pgio(struct nfs_pageio_descriptor *, struct nfs_pgio_header *);
int nfs_initiate_pgio(struct rpc_clnt *clnt, struct nfs_pgio_header *hdr,
		      const struct cred *cred, const struct nfs_rpc_ops *rpc_ops,
		      const struct rpc_call_ops *call_ops, int how, int flags,
		      struct nfsd_file *localio);
void nfs_free_request(struct nfs_page *req);
struct nfs_pgio_mirror *
nfs_pgio_current_mirror(struct nfs_pageio_descriptor *desc);

static inline bool nfs_match_open_context(const struct nfs_open_context *ctx1,
		const struct nfs_open_context *ctx2)
{
	return cred_fscmp(ctx1->cred, ctx2->cred) == 0 && ctx1->state == ctx2->state;
}

/* nfs2xdr.c */
extern const struct rpc_procinfo nfs_procedures[];
extern int nfs2_decode_dirent(struct xdr_stream *,
				struct nfs_entry *, bool);

/* nfs3xdr.c */
extern const struct rpc_procinfo nfs3_procedures[];
extern int nfs3_decode_dirent(struct xdr_stream *,
				struct nfs_entry *, bool);

/* nfs4xdr.c */
#if IS_ENABLED(CONFIG_NFS_V4)
extern int nfs4_decode_dirent(struct xdr_stream *,
				struct nfs_entry *, bool);
extern const u32 nfs41_maxread_overhead;
extern const u32 nfs41_maxwrite_overhead;
extern const u32 nfs41_maxgetdevinfo_overhead;

/* nfs4proc.c */
extern const struct rpc_procinfo nfs4_procedures[];
#endif /* CONFIG_NFS_V4 */

#ifdef CONFIG_NFS_V4_SECURITY_LABEL
extern struct nfs4_label *nfs4_label_alloc(struct nfs_server *server, gfp_t flags);
static inline struct nfs4_label *
nfs4_label_copy(struct nfs4_label *dst, struct nfs4_label *src)
{
	if (!dst || !src)
		return NULL;

	if (src->len > NFS4_MAXLABELLEN)
		return NULL;

	dst->lfs = src->lfs;
	dst->pi = src->pi;
	dst->len = src->len;
	memcpy(dst->label, src->label, src->len);

	return dst;
}

static inline void nfs_zap_label_cache_locked(struct nfs_inode *nfsi)
{
	if (nfs_server_capable(&nfsi->vfs_inode, NFS_CAP_SECURITY_LABEL))
		nfsi->cache_validity |= NFS_INO_INVALID_LABEL;
}
#else
static inline struct nfs4_label *nfs4_label_alloc(struct nfs_server *server, gfp_t flags) { return NULL; }
static inline void nfs_zap_label_cache_locked(struct nfs_inode *nfsi)
{
}
static inline struct nfs4_label *
nfs4_label_copy(struct nfs4_label *dst, struct nfs4_label *src)
{
	return NULL;
}
#endif /* CONFIG_NFS_V4_SECURITY_LABEL */

/* proc.c */
void nfs_close_context(struct nfs_open_context *ctx, int is_sync);
extern struct nfs_client *nfs_init_client(struct nfs_client *clp,
			   const struct nfs_client_initdata *);

/* dir.c */
extern void nfs_readdir_record_entry_cache_hit(struct inode *dir);
extern void nfs_readdir_record_entry_cache_miss(struct inode *dir);
extern unsigned long nfs_access_cache_count(struct shrinker *shrink,
					    struct shrink_control *sc);
extern unsigned long nfs_access_cache_scan(struct shrinker *shrink,
					   struct shrink_control *sc);
extern void nfs_drop_nlink(struct inode *inode, unsigned long gencount);
struct dentry *nfs_lookup(struct inode *, struct dentry *, unsigned int);
void nfs_d_prune_case_insensitive_aliases(struct inode *inode);
int nfs_create(const struct mnt_idmap *, struct inode *, struct dentry *,
	       umode_t);
struct dentry *nfs_mkdir(const struct mnt_idmap *, struct inode *, struct dentry *,
			 umode_t);
int nfs_rmdir(struct inode *, struct dentry *);
int nfs_unlink(struct inode *, struct dentry *);
int nfs_unlink_shared(struct inode *dir, struct dentry *dentry);
void nfs_unlink_shared_done(struct inode *dir, struct dentry *dentry);
int nfs_symlink(const struct mnt_idmap *, struct inode *, struct dentry *,
		const char *);
int nfs_link(struct dentry *, struct inode *, struct dentry *);
int nfs_mknod(const struct mnt_idmap *, struct inode *, struct dentry *, umode_t,
	      dev_t);
int nfs_rename(const struct mnt_idmap *, struct inode *, struct dentry *,
	       struct inode *, struct dentry *, unsigned int);

#ifdef CONFIG_NFS_V4_2
static inline __u32 nfs_access_xattr_mask(const struct nfs_server *server)
{
	if (!(server->caps & NFS_CAP_XATTR))
		return 0;
	return NFS4_ACCESS_XAREAD | NFS4_ACCESS_XAWRITE | NFS4_ACCESS_XALIST;
}
#else
static inline __u32 nfs_access_xattr_mask(const struct nfs_server *server)
{
	return 0;
}
#endif

/* file.c */
int nfs_file_fsync(struct file *file, loff_t start, loff_t end, int datasync);
int nfs_file_fsync_direct(struct file *file, loff_t start, loff_t end);
loff_t nfs_file_llseek(struct file *, loff_t, int);
ssize_t nfs_file_read(struct kiocb *, struct iov_iter *);
ssize_t nfs_file_splice_read(struct file *in, loff_t *ppos, struct pipe_inode_info *pipe,
			     size_t len, unsigned int flags);
int nfs_file_mmap_prepare(struct vm_area_desc *);
ssize_t nfs_file_write(struct kiocb *, struct iov_iter *);
void nfs_file_open_nowait(struct file *filp);
int nfs_file_release(struct inode *, struct file *);
int nfs_lock(struct file *, int, struct file_lock *);
int nfs_flock(struct file *, int, struct file_lock *);
int nfs_check_flags(int);
void nfs_truncate_last_folio(struct address_space *mapping, loff_t from,
			     loff_t to);

/* inode.c */
extern struct workqueue_struct *nfsiod_workqueue;
extern struct workqueue_struct *nfsiod_nowait_workqueue;
extern struct workqueue_struct *nfslocaliod_workqueue;
extern struct inode *nfs_alloc_inode(struct super_block *sb);
extern void nfs_free_inode(struct inode *);
extern int nfs_write_inode(struct inode *, struct writeback_control *);
extern int nfs_drop_inode(struct inode *);
extern void nfs_clear_inode(struct inode *);
extern void nfs_evict_inode(struct inode *);
extern void nfs_zap_acl_cache(struct inode *inode);
extern void nfs_set_cache_invalid(struct inode *inode, unsigned long flags);
extern bool nfs_check_cache_invalid(struct inode *, unsigned long);
extern int nfs_wait_bit_killable(struct wait_bit_key *key, int mode);

struct file_kattr;
int nfs_fileattr_get(struct dentry *dentry, struct file_kattr *fa);

/* pagelist.c: requests of a direct write, see nfs_page_frag_joinable() */
static inline bool nfs_page_is_contiguous(const struct nfs_page *prev,
					  const struct nfs_page *req)
{
	size_t prev_end = prev->wb_pgbase + prev->wb_bytes;

	if (req_offset(req) != req_offset(prev) + prev->wb_bytes)
		return false;
	if (req->wb_pgbase == 0)
		return prev_end == nfs_page_max_length(prev);
	if (req->wb_pgbase == prev_end) {
		struct folio *folio = nfs_page_to_folio(req);

		if (folio)
			return folio == nfs_page_to_folio(prev);
		return req->wb_page == prev->wb_page;
	}
	return false;
}

/* Page-based requests adjacent in the file, wherever their memory lies. */
static inline bool nfs_page_frag_adjacent(const struct nfs_page *prev,
					  const struct nfs_page *req)
{
	return !nfs_page_to_folio(prev) && !nfs_page_to_folio(req) &&
	       req_offset(req) == req_offset(prev) + prev->wb_bytes;
}

/*
 * A fragmented header's page array, and the bvec LOCALIO builds for it, have
 * one entry per request.  Bound them as nfs_generic_pg_test() bounds an
 * ordinary header's page array: to a page of pointers.
 */
#define NFS_PGIO_FRAG_MAX_REQS	(PAGE_SIZE / sizeof(struct page *))

/**
 * nfs_pgio_frag_may_add - may one more request join a header?
 * @fragmented: the header is, or would become, fragmented
 * @nreqs: requests already in the header
 */
static inline bool nfs_pgio_frag_may_add(bool fragmented, unsigned int nreqs)
{
	return !fragmented || nreqs < NFS_PGIO_FRAG_MAX_REQS;
}

/**
 * nfs_pgio_frag_admit - may @req join the header ending in @prev?
 * @prev: the header's last request
 * @req: the request to add
 * @may_join: the descriptor lets file-adjacent fragments join
 * @fragmented: the header is fragmented already
 * @nreqs: requests in the header
 * @fragment: set if @req would join as a fragment
 *
 * Decides for the whole of @req ahead of pg_test, so that a partial pg_test
 * result never makes a subrequest that the request cap then refuses.
 */
static inline bool nfs_pgio_frag_admit(const struct nfs_page *prev,
				       const struct nfs_page *req,
				       bool may_join, bool fragmented,
				       unsigned int nreqs, bool *fragment)
{
	if (!nfs_page_is_contiguous(prev, req)) {
		if (!may_join || !nfs_page_frag_adjacent(prev, req))
			return false;
		*fragment = true;
	}
	return nfs_pgio_frag_may_add(*fragment || fragmented, nreqs);
}

/**
 * nfs_pgio_cut_run - split off a list's leading page-contiguous run
 * @list: requests in file order; keeps its leading run
 * @rest: empty; receives the requests after the run, in order
 *
 * Return: the bytes of the run left on @list.
 */
static inline size_t nfs_pgio_cut_run(struct list_head *list,
				      struct list_head *rest)
{
	struct nfs_page *req, *prev = NULL;
	size_t bytes = 0;

	list_for_each_entry(req, list, wb_list) {
		if (prev && !nfs_page_is_contiguous(prev, req)) {
			LIST_HEAD(run);

			list_cut_position(&run, list, &prev->wb_list);
			list_splice_init(list, rest);
			list_splice(&run, list);
			break;
		}
		bytes += req->wb_bytes;
		prev = req;
	}
	return bytes;
}

#if IS_ENABLED(CONFIG_NFS_LOCALIO)
/* localio.c */
struct nfs_local_dio {
	u32 mem_align;
	u32 offset_align;
	loff_t middle_offset;
	loff_t end_offset;
	ssize_t	start_len;	/* Length for misaligned first extent */
	ssize_t	middle_len;	/* Length for DIO-aligned middle extent */
	ssize_t	end_len;	/* Length for misaligned last extent */
};

extern void nfs_local_probe_async(struct nfs_client *);
extern void nfs_local_probe_async_work(struct work_struct *);
void nfs_local_open_prepare(struct file *file);
extern struct nfsd_file *nfs_local_open_fh(struct nfs_client *,
					   const struct nfs_client *,
					   const struct cred *,
					   struct nfs_fh *,
					   struct nfs_file_localio *,
					   const fmode_t);
extern int nfs_local_doio(struct nfs_client *,
			  struct nfsd_file *,
			  struct nfs_pgio_header *,
			  const struct rpc_call_ops *);
extern int nfs_local_commit(struct nfsd_file *,
			    struct nfs_commit_data *,
			    const struct rpc_call_ops *);
extern bool nfs_server_is_local(const struct nfs_client *clp);
int nfs_local_direct_write_flush(struct kiocb *iocb);
bool nfs_local_dsync_enabled(void);
void __init nfs_local_copies_init(void);
void nfs_local_copies_exit(void);

/*
 * Why a segment of a LOCALIO O_DIRECT I/O copied data, as reported by
 * /sys/kernel/debug/nfs_localio_copies.
 */
enum nfs_local_copy_cause {
	NFS_LOCAL_COPY_NONE,		/* a direct segment: nothing copied */
	NFS_LOCAL_COPY_MERGE_TAIL,	/* buffered prefix/suffix of a direct split */
	NFS_LOCAL_COPY_SMALL,		/* NFS_DIO_TOO_SMALL */
	NFS_LOCAL_COPY_PRP_GAP,		/* NFS_DIO_GAP_MISALIGNED */
	NFS_LOCAL_COPY_MEM_MISALIGNED,	/* NFS_DIO_MEM_MISALIGNED */
	NFS_LOCAL_COPY_NO_MIDDLE,	/* NFS_DIO_NO_MIDDLE */
	NFS_LOCAL_COPY_NO_ALIGNMENT,	/* NFS_DIO_NO_ALIGNMENT */
	NFS_LOCAL_COPY_STABLE_WRITES,	/* direct, but the backing fs bounces it */
	NFS_LOCAL_COPY_NR,
};

/**
 * nfs_local_seg_copy_cause - why a segment of a split I/O copies its bytes
 * @split: how nfs_dio_split() split the I/O
 * @seg: one of @split's segments
 * @stable_writes: the backing mapping has mapping_stable_writes(), so the
 *	file system bounces direct I/O through a copy
 *
 * A direct segment copies only if @stable_writes.  That matches XFS, the
 * product's backing file system; btrfs bounces checksummed direct writes
 * regardless of the mapping (reported as direct), and ext4 does not bounce
 * on a stable-writes device (reported as copied).  A buffered segment of a
 * direct split is its prefix or suffix; any other split is one buffered
 * segment, copied for the reason the split gives.
 *
 * Return: the cause of the segment's copy, or %NFS_LOCAL_COPY_NONE if it
 * copies nothing.
 */
static inline enum nfs_local_copy_cause
nfs_local_seg_copy_cause(const struct nfs_dio_split *split,
			 const struct nfs_dio_seg *seg, bool stable_writes)
{
	if (seg->flags & IOCB_DIRECT)
		return stable_writes ? NFS_LOCAL_COPY_STABLE_WRITES :
				       NFS_LOCAL_COPY_NONE;
	switch (split->disposition) {
	case NFS_DIO_DIRECT:
		return NFS_LOCAL_COPY_MERGE_TAIL;
	case NFS_DIO_TOO_SMALL:
		return NFS_LOCAL_COPY_SMALL;
	case NFS_DIO_GAP_MISALIGNED:
		return NFS_LOCAL_COPY_PRP_GAP;
	case NFS_DIO_MEM_MISALIGNED:
		return NFS_LOCAL_COPY_MEM_MISALIGNED;
	case NFS_DIO_NO_MIDDLE:
		return NFS_LOCAL_COPY_NO_MIDDLE;
	case NFS_DIO_NO_ALIGNMENT:
		return NFS_LOCAL_COPY_NO_ALIGNMENT;
	}
	WARN_ON_ONCE(1);
	return NFS_LOCAL_COPY_NO_ALIGNMENT;
}

/**
 * nfs_local_bvec_from_reqs - describe a fragmented header's payload as a bvec
 * @bvec: filled in, one entry per discontiguous memory fragment
 * @maxvecs: entries in @bvec
 * @reqs: the header's requests, in file order, each within one page
 * @skip: bytes of the payload already transferred, for a restarted I/O
 * @count: in, the bytes to describe; out, the bytes described
 *
 * The requests of an NFS_IOHDR_FRAGMENTED header do not tile their pages
 * contiguously: a fragment may end mid-page, or its successor start at a
 * non-zero offset, as kernel bvecs from loaned receive pages do.  Its page
 * array and base offset cannot describe that, so each request's own page,
 * offset and length become a bvec, merged into the previous one where the
 * two are adjacent in the same page.  nfs_dio_split() then sees the real
 * fragments and judges each, and each joint, by the backing file's policy.
 *
 * Return: the number of entries used.
 */
static inline unsigned int
nfs_local_bvec_from_reqs(struct bio_vec *bvec, unsigned int maxvecs,
			 const struct list_head *reqs, size_t skip,
			 size_t *count)
{
	const struct nfs_page *req;
	size_t left = *count;
	unsigned int v = 0;

	list_for_each_entry(req, reqs, wb_list) {
		unsigned int off = req->wb_pgbase;
		size_t len = req->wb_bytes;

		if (!left)
			break;
		if (skip >= len) {
			skip -= len;
			continue;
		}
		off += skip;
		len = min(len - skip, left);
		skip = 0;
		if (v && bvec[v - 1].bv_page == req->wb_page &&
		    bvec[v - 1].bv_offset + bvec[v - 1].bv_len == off) {
			bvec[v - 1].bv_len += len;
		} else {
			if (WARN_ON_ONCE(v == maxvecs))
				break;
			bvec_set_page(&bvec[v++], req->wb_page, len, off);
		}
		left -= len;
	}
	*count -= left;
	return v;
}

/*
 * The bytes of a fragmented header already transferred: a restarted write
 * advances args.offset past its first request.
 */
static inline size_t nfs_local_frag_skip(const struct nfs_pgio_header *hdr)
{
	return hdr->args.offset - req_offset(hdr->req);
}

#else /* CONFIG_NFS_LOCALIO */
static inline void nfs_local_copies_init(void) {}
static inline void nfs_local_copies_exit(void) {}
static inline void nfs_local_probe(struct nfs_client *clp) {}
static inline void nfs_local_probe_async(struct nfs_client *clp) {}
static inline void nfs_local_open_prepare(struct file *file) {}
static inline struct nfsd_file *
nfs_local_open_fh(struct nfs_client *clp, const struct nfs_client *state_clp,
		  const struct cred *cred, struct nfs_fh *fh,
		  struct nfs_file_localio *nfl, const fmode_t mode)
{
	return NULL;
}
static inline int nfs_local_doio(struct nfs_client *clp,
				 struct nfsd_file *localio,
				 struct nfs_pgio_header *hdr,
				 const struct rpc_call_ops *call_ops)
{
	return -EINVAL;
}
static inline int nfs_local_commit(struct nfsd_file *localio,
				struct nfs_commit_data *data,
				const struct rpc_call_ops *call_ops)
{
	return -EINVAL;
}
static inline bool nfs_server_is_local(const struct nfs_client *clp)
{
	return false;
}

static inline int nfs_local_direct_write_flush(struct kiocb *iocb)
{
	return FLUSH_COND_STABLE;
}

static inline bool nfs_local_dsync_enabled(void)
{
	return false;
}
#endif /* CONFIG_NFS_LOCALIO */

/* Whether a direct write to @server may go to LOCALIO. */
static inline bool nfs_direct_write_may_go_local(struct nfs_open_context *ctx,
						 struct nfs_server *server)
{
	return nfs_server_is_local(server->nfs_client) ||
	       (IS_ENABLED(CONFIG_NFS_LOCALIO) &&
		rcu_access_pointer(ctx->nfl.nfs_uuid));
}

/*
 * nfs.nowait_writable: N never sets FMODE_NOWAIT on a writable open that can
 * take NOWAIT direct writes (nfs_nowait_write_capable()), Y always does, auto
 * does and also sends a NOWAIT direct write that LOCALIO may serve to io-wq
 * (-EAGAIN), so only RPC-path writes stay inline.
 */
enum { NFS_NOWAIT_WRITABLE_N, NFS_NOWAIT_WRITABLE_Y, NFS_NOWAIT_WRITABLE_AUTO };

/*
 * NOWAIT direct writes: NFSv3, and NFSv4 without a layout driver (a layout
 * driver's pg_init, pnfs_update_layout(), may sleep in the submitter).
 * NFSv4 issues the WRITE as a NOWAIT read does
 * (rpc_inline_ok(RPC_INLINE_NOWAIT)).  The pnfs_curr_ld test is advisory:
 * nfs_file_direct_write() passes the nowait flag as force_mds, so a layout
 * driver set after the test is not used for this write.
 */
static inline bool nfs_nowait_write_capable(const struct nfs_server *server,
					    u32 version)
{
	if (version == 3)
		return true;
#if IS_ENABLED(CONFIG_NFS_V4)
	return version == 4 && !server->pnfs_curr_ld;
#else
	return false;
#endif
}

static inline bool nfs_nowait_open_sets_fmode(int mode, bool write_capable,
					      bool writable)
{
	return !writable || (write_capable && mode != NFS_NOWAIT_WRITABLE_N);
}

/* Refuse a NOWAIT direct write: opened under auto and LOCALIO may serve it. */
static inline bool nfs_nowait_write_refuse_local(struct nfs_open_context *ctx,
						 struct nfs_server *server)
{
	return test_bit(NFS_CONTEXT_NOWAIT_AUTO, &ctx->flags) &&
	       nfs_direct_write_may_go_local(ctx, server);
}

/* The old bool spellings keep their meaning; no value is Y, as for a bool. */
static inline int nfs_nowait_writable_parse(const char *val, int *mode)
{
	bool b;
	int ret;

	if (val && sysfs_streq(val, "auto")) {
		*mode = NFS_NOWAIT_WRITABLE_AUTO;
		return 0;
	}
	if (!val) {
		*mode = NFS_NOWAIT_WRITABLE_Y;
		return 0;
	}
	ret = kstrtobool(val, &b);
	if (!ret)
		*mode = b ? NFS_NOWAIT_WRITABLE_Y : NFS_NOWAIT_WRITABLE_N;
	return ret;
}

static inline const char *nfs_nowait_writable_name(int mode)
{
	return mode == NFS_NOWAIT_WRITABLE_AUTO ? "auto" :
	       mode == NFS_NOWAIT_WRITABLE_Y ? "Y" : "N";
}

/* super.c */
extern const struct super_operations nfs_sops;
bool nfs_auth_info_match(const struct nfs_auth_info *, rpc_authflavor_t);
int nfs_try_get_tree(struct fs_context *);
int nfs_get_tree_common(struct fs_context *);
void nfs_kill_super(struct super_block *);

extern int __init register_nfs_fs(void);
extern void __exit unregister_nfs_fs(void);
extern bool nfs_sb_active(struct super_block *sb);
extern void nfs_sb_deactive(struct super_block *sb);
void put_nfs_open_context_async(struct nfs_open_context *ctx);
void nfs_put_lock_context_async(struct nfs_lock_context *l_ctx);
extern void nfs_sb_deactive_workfn(struct work_struct *work);
extern int nfs_client_for_each_server(struct nfs_client *clp,
				      int (*fn)(struct nfs_server *, void *),
				      void *data);
#ifdef CONFIG_NFS_FSCACHE
extern const struct netfs_request_ops nfs_netfs_ops;
#endif

/* io.c */
extern __must_check int nfs_start_io_read(struct inode *inode);
extern void nfs_end_io_read(struct inode *inode);
extern  __must_check int nfs_start_io_write(struct inode *inode);
extern void nfs_end_io_write(struct inode *inode);
/* nfs_start_io_direct*(): lockless, caller owns an i_dio_count reference */
#define NFS_IO_DIRECT_LOCKLESS	1
extern __must_check int nfs_start_io_direct(struct inode *inode);
extern __must_check int nfs_start_io_direct_nowait(struct inode *inode);
extern void nfs_end_io_direct(struct inode *inode);

static inline bool nfs_file_io_is_buffered(struct nfs_inode *nfsi)
{
	return test_bit(NFS_INO_ODIRECT, &nfsi->flags) == 0;
}

/*
 * Module-private nfs_inode->flags bit (not in <linux/nfs_fs.h>, so no
 * exported layout changes): set, and never cleared for the life of the
 * in-core inode, once a layout driver has seen the server forbid I/O
 * through the MDS for this file (flexfiles sets it from
 * FF_FLAGS_NO_IO_THRU_MDS in ff_layout_alloc_lseg()).  The RFC 5661
 * mdsthreshold hint must not be acted on for such a file, since the only
 * thing pnfs_within_mdsthreshold() can ask for is the one thing the
 * layout forbids.  Servers are assumed to be consistent in their
 * no-fallback policy per file, the same assumption
 * ff_layout_hdr_no_fallback_to_mds() already makes; if one were not, the
 * only effect is that its mdsthreshold hint - a SHOULD - stops being
 * honored for an inode that is already in core.
 */
#define NFS_INO_NO_IO_THRU_MDS	(30)

static inline void nfs_set_no_io_thru_mds(struct inode *inode)
{
	struct nfs_inode *nfsi = NFS_I(inode);

	if (!test_bit(NFS_INO_NO_IO_THRU_MDS, &nfsi->flags))
		set_bit(NFS_INO_NO_IO_THRU_MDS, &nfsi->flags);
}

static inline bool nfs_no_io_thru_mds(struct inode *inode)
{
	return test_bit(NFS_INO_NO_IO_THRU_MDS, &NFS_I(inode)->flags);
}

/*
 * Module-private nfs_inode->flags bit, as above: set, and never cleared
 * for the life of the in-core inode, once any NFSv4 OPEN of this inode
 * has installed an mdsthreshold hint carrying an I/O-size threshold
 * (THRESHOLD_RD_IO or THRESHOLD_WR_IO) in an open context.  The
 * cumulative nfsi->read_io and nfsi->write_io counters have no consumer
 * other than pnfs_within_mdsthreshold(), which only reads them for such a
 * hint, so until this bit is set the per-I/O stores to them are skipped.
 * That avoids dirtying a shared nfs_inode cacheline on every I/O for files
 * that can never be subject to an I/O-size threshold (all NFSv3/v4.0 files
 * and every pNFS file whose server returns no RD_IO/WR_IO threshold).
 */
#define NFS_INO_MDSTHRESHOLD_IO	(31)

/*
 * One load of nfsi->flags for both bits: account only while an I/O-size
 * threshold is in use and the server has not forbidden I/O through the
 * MDS, since pnfs_within_mdsthreshold() bails out before reading the
 * counters for such a file.
 */
static inline bool nfs_mdsthreshold_io_accounting(struct inode *inode)
{
	unsigned long flags = READ_ONCE(NFS_I(inode)->flags);

	return unlikely((flags & (BIT(NFS_INO_MDSTHRESHOLD_IO) |
				  BIT(NFS_INO_NO_IO_THRU_MDS))) ==
			BIT(NFS_INO_MDSTHRESHOLD_IO));
}

static inline void nfs_account_read_io(struct inode *inode, u64 count)
{
	if (nfs_mdsthreshold_io_accounting(inode))
		NFS_I(inode)->read_io += count;
}

static inline void nfs_account_write_io(struct inode *inode, u64 count)
{
	if (nfs_mdsthreshold_io_accounting(inode))
		NFS_I(inode)->write_io += count;
}

/*
 * Must be called with exclusively locked inode->i_rwsem.
 *
 * Besides switching the inode out of O_DIRECT mode, this is what excludes
 * lockless O_DIRECT (nfs_start_io_direct_lockless()) for the rest of the
 * exclusive section: after it returns, no O_DIRECT request admitted
 * without i_rwsem is in flight and no new one can be admitted until the
 * flag is set again under the exclusive lock.  Any exclusive i_rwsem
 * holder that needs O_DIRECT quiesced must call this, not just
 * inode_dio_wait().  The barrier pairs with smp_mb__after_atomic() in
 * nfs_start_io_direct_lockless().
 */
static inline void nfs_file_block_o_direct(struct nfs_inode *nfsi)
{
	if (test_bit(NFS_INO_ODIRECT, &nfsi->flags)) {
		clear_bit(NFS_INO_ODIRECT, &nfsi->flags);
		smp_mb__after_atomic();
		inode_dio_wait(&nfsi->vfs_inode);
	}
}


/* namespace.c */
#define NFS_PATH_CANONICAL 1
extern char *nfs_path(char **p, struct dentry *dentry,
		      char *buffer, ssize_t buflen, unsigned flags);
extern struct vfsmount *nfs_d_automount(struct path *path);
int nfs_submount(struct fs_context *, struct nfs_server *);
int nfs_do_submount(struct fs_context *);

/* getroot.c */
extern int nfs_get_root(struct super_block *s, struct fs_context *fc);
#if IS_ENABLED(CONFIG_NFS_V4)
extern int nfs4_get_rootfh(struct nfs_server *server, struct nfs_fh *mntfh, bool);
#endif

struct nfs_pgio_completion_ops;
/* read.c */
extern const struct nfs_pgio_completion_ops nfs_async_read_completion_ops;
extern void nfs_pageio_init_read(struct nfs_pageio_descriptor *pgio,
			struct inode *inode, bool force_mds,
			const struct nfs_pgio_completion_ops *compl_ops);
extern bool nfs_read_alloc_scratch(struct nfs_pgio_header *hdr, size_t size);
extern int nfs_read_add_folio(struct nfs_pageio_descriptor *pgio,
			       struct nfs_open_context *ctx,
			       struct folio *folio);
extern void nfs_pageio_complete_read(struct nfs_pageio_descriptor *pgio);
extern void nfs_pageio_reset_read_mds(struct nfs_pageio_descriptor *pgio);

/* super.c */
void nfs_umount_begin(struct super_block *);
int  nfs_statfs(struct dentry *, struct kstatfs *);
int  nfs_show_options(struct seq_file *, struct dentry *);
int  nfs_show_devname(struct seq_file *, struct dentry *);
int  nfs_show_path(struct seq_file *, struct dentry *);
int  nfs_show_stats(struct seq_file *, struct dentry *);
int  nfs_reconfigure(struct fs_context *);

/* write.c */
/*
 * nfs_open_context::flags, private to fs/nfs (the public bits 2-6 are in
 * linux/nfs_fs.h): a whole-file COMMIT to the MDS for this context's
 * requests has been sent since nfs_file_fsync() last cleared the bit.
 */
#define NFS_CONTEXT_COMMIT_SENT		(31)

/* A COMMIT is about to be sent: count it, unless it is a direct-I/O one. */
static inline void nfs_commit_note_sent(struct nfs_commit_data *data)
{
	/*
	 * A direct-I/O COMMIT reports its errors to the dreq, not to the
	 * mapping fsync checks: not counted.
	 */
	if (data->dreq)
		return;
	/*
	 * rpcs_out was raised (nfs_commit_begin(), atomic_inc, unordered)
	 * before this call.  Make it visible before the bit, so a waiter that
	 * reads the bit set and then rpcs_out (acquire, below) cannot see 0.
	 */
	smp_mb__before_atomic();
	set_bit(NFS_CONTEXT_COMMIT_SENT, &data->context->flags);
}

/* Start of an fsync pass, after the direct writes are drained. */
static inline void nfs_fsync_pass_begin(struct nfs_open_context *ctx)
{
	clear_bit(NFS_CONTEXT_COMMIT_SENT, &ctx->flags);
}

/* Does fsync owe a metadata COMMIT for earlier DATA_SYNC writes at all? */
static inline bool nfs_fsync_dsync_applies(int datasync, bool dsync_policy)
{
	return !datasync && dsync_policy;
}

/*
 * Was a whole-file COMMIT sent since the pass began?  Then fsync waits for it
 * (nfs_commit_inode(FLUSH_SYNC) waits for rpcs_out == 0) instead of sending a
 * second.  Acquire: the wait's read of rpcs_out is ordered after this read.
 */
static inline bool nfs_fsync_commit_counted(const struct nfs_open_context *ctx)
{
	return test_bit_acquire(NFS_CONTEXT_COMMIT_SENT, &ctx->flags);
}

/*
 * Is a WRITE reply below FILE_SYNC (DATA_SYNC or UNSTABLE) outstanding on the
 * inode, not covered by a successful whole-file COMMIT?  Two counters in the
 * nfs_inode: ->unstable_replies counts those replies, ->unstable_committed is
 * the highest ->unstable_replies value read before sending a whole-file COMMIT
 * that then succeeded with no verifier mismatch.  Only such a COMMIT advances
 * it, and only to the count it read, so a COMMIT sent before a reply, a failed
 * COMMIT or a mismatched one never covers that reply.
 *
 * Ordering needs no barrier of its own; three call-site rules carry it:
 *  - a reply is counted in ->rpc_call_done, before the ->rpc_release that
 *    completes the write to its caller (inode_dio_end(), the completion
 *    wake-up, folio writeback end: each an ordered atomic or a lock that the
 *    caller's wait pairs with), so an fsync that saw the write complete
 *    reads a count that includes it;
 *  - the count is read before the COMMIT is sent, in the sending thread, so
 *    every reply it includes was answered before the server saw the COMMIT;
 *  - the covered value advances before nfs_commit_end() drops rpcs_out with
 *    a fully ordered atomic_dec_and_test(), so an fsync woken from
 *    wait_on_commit() by that COMMIT reads the advance.
 * Any other stale read can only find the counters unequal and send a
 * redundant COMMIT, never skip one that is owed.
 *
 * Coverage is per client inode: a page-less COMMIT goes to the MDS, so under
 * pNFS it also marks DS replies covered that it never reached, as the single
 * page-less MDS COMMIT before this change did; DS stability stays with the
 * layout driver's own COMMITs.
 *
 * nfs_commit_data::flags, private to fs/nfs (the NFS_IOHDR_* bits are in
 * linux/nfs_xdr.h): ->unstable_seq holds the count this COMMIT covers.
 */
#define NFS_COMMIT_UNSTABLE_SEQ		(31)

/*
 * A freshly instantiated inode cannot know what replies an earlier instance
 * (evicted, or on another superblock of the export) left uncovered, so it
 * starts with one outstanding: its first full fsync sends the COMMIT, as
 * before this change, and later ones skip it once that COMMIT succeeds.
 */
static inline void nfs_inode_init_unstable(struct nfs_inode *nfsi)
{
	atomic_long_set(&nfsi->unstable_replies, 1);
	atomic_long_set(&nfsi->unstable_committed, 0);
}

/* A WRITE reply, judged by the stability the server reported, not asked for. */
static inline void nfs_write_note_reply(const struct nfs_pgio_header *hdr)
{
	if (hdr->res.verf->committed == NFS_FILE_SYNC)
		return;
	atomic_long_inc(&NFS_I(hdr->inode)->unstable_replies);
}

/* A whole-file COMMIT is about to be sent: the replies it covers. */
static inline void nfs_commit_note_unstable_seq(struct nfs_commit_data *data)
{
	/* A direct-I/O COMMIT completes through the dreq: never counted. */
	if (data->dreq)
		return;
	data->unstable_seq =
		atomic_long_read(&NFS_I(data->inode)->unstable_replies);
	__set_bit(NFS_COMMIT_UNSTABLE_SEQ, &data->flags);
}

/* A COMMIT completed: a successful, matched counted one covers its count. */
static inline void nfs_commit_note_done(struct nfs_commit_data *data,
					bool mismatch)
{
	atomic_long_t *covered = &NFS_I(data->inode)->unstable_committed;
	long old;

	if (!test_bit(NFS_COMMIT_UNSTABLE_SEQ, &data->flags) ||
	    data->task.tk_status < 0 || mismatch)
		return;
	old = atomic_long_read(covered);
	do {
		/* Concurrent COMMITs: never move it back (wrap-safe). */
		if ((long)(data->unstable_seq - old) <= 0)
			return;
	} while (!atomic_long_try_cmpxchg(covered, &old, data->unstable_seq));
}

static inline bool nfs_fsync_unstable_outstanding(struct nfs_inode *nfsi)
{
	return atomic_long_read(&nfsi->unstable_replies) !=
	       atomic_long_read(&nfsi->unstable_committed);
}

/* What the metadata COMMIT step of an fsync pass does. */
enum nfs_fsync_metadata_commit {
	NFS_FSYNC_METADATA_NONE,	/* nothing owed */
	NFS_FSYNC_METADATA_WAIT,	/* wait for the pass's counted COMMIT */
	NFS_FSYNC_METADATA_SEND,	/* send the page-less COMMIT */
};

/*
 * nfs_file_fsync_commit()'s decision.  The page-less COMMIT is owed only when
 * a reply below FILE_SYNC is outstanding: a FILE_SYNC reply already put data
 * and all file metadata on stable storage (RFC 1813 s3.3.7, RFC 8881 s18.32).
 */
static inline enum nfs_fsync_metadata_commit
nfs_fsync_metadata_commit(int datasync, bool dsync_policy,
			  const struct nfs_open_context *ctx,
			  struct nfs_inode *nfsi)
{
	if (!nfs_fsync_dsync_applies(datasync, dsync_policy))
		return NFS_FSYNC_METADATA_NONE;
	if (nfs_fsync_commit_counted(ctx))
		return NFS_FSYNC_METADATA_WAIT;
	if (nfs_fsync_unstable_outstanding(nfsi))
		return NFS_FSYNC_METADATA_SEND;
	return NFS_FSYNC_METADATA_NONE;
}

int nfs_commit_file(struct file *file);
extern void nfs_pageio_init_write(struct nfs_pageio_descriptor *pgio,
			struct inode *inode, int ioflags, bool force_mds,
			const struct nfs_pgio_completion_ops *compl_ops);
extern void nfs_pageio_reset_write_mds(struct nfs_pageio_descriptor *pgio);
extern void nfs_commit_free(struct nfs_commit_data *p);
extern void nfs_commit_prepare(struct rpc_task *task, void *calldata);
extern int nfs_initiate_commit(struct rpc_clnt *clnt,
			       struct nfs_commit_data *data,
			       const struct nfs_rpc_ops *nfs_ops,
			       const struct rpc_call_ops *call_ops,
			       int how, int flags,
			       struct nfsd_file *localio);
extern void nfs_init_commit(struct nfs_commit_data *data,
			    struct list_head *head,
			    struct pnfs_layout_segment *lseg,
			    struct nfs_commit_info *cinfo);
int nfs_scan_commit_list(struct list_head *src, struct list_head *dst,
			 struct nfs_commit_info *cinfo, int max);
static inline unsigned long nfs_reqs_to_commit(struct nfs_commit_info *cinfo)
{
	return atomic_long_read(&cinfo->mds->ncommit);
}
int nfs_scan_commit(struct inode *inode, struct list_head *dst,
		    struct nfs_commit_info *cinfo);
void nfs_mark_request_commit(struct nfs_page *req,
			     struct pnfs_layout_segment *lseg,
			     struct nfs_commit_info *cinfo,
			     u32 ds_commit_idx);
int nfs_write_need_commit(struct nfs_pgio_header *);
void nfs_writeback_update_inode(struct nfs_pgio_header *hdr);
int nfs_generic_commit_list(struct inode *inode, struct list_head *head,
			    int how, struct nfs_commit_info *cinfo);
void nfs_retry_commit(struct list_head *page_list,
		      struct pnfs_layout_segment *lseg,
		      struct nfs_commit_info *cinfo,
		      u32 ds_commit_idx);
void nfs_commitdata_release(struct nfs_commit_data *data);
void nfs_request_add_commit_list(struct nfs_page *req,
				 struct nfs_commit_info *cinfo);
void nfs_request_add_commit_list_locked(struct nfs_page *req,
		struct list_head *dst,
		struct nfs_commit_info *cinfo);
void nfs_request_remove_commit_list(struct nfs_page *req,
				    struct nfs_commit_info *cinfo);
void nfs_init_cinfo(struct nfs_commit_info *cinfo,
		    struct inode *inode,
		    struct nfs_direct_req *dreq);
int nfs_key_timeout_notify(struct file *filp, struct inode *inode);
int nfs_key_timeout_notify_nowait(struct file *filp);
bool nfs_ctx_key_to_expire(struct nfs_open_context *ctx, struct inode *inode);
void nfs_pageio_stop_mirroring(struct nfs_pageio_descriptor *pgio);

int nfs_filemap_write_and_wait_range(struct address_space *mapping,
		loff_t lstart, loff_t lend);

#ifdef CONFIG_NFS_V4
static inline void
pnfs_bucket_clear_pnfs_ds_commit_verifiers(struct pnfs_commit_bucket *buckets,
		unsigned int nbuckets)
{
	unsigned int i;

	for (i = 0; i < nbuckets; i++)
		buckets[i].direct_verf.committed = NFS_INVALID_STABLE_HOW;
}
static inline
void nfs_clear_pnfs_ds_commit_verifiers(struct pnfs_ds_commit_info *cinfo)
{
	struct pnfs_commit_array *array;

	rcu_read_lock();
	list_for_each_entry_rcu(array, &cinfo->commits, cinfo_list)
		pnfs_bucket_clear_pnfs_ds_commit_verifiers(array->buckets,
				array->nbuckets);
	rcu_read_unlock();
}
#else /* CONFIG_NFS_V4 */
static inline
void nfs_clear_pnfs_ds_commit_verifiers(struct pnfs_ds_commit_info *cinfo)
{
}
#endif /* CONFIG_NFS_V4 */

#ifdef CONFIG_MIGRATION
int nfs_migrate_folio(struct address_space *, struct folio *dst,
		struct folio *src, enum migrate_mode);
#else
#define nfs_migrate_folio NULL
#endif

static inline int
nfs_write_verifier_cmp(const struct nfs_write_verifier *v1,
		const struct nfs_write_verifier *v2)
{
	return memcmp(v1->data, v2->data, sizeof(v1->data));
}

static inline bool
nfs_write_match_verf(const struct nfs_writeverf *verf,
		struct nfs_page *req)
{
	return verf->committed > NFS_UNSTABLE &&
		!nfs_write_verifier_cmp(&req->wb_verf, &verf->verifier);
}

static inline gfp_t nfs_io_gfp_mask(void)
{
	gfp_t ret = current_gfp_context(GFP_KERNEL);

	/* For workers __GFP_NORETRY only with __GFP_IO or __GFP_FS */
	if ((current->flags & PF_WQ_WORKER) && ret == GFP_KERNEL)
		ret |= __GFP_NORETRY | __GFP_NOWARN;
	return ret;
}

/*
 * Special version of should_remove_suid() that ignores capabilities.
 */
static inline int nfs_should_remove_suid(const struct inode *inode)
{
	umode_t mode = inode->i_mode;
	int kill = 0;

	/* suid always must be killed */
	if (unlikely(mode & S_ISUID))
		kill = ATTR_KILL_SUID;

	/*
	 * sgid without any exec bits is just a mandatory locking mark; leave
	 * it alone.  If some exec bits are set, it's a real sgid; kill it.
	 */
	if (unlikely((mode & S_ISGID) && (mode & S_IXGRP)))
		kill |= ATTR_KILL_SGID;

	if (unlikely(kill && S_ISREG(mode)))
		return kill;

	return 0;
}

/* unlink.c */
extern struct rpc_task *
nfs_async_rename(struct inode *old_dir, struct inode *new_dir,
		 struct dentry *old_dentry, struct dentry *new_dentry,
		 void (*complete)(struct rpc_task *, struct nfs_renamedata *));
extern int nfs_sillyrename(struct inode *dir, struct dentry *dentry);

/* direct.c */
#ifdef CONFIG_NFS_LOCALIO
extern bool nfs_localio_optimized_completion;

static inline bool nfs_localio_optimized_completion_enabled(void)
{
	return nfs_localio_optimized_completion;
}
#else
static inline bool nfs_localio_optimized_completion_enabled(void)
{
	return false;
}
#endif

bool nfs_direct_queue_task_work(struct nfs_direct_req *dreq,
				struct callback_head *work);
void nfs_init_cinfo_from_dreq(struct nfs_commit_info *cinfo,
			      struct nfs_direct_req *dreq);
extern ssize_t nfs_dreq_bytes_left(struct nfs_direct_req *dreq, loff_t offset);
void nfs_direct_set_error(struct nfs_direct_req *dreq, int error, loff_t pos);
ssize_t nfs_direct_batch_pages(struct iov_iter *iter, size_t size,
			       struct page ***pagesp, size_t *pgbase,
			       bool *pinned, gfp_t gfp);
void nfs_direct_release_batch(struct page **pages, unsigned int npages,
			      bool pinned);

/* nfs4proc.c */
extern struct nfs_client *nfs4_init_client(struct nfs_client *clp,
			    const struct nfs_client_initdata *);
extern int nfs41_walk_client_list(struct nfs_client *clp,
				struct nfs_client **result,
				const struct cred *cred);
extern void nfs4_test_session_trunk(struct rpc_clnt *clnt,
				struct rpc_xprt *xprt,
				void *data);

static inline struct inode *nfs_igrab_and_active(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;

	if (sb && nfs_sb_active(sb)) {
		if (igrab(inode))
			return inode;
		nfs_sb_deactive(sb);
	}
	return NULL;
}

static inline void nfs_iput_and_deactive(struct inode *inode)
{
	if (inode != NULL) {
		struct super_block *sb = inode->i_sb;

		iput(inode);
		nfs_sb_deactive(sb);
	}
}

/*
 * Determine the device name as a string
 */
static inline char *nfs_devname(struct dentry *dentry,
				char *buffer, ssize_t buflen)
{
	char *dummy;
	return nfs_path(&dummy, dentry, buffer, buflen, NFS_PATH_CANONICAL);
}

/*
 * Determine the actual block size (and log2 thereof)
 */
static inline
unsigned long nfs_block_bits(unsigned long bsize, unsigned char *nrbitsp)
{
	/* make sure blocksize is a power of two */
	if ((bsize & (bsize - 1)) || nrbitsp) {
		unsigned char	nrbits;

		for (nrbits = 31; nrbits && !(bsize & (1UL << nrbits)); nrbits--)
			;
		bsize = 1UL << nrbits;
		if (nrbitsp)
			*nrbitsp = nrbits;
	}

	return bsize;
}

/*
 * Calculate the number of 512byte blocks used.
 */
static inline blkcnt_t nfs_calc_block_size(u64 tsize)
{
	blkcnt_t used = (tsize + 511) >> 9;
	return (used > ULONG_MAX) ? ULONG_MAX : used;
}

/*
 * Compute and set NFS server blocksize
 */
static inline
unsigned long nfs_block_size(unsigned long bsize, unsigned char *nrbitsp)
{
	if (bsize < NFS_MIN_FILE_IO_SIZE)
		bsize = NFS_DEF_FILE_IO_SIZE;
	else if (bsize >= NFS_MAX_FILE_IO_SIZE)
		bsize = NFS_MAX_FILE_IO_SIZE;

	return nfs_block_bits(bsize, nrbitsp);
}

/*
 * Compute and set NFS server rsize / wsize
 */
static inline
unsigned long nfs_io_size(unsigned long iosize, enum xprt_transports proto)
{
	if (iosize < NFS_MIN_FILE_IO_SIZE)
		iosize = NFS_DEF_FILE_IO_SIZE;
	else if (iosize >= NFS_MAX_FILE_IO_SIZE)
		iosize = NFS_MAX_FILE_IO_SIZE;

	if (proto == XPRT_TRANSPORT_UDP || iosize < PAGE_SIZE)
		return nfs_block_bits(iosize, NULL);
	return iosize & PAGE_MASK;
}

/*
 * Determine the maximum file size for a superblock
 */
static inline
void nfs_super_set_maxbytes(struct super_block *sb, __u64 maxfilesize)
{
	sb->s_maxbytes = (loff_t)maxfilesize;
	if (sb->s_maxbytes > MAX_LFS_FILESIZE || sb->s_maxbytes <= 0)
		sb->s_maxbytes = MAX_LFS_FILESIZE;
}

/*
 * Record the request's range as unstable (an extra writeback period) and
 * mark its inode as dirty.
 */
static inline void nfs_folio_mark_unstable(struct nfs_page *req,
					   struct nfs_commit_info *cinfo)
{
	struct folio *folio = nfs_page_to_folio(req);

	if (folio && !cinfo->dreq) {
		struct inode *inode = folio->mapping->host;
		long nr = DIV_ROUND_UP(req->wb_bytes, PAGE_SIZE);

		/* This range is really still in write-back - just that the
		 * writeback is happening on the server now.
		 */
		node_stat_mod_folio(folio, NR_WRITEBACK, nr);
		bdi_wb_stat_mod(inode, WB_WRITEBACK, nr);
		__mark_inode_dirty(inode, I_DIRTY_DATASYNC);
	}
}

/*
 * Determine the number of bytes of data the page contains
 */
static inline size_t nfs_folio_length(struct folio *folio)
{
	loff_t i_size = i_size_read(folio->mapping->host);

	if (i_size > 0) {
		pgoff_t index = folio->index >> folio_order(folio);
		pgoff_t end_index = (i_size - 1) >> folio_shift(folio);
		if (index < end_index)
			return folio_size(folio);
		if (index == end_index)
			return offset_in_folio(folio, i_size - 1) + 1;
	}
	return 0;
}

/*
 * Convert a umode to a dirent->d_type
 */
static inline
unsigned char nfs_umode_to_dtype(umode_t mode)
{
	return (mode >> 12) & 15;
}

/*
 * Determine the number of pages in an array of length 'len' and
 * with a base offset of 'base'
 */
static inline unsigned int nfs_page_array_len(unsigned int base, size_t len)
{
	return ((unsigned long)len + (unsigned long)base + PAGE_SIZE - 1) >>
	       PAGE_SHIFT;
}

/*
 * Convert a struct timespec64 into a 64-bit change attribute
 *
 * This does approximately the same thing as timespec64_to_ns(),
 * but for calculation efficiency, we multiply the seconds by
 * 1024*1024*1024.
 */
static inline
u64 nfs_timespec_to_change_attr(const struct timespec64 *ts)
{
	return ((u64)ts->tv_sec << 30) + ts->tv_nsec;
}

static inline u32 nfs_stateid_hash(const nfs4_stateid *stateid)
{
	return ~crc32_le(0xFFFFFFFF, &stateid->other[0],
				NFS4_STATEID_OTHER_SIZE);
}

static inline bool nfs_current_task_exiting(void)
{
	return (current->flags & PF_EXITING) != 0;
}

static inline bool nfs_error_is_fatal(int err)
{
	switch (err) {
	case -ERESTARTSYS:
	case -EINTR:
	case -EACCES:
	case -EDQUOT:
	case -EFBIG:
	case -EIO:
	case -ENOSPC:
	case -EROFS:
	case -ESTALE:
	case -E2BIG:
	case -ENOMEM:
	case -ETIMEDOUT:
		return true;
	default:
		return false;
	}
}

static inline bool nfs_error_is_fatal_on_server(int err)
{
	switch (err) {
	case 0:
	case -ERESTARTSYS:
	case -EINTR:
	case -ENOMEM:
		return false;
	}
	return nfs_error_is_fatal(err);
}

/*
 * Select between a default port value and a user-specified port value.
 * If a zero value is set, then autobind will be used.
 */
static inline void nfs_set_port(struct sockaddr_storage *sap, int *port,
				const unsigned short default_port)
{
	if (*port == NFS_UNSPEC_PORT)
		*port = default_port;

	rpc_set_port((struct sockaddr *)sap, *port);
}

struct nfs_direct_req {
	struct kref		kref;		/* release manager */

	/* I/O parameters */
	struct nfs_open_context	*ctx;		/* file open context info */
	struct nfs_lock_context *l_ctx;		/* Lock context info */
	struct kiocb *		iocb;		/* controlling i/o request */
	struct inode *		inode;		/* target file of i/o */

	/* completion state */
	atomic_t		io_count;	/* i/os we're waiting for */
	spinlock_t		lock;		/* protect completion state */

	loff_t			io_start;	/* Start offset for I/O */
	ssize_t			count,		/* bytes actually processed */
				max_count,	/* max expected count */
				max_good_end,	/* NOWAIT write success before prefix clamp */
				error;		/* any reported error */
	struct completion	completion;	/* wait for i/o completion */
	/* Protected by completion.wait.lock; non-NULL only inside the wait. */
	struct task_struct	*completion_task;

	/* commit state */
	struct nfs_mds_commit_info mds_cinfo;	/* Storage for cinfo */
	struct pnfs_ds_commit_info ds_cinfo;	/* Storage for cinfo */
	struct work_struct	work;
	int			flags;
	struct work_struct	nowait_work;	/* NOWAIT write's invalidation */
	pgoff_t			nowait_last;	/* its last page, set at submit */
	/* Batched WRITEs by RPC, kept until the write finishes. */
	struct list_head	write_batches;
	/* for write */
	bool			datasync;	/* O_DSYNC without __O_SYNC */
#define NFS_ODIRECT_DO_COMMIT		(1)	/* an unstable reply was received */
#define NFS_ODIRECT_RESCHED_WRITES	(2)	/* write verification failed */
	/* for read */
#define NFS_ODIRECT_SHOULD_DIRTY	(3)	/* dirty user-space page after read */
#define NFS_ODIRECT_DONE		INT_MAX	/* write verification failed */
};

/* O_DSYNC without __O_SYNC asks for data integrity only (RFC 1813 3.3.7). */
#if IS_ENABLED(CONFIG_KUNIT)
/* direct.c, visible to the KUnit suite only */
void nfs_direct_write_complete(struct nfs_direct_req *dreq);
void nfs_direct_write_schedule_work(struct work_struct *work);
ssize_t nfs_direct_write_wait(struct nfs_direct_req *dreq,
			      struct kiocb *iocb, loff_t pos);
#endif

static inline bool nfs_direct_iocb_datasync(int ki_flags)
{
	return (ki_flags & (IOCB_DSYNC | IOCB_SYNC)) == IOCB_DSYNC;
}

/*
 * The stable_how of a WRITE: UNSTABLE unless @how asks for a stable one (a
 * lone request under FLUSH_COND_STABLE with nothing to commit counts), then
 * NFS_DATA_SYNC for an O_DSYNC direct write and NFS_FILE_SYNC for the rest.
 * A pNFS data-server write (hdr->lseg set) stays NFS_FILE_SYNC: a DATA_SYNC
 * reply from a files-layout DS needs a LAYOUTCOMMIT for the new size, which
 * the O_DSYNC path never sends (pnfs_nfs_generic_sync() stops at datasync).
 */
static inline enum nfs3_stable_how
nfs_pgio_stable_how(const struct nfs_pgio_header *hdr, int how,
		    struct nfs_commit_info *cinfo)
{
	switch (how & (FLUSH_STABLE | FLUSH_COND_STABLE)) {
	case 0:
		return NFS_UNSTABLE;
	case FLUSH_COND_STABLE:
		if (nfs_reqs_to_commit(cinfo))
			return NFS_UNSTABLE;
		fallthrough;
	default:
		return hdr->dreq && hdr->dreq->datasync && !hdr->lseg ?
			NFS_DATA_SYNC : NFS_FILE_SYNC;
	}
}
