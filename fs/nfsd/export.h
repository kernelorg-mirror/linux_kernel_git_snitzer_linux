/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 1995-1997 Olaf Kirch <okir@monad.swb.de>
 */
#ifndef NFSD_EXPORT_H
#define NFSD_EXPORT_H

#include <linux/sunrpc/cache.h>
#include <linux/percpu_counter.h>
#include <uapi/linux/nfsd/export.h>
#include <linux/nfs4.h>

struct knfsd_fh;
struct nfsd_net;
struct svc_fh;
struct svc_rqst;
struct nfsd_exp_slot;

/*
 * FS Locations
 */

#define MAX_FS_LOCATIONS	128

struct nfsd4_fs_location {
	char *hosts; /* colon separated list of hosts */
	char *path;  /* slash separated list of path components */
};

struct nfsd4_fs_locations {
	uint32_t locations_count;
	struct nfsd4_fs_location *locations;
/* If we're not actually serving this data ourselves (only providing a
 * list of replicas that do serve it) then we set "migrated": */
	int migrated;
};

/*
 * We keep an array of pseudoflavors with the export, in order from most
 * to least preferred.  For the foreseeable future, we don't expect more
 * than the eight pseudoflavors null, unix, krb5, krb5i, krb5p, skpm3,
 * spkm3i, and spkm3p (and using all 8 at once should be rare).
 */
#define MAX_SECINFO_LIST	8
#define EX_UUID_LEN		16

struct exp_flavor_info {
	u32	pseudoflavor;
	u32	flags;
};

/* Per-export stats */
enum {
	EXP_STATS_FH_STALE,
	EXP_STATS_IO_READ,
	EXP_STATS_IO_WRITE,
	EXP_STATS_IO_READ_STORAGE,
	EXP_STATS_COUNTERS_NUM
};

/*
 * Export cache entries are replaced when mountd refreshes them and are
 * removed by a cache flush. The statistics of an export outlive its
 * cache entries: every entry for the same export root and client shares
 * one export_stats, which stays in nn->export_stats_hash for a time
 * after its last entry is gone.
 */
struct export_stats {
	struct hlist_node	es_node;
	struct nfsd_net		*es_nn;
	unsigned int		es_users;	/* under nn->export_stats_lock */
	time64_t		es_idle_since;
	dev_t			es_dev;
	u64			es_ino;
	u32			es_gen;
	char			*es_client;
	time64_t		start_time;
	struct percpu_counter	counter[EXP_STATS_COUNTERS_NUM];
};

struct svc_export {
	struct cache_head	h;
	struct auth_domain *	ex_client;
	int			ex_flags;
	int			ex_fsid;
	struct path		ex_path;
	kuid_t			ex_anon_uid;
	kgid_t			ex_anon_gid;
	unsigned char *		ex_uuid; /* 16 byte fsid */
	struct nfsd4_fs_locations ex_fslocs;
	uint32_t		ex_nflavors;
	struct exp_flavor_info	ex_flavors[MAX_SECINFO_LIST];
	u32			ex_layout_types;
	struct nfsd4_deviceid_map *ex_devid_map;
	struct cache_detail	*cd;
	struct rcu_head		ex_rcu;
	unsigned long		ex_xprtsec_modes;
	s8			ex_read_io;
	s8			ex_write_io;
	struct export_stats	*ex_stats;
};

/* an "export key" (expkey) maps a filehandlefragement to an
 * svc_export for a given client.  There can be several per export,
 * for the different fsid types.
 */
struct svc_expkey {
	struct cache_head	h;

	struct auth_domain *	ek_client;
	u8			ek_fsidtype;
	u32			ek_fsid[6];

	struct path		ek_path;
	struct rcu_head		ek_rcu;
};

#define EX_ISSYNC(exp)		(!((exp)->ex_flags & NFSEXP_ASYNC))
#define EX_NOHIDE(exp)		((exp)->ex_flags & NFSEXP_NOHIDE)
#define EX_WGATHER(exp)		((exp)->ex_flags & NFSEXP_GATHERED_WRITES)

struct svc_cred;
int nfsexp_flags(struct svc_cred *cred, struct svc_export *exp);
__be32 check_xprtsec_policy(struct svc_export *exp, struct svc_rqst *rqstp);
__be32 check_security_flavor(struct svc_export *exp, struct svc_rqst *rqstp,
			     bool may_bypass_gss);
__be32 check_nfsd_access(struct svc_export *exp, struct svc_rqst *rqstp,
			 int access);

/*
 * Function declarations
 */
int			nfsd_export_init(struct net *);
void			nfsd_export_shutdown(struct net *);
void			nfsd_export_flush(struct net *);
struct svc_export *nfsd_exp_borrow(struct svc_rqst *rqstp, struct net *net,
				   struct auth_domain *client,
				   struct auth_domain *gssclient,
				   int fsid_type, u32 *fsidv,
				   struct nfsd_exp_slot **slotp);
void			nfsd_exp_slot_return(struct nfsd_exp_slot *slot);
void			nfsd_exp_slot_init(struct nfsd_exp_slot *slot);
void			nfsd_exp_slot_register(struct nfsd_exp_slot *slot);
void			nfsd_exp_slot_exit(struct nfsd_exp_slot *slot);
void			nfsd_exp_slots_drain(void);
struct dentry *nfsd_fh_borrow(struct nfsd_exp_slot *slot,
			      const struct svc_export *exp, int fileid_type,
			      const u32 *fid, int len);
void nfsd_fh_borrow_fill(struct nfsd_exp_slot *slot, struct svc_export *exp,
			 int fileid_type, const u32 *fid, int len,
			 struct dentry *dentry);
struct svc_fh;
struct nfsd_file;
struct nfsd_file *nfsd_fh_borrow_file(const struct svc_fh *fhp);
void nfsd_fh_borrow_keep_file(const struct svc_fh *fhp, struct nfsd_file *nf);
void nfsd_exp_borrow_shutdown(void);

/* Per-CPU sums of the export borrow counters (debugfs export_borrow). */
struct nfsd_exp_borrow_counts {
	unsigned long	hit;		/* lent the slot's export */
	unsigned long	mru;		/* the key was the entry used last */
	unsigned long	fill;		/* missed, filled an entry */
	unsigned long	evict;		/* a fill that dropped a live entry */
	unsigned long	skip;		/* ineligible or already borrowed */
	unsigned long	drain;		/* slot drains */
	unsigned long	bad_return;	/* return without a borrow (WARN) */
	unsigned long	fh_hit;		/* a file handle's dentry lent */
	unsigned long	fh_miss;	/* an eligible handle not kept */
	unsigned long	fh_fill;	/* a decoded handle kept */
	unsigned long	fh_evict;	/* a fill that dropped a kept one */
	unsigned long	fh_stale;	/* a kept handle's file unlinked */
	unsigned long	fh_aged;	/* kept handles idle past the ttl */
	unsigned long	fh_handed;	/* of those, unlinked: to the threads */
};

void			nfsd_exp_borrow_read_counts(struct nfsd_exp_borrow_counts *c);
struct nfsd_net;
void			nfsd_fh_dispose(struct nfsd_net *nn);
struct svc_export *	rqst_exp_get_by_name(struct svc_rqst *,
					     const struct path *);
struct svc_export *	rqst_exp_parent(struct svc_rqst *,
					struct path *);
struct svc_export *	rqst_find_fsidzero_export(struct svc_rqst *);
int			exp_rootfh(struct net *, struct auth_domain *,
					char *path, struct knfsd_fh *, int maxsize);
__be32			exp_pseudoroot(struct svc_rqst *, struct svc_fh *);

static inline void exp_put(struct svc_export *exp)
{
	cache_put(&exp->h, exp->cd);
}

static inline struct svc_export *exp_get(struct svc_export *exp)
{
	cache_get(&exp->h);
	return exp;
}

/*
 * Drop the export nfsd_set_fh_dentry() put in an svc_fh: return the
 * borrow when @slot is set, else put the reference.
 */
static inline void nfsd_exp_release(struct svc_export *exp,
				    struct nfsd_exp_slot *slot)
{
	if (slot)
		nfsd_exp_slot_return(slot);
	else
		exp_put(exp);
}

struct svc_export *rqst_exp_find(struct cache_req *reqp, struct net *net,
				 struct auth_domain *cl, struct auth_domain *gsscl,
				 int fsid_type, u32 *fsidv);

#if IS_ENABLED(CONFIG_KUNIT)
extern const struct cache_detail svc_export_cache_template;
extern const struct cache_detail svc_expkey_cache_template;
struct svc_expkey *svc_expkey_lookup(struct cache_detail *cd,
				     struct svc_expkey *item);
struct svc_expkey *svc_expkey_update(struct cache_detail *cd,
				     struct svc_expkey *new,
				     struct svc_expkey *old);
struct svc_export *svc_export_lookup(struct svc_export *exp);
struct svc_export *svc_export_update(struct svc_export *new,
				     struct svc_export *old);
void export_stats_init(struct nfsd_net *nn);
void export_stats_shutdown(struct nfsd_net *nn);
bool nfsd_fh_slots_sweep(time64_t now, unsigned int ttl);
unsigned int nfsd_fh_borrow_kunit_ttl(unsigned int ttl);
unsigned int nfsd_fh_borrow_kunit_slots(unsigned int nr);
struct svc_fh;
#if IS_ENABLED(CONFIG_NFSD_V4)
void nfsd4_fh_dup2_kunit(struct svc_fh *dst, struct svc_fh *src);
#endif
#endif

#endif /* NFSD_EXPORT_H */
