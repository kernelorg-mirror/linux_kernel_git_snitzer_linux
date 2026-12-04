// SPDX-License-Identifier: GPL-2.0
/*
 * NFS exporting and validation.
 *
 * We maintain a list of clients, each of which has a list of
 * exports. To export an fs to a given client, you first have
 * to create the client entry with NFSCTL_ADDCLIENT, which
 * creates a client control block and adds it to the hash
 * table. Then, you call NFSCTL_EXPORT for each fs.
 *
 *
 * Copyright (C) 1995, 1996 Olaf Kirch, <okir@monad.swb.de>
 */

#include <linux/slab.h>
#include <linux/jhash.h>
#include <linux/namei.h>
#include <linux/module.h>
#include <linux/exportfs.h>
#include <linux/sunrpc/svc_xprt.h>
#include <net/genetlink.h>
#include <kunit/visibility.h>
#include <uapi/linux/nfsd_netlink.h>

#include "nfsd.h"
#include "nfserr.h"
#include "nfs4ctl.h"
#include "nfsfh.h"
#include "netns.h"
#include "pnfs.h"
#include "filecache.h"
#include "trace.h"
#include "netlink.h"

#define NFSDDBG_FACILITY	NFSDDBG_EXPORT

/*
 * We have two caches.
 * One maps client+vfsmnt+dentry to export options - the export map
 * The other maps client+filehandle-fragment to export options. - the expkey map
 *
 * The export options are actually stored in the first map, and the
 * second map contains a reference to the entry in the first map.
 */

#define	EXPKEY_HASHBITS		8
#define	EXPKEY_HASHMAX		(1 << EXPKEY_HASHBITS)
#define	EXPKEY_HASHMASK		(EXPKEY_HASHMAX -1)

static void expkey_put(struct kref *ref)
{
	struct svc_expkey *key = container_of(ref, struct svc_expkey, h.ref);

	if (test_bit(CACHE_VALID, &key->h.flags) &&
	    !test_bit(CACHE_NEGATIVE, &key->h.flags))
		path_put(&key->ek_path);
	auth_domain_put(key->ek_client);
	kfree_rcu(key, ek_rcu);
}

static int expkey_upcall(struct cache_detail *cd, struct cache_head *h)
{
	return sunrpc_cache_upcall(cd, h);
}

static void expkey_request(struct cache_detail *cd,
			   struct cache_head *h,
			   char **bpp, int *blen)
{
	/* client fsidtype \xfsid */
	struct svc_expkey *ek = container_of(h, struct svc_expkey, h);
	char type[5];

	qword_add(bpp, blen, ek->ek_client->name);
	snprintf(type, 5, "%d", ek->ek_fsidtype);
	qword_add(bpp, blen, type);
	qword_addhex(bpp, blen, (char*)ek->ek_fsid, key_len(ek->ek_fsidtype));
	(*bpp)[-1] = '\n';
}

#if !IS_ENABLED(CONFIG_KUNIT)
static struct svc_expkey *svc_expkey_update(struct cache_detail *cd, struct svc_expkey *new,
					    struct svc_expkey *old);
static struct svc_expkey *svc_expkey_lookup(struct cache_detail *cd, struct svc_expkey *);
#endif

static int expkey_parse(struct cache_detail *cd, char *mesg, int mlen)
{
	/* client fsidtype fsid expiry [path] */
	char *buf;
	int len;
	struct auth_domain *dom = NULL;
	int err;
	u8 fsidtype;
	struct svc_expkey key;
	struct svc_expkey *ek = NULL;

	if (mesg[mlen - 1] != '\n')
		return -EINVAL;
	mesg[mlen-1] = 0;

	buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	err = -ENOMEM;
	if (!buf)
		goto out;

	err = -EINVAL;
	if (qword_get(&mesg, buf, PAGE_SIZE) <= 0)
		goto out;

	err = -ENOENT;
	dom = auth_domain_find(buf);
	if (!dom)
		goto out;
	dprintk("found domain %s\n", buf);

	err = -EINVAL;
	if (qword_get(&mesg, buf, PAGE_SIZE) <= 0)
		goto out;
	if (kstrtou8(buf, 10, &fsidtype))
		goto out;
	dprintk("found fsidtype %u\n", fsidtype);
	if (key_len(fsidtype)==0) /* invalid type */
		goto out;
	if ((len=qword_get(&mesg, buf, PAGE_SIZE)) <= 0)
		goto out;
	dprintk("found fsid length %d\n", len);
	if (len != key_len(fsidtype))
		goto out;

	/* OK, we seem to have a valid key */
	key.h.flags = 0;
	err = get_expiry(&mesg, &key.h.expiry_time);
	if (err)
		goto out;

	key.ek_client = dom;
	key.ek_fsidtype = fsidtype;
	memcpy(key.ek_fsid, buf, len);

	ek = svc_expkey_lookup(cd, &key);
	err = -ENOMEM;
	if (!ek)
		goto out;

	/* now we want a pathname, or empty meaning NEGATIVE  */
	err = -EINVAL;
	len = qword_get(&mesg, buf, PAGE_SIZE);
	if (len < 0)
		goto out;
	dprintk("Path seems to be <%s>\n", buf);
	err = 0;
	if (len == 0) {
		set_bit(CACHE_NEGATIVE, &key.h.flags);
		ek = svc_expkey_update(cd, &key, ek);
		if (ek)
			trace_nfsd_expkey_update(ek, NULL);
		else
			err = -ENOMEM;
	} else {
		err = kern_path(buf, 0, &key.ek_path);
		if (err)
			goto out;

		dprintk("Found the path %s\n", buf);

		ek = svc_expkey_update(cd, &key, ek);
		if (ek)
			trace_nfsd_expkey_update(ek, buf);
		else
			err = -ENOMEM;
		path_put(&key.ek_path);
	}
	cache_flush();
 out:
	if (ek)
		cache_put(&ek->h, cd);
	if (dom)
		auth_domain_put(dom);
	kfree(buf);
	return err;
}

static int expkey_show(struct seq_file *m,
		       struct cache_detail *cd,
		       struct cache_head *h)
{
	struct svc_expkey *ek ;
	int i;

	if (h ==NULL) {
		seq_puts(m, "#domain fsidtype fsid [path]\n");
		return 0;
	}
	ek = container_of(h, struct svc_expkey, h);
	seq_printf(m, "%s %d 0x", ek->ek_client->name,
		   ek->ek_fsidtype);
	for (i=0; i < key_len(ek->ek_fsidtype)/4; i++)
		seq_printf(m, "%08x", ek->ek_fsid[i]);
	if (test_bit(CACHE_VALID, &h->flags) && 
	    !test_bit(CACHE_NEGATIVE, &h->flags)) {
		seq_printf(m, " ");
		seq_path(m, &ek->ek_path, "\\ \t\n");
	}
	seq_printf(m, "\n");
	return 0;
}

static inline int expkey_match (struct cache_head *a, struct cache_head *b)
{
	struct svc_expkey *orig = container_of(a, struct svc_expkey, h);
	struct svc_expkey *new = container_of(b, struct svc_expkey, h);

	if (orig->ek_fsidtype != new->ek_fsidtype ||
	    orig->ek_client != new->ek_client ||
	    memcmp(orig->ek_fsid, new->ek_fsid, key_len(orig->ek_fsidtype)) != 0)
		return 0;
	return 1;
}

static inline void expkey_init(struct cache_head *cnew,
				   struct cache_head *citem)
{
	struct svc_expkey *new = container_of(cnew, struct svc_expkey, h);
	struct svc_expkey *item = container_of(citem, struct svc_expkey, h);

	kref_get(&item->ek_client->ref);
	new->ek_client = item->ek_client;
	new->ek_fsidtype = item->ek_fsidtype;

	memcpy(new->ek_fsid, item->ek_fsid, sizeof(new->ek_fsid));
}

static inline void expkey_update(struct cache_head *cnew,
				   struct cache_head *citem)
{
	struct svc_expkey *new = container_of(cnew, struct svc_expkey, h);
	struct svc_expkey *item = container_of(citem, struct svc_expkey, h);

	new->ek_path = item->ek_path;
	path_get(&item->ek_path);
}

static struct cache_head *expkey_alloc(void)
{
	struct svc_expkey *i = kmalloc_obj(*i);
	if (i)
		return &i->h;
	else
		return NULL;
}

static void expkey_flush(void)
{
	nfsd_file_cache_purge(current->nsproxy->net_ns);
	nfsd_exp_slots_drain();
}

static void svc_export_flush(void)
{
	nfsd_exp_slots_drain();
}

static int expkey_notify(struct cache_detail *cd, struct cache_head *h)
{
	return nfsd_cache_notify(cd, h, NFSD_CACHE_TYPE_EXPKEY);
}

VISIBLE_IF_KUNIT const struct cache_detail svc_expkey_cache_template = {
	.owner		= THIS_MODULE,
	.hash_size	= EXPKEY_HASHMAX,
	.name		= "nfsd.fh",
	.cache_put	= expkey_put,
	.cache_upcall	= expkey_upcall,
	.cache_notify	= expkey_notify,
	.cache_request	= expkey_request,
	.cache_parse	= expkey_parse,
	.cache_show	= expkey_show,
	.match		= expkey_match,
	.init		= expkey_init,
	.update       	= expkey_update,
	.alloc		= expkey_alloc,
	.flush		= expkey_flush,
};

static int
svc_expkey_hash(struct svc_expkey *item)
{
	int hash = item->ek_fsidtype;
	char * cp = (char*)item->ek_fsid;
	int len = key_len(item->ek_fsidtype);

	hash ^= hash_mem(cp, len, EXPKEY_HASHBITS);
	hash ^= hash_ptr(item->ek_client, EXPKEY_HASHBITS);
	hash &= EXPKEY_HASHMASK;
	return hash;
}

VISIBLE_IF_KUNIT struct svc_expkey *
svc_expkey_lookup(struct cache_detail *cd, struct svc_expkey *item)
{
	struct cache_head *ch;
	int hash = svc_expkey_hash(item);

	ch = sunrpc_cache_lookup_rcu(cd, &item->h, hash);
	if (ch)
		return container_of(ch, struct svc_expkey, h);
	else
		return NULL;
}

VISIBLE_IF_KUNIT struct svc_expkey *
svc_expkey_update(struct cache_detail *cd, struct svc_expkey *new,
		  struct svc_expkey *old)
{
	struct cache_head *ch;
	int hash = svc_expkey_hash(new);

	ch = sunrpc_cache_update(cd, &new->h, &old->h, hash);
	if (ch)
		return container_of(ch, struct svc_expkey, h);
	else
		return NULL;
}

/**
 * nfsd_nl_expkey_get_reqs_dumpit - dump pending expkey requests
 * @skb: reply buffer
 * @cb: netlink metadata and command arguments
 *
 * Walk the expkey cache's pending request list and create a netlink
 * message with a nested entry for each cache_request, containing the
 * seqno, client string, fsidtype and fsid.
 *
 * Uses cb->args[0] as a seqno cursor for dump continuation across
 * multiple netlink messages.
 *
 * Returns the size of the reply or a negative errno.
 */
int nfsd_nl_expkey_get_reqs_dumpit(struct sk_buff *skb,
				   struct netlink_callback *cb)
{
	struct nfsd_net *nn;
	struct cache_detail *cd;
	struct cache_head **items;
	u64 *seqnos;
	int cnt, i, emitted;
	void *hdr;
	int ret;

	nn = net_generic(sock_net(skb->sk), nfsd_net_id);

	mutex_lock(&nn->nfsd_mutex);

	cd = nn->svc_expkey_cache;
	if (!cd) {
		ret = -ENODEV;
		goto out_unlock;
	}

	cnt = sunrpc_cache_requests_count(cd);
	if (!cnt) {
		ret = 0;
		goto out_unlock;
	}

	items = kzalloc_objs(*items, cnt);
	seqnos = kcalloc(cnt, sizeof(*seqnos), GFP_KERNEL);
	if (!items || !seqnos) {
		ret = -ENOMEM;
		goto out_alloc;
	}

	cnt = sunrpc_cache_requests_snapshot(cd, items, seqnos, cnt,
					     cb->args[0]);
	if (!cnt) {
		ret = 0;
		goto out_alloc;
	}

	hdr = genlmsg_put(skb, NETLINK_CB(cb->skb).portid,
			  cb->nlh->nlmsg_seq, &nfsd_nl_family,
			  NLM_F_MULTI, NFSD_CMD_EXPKEY_GET_REQS);
	if (!hdr) {
		ret = -ENOBUFS;
		goto out_put;
	}

	emitted = 0;
	for (i = 0; i < cnt; i++) {
		struct svc_expkey *ek;
		struct nlattr *nest;

		ek = container_of(items[i], struct svc_expkey, h);

		nest = nla_nest_start(skb, NFSD_A_EXPKEY_REQS_REQUESTS);
		if (!nest)
			break;

		if (nla_put_u64_64bit(skb, NFSD_A_EXPKEY_SEQNO,
				      seqnos[i], 0) ||
		    nla_put_string(skb, NFSD_A_EXPKEY_CLIENT,
				   ek->ek_client->name) ||
		    nla_put_u8(skb, NFSD_A_EXPKEY_FSIDTYPE,
			       ek->ek_fsidtype) ||
		    nla_put(skb, NFSD_A_EXPKEY_FSID,
			    key_len(ek->ek_fsidtype), ek->ek_fsid)) {
			nla_nest_cancel(skb, nest);
			break;
		}

		nla_nest_end(skb, nest);
		cb->args[0] = seqnos[i];
		emitted++;
	}

	if (!emitted) {
		genlmsg_cancel(skb, hdr);
		ret = -EMSGSIZE;
		goto out_put;
	}

	genlmsg_end(skb, hdr);
	ret = skb->len;
out_put:
	for (i = 0; i < cnt; i++)
		cache_put(items[i], cd);
out_alloc:
	kfree(seqnos);
	kfree(items);
out_unlock:
	mutex_unlock(&nn->nfsd_mutex);
	return ret;
}

/**
 * nfsd_nl_parse_one_expkey - parse one expkey entry from netlink
 * @cd: cache_detail for the expkey cache
 * @attr: nested attribute containing expkey fields
 *
 * Parses one expkey entry from a netlink message and updates the
 * cache. Mirrors the logic in expkey_parse().
 *
 * Returns 0 on success or a negative errno.
 */
static int nfsd_nl_parse_one_expkey(struct cache_detail *cd,
				    struct nlattr *attr)
{
	struct nlattr *tb[NFSD_A_EXPKEY_PATH + 1];
	struct auth_domain *dom = NULL;
	struct svc_expkey key;
	struct svc_expkey *ek = NULL;
	struct timespec64 boot;
	int err;
	u8 fsidtype;
	int fsid_len;

	err = nla_parse_nested(tb, NFSD_A_EXPKEY_PATH, attr,
			       nfsd_expkey_nl_policy, NULL);
	if (err)
		return err;

	/* client (required) */
	if (!tb[NFSD_A_EXPKEY_CLIENT])
		return -EINVAL;

	dom = auth_domain_find(nla_data(tb[NFSD_A_EXPKEY_CLIENT]));
	if (!dom)
		return -ENOENT;

	/* fsidtype (required) */
	if (!tb[NFSD_A_EXPKEY_FSIDTYPE]) {
		err = -EINVAL;
		goto out_dom;
	}
	fsidtype = nla_get_u8(tb[NFSD_A_EXPKEY_FSIDTYPE]);
	if (key_len(fsidtype) == 0) {
		err = -EINVAL;
		goto out_dom;
	}

	/* fsid (required) */
	if (!tb[NFSD_A_EXPKEY_FSID]) {
		err = -EINVAL;
		goto out_dom;
	}
	fsid_len = nla_len(tb[NFSD_A_EXPKEY_FSID]);
	if (fsid_len != key_len(fsidtype)) {
		err = -EINVAL;
		goto out_dom;
	}

	/* expiry (required, wallclock seconds) */
	if (!tb[NFSD_A_EXPKEY_EXPIRY]) {
		err = -EINVAL;
		goto out_dom;
	}

	key.h.flags = 0;
	getboottime64(&boot);
	key.h.expiry_time = nla_get_u64(tb[NFSD_A_EXPKEY_EXPIRY]) -
			    boot.tv_sec;
	key.ek_client = dom;
	key.ek_fsidtype = fsidtype;
	memcpy(key.ek_fsid, nla_data(tb[NFSD_A_EXPKEY_FSID]), fsid_len);

	ek = svc_expkey_lookup(cd, &key);
	if (!ek) {
		err = -ENOMEM;
		goto out_dom;
	}

	if (tb[NFSD_A_EXPKEY_NEGATIVE]) {
		set_bit(CACHE_NEGATIVE, &key.h.flags);
		ek = svc_expkey_update(cd, &key, ek);
		if (ek)
			trace_nfsd_expkey_update(ek, NULL);
		else
			err = -ENOMEM;
	} else if (tb[NFSD_A_EXPKEY_PATH]) {
		err = kern_path(nla_data(tb[NFSD_A_EXPKEY_PATH]), 0,
				&key.ek_path);
		if (err)
			goto out_ek;
		ek = svc_expkey_update(cd, &key, ek);
		if (ek)
			trace_nfsd_expkey_update(ek,
					nla_data(tb[NFSD_A_EXPKEY_PATH]));
		else
			err = -ENOMEM;
		path_put(&key.ek_path);
	} else {
		err = -EINVAL;
		goto out_ek;
	}

	cache_flush();

out_ek:
	if (ek)
		cache_put(&ek->h, cd);
out_dom:
	auth_domain_put(dom);
	return err;
}

/**
 * nfsd_nl_expkey_set_reqs_doit - respond to expkey requests
 * @skb: reply buffer
 * @info: netlink metadata and command arguments
 *
 * Parse one or more expkey cache responses from userspace and
 * update the expkey cache accordingly.
 *
 * Returns 0 on success or a negative errno.
 */
int nfsd_nl_expkey_set_reqs_doit(struct sk_buff *skb,
				 struct genl_info *info)
{
	struct nfsd_net *nn;
	struct cache_detail *cd;
	const struct nlattr *attr;
	int rem, ret = 0;

	nn = net_generic(genl_info_net(info), nfsd_net_id);

	mutex_lock(&nn->nfsd_mutex);

	cd = nn->svc_expkey_cache;
	if (!cd) {
		ret = -ENODEV;
		goto out_unlock;
	}

	nlmsg_for_each_attr_type(attr, NFSD_A_EXPKEY_REQS_REQUESTS,
				 info->nlhdr, GENL_HDRLEN, rem) {
		ret = nfsd_nl_parse_one_expkey(cd, (struct nlattr *)attr);
		if (ret)
			break;
	}

out_unlock:
	mutex_unlock(&nn->nfsd_mutex);
	return ret;
}

#define	EXPORT_HASHBITS		8
#define	EXPORT_HASHMAX		(1<< EXPORT_HASHBITS)

static void nfsd4_fslocs_free(struct nfsd4_fs_locations *fsloc)
{
	struct nfsd4_fs_location *locations = fsloc->locations;
	int i;

	if (!locations)
		return;

	for (i = 0; i < fsloc->locations_count; i++) {
		kfree(locations[i].path);
		kfree(locations[i].hosts);
	}

	kfree(locations);
	fsloc->locations = NULL;
}

/* Drop export_stats that no export cache entry has used for this long */
#define EXPORT_STATS_IDLE_SECS	3600

static u64 export_stats_key(dev_t dev, u64 ino)
{
	return ((u64)dev << 32) ^ ino;
}

static bool export_stats_expired(const struct export_stats *stats,
				 time64_t now)
{
	return !stats->es_users &&
	       now - stats->es_idle_since > EXPORT_STATS_IDLE_SECS;
}

/*
 * Expired statistics never match: once the filesystem is gone, its
 * dev_t can be reused by a different one.
 */
static struct export_stats *export_stats_find(struct nfsd_net *nn, dev_t dev,
					      u64 ino, u32 gen,
					      const char *client, time64_t now)
{
	struct export_stats *stats;

	hash_for_each_possible(nn->export_stats_hash, stats, es_node,
			       export_stats_key(dev, ino))
		if (stats->es_dev == dev && stats->es_ino == ino &&
		    stats->es_gen == gen && !strcmp(stats->es_client, client) &&
		    !export_stats_expired(stats, now))
			return stats;
	return NULL;
}

static void export_stats_free(struct export_stats *stats)
{
	percpu_counter_destroy_many(stats->counter, EXP_STATS_COUNTERS_NUM);
	kfree(stats->es_client);
	kfree(stats);
}

static void export_stats_queue_reap(struct nfsd_net *nn)
{
	queue_delayed_work(system_dfl_wq, &nn->export_stats_reaper,
			   (EXPORT_STATS_IDLE_SECS + 1) * HZ);
}

/*
 * Free expired statistics. Re-arm while idle ones remain, because
 * export_stats_put() does not queue the work while it is pending.
 */
static void export_stats_reap(struct work_struct *work)
{
	struct nfsd_net *nn = container_of(to_delayed_work(work),
					   struct nfsd_net,
					   export_stats_reaper);
	time64_t now = ktime_get_seconds();
	struct export_stats *stats;
	struct hlist_node *tmp;
	HLIST_HEAD(expired);
	bool idle = false;
	int bkt;

	spin_lock_bh(&nn->export_stats_lock);
	hash_for_each_safe(nn->export_stats_hash, bkt, tmp, stats, es_node) {
		if (export_stats_expired(stats, now)) {
			hash_del(&stats->es_node);
			hlist_add_head(&stats->es_node, &expired);
		} else if (!stats->es_users) {
			idle = true;
		}
	}
	if (idle)
		export_stats_queue_reap(nn);
	spin_unlock_bh(&nn->export_stats_lock);

	hlist_for_each_entry_safe(stats, tmp, &expired, es_node) {
		hlist_del(&stats->es_node);
		export_stats_free(stats);
	}
}

/*
 * Return the statistics of the export root and client of @exp, with a
 * reference. Keying them on the root inode rather than on ex_path keeps
 * an unused export_stats from pinning the exported mount. Returns NULL
 * if getattr or memory allocation fails.
 */
static struct export_stats *export_stats_get(struct svc_export *exp)
{
	struct nfsd_net *nn = net_generic(exp->cd->net, nfsd_net_id);
	struct inode *inode = d_inode(exp->ex_path.dentry);
	const char *client = exp->ex_client->name;
	time64_t now = ktime_get_seconds();
	u32 gen = inode->i_generation;
	struct export_stats *stats, *new;
	struct kstat stat;
	dev_t dev;
	u64 ino;

	/*
	 * btrfs subvolumes share i_sb->s_dev, and a snapshot's root has the
	 * inode number and generation of its source. getattr reports a
	 * separate st_dev for each subvolume. The key is never shown to
	 * anyone, so skip the LSM check.
	 */
	if (vfs_getattr_nosec(&exp->ex_path, &stat, STATX_INO,
			      AT_STATX_DONT_SYNC))
		return NULL;
	dev = stat.dev;
	ino = stat.ino;

	spin_lock_bh(&nn->export_stats_lock);
	stats = export_stats_find(nn, dev, ino, gen, client, now);
	if (stats)
		stats->es_users++;
	spin_unlock_bh(&nn->export_stats_lock);
	if (stats)
		return stats;

	new = kzalloc_obj(*new);
	if (!new)
		return NULL;
	new->es_client = kstrdup(client, GFP_KERNEL);
	if (!new->es_client ||
	    percpu_counter_init_many(new->counter, 0, GFP_KERNEL,
				     EXP_STATS_COUNTERS_NUM)) {
		kfree(new->es_client);
		kfree(new);
		return NULL;
	}
	new->es_nn = nn;
	new->es_users = 1;
	new->es_dev = dev;
	new->es_ino = ino;
	new->es_gen = gen;
	new->start_time = now;

	spin_lock_bh(&nn->export_stats_lock);
	stats = export_stats_find(nn, dev, ino, gen, client, now);
	if (stats) {
		stats->es_users++;
	} else {
		hash_add(nn->export_stats_hash, &new->es_node,
			 export_stats_key(dev, ino));
		stats = new;
		new = NULL;
	}
	spin_unlock_bh(&nn->export_stats_lock);

	if (new)
		export_stats_free(new);
	return stats;
}

/* Called from an RCU callback */
static void export_stats_put(struct export_stats *stats)
{
	struct nfsd_net *nn;

	if (!stats)
		return;
	nn = stats->es_nn;
	spin_lock_bh(&nn->export_stats_lock);
	if (!--stats->es_users) {
		stats->es_idle_since = ktime_get_seconds();
		export_stats_queue_reap(nn);
	}
	spin_unlock_bh(&nn->export_stats_lock);
}

static s64 export_stats_sum(struct export_stats *stats, int counter)
{
	return stats ? percpu_counter_sum_positive(&stats->counter[counter]) : 0;
}

VISIBLE_IF_KUNIT void export_stats_shutdown(struct nfsd_net *nn)
{
	struct export_stats *stats;
	struct hlist_node *tmp;
	int bkt;

	/* Wait for svc_export_release() to drop its references */
	rcu_barrier();
	/* Only now, as those last puts can queue the reaper */
	cancel_delayed_work_sync(&nn->export_stats_reaper);
	hash_for_each_safe(nn->export_stats_hash, bkt, tmp, stats, es_node) {
		hash_del(&stats->es_node);
		if (WARN_ON_ONCE(stats->es_users))
			continue;
		export_stats_free(stats);
	}
}

#if IS_ENABLED(CONFIG_KUNIT)
/* What nfsd_export_init() sets up of an nfsd_net's export statistics. */
void export_stats_init(struct nfsd_net *nn)
{
	spin_lock_init(&nn->export_stats_lock);
	hash_init(nn->export_stats_hash);
	INIT_DELAYED_WORK(&nn->export_stats_reaper, export_stats_reap);
}
#endif

static void svc_export_release(struct rcu_head *rcu_head)
{
	struct svc_export *exp = container_of(rcu_head, struct svc_export,
			ex_rcu);

	nfsd4_fslocs_free(&exp->ex_fslocs);
	export_stats_put(exp->ex_stats);
	kfree(exp->ex_uuid);
	kfree(exp);
}

static void svc_export_put(struct kref *ref)
{
	struct svc_export *exp = container_of(ref, struct svc_export, h.ref);

	path_put(&exp->ex_path);
	auth_domain_put(exp->ex_client);
	call_rcu(&exp->ex_rcu, svc_export_release);
}

/**
 * nfsd_nl_svc_export_get_reqs_dumpit - dump pending svc_export requests
 * @skb: reply buffer
 * @cb: netlink metadata and command arguments
 *
 * Walk the svc_export cache's pending request list and create a netlink
 * message with a nested entry for each cache_request, containing the
 * seqno, client string, and path.
 *
 * Uses cb->args[0] as a seqno cursor for dump continuation across
 * multiple netlink messages.
 *
 * Returns the size of the reply or a negative errno.
 */
int nfsd_nl_svc_export_get_reqs_dumpit(struct sk_buff *skb,
				       struct netlink_callback *cb)
{
	struct nfsd_net *nn;
	struct cache_detail *cd;
	struct cache_head **items;
	u64 *seqnos;
	int cnt, i, emitted;
	char *pathbuf;
	void *hdr;
	int ret;

	nn = net_generic(sock_net(skb->sk), nfsd_net_id);

	mutex_lock(&nn->nfsd_mutex);

	cd = nn->svc_export_cache;
	if (!cd) {
		ret = -ENODEV;
		goto out_unlock;
	}

	cnt = sunrpc_cache_requests_count(cd);
	if (!cnt) {
		ret = 0;
		goto out_unlock;
	}

	items = kzalloc_objs(*items, cnt);
	seqnos = kcalloc(cnt, sizeof(*seqnos), GFP_KERNEL);
	pathbuf = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!items || !seqnos || !pathbuf) {
		ret = -ENOMEM;
		goto out_alloc;
	}

	cnt = sunrpc_cache_requests_snapshot(cd, items, seqnos, cnt,
					     cb->args[0]);
	if (!cnt) {
		ret = 0;
		goto out_alloc;
	}

	hdr = genlmsg_put(skb, NETLINK_CB(cb->skb).portid,
			  cb->nlh->nlmsg_seq, &nfsd_nl_family,
			  NLM_F_MULTI, NFSD_CMD_SVC_EXPORT_GET_REQS);
	if (!hdr) {
		ret = -ENOBUFS;
		goto out_put;
	}

	emitted = 0;
	for (i = 0; i < cnt; i++) {
		struct svc_export *exp;
		struct nlattr *nest;
		char *pth;

		exp = container_of(items[i], struct svc_export, h);

		pth = d_path(&exp->ex_path, pathbuf, PATH_MAX);
		if (IS_ERR(pth))
			continue;

		nest = nla_nest_start(skb,
				      NFSD_A_SVC_EXPORT_REQS_REQUESTS);
		if (!nest)
			break;

		if (nla_put_u64_64bit(skb, NFSD_A_SVC_EXPORT_SEQNO,
				      seqnos[i], 0) ||
		    nla_put_string(skb, NFSD_A_SVC_EXPORT_CLIENT,
				   exp->ex_client->name) ||
		    nla_put_string(skb, NFSD_A_SVC_EXPORT_PATH, pth)) {
			nla_nest_cancel(skb, nest);
			break;
		}

		nla_nest_end(skb, nest);
		cb->args[0] = seqnos[i];
		emitted++;
	}

	if (!emitted) {
		genlmsg_cancel(skb, hdr);
		ret = -EMSGSIZE;
		goto out_put;
	}

	genlmsg_end(skb, hdr);
	ret = skb->len;
out_put:
	for (i = 0; i < cnt; i++)
		cache_put(items[i], cd);
out_alloc:
	kfree(pathbuf);
	kfree(seqnos);
	kfree(items);
out_unlock:
	mutex_unlock(&nn->nfsd_mutex);
	return ret;
}

/**
 * nfsd_nl_parse_fslocations - parse fslocations from netlink
 * @attr: NFSD_A_SVC_EXPORT_FSLOCATIONS nested attribute
 * @fsloc: fslocations struct to fill in
 *
 * Returns 0 on success or a negative errno.
 */
static int nfsd_nl_parse_fslocations(struct nlattr *attr,
				     struct nfsd4_fs_locations *fsloc)
{
	struct nlattr *loc_attr;
	int rem, count = 0;
	int err;

	if (fsloc->locations)
		return -EINVAL;

	/* Count locations first */
	nla_for_each_nested_type(loc_attr, NFSD_A_FSLOCATIONS_LOCATION,
				 attr, rem)
		count++;

	if (count > MAX_FS_LOCATIONS)
		return -EINVAL;
	if (!count)
		return 0;

	fsloc->locations = kzalloc_objs(struct nfsd4_fs_location, count);
	if (!fsloc->locations)
		return -ENOMEM;

	nla_for_each_nested_type(loc_attr, NFSD_A_FSLOCATIONS_LOCATION,
				 attr, rem) {
		struct nlattr *tb[NFSD_A_FSLOCATION_PATH + 1];
		struct nfsd4_fs_location *loc;

		err = nla_parse_nested(tb, NFSD_A_FSLOCATION_PATH, loc_attr,
				       nfsd_fslocation_nl_policy, NULL);
		if (err)
			goto out_free;

		if (!tb[NFSD_A_FSLOCATION_HOST] ||
		    !tb[NFSD_A_FSLOCATION_PATH]) {
			err = -EINVAL;
			goto out_free;
		}

		loc = &fsloc->locations[fsloc->locations_count++];
		loc->hosts = kstrdup(nla_data(tb[NFSD_A_FSLOCATION_HOST]),
				     GFP_KERNEL);
		loc->path = kstrdup(nla_data(tb[NFSD_A_FSLOCATION_PATH]),
				    GFP_KERNEL);
		if (!loc->hosts || !loc->path) {
			err = -ENOMEM;
			goto out_free;
		}
	}

	return 0;
out_free:
	nfsd4_fslocs_free(fsloc);
	return err;
}

#if !IS_ENABLED(CONFIG_KUNIT)
static struct svc_export *svc_export_update(struct svc_export *new,
					    struct svc_export *old);
static struct svc_export *svc_export_lookup(struct svc_export *);
#endif
static int check_export(const struct path *path, int *flags,
			unsigned char *uuid);

/**
 * nfsd_nl_parse_one_export - parse one svc_export entry from a netlink message
 * @cd: cache_detail for the svc_export cache
 * @attr: nested attribute containing svc-export fields
 *
 * Parses one svc-export entry from a netlink message and updates the
 * cache. Mirrors the logic in svc_export_parse().
 *
 * Returns 0 on success or a negative errno.
 */
static int nfsd_nl_parse_one_export(struct cache_detail *cd,
				    struct nlattr *attr)
{
	struct nlattr *tb[NFSD_A_SVC_EXPORT_WRITE_IO + 1];
	struct auth_domain *dom = NULL;
	struct svc_export exp = {}, *expp;
	struct nlattr *secinfo_attr;
	struct timespec64 boot;
	int err, rem;

	err = nla_parse_nested(tb, NFSD_A_SVC_EXPORT_WRITE_IO, attr,
			       nfsd_svc_export_nl_policy, NULL);
	if (err)
		return err;

	/* client (required) */
	if (!tb[NFSD_A_SVC_EXPORT_CLIENT])
		return -EINVAL;

	dom = auth_domain_find(nla_data(tb[NFSD_A_SVC_EXPORT_CLIENT]));
	if (!dom)
		return -ENOENT;

	/* path (required) */
	if (!tb[NFSD_A_SVC_EXPORT_PATH]) {
		err = -EINVAL;
		goto out_dom;
	}

	err = kern_path(nla_data(tb[NFSD_A_SVC_EXPORT_PATH]), 0,
			&exp.ex_path);
	if (err)
		goto out_dom;

	exp.ex_client = dom;
	exp.cd = cd;
	exp.ex_devid_map = NULL;
	exp.ex_xprtsec_modes = NFSEXP_XPRTSEC_ALL;
	exp.ex_read_io = NFSD_IO_DEFAULT;
	exp.ex_write_io = NFSD_IO_DEFAULT;

	/* expiry (required, wallclock seconds) */
	if (!tb[NFSD_A_SVC_EXPORT_EXPIRY]) {
		err = -EINVAL;
		goto out_path;
	}
	getboottime64(&boot);
	exp.h.expiry_time = nla_get_u64(tb[NFSD_A_SVC_EXPORT_EXPIRY]) -
			    boot.tv_sec;

	if (tb[NFSD_A_SVC_EXPORT_NEGATIVE]) {
		set_bit(CACHE_NEGATIVE, &exp.h.flags);
	} else {
		/* flags */
		if (tb[NFSD_A_SVC_EXPORT_FLAGS])
			exp.ex_flags = nla_get_u32(tb[NFSD_A_SVC_EXPORT_FLAGS]);

		/* anon uid */
		if (tb[NFSD_A_SVC_EXPORT_ANON_UID]) {
			u32 uid = nla_get_u32(tb[NFSD_A_SVC_EXPORT_ANON_UID]);

			exp.ex_anon_uid = make_kuid(current_user_ns(), uid);
		}

		/* anon gid */
		if (tb[NFSD_A_SVC_EXPORT_ANON_GID]) {
			u32 gid = nla_get_u32(tb[NFSD_A_SVC_EXPORT_ANON_GID]);

			exp.ex_anon_gid = make_kgid(current_user_ns(), gid);
		}

		/* fsid */
		if (tb[NFSD_A_SVC_EXPORT_FSID])
			exp.ex_fsid = nla_get_s32(tb[NFSD_A_SVC_EXPORT_FSID]);

		/* fslocations */
		if (tb[NFSD_A_SVC_EXPORT_FSLOCATIONS]) {
			struct nlattr *fsl = tb[NFSD_A_SVC_EXPORT_FSLOCATIONS];

			err = nfsd_nl_parse_fslocations(fsl,
							&exp.ex_fslocs);
			if (err)
				goto out_path;
		}

		/* uuid */
		if (tb[NFSD_A_SVC_EXPORT_UUID]) {
			if (nla_len(tb[NFSD_A_SVC_EXPORT_UUID]) !=
			    EX_UUID_LEN) {
				err = -EINVAL;
				goto out_fslocs;
			}
			exp.ex_uuid = kmemdup(nla_data(tb[NFSD_A_SVC_EXPORT_UUID]),
					      EX_UUID_LEN, GFP_KERNEL);
			if (!exp.ex_uuid) {
				err = -ENOMEM;
				goto out_fslocs;
			}
		}

		/* secinfo (multi-attr) */
		nla_for_each_nested_type(secinfo_attr,
					 NFSD_A_SVC_EXPORT_SECINFO,
					 attr, rem) {
			struct nlattr *ftb[NFSD_A_AUTH_FLAVOR_FLAGS + 1];
			struct exp_flavor_info *f;

			if (exp.ex_nflavors >= MAX_SECINFO_LIST) {
				err = -EINVAL;
				goto out_uuid;
			}

			err = nla_parse_nested(ftb,
					       NFSD_A_AUTH_FLAVOR_FLAGS,
					       secinfo_attr,
					       nfsd_auth_flavor_nl_policy,
					       NULL);
			if (err)
				goto out_uuid;

			f = &exp.ex_flavors[exp.ex_nflavors++];

			if (ftb[NFSD_A_AUTH_FLAVOR_PSEUDOFLAVOR])
				f->pseudoflavor = nla_get_u32(ftb[NFSD_A_AUTH_FLAVOR_PSEUDOFLAVOR]);

			if (ftb[NFSD_A_AUTH_FLAVOR_FLAGS])
				f->flags = nla_get_u32(ftb[NFSD_A_AUTH_FLAVOR_FLAGS]);

			/* Only some flags are allowed to differ between flavors: */
			if (~NFSEXP_SECINFO_FLAGS & (f->flags ^ exp.ex_flags)) {
				err = -EINVAL;
				goto out_uuid;
			}
		}

		/* xprtsec (multi-attr u32) */
		if (tb[NFSD_A_SVC_EXPORT_XPRTSEC]) {
			struct nlattr *xp_attr;

			exp.ex_xprtsec_modes = 0;
			nla_for_each_nested_type(xp_attr,
						 NFSD_A_SVC_EXPORT_XPRTSEC,
						 attr, rem) {
				u32 mode = nla_get_u32(xp_attr);

				if (mode > NFSEXP_XPRTSEC_MTLS) {
					err = -EINVAL;
					goto out_uuid;
				}
				exp.ex_xprtsec_modes |= mode;
			}
		}

		/* read-io / write-io (optional u32) */
		if (tb[NFSD_A_SVC_EXPORT_READ_IO])
			exp.ex_read_io = nla_get_u32(tb[NFSD_A_SVC_EXPORT_READ_IO]);
		if (tb[NFSD_A_SVC_EXPORT_WRITE_IO])
			exp.ex_write_io = nla_get_u32(tb[NFSD_A_SVC_EXPORT_WRITE_IO]);

		err = check_export(&exp.ex_path, &exp.ex_flags,
				   exp.ex_uuid);
		if (err)
			goto out_uuid;

		if (exp.h.expiry_time < seconds_since_boot())
			goto out_uuid;

		err = -EINVAL;
		if (!uid_valid(exp.ex_anon_uid))
			goto out_uuid;
		if (!gid_valid(exp.ex_anon_gid))
			goto out_uuid;
		err = 0;

		if (exp.ex_flags & NFSEXP_PNFS)
			nfsd4_setup_layout_type(&exp);
	}

	expp = svc_export_lookup(&exp);
	if (!expp) {
		err = -ENOMEM;
		goto out_uuid;
	}
	expp = svc_export_update(&exp, expp);
	if (expp) {
		trace_nfsd_export_update(expp);
		cache_flush();
		exp_put(expp);
	} else {
		err = -ENOMEM;
	}

out_uuid:
	kfree(exp.ex_uuid);
out_fslocs:
	nfsd4_fslocs_free(&exp.ex_fslocs);
out_path:
	path_put(&exp.ex_path);
out_dom:
	auth_domain_put(dom);
	return err;
}

/**
 * nfsd_nl_svc_export_set_reqs_doit - respond to svc_export requests
 * @skb: reply buffer
 * @info: netlink metadata and command arguments
 *
 * Parse one or more svc_export cache responses from userspace and
 * update the export cache accordingly.
 *
 * Returns 0 on success or a negative errno.
 */
int nfsd_nl_svc_export_set_reqs_doit(struct sk_buff *skb,
				     struct genl_info *info)
{
	struct nfsd_net *nn;
	struct cache_detail *cd;
	const struct nlattr *attr;
	int rem, ret = 0;

	nn = net_generic(genl_info_net(info), nfsd_net_id);

	mutex_lock(&nn->nfsd_mutex);

	cd = nn->svc_export_cache;
	if (!cd) {
		ret = -ENODEV;
		goto out_unlock;
	}

	nlmsg_for_each_attr_type(attr, NFSD_A_SVC_EXPORT_REQS_REQUESTS,
				 info->nlhdr, GENL_HDRLEN, rem) {
		ret = nfsd_nl_parse_one_export(cd, (struct nlattr *)attr);
		if (ret)
			break;
	}

out_unlock:
	mutex_unlock(&nn->nfsd_mutex);
	return ret;
}

static int svc_export_upcall(struct cache_detail *cd, struct cache_head *h)
{
	return sunrpc_cache_upcall(cd, h);
}

static int svc_export_notify(struct cache_detail *cd, struct cache_head *h)
{
	return nfsd_cache_notify(cd, h, NFSD_CACHE_TYPE_SVC_EXPORT);
}

static void svc_export_request(struct cache_detail *cd,
			       struct cache_head *h,
			       char **bpp, int *blen)
{
	/*  client path */
	struct svc_export *exp = container_of(h, struct svc_export, h);
	char *pth;

	qword_add(bpp, blen, exp->ex_client->name);
	pth = d_path(&exp->ex_path, *bpp, *blen);
	if (IS_ERR(pth)) {
		/* is this correct? */
		(*bpp)[0] = '\n';
		return;
	}
	qword_add(bpp, blen, pth);
	(*bpp)[-1] = '\n';
}

static int check_export(const struct path *path, int *flags, unsigned char *uuid)
{
	struct inode *inode = d_inode(path->dentry);

	/*
	 * We currently export only dirs, regular files, and (for v4
	 * pseudoroot) symlinks.
	 */
	if (!S_ISDIR(inode->i_mode) &&
	    !S_ISLNK(inode->i_mode) &&
	    !S_ISREG(inode->i_mode))
		return -ENOTDIR;

	/*
	 * Mountd should never pass down a writeable V4ROOT export, but,
	 * just to make sure:
	 */
	if (*flags & NFSEXP_V4ROOT)
		*flags |= NFSEXP_READONLY;

	/* There are two requirements on a filesystem to be exportable.
	 * 1:  We must be able to identify the filesystem from a number.
	 *       either a device number (so FS_REQUIRES_DEV needed)
	 *       or an FSID number (so NFSEXP_FSID or ->uuid is needed).
	 * 2:  We must be able to find an inode from a filehandle.
	 *       This means that s_export_op must be set and comply with
	 *       the requirements for remote filesystem export.
	 * 3: We must not currently be on an idmapped mount.
	 */
	if (!(inode->i_sb->s_type->fs_flags & FS_REQUIRES_DEV) &&
	    !(*flags & NFSEXP_FSID) &&
	    uuid == NULL) {
		dprintk("exp_export: export of non-dev fs without fsid\n");
		return -EINVAL;
	}

	if (!exportfs_may_export(inode->i_sb->s_export_op)) {
		dprintk("exp_export: export of invalid fs type (%s).\n",
			inode->i_sb->s_type->name);
		return -EINVAL;
	}

	if (is_idmapped_mnt(path->mnt)) {
		dprintk("exp_export: export of idmapped mounts not yet supported.\n");
		return -EINVAL;
	}

	if (inode->i_sb->s_export_op->flags & EXPORT_OP_NOSUBTREECHK &&
	    !(*flags & NFSEXP_NOSUBTREECHECK)) {
		dprintk("%s: %s does not support subtree checking!\n",
			__func__, inode->i_sb->s_type->name);
		return -EINVAL;
	}
	return 0;
}

#ifdef CONFIG_NFSD_V4

static int
fsloc_parse(char **mesg, char *buf, struct nfsd4_fs_locations *fsloc)
{
	int len;
	int migrated, i, err;

	/* more than one fsloc */
	if (fsloc->locations)
		return -EINVAL;

	/* listsize */
	err = get_uint(mesg, &fsloc->locations_count);
	if (err)
		return err;
	if (fsloc->locations_count > MAX_FS_LOCATIONS)
		return -EINVAL;
	if (fsloc->locations_count == 0)
		return 0;

	fsloc->locations = kzalloc_objs(struct nfsd4_fs_location,
					fsloc->locations_count);
	if (!fsloc->locations)
		return -ENOMEM;
	for (i=0; i < fsloc->locations_count; i++) {
		/* colon separated host list */
		err = -EINVAL;
		len = qword_get(mesg, buf, PAGE_SIZE);
		if (len <= 0)
			goto out_free_all;
		err = -ENOMEM;
		fsloc->locations[i].hosts = kstrdup(buf, GFP_KERNEL);
		if (!fsloc->locations[i].hosts)
			goto out_free_all;
		err = -EINVAL;
		/* slash separated path component list */
		len = qword_get(mesg, buf, PAGE_SIZE);
		if (len <= 0)
			goto out_free_all;
		err = -ENOMEM;
		fsloc->locations[i].path = kstrdup(buf, GFP_KERNEL);
		if (!fsloc->locations[i].path)
			goto out_free_all;
	}
	/* migrated */
	err = get_int(mesg, &migrated);
	if (err)
		goto out_free_all;
	err = -EINVAL;
	if (migrated < 0 || migrated > 1)
		goto out_free_all;
	fsloc->migrated = migrated;
	return 0;
out_free_all:
	nfsd4_fslocs_free(fsloc);
	return err;
}

static int secinfo_parse(char **mesg, char *buf, struct svc_export *exp)
{
	struct exp_flavor_info *f;
	u32 listsize;
	int err;

	/* more than one secinfo */
	if (exp->ex_nflavors)
		return -EINVAL;

	err = get_uint(mesg, &listsize);
	if (err)
		return err;
	if (listsize > MAX_SECINFO_LIST)
		return -EINVAL;

	for (f = exp->ex_flavors; f < exp->ex_flavors + listsize; f++) {
		err = get_uint(mesg, &f->pseudoflavor);
		if (err)
			return err;
		/*
		 * XXX: It would be nice to also check whether this
		 * pseudoflavor is supported, so we can discover the
		 * problem at export time instead of when a client fails
		 * to authenticate.
		 */
		err = get_uint(mesg, &f->flags);
		if (err)
			return err;
		/* Only some flags are allowed to differ between flavors: */
		if (~NFSEXP_SECINFO_FLAGS & (f->flags ^ exp->ex_flags))
			return -EINVAL;
	}
	exp->ex_nflavors = listsize;
	return 0;
}

#else /* CONFIG_NFSD_V4 */
static inline int
fsloc_parse(char **mesg, char *buf, struct nfsd4_fs_locations *fsloc){return 0;}
static inline int
secinfo_parse(char **mesg, char *buf, struct svc_export *exp) { return 0; }
#endif

static int xprtsec_parse(char **mesg, char *buf, struct svc_export *exp)
{
	unsigned int i, mode, listsize;
	int err;

	err = get_uint(mesg, &listsize);
	if (err)
		return err;
	if (listsize > NFSEXP_XPRTSEC_NUM)
		return -EINVAL;

	exp->ex_xprtsec_modes = 0;
	for (i = 0; i < listsize; i++) {
		err = get_uint(mesg, &mode);
		if (err)
			return err;
		if (mode > NFSEXP_XPRTSEC_MTLS)
			return -EINVAL;
		exp->ex_xprtsec_modes |= mode;
	}
	return 0;
}

static inline int
nfsd_uuid_parse(char **mesg, char *buf, unsigned char **puuid)
{
	int len;

	/* more than one uuid */
	if (*puuid)
		return -EINVAL;

	/* expect a 16 byte uuid encoded as \xXXXX... */
	len = qword_get(mesg, buf, PAGE_SIZE);
	if (len != EX_UUID_LEN)
		return -EINVAL;

	*puuid = kmemdup(buf, EX_UUID_LEN, GFP_KERNEL);
	if (*puuid == NULL)
		return -ENOMEM;

	return 0;
}

static int svc_export_parse(struct cache_detail *cd, char *mesg, int mlen)
{
	/* client path expiry [flags anonuid anongid fsid] */
	char *buf;
	int err;
	struct auth_domain *dom = NULL;
	struct svc_export exp = {}, *expp;
	int an_int;

	if (mesg[mlen-1] != '\n')
		return -EINVAL;
	mesg[mlen-1] = 0;

	buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	/* client */
	err = -EINVAL;
	if (qword_get(&mesg, buf, PAGE_SIZE) <= 0)
		goto out;

	err = -ENOENT;
	dom = auth_domain_find(buf);
	if (!dom)
		goto out;

	/* path */
	err = -EINVAL;
	if (qword_get(&mesg, buf, PAGE_SIZE) <= 0)
		goto out1;

	err = kern_path(buf, 0, &exp.ex_path);
	if (err)
		goto out1;

	exp.ex_client = dom;
	exp.cd = cd;
	exp.ex_devid_map = NULL;
	exp.ex_xprtsec_modes = NFSEXP_XPRTSEC_ALL;
	exp.ex_read_io = NFSD_IO_DEFAULT;
	exp.ex_write_io = NFSD_IO_DEFAULT;

	/* expiry */
	err = get_expiry(&mesg, &exp.h.expiry_time);
	if (err)
		goto out3;

	/* flags */
	err = get_int(&mesg, &an_int);
	if (err == -ENOENT) {
		err = 0;
		set_bit(CACHE_NEGATIVE, &exp.h.flags);
	} else {
		if (err || an_int < 0)
			goto out3;
		exp.ex_flags= an_int;

		/* anon uid */
		err = get_int(&mesg, &an_int);
		if (err)
			goto out3;
		exp.ex_anon_uid= make_kuid(current_user_ns(), an_int);

		/* anon gid */
		err = get_int(&mesg, &an_int);
		if (err)
			goto out3;
		exp.ex_anon_gid= make_kgid(current_user_ns(), an_int);

		/* fsid */
		err = get_int(&mesg, &an_int);
		if (err)
			goto out3;
		exp.ex_fsid = an_int;

		while (qword_get(&mesg, buf, PAGE_SIZE) > 0) {
			if (strcmp(buf, "fsloc") == 0)
				err = fsloc_parse(&mesg, buf, &exp.ex_fslocs);
			else if (strcmp(buf, "uuid") == 0)
				err = nfsd_uuid_parse(&mesg, buf, &exp.ex_uuid);
			else if (strcmp(buf, "secinfo") == 0)
				err = secinfo_parse(&mesg, buf, &exp);
			else if (strcmp(buf, "xprtsec") == 0)
				err = xprtsec_parse(&mesg, buf, &exp);
			else
				/* quietly ignore unknown words and anything
				 * following. Newer user-space can try to set
				 * new values, then see what the result was.
				 */
				break;
			if (err)
				goto out4;
		}

		err = check_export(&exp.ex_path, &exp.ex_flags, exp.ex_uuid);
		if (err)
			goto out4;

		/*
		 * No point caching this if it would immediately expire.
		 * Also, this protects exportfs's dummy export from the
		 * anon_uid/anon_gid checks:
		 */
		if (exp.h.expiry_time < seconds_since_boot())
			goto out4;
		/*
		 * For some reason exportfs has been passing down an
		 * invalid (-1) uid & gid on the "dummy" export which it
		 * uses to test export support.  To make sure exportfs
		 * sees errors from check_export we therefore need to
		 * delay these checks till after check_export:
		 */
		err = -EINVAL;
		if (!uid_valid(exp.ex_anon_uid))
			goto out4;
		if (!gid_valid(exp.ex_anon_gid))
			goto out4;
		err = 0;

		if (exp.ex_flags & NFSEXP_PNFS)
			nfsd4_setup_layout_type(&exp);
	}

	expp = svc_export_lookup(&exp);
	if (!expp) {
		err = -ENOMEM;
		goto out4;
	}
	expp = svc_export_update(&exp, expp);
	if (expp) {
		trace_nfsd_export_update(expp);
		cache_flush();
		exp_put(expp);
	} else
		err = -ENOMEM;
out4:
	nfsd4_fslocs_free(&exp.ex_fslocs);
	kfree(exp.ex_uuid);
out3:
	path_put(&exp.ex_path);
out1:
	auth_domain_put(dom);
out:
	kfree(buf);
	return err;
}

static void exp_flags(struct seq_file *m, int flag, int fsid,
		kuid_t anonu, kgid_t anong, struct nfsd4_fs_locations *fslocs);
static void show_secinfo(struct seq_file *m, struct svc_export *exp);

static int is_export_stats_file(struct seq_file *m)
{
	/*
	 * The export_stats file uses the same ops as the exports file.
	 * We use the file's name to determine the reported info per export.
	 * There is no rename in nsfdfs, so d_name.name is stable.
	 */
	return !strcmp(m->file->f_path.dentry->d_name.name, "export_stats");
}

static const char * const nfsd_io_mode_names[] = {
	[NFSD_IO_BUFFERED]	= "buffered",
	[NFSD_IO_DONTCACHE]	= "dontcache",
	[NFSD_IO_DIRECT]	= "direct",
};

static int svc_export_show(struct seq_file *m,
			   struct cache_detail *cd,
			   struct cache_head *h)
{
	struct svc_export *exp;
	bool export_stats = is_export_stats_file(m);

	if (h == NULL) {
		if (export_stats)
			seq_puts(m, "#path domain start-time\n#\tstats\n");
		else
			seq_puts(m, "#path domain(flags)\n");
		return 0;
	}
	exp = container_of(h, struct svc_export, h);
	seq_path(m, &exp->ex_path, " \t\n\\");
	seq_putc(m, '\t');
	seq_escape(m, exp->ex_client->name, " \t\n\\");
	if (export_stats) {
		struct export_stats *stats = exp->ex_stats;

		seq_printf(m, "\t%lld\n", stats ? stats->start_time : 0);
		seq_printf(m, "\tfh_stale: %lld\n",
			   export_stats_sum(stats, EXP_STATS_FH_STALE));
		seq_printf(m, "\tio_read: %lld\n",
			   export_stats_sum(stats, EXP_STATS_IO_READ));
		seq_printf(m, "\tio_write: %lld\n",
			   export_stats_sum(stats, EXP_STATS_IO_WRITE));
		if (IS_ENABLED(CONFIG_TASK_IO_ACCOUNTING))
			seq_printf(m, "\tio_read_storage: %lld\n",
				   export_stats_sum(stats,
						    EXP_STATS_IO_READ_STORAGE));
		seq_putc(m, '\n');
		return 0;
	}
	seq_putc(m, '(');
	if (test_bit(CACHE_VALID, &h->flags) &&
	    !test_bit(CACHE_NEGATIVE, &h->flags)) {
		exp_flags(m, exp->ex_flags, exp->ex_fsid,
			  exp->ex_anon_uid, exp->ex_anon_gid, &exp->ex_fslocs);
		if (exp->ex_read_io != NFSD_IO_DEFAULT)
			seq_printf(m, ",read_io=%s",
				   nfsd_io_mode_names[exp->ex_read_io]);
		if (exp->ex_write_io != NFSD_IO_DEFAULT)
			seq_printf(m, ",write_io=%s",
				   nfsd_io_mode_names[exp->ex_write_io]);
		if (exp->ex_uuid) {
			int i;
			seq_puts(m, ",uuid=");
			for (i = 0; i < EX_UUID_LEN; i++) {
				if ((i&3) == 0 && i)
					seq_putc(m, ':');
				seq_printf(m, "%02x", exp->ex_uuid[i]);
			}
		}
		show_secinfo(m, exp);
	}
	seq_puts(m, ")\n");
	return 0;
}
static int svc_export_match(struct cache_head *a, struct cache_head *b)
{
	struct svc_export *orig = container_of(a, struct svc_export, h);
	struct svc_export *new = container_of(b, struct svc_export, h);
	return orig->ex_client == new->ex_client &&
		path_equal(&orig->ex_path, &new->ex_path);
}

static void svc_export_init(struct cache_head *cnew, struct cache_head *citem)
{
	struct svc_export *new = container_of(cnew, struct svc_export, h);
	struct svc_export *item = container_of(citem, struct svc_export, h);

	kref_get(&item->ex_client->ref);
	new->ex_client = item->ex_client;
	new->ex_path = item->ex_path;
	path_get(&item->ex_path);
	new->ex_fslocs.locations = NULL;
	new->ex_fslocs.locations_count = 0;
	new->ex_fslocs.migrated = 0;
	new->ex_layout_types = 0;
	new->ex_uuid = NULL;
	new->cd = item->cd;
	new->ex_stats = export_stats_get(new);
}

static void export_update(struct cache_head *cnew, struct cache_head *citem)
{
	struct svc_export *new = container_of(cnew, struct svc_export, h);
	struct svc_export *item = container_of(citem, struct svc_export, h);
	int i;

	new->ex_flags = item->ex_flags;
	new->ex_anon_uid = item->ex_anon_uid;
	new->ex_anon_gid = item->ex_anon_gid;
	new->ex_fsid = item->ex_fsid;
	new->ex_devid_map = item->ex_devid_map;
	item->ex_devid_map = NULL;
	new->ex_uuid = item->ex_uuid;
	item->ex_uuid = NULL;
	new->ex_fslocs.locations = item->ex_fslocs.locations;
	item->ex_fslocs.locations = NULL;
	new->ex_fslocs.locations_count = item->ex_fslocs.locations_count;
	item->ex_fslocs.locations_count = 0;
	new->ex_fslocs.migrated = item->ex_fslocs.migrated;
	item->ex_fslocs.migrated = 0;
	new->ex_layout_types = item->ex_layout_types;
	new->ex_nflavors = item->ex_nflavors;
	for (i = 0; i < MAX_SECINFO_LIST; i++) {
		new->ex_flavors[i] = item->ex_flavors[i];
	}
	new->ex_xprtsec_modes = item->ex_xprtsec_modes;
	new->ex_read_io = item->ex_read_io;
	new->ex_write_io = item->ex_write_io;
}

static struct cache_head *svc_export_alloc(void)
{
	struct svc_export *i = kmalloc_obj(*i);
	if (!i)
		return NULL;

	/* svc_export_init() attaches the shared statistics */
	i->ex_stats = NULL;
	return &i->h;
}

VISIBLE_IF_KUNIT const struct cache_detail svc_export_cache_template = {
	.owner		= THIS_MODULE,
	.hash_size	= EXPORT_HASHMAX,
	.name		= "nfsd.export",
	.cache_put	= svc_export_put,
	.cache_upcall	= svc_export_upcall,
	.cache_notify	= svc_export_notify,
	.cache_request	= svc_export_request,
	.cache_parse	= svc_export_parse,
	.cache_show	= svc_export_show,
	.match		= svc_export_match,
	.init		= svc_export_init,
	.update		= export_update,
	.alloc		= svc_export_alloc,
	.flush		= svc_export_flush,
};

static int
svc_export_hash(struct svc_export *exp)
{
	int hash;

	hash = hash_ptr(exp->ex_client, EXPORT_HASHBITS);
	hash ^= hash_ptr(exp->ex_path.dentry, EXPORT_HASHBITS);
	hash ^= hash_ptr(exp->ex_path.mnt, EXPORT_HASHBITS);
	return hash;
}

VISIBLE_IF_KUNIT struct svc_export *
svc_export_lookup(struct svc_export *exp)
{
	struct cache_head *ch;
	int hash = svc_export_hash(exp);

	ch = sunrpc_cache_lookup_rcu(exp->cd, &exp->h, hash);
	if (ch)
		return container_of(ch, struct svc_export, h);
	else
		return NULL;
}

VISIBLE_IF_KUNIT struct svc_export *
svc_export_update(struct svc_export *new, struct svc_export *old)
{
	struct cache_head *ch;
	int hash = svc_export_hash(old);

	ch = sunrpc_cache_update(old->cd, &new->h, &old->h, hash);
	if (ch)
		return container_of(ch, struct svc_export, h);
	else
		return NULL;
}


static struct svc_expkey *
exp_find_key(struct cache_detail *cd, struct auth_domain *clp, int fsid_type,
	     u32 *fsidv, struct cache_req *reqp)
{
	struct svc_expkey key, *ek;
	int err;
	
	if (!clp)
		return ERR_PTR(-ENOENT);

	key.ek_client = clp;
	key.ek_fsidtype = fsid_type;
	memcpy(key.ek_fsid, fsidv, key_len(fsid_type));

	ek = svc_expkey_lookup(cd, &key);
	if (ek == NULL)
		return ERR_PTR(-ENOMEM);
	err = cache_check(cd, &ek->h, reqp);
	if (err) {
		trace_nfsd_exp_find_key(&key, err);
		return ERR_PTR(err);
	}
	return ek;
}

static struct svc_export *
exp_get_by_name(struct cache_detail *cd, struct auth_domain *clp,
		const struct path *path, struct cache_req *reqp)
{
	struct svc_export *exp, key;
	int err;

	if (!clp)
		return ERR_PTR(-ENOENT);

	key.ex_client = clp;
	key.ex_path = *path;
	key.cd = cd;

	exp = svc_export_lookup(&key);
	if (exp == NULL)
		return ERR_PTR(-ENOMEM);
	err = cache_check(cd, &exp->h, reqp);
	if (err) {
		trace_nfsd_exp_get_by_name(&key, err);
		return ERR_PTR(err);
	}
	return exp;
}

/*
 * Find the export entry for a given dentry.
 */
static struct svc_export *
exp_parent(struct cache_detail *cd, struct auth_domain *clp, struct path *path)
{
	struct dentry *saved = dget(path->dentry);
	struct svc_export *exp = exp_get_by_name(cd, clp, path, NULL);

	while (PTR_ERR(exp) == -ENOENT && !IS_ROOT(path->dentry)) {
		struct dentry *parent = dget_parent(path->dentry);
		dput(path->dentry);
		path->dentry = parent;
		exp = exp_get_by_name(cd, clp, path, NULL);
	}
	dput(path->dentry);
	path->dentry = saved;
	return exp;
}



/*
 * Obtain the root fh on behalf of a client.
 * This could be done in user space, but I feel that it adds some safety
 * since its harder to fool a kernel module than a user space program.
 */
int
exp_rootfh(struct net *net, struct auth_domain *clp, char *name,
	   struct knfsd_fh *f, int maxsize)
{
	struct svc_export	*exp;
	struct path		path;
	struct inode		*inode __maybe_unused;
	struct svc_fh		fh;
	int			err;
	struct nfsd_net		*nn = net_generic(net, nfsd_net_id);
	struct cache_detail	*cd = nn->svc_export_cache;

	err = -EPERM;
	/* NB: we probably ought to check that it's NUL-terminated */
	if (kern_path(name, 0, &path)) {
		printk("nfsd: exp_rootfh path not found %s", name);
		return err;
	}
	inode = d_inode(path.dentry);

	dprintk("nfsd: exp_rootfh(%s [%p] %s:%s/%llu)\n",
		 name, path.dentry, clp->name,
		 inode->i_sb->s_id, inode->i_ino);
	exp = exp_parent(cd, clp, &path);
	if (IS_ERR(exp)) {
		err = PTR_ERR(exp);
		goto out;
	}

	/*
	 * fh must be initialized before calling fh_compose
	 */
	fh_init(&fh, maxsize);
	if (fh_compose(&fh, exp, path.dentry, NULL))
		err = -EINVAL;
	else
		err = 0;
	memcpy(f, &fh.fh_handle, sizeof(struct knfsd_fh));
	fh_put(&fh);
	exp_put(exp);
out:
	path_put(&path);
	return err;
}

static struct svc_export *exp_find(struct cache_detail *cd,
				   struct auth_domain *clp, int fsid_type,
				   u32 *fsidv, struct cache_req *reqp)
{
	struct svc_export *exp;
	struct nfsd_net *nn = net_generic(cd->net, nfsd_net_id);
	struct svc_expkey *ek = exp_find_key(nn->svc_expkey_cache, clp, fsid_type, fsidv, reqp);
	if (IS_ERR(ek))
		return ERR_CAST(ek);

	exp = exp_get_by_name(cd, clp, &ek->ek_path, reqp);
	cache_put(&ek->h, nn->svc_expkey_cache);

	if (IS_ERR(exp))
		return ERR_CAST(exp);
	return exp;
}

/**
 * check_xprtsec_policy - check if access to export is allowed by the
 *			  xprtsec policy
 * @exp: svc_export that is being accessed.
 * @rqstp: svc_rqst attempting to access @exp.
 *
 * Helper function for check_nfsd_access().  Note that callers should be
 * using check_nfsd_access() instead of calling this function directly.  The
 * one exception is __fh_verify() since it has logic that may result in one
 * or both of the helpers being skipped.
 *
 * Return values:
 *   %nfs_ok if access is granted, or
 *   %nfserr_wrongsec if access is denied
 */
__be32 check_xprtsec_policy(struct svc_export *exp, struct svc_rqst *rqstp)
{
	struct svc_xprt *xprt = rqstp->rq_xprt;

	if (exp->ex_xprtsec_modes & NFSEXP_XPRTSEC_NONE) {
		if (!test_bit(XPT_TLS_SESSION, &xprt->xpt_flags))
			return nfs_ok;
	}
	if (exp->ex_xprtsec_modes & NFSEXP_XPRTSEC_TLS) {
		if (test_bit(XPT_TLS_SESSION, &xprt->xpt_flags) &&
		    !test_bit(XPT_PEER_AUTH, &xprt->xpt_flags))
			return nfs_ok;
	}
	if (exp->ex_xprtsec_modes & NFSEXP_XPRTSEC_MTLS) {
		if (test_bit(XPT_TLS_SESSION, &xprt->xpt_flags) &&
		    test_bit(XPT_PEER_AUTH, &xprt->xpt_flags))
			return nfs_ok;
	}
	return nfserr_wrongsec;
}

/**
 * check_security_flavor - check if access to export is allowed by the
 *			   security flavor
 * @exp: svc_export that is being accessed.
 * @rqstp: svc_rqst attempting to access @exp.
 * @may_bypass_gss: reduce strictness of authorization check
 *
 * Helper function for check_nfsd_access().  Note that callers should be
 * using check_nfsd_access() instead of calling this function directly.  The
 * one exception is __fh_verify() since it has logic that may result in one
 * or both of the helpers being skipped.
 *
 * Return values:
 *   %nfs_ok if access is granted, or
 *   %nfserr_wrongsec if access is denied
 */
__be32 check_security_flavor(struct svc_export *exp, struct svc_rqst *rqstp,
			     bool may_bypass_gss)
{
	struct exp_flavor_info *f, *end = exp->ex_flavors + exp->ex_nflavors;

	/* legacy gss-only clients are always OK: */
	if (exp->ex_client == rqstp->rq_gssclient)
		return nfs_ok;
	/* ip-address based client; check sec= export option: */
	for (f = exp->ex_flavors; f < end; f++) {
		if (f->pseudoflavor == rqstp->rq_cred.cr_flavor)
			return nfs_ok;
	}
	/* defaults in absence of sec= options: */
	if (exp->ex_nflavors == 0) {
		if (rqstp->rq_cred.cr_flavor == RPC_AUTH_NULL ||
		    rqstp->rq_cred.cr_flavor == RPC_AUTH_UNIX)
			return nfs_ok;
	}

	/* If the compound op contains a spo_must_allowed op,
	 * it will be sent with integrity/protection which
	 * will have to be expressly allowed on mounts that
	 * don't support it
	 */

	if (nfsd4_spo_must_allow(rqstp))
		return nfs_ok;

	/* Some calls may be processed without authentication
	 * on GSS exports. For example NFS2/3 calls on root
	 * directory, see section 2.3.2 of rfc 2623.
	 * For "may_bypass_gss" check that export has really
	 * enabled some flavor with authentication (GSS or any
	 * other) and also check that the used auth flavor is
	 * without authentication (none or sys).
	 */
	if (may_bypass_gss && (
	     rqstp->rq_cred.cr_flavor == RPC_AUTH_NULL ||
	     rqstp->rq_cred.cr_flavor == RPC_AUTH_UNIX)) {
		for (f = exp->ex_flavors; f < end; f++) {
			if (f->pseudoflavor >= RPC_AUTH_DES)
				return 0;
		}
	}

	return nfserr_wrongsec;
}

/**
 * check_nfsd_access - check if access to export is allowed.
 * @exp: svc_export that is being accessed.
 * @rqstp: svc_rqst attempting to access @exp.
 * @access: NFSD_MAY_* flags; %NFSD_MAY_BYPASS_FLAVOR skips the security
 *	flavor check, %NFSD_MAY_BYPASS_PORT skips the secure-port check
 *
 * Context: Process context.
 *
 * Return values:
 *   %nfs_ok if access is granted,
 *   %nfserr_wrongsec if access is denied, or
 *   %nfserr_perm if the secure-port check denies an NFSv2 or NFSv3
 *   request
 */
__be32 check_nfsd_access(struct svc_export *exp, struct svc_rqst *rqstp,
			 int access)
{
	__be32 status;

	status = nfsd_check_port(rqstp, &rqstp->rq_cred, exp, access);
	if (status != nfs_ok)
		return status;
	status = check_xprtsec_policy(exp, rqstp);
	if (status != nfs_ok)
		return status;
	if (access & NFSD_MAY_BYPASS_FLAVOR)
		return nfs_ok;
	return check_security_flavor(exp, rqstp, false);
}

/*
 * Uses rq_client and rq_gssclient to find an export; uses rq_client (an
 * auth_unix client) if it's available and has secinfo information;
 * otherwise, will try to use rq_gssclient.
 *
 * Called from functions that handle requests; functions that do work on
 * behalf of mountd are passed a single client name to use, and should
 * use exp_get_by_name() or exp_find().
 */
struct svc_export *
rqst_exp_get_by_name(struct svc_rqst *rqstp, const struct path *path)
{
	struct svc_export *gssexp, *exp = ERR_PTR(-ENOENT);
	struct nfsd_net *nn = net_generic(SVC_NET(rqstp), nfsd_net_id);
	struct cache_detail *cd = nn->svc_export_cache;

	if (rqstp->rq_client == NULL)
		goto gss;

	/* First try the auth_unix client: */
	exp = exp_get_by_name(cd, rqstp->rq_client, path, &rqstp->rq_chandle);
	if (PTR_ERR(exp) == -ENOENT)
		goto gss;
	if (IS_ERR(exp))
		return exp;
	/* If it has secinfo, assume there are no gss/... clients */
	if (exp->ex_nflavors > 0)
		return exp;
gss:
	/* Otherwise, try falling back on gss client */
	if (rqstp->rq_gssclient == NULL)
		return exp;
	gssexp = exp_get_by_name(cd, rqstp->rq_gssclient, path, &rqstp->rq_chandle);
	if (PTR_ERR(gssexp) == -ENOENT)
		return exp;
	if (!IS_ERR(exp))
		exp_put(exp);
	return gssexp;
}

/**
 * rqst_exp_find - Find an svc_export in the context of a rqst or similar
 * @reqp:	The handle to be used to suspend the request if a cache-upcall is needed
 *		If NULL, missing in-cache information will result in failure.
 * @net:	The network namespace in which the request exists
 * @cl:		default auth_domain to use for looking up the export
 * @gsscl:	an alternate auth_domain defined using deprecated gss/krb5 format.
 * @fsid_type:	The type of fsid to look for
 * @fsidv:	The actual fsid to look up in the context of either client.
 *
 * Perform a lookup for @cl/@fsidv in the given @net for an export.  If
 * none found and @gsscl specified, repeat the lookup.
 *
 * Returns an export, or an error pointer.
 */
struct svc_export *
rqst_exp_find(struct cache_req *reqp, struct net *net,
	      struct auth_domain *cl, struct auth_domain *gsscl,
	      int fsid_type, u32 *fsidv)
{
	struct nfsd_net *nn = net_generic(net, nfsd_net_id);
	struct svc_export *gssexp, *exp = ERR_PTR(-ENOENT);
	struct cache_detail *cd = nn->svc_export_cache;

	if (!cl)
		goto gss;

	/* First try the auth_unix client: */
	exp = exp_find(cd, cl, fsid_type, fsidv, reqp);
	if (PTR_ERR(exp) == -ENOENT)
		goto gss;
	if (IS_ERR(exp))
		return exp;
	/* If it has secinfo, assume there are no gss/... clients */
	if (exp->ex_nflavors > 0)
		return exp;
gss:
	/* Otherwise, try falling back on gss client */
	if (!gsscl)
		return exp;
	gssexp = exp_find(cd, gsscl, fsid_type, fsidv, reqp);
	if (PTR_ERR(gssexp) == -ENOENT)
		return exp;
	if (!IS_ERR(exp))
		exp_put(exp);
	return gssexp;
}

/*
 * Per-thread export borrow.
 *
 * Every NFSv3 request, and every NFSv4 PUTFH or other file handle verify
 * while no other handle of the compound is lent, otherwise looks up the
 * one svc_expkey and the one svc_export that serve it (exp_find_key() and
 * exp_get_by_name()) and drops the export reference again at fh_put(), so
 * every nfsd thread
 * walks two hash chains and writes the same two refcounts of each export
 * it serves.  Instead each nfsd thread keeps up to export_borrow_slots
 * (expkey, export) pairs in its nfsd_thread_local_info slot, with its own
 * reference on each, and a request whose (net, auth_domain, fsid type,
 * fsid) match an entry whose two cache entries are still fresh borrows
 * that export: no lookup and no refcount write.  A miss fills an empty
 * entry, or replaces a stale one with the same key, or else the least
 * recently used, so a server with several exports keeps a hit on each
 * as long as a thread serves no more of them than it has entries.
 * fh_put() returns the borrow.  Each rtc pool rqst has a slot too, in its
 * kzalloc'ed nfsd_thread_local_info; one call at a time owns it, so
 * "owner" below is that call's work items.
 *
 * Slot protocol.  slot->lock guards ->borrowed and ->dead; nothing sleeps
 * or puts an entry under it.
 *  - Claim (owner): lock; if ->borrowed, unlock and use rqst_exp_find()
 *    (a nested fh_verify(), or a drain emptying the slot); else set
 *    ->borrowed and unlock.
 *  - While ->borrowed is set only its holder reads or writes the entries,
 *    so the key match, freshness check, dropping an entry and filling it
 *    take no lock.  An empty entry never matches.
 *  - Return, nfsd_exp_slot_return(), the only one: lock; if ->borrowed is
 *    clear, unlock and warn; if ->dead is set, clear it, unlock, and put
 *    every entry, then lock again; clear ->borrowed; unlock.
 *  - Drain, under nfsd_exp_slots_mutex for the whole walk: per slot, lock;
 *    if ->borrowed, set ->dead and unlock; else set ->borrowed itself,
 *    unlock, put every entry, lock, clear ->borrowed, unlock.  A drain
 *    never touches the entries of a slot whose owner holds it.
 *  - An nfsd thread's first borrow registers its slot on the drain list;
 *    rtc pool rqst_init registers it before the rqst serves a call.
 *  - Thread exit or pool rqst_free unlinks the slot under
 *    nfsd_exp_slots_mutex, then puts every entry and frees them.
 * Lock order: nn->nfsd_mutex or svc_rtc_mutex, nfsd_exp_slots_mutex,
 * slot->lock.  Neither outer mutex is taken under nfsd_exp_slots_mutex.
 *
 * Freshness, checked on every borrow for both entries: CACHE_VALID set,
 * CACHE_NEGATIVE and CACHE_CLEANED clear (CACHE_CLEANED is set on every
 * removal from the hash), not cache_is_expired(), and not past half the
 * refresh age, where cache_check() would start a refresh upcall.  A miss
 * fills an entry with the request's own cache_req, which is exactly
 * rqst_exp_find()'s lookup: it upcalls and defers as that does.
 *
 * Drains: the export and expkey caches' ->flush callbacks, which every
 * write to a flush file (exportfs -r/-u/-f) runs, nfsd_export_flush() and
 * the netlink cache flush.  So idle threads never pin an unexported
 * export, its path or its mount.
 */
#define NFSD_EXP_SLOT_MAX	64

static unsigned int export_borrow_slots = 16;

static int export_borrow_slots_set(const char *val,
				   const struct kernel_param *kp)
{
	unsigned int n;
	int ret = kstrtouint(val, 0, &n);

	if (ret)
		return ret;
	if (n > NFSD_EXP_SLOT_MAX)
		return -EINVAL;
	WRITE_ONCE(export_borrow_slots, n);
	return 0;
}

static const struct kernel_param_ops export_borrow_slots_ops = {
	.set	= export_borrow_slots_set,
	.get	= param_get_uint,
};
module_param_cb(export_borrow_slots, &export_borrow_slots_ops,
		&export_borrow_slots, 0644);
MODULE_PARM_DESC(export_borrow_slots,
		 "Exports each nfsd thread caches for NFSv3 and NFSv4 (0 to 64, 0 disables; read as a thread starts)");

/*
 * The file handle borrow.  A slot also keeps the dentries of the file
 * handles it decoded last under its exports: nfsd_set_fh_dentry(), with an
 * export lent, looks there before exportfs_decode_fh_raw() and on a hit
 * lends the svc_fh the kept dentry without a reference of its own, as the
 * export is lent: fh_dentry_lent is set, and fh_put() drops no reference
 * before it returns the slot.  It saves the decode (the file system's
 * inode lookup, igrab() and d_obtain_alias(), each taking the inode's
 * locks) and the puts of what it made, and on a hit the dentry's shared
 * reference count is not written at all.
 *
 * Only a regular file under a no_subtree_check export that does not sign
 * its handles is kept: there the decode checks nothing but the handle and
 * the inode, so the same file id under the same export resolves to the
 * same dentry while its inode lives.  A hit is the whole file id and the
 * lent export; it misses, and drops the entry, once the file is unlinked,
 * which a decode would refuse as stale.  The entries are the slot's, under
 * its protocol above: an export's entries are dropped before the slot's
 * reference on that export, so a kept dentry never outlives the mount the
 * export pins, and a drain drops them all.  An unlinked file's entry would
 * pin its inode, so entries idle for fh_borrow_ttl seconds are dropped by
 * a sweep of the idle slots, as the open file cache lets go of idle files.
 *
 * A slot serves whichever connection its thread or rtc pool rqst is given
 * next, so it must hold every hot file, not one connection's: a handle
 * lives only in the NFSD_FH_SLOT_WAYS entries its file id and export hash
 * to, and a lookup or a fill touches those alone, however many are kept.
 */
#define NFSD_FH_SLOT_MAX	1024
#define NFSD_FH_SLOT_WAYS	4U

static unsigned int fh_borrow_slots = NFSD_FH_SLOT_MAX;

static int fh_borrow_slots_set(const char *val, const struct kernel_param *kp)
{
	unsigned int n;
	int ret = kstrtouint(val, 0, &n);

	if (ret)
		return ret;
	if (n > NFSD_FH_SLOT_MAX)
		return -EINVAL;
	WRITE_ONCE(fh_borrow_slots, n);
	return 0;
}

static const struct kernel_param_ops fh_borrow_slots_ops = {
	.set	= fh_borrow_slots_set,
	.get	= param_get_uint,
};
module_param_cb(fh_borrow_slots, &fh_borrow_slots_ops, &fh_borrow_slots, 0644);
MODULE_PARM_DESC(fh_borrow_slots,
		 "Decoded NFSv3 and NFSv4 file handles each nfsd thread keeps (0 to 1024, 0 disables; read as a thread starts)");

static unsigned int fh_borrow_ttl = 2;
module_param(fh_borrow_ttl, uint, 0644);
MODULE_PARM_DESC(fh_borrow_ttl,
		 "Seconds a kept file handle may go unused before it is dropped (at least 1)");

static LIST_HEAD(nfsd_exp_slots);
static DEFINE_MUTEX(nfsd_exp_slots_mutex);
static DEFINE_PER_CPU(struct nfsd_exp_borrow_counts, nfsd_exp_borrow_pcpu);

static void nfsd_fh_slots_age(struct work_struct *work);
static DECLARE_DELAYED_WORK(nfsd_fh_age_work, nfsd_fh_slots_age);

/*
 * An unlinked file's kept dentry that the sweep finds is handed to the
 * nfsd threads to drop, as the open file cache hands them its closes
 * (nfsd_file_dispose_list_delayed()): its last reference starts the
 * file system's freeing of the file (XFS queues the inode's inactivation
 * on the CPU that drops it), which belongs on nfsd's CPUs, spread over
 * its threads, and not in one worker that may run anywhere.  Each holds
 * the export's mount, which the slot no longer pins once the entry is
 * gone.  A drain drops what is left.
 */
struct nfsd_fh_dispose {
	struct list_head	list;
	struct path		path;
};

static LIST_HEAD(nfsd_fh_dispose_list);
static DEFINE_SPINLOCK(nfsd_fh_dispose_lock);

static unsigned int nfsd_fh_ttl(void)
{
	return max(READ_ONCE(fh_borrow_ttl), 1U);
}

/**
 * nfsd_exp_borrow_read_counts - sum the per-CPU export borrow counters
 * @c: filled with the sums
 */
void nfsd_exp_borrow_read_counts(struct nfsd_exp_borrow_counts *c)
{
	int cpu;

	memset(c, 0, sizeof(*c));
	for_each_possible_cpu(cpu) {
		const struct nfsd_exp_borrow_counts *p =
			per_cpu_ptr(&nfsd_exp_borrow_pcpu, cpu);

		c->hit += READ_ONCE(p->hit);
		c->mru += READ_ONCE(p->mru);
		c->fill += READ_ONCE(p->fill);
		c->evict += READ_ONCE(p->evict);
		c->skip += READ_ONCE(p->skip);
		c->drain += READ_ONCE(p->drain);
		c->bad_return += READ_ONCE(p->bad_return);
		c->fh_hit += READ_ONCE(p->fh_hit);
		c->fh_miss += READ_ONCE(p->fh_miss);
		c->fh_fill += READ_ONCE(p->fh_fill);
		c->fh_evict += READ_ONCE(p->fh_evict);
		c->fh_stale += READ_ONCE(p->fh_stale);
		c->fh_aged += READ_ONCE(p->fh_aged);
		c->fh_handed += READ_ONCE(p->fh_handed);
	}
}

/* One read of each field, so the decision is internally consistent. */
static bool nfsd_exp_entry_fresh(const struct cache_detail *cd,
				 const struct cache_head *h, time64_t now)
{
	unsigned long flags = READ_ONCE(h->flags);
	time64_t expiry = READ_ONCE(h->expiry_time);
	time64_t refreshed = READ_ONCE(h->last_refresh);

	if (!(flags & BIT(CACHE_VALID)) ||
	    (flags & (BIT(CACHE_NEGATIVE) | BIT(CACHE_CLEANED))))
		return false;
	/*
	 * cache_is_expired(), one second stricter: an entry that
	 * sunrpc_cache_update() replaced has expiry_time 0, which must miss
	 * even within the first second after boot.
	 */
	if (expiry <= now || READ_ONCE(cd->flush_time) >= refreshed)
		return false;
	/*
	 * cache_check() starts a refresh upcall past half the refresh age;
	 * once one is pending it returns the entry as it stands until the
	 * entry expires, so a borrow may too, rather than miss on every
	 * call until mountd answers.
	 */
	return now - refreshed <= (expiry - refreshed) / 2 ||
	       (flags & BIT(CACHE_PENDING));
}

/* Drop one kept file handle and its file.  May sleep; the slot is held. */
static void nfsd_fh_ent_put(struct nfsd_fh_slot_ent *f)
{
	if (f->nf)
		nfsd_file_put(f->nf);
	if (f->dentry)
		dput(f->dentry);
	memset(f, 0, sizeof(*f));
}

/*
 * Hand one kept file handle's dentry to the nfsd threads, with a
 * reference on its export's mount, and empty the entry.  Returns false,
 * leaving the entry as it was, if no memory is to be had.  The slot is
 * held, so its export, and the service of a thread that owns the slot,
 * are alive.
 */
static bool nfsd_fh_ent_dispose(struct nfsd_fh_slot_ent *f)
{
	struct nfsd_net *nn = net_generic(f->exp->cd->net, nfsd_net_id);
	struct nfsd_fh_dispose *d;

	d = kmalloc(sizeof(*d), GFP_KERNEL | __GFP_NOWARN);
	if (!d)
		return false;
	/* the file holds its own path: put it here, the sweep may sleep */
	if (f->nf)
		nfsd_file_put(f->nf);
	d->path.mnt = mntget(f->exp->ex_path.mnt);
	d->path.dentry = f->dentry;
	memset(f, 0, sizeof(*f));
	INIT_LIST_HEAD(&d->list);
	nfsd_dispose_queue(&nfsd_fh_dispose_lock, &nfsd_fh_dispose_list,
			   &d->list, READ_ONCE(nn->nfsd_serv));
	this_cpu_inc(nfsd_exp_borrow_pcpu.fh_handed);
	return true;
}

/* Drop the dentries and mounts on @batch.  May sleep. */
static void nfsd_fh_dispose_put(struct list_head *batch)
{
	struct nfsd_fh_dispose *d, *n;

	list_for_each_entry_safe(d, n, batch, list) {
		list_del(&d->list);
		path_put(&d->path);
		kfree(d);
	}
}

/**
 * nfsd_fh_dispose - drop unlinked files' dentries the sweep handed over
 * @nn: the calling nfsd thread's nfsd_net
 *
 * Called by an nfsd thread between requests, as nfsd_file_net_dispose()
 * is.  Takes eight at a time, waking another thread first when more are
 * left, so that a sweep's batch is shared out.
 */
void nfsd_fh_dispose(struct nfsd_net *nn)
{
	LIST_HEAD(batch);

	if (list_empty(&nfsd_fh_dispose_list))
		return;
	if (nfsd_dispose_take(&nfsd_fh_dispose_lock, &nfsd_fh_dispose_list,
			      &batch, 8) && nn->nfsd_serv)
		svc_wake_up(nn->nfsd_serv);
	nfsd_fh_dispose_put(&batch);
}

/* Drop the kept file handles under @exp, or every one for NULL. */
static void nfsd_fh_slot_put(struct nfsd_exp_slot *s,
			     const struct svc_export *exp)
{
	unsigned int i;

	for (i = 0; i < s->nfh; i++)
		if (s->fh[i].dentry && (!exp || s->fh[i].exp == exp))
			nfsd_fh_ent_put(&s->fh[i]);
}

/*
 * Drop one entry's references and empty it, the file handles kept under
 * its export first: the export pins their mount.  May sleep; the slot is
 * held.
 */
static void nfsd_exp_ent_put(struct nfsd_exp_slot *s,
			     struct nfsd_exp_slot_ent *e)
{
	if (e->exp) {
		nfsd_fh_slot_put(s, e->exp);
		exp_put(e->exp);
	}
	if (e->ek)
		cache_put(&e->ek->h, e->ekcd);
	memset(e, 0, sizeof(*e));
}

/* Drop every entry.  May sleep; the holder of ->borrowed, or after exit. */
static void nfsd_exp_slot_put_all(struct nfsd_exp_slot *s)
{
	unsigned int i;

	nfsd_fh_slot_put(s, NULL);
	for (i = 0; i < s->nr; i++)
		nfsd_exp_ent_put(s, &s->ent[i]);
}

/**
 * nfsd_exp_slot_init - make an nfsd thread's slot able to borrow
 * @s: the slot, zeroed, in the thread's nfsd_thread_local_info
 *
 * Allocates export_borrow_slots entries.  With none configured, or if
 * the allocation fails, the slot stays disabled and every request takes
 * rqst_exp_find(), as before.  May sleep.
 */
void nfsd_exp_slot_init(struct nfsd_exp_slot *s)
{
	unsigned int nr = READ_ONCE(export_borrow_slots);

	spin_lock_init(&s->lock);
	INIT_LIST_HEAD(&s->link);
	if (!nr)
		return;
	s->ent = kcalloc(nr, sizeof(*s->ent), GFP_KERNEL);
	if (!s->ent)
		return;
	s->nr = nr;
	s->enabled = true;
	/* without them only the file handle borrow is off */
	nr = READ_ONCE(fh_borrow_slots);
	if (nr)
		s->fh = kvcalloc(nr, sizeof(*s->fh), GFP_KERNEL);
	if (s->fh)
		s->nfh = nr;
}

/**
 * nfsd_exp_slot_register - put an initialized slot on the drain list
 * @s: the slot; its owner, which may sleep, is the only caller
 *
 * An nfsd thread's first borrow registers its slot; an rtc pool rqst's
 * slot is registered when the rqst is made, so that no pool work item
 * takes nfsd_exp_slots_mutex.  A disabled slot is not registered.
 */
void nfsd_exp_slot_register(struct nfsd_exp_slot *s)
{
	if (!s->enabled)
		return;
	mutex_lock(&nfsd_exp_slots_mutex);
	list_add(&s->link, &nfsd_exp_slots);
	/* the sweep runs while any slot is registered; a no-op if queued */
	if (s->nfh)
		queue_delayed_work(system_dfl_wq, &nfsd_fh_age_work,
				   nfsd_fh_ttl() * HZ);
	mutex_unlock(&nfsd_exp_slots_mutex);
	s->registered = true;
}

/*
 * The fsid type and its first word tell most entries apart, so they are
 * compared first; the memcmp() of the rest runs only on a likely match.
 */
static __always_inline bool
nfsd_exp_ent_match(const struct nfsd_exp_slot_ent *e, struct net *net,
		   struct auth_domain *client, int fsid_type,
		   const u32 *fsidv, int klen)
{
	return e->fsid_type == fsid_type && e->fsid[0] == fsidv[0] &&
	       e->exp && e->client == client && e->net == net &&
	       !memcmp(e->fsid, fsidv, klen);
}

/**
 * nfsd_exp_borrow - lend one of this nfsd thread's cached exports
 * @rqstp: the request
 * @net: network namespace of the request
 * @client: the request's auth_domain (rqstp->rq_client)
 * @gssclient: the request's gss auth_domain; a borrow needs NULL
 * @fsid_type: file handle fsid type
 * @fsidv: file handle fsid
 * @slotp: set to the slot when an export is returned; NULL otherwise
 *
 * Only an NFSv3 or NFSv4 request on an nfsd thread whose rq_client svcauth_unix set
 * (AUTH_SYS or AUTH_NULL, no gss client) is eligible.  On a key match with
 * fresh entries that entry's export is lent without a lookup or a
 * reference; otherwise an entry is filled with rqst_exp_find()'s own
 * lookup, using @rqstp's cache_req: the matching one if it went stale,
 * else an empty one, else the least recently used.  Either way the export
 * stays the slot's: return it with nfsd_exp_slot_return(@*slotp), never
 * exp_put().
 *
 * Return: the export; NULL for an ineligible request or a slot already
 * held, in which case the caller uses rqst_exp_find(); or the fill's
 * error pointer, which the caller reports as it would rqst_exp_find()'s,
 * without looking up again.
 */
struct svc_export *nfsd_exp_borrow(struct svc_rqst *rqstp, struct net *net,
				   struct auth_domain *client,
				   struct auth_domain *gssclient,
				   int fsid_type, u32 *fsidv,
				   struct nfsd_exp_slot **slotp)
{
	struct nfsd_thread_local_info *ntli;
	struct nfsd_exp_slot_ent *e, *victim;
	struct nfsd_exp_slot *s;
	struct svc_expkey *ek;
	struct svc_export *exp;
	struct nfsd_net *nn;
	int klen = key_len(fsid_type);
	unsigned int i, idx;
	time64_t now;

	*slotp = NULL;
	/* not NFSv3 or NFSv4: not counted, so skip measures their engagement */
	if (!rqstp || rqstp->rq_prog != NFS_PROGRAM ||
	    (rqstp->rq_vers != 3 && rqstp->rq_vers != 4))
		return NULL;
	ntli = rqstp->rq_private;
	if (!client || gssclient || !ntli || !ntli->ntli_exp_slot.enabled ||
	    client != rqstp->rq_client || rqstp->rq_gssclient ||
	    (rqstp->rq_cred.cr_flavor != RPC_AUTH_UNIX &&
	     rqstp->rq_cred.cr_flavor != RPC_AUTH_NULL) ||
	    klen <= 0 || klen > sizeof(ntli->ntli_exp_slot.ent[0].fsid))
		goto skip;
	s = &ntli->ntli_exp_slot;
	if (unlikely(!s->registered))
		nfsd_exp_slot_register(s);

	spin_lock(&s->lock);
	if (s->borrowed) {
		/* a nested fh_verify() on this thread, or a drain */
		spin_unlock(&s->lock);
		goto skip;
	}
	s->borrowed = true;
	spin_unlock(&s->lock);

	/*
	 * The entry used last first: a thread's calls often come from one
	 * connection, so one mount and one export, in a row.  Then the
	 * rest, choosing the victim for a miss on the way.
	 */
	victim = NULL;
	idx = s->mru;
	e = &s->ent[idx];
	if (nfsd_exp_ent_match(e, net, client, fsid_type, fsidv, klen)) {
		this_cpu_inc(nfsd_exp_borrow_pcpu.mru);
		goto found;
	}
	for (i = 0; i < s->nr; i++) {
		e = &s->ent[i];
		if (i != s->mru &&
		    nfsd_exp_ent_match(e, net, client, fsid_type, fsidv, klen)) {
			idx = i;
			goto found;
		}
		if (!e->exp) {
			if (!victim || victim->exp)
				victim = e;
		} else if (!victim || (victim->exp && e->used < victim->used)) {
			victim = e;
		}
	}
	goto miss;

found:
	now = seconds_since_boot();
	if (nfsd_exp_entry_fresh(e->ekcd, &e->ek->h, now) &&
	    nfsd_exp_entry_fresh(e->exp->cd, &e->exp->h, now)) {
		e->used = ++s->clock;
		s->mru = idx;
		this_cpu_inc(nfsd_exp_borrow_pcpu.hit);
		*slotp = s;
		return e->exp;
	}
	/* stale: refill this one, the key is unique */
	victim = e;

miss:

	/*
	 * Miss: drop the victim's pair first, so a key change or a fill
	 * error leaves nothing pinned, then do rqst_exp_find()'s lookup with
	 * the request's cache_req.  It upcalls and defers exactly as that
	 * does.
	 */
	if (victim->exp && !nfsd_exp_ent_match(victim, net, client, fsid_type,
					       fsidv, klen))
		this_cpu_inc(nfsd_exp_borrow_pcpu.evict);
	nfsd_exp_ent_put(s, victim);

	nn = net_generic(net, nfsd_net_id);
	ek = exp_find_key(nn->svc_expkey_cache, client, fsid_type, fsidv,
			  &rqstp->rq_chandle);
	if (IS_ERR(ek)) {
		exp = ERR_CAST(ek);
		goto out_return;
	}
	exp = exp_get_by_name(nn->svc_export_cache, client, &ek->ek_path,
			      &rqstp->rq_chandle);
	if (IS_ERR(exp)) {
		cache_put(&ek->h, nn->svc_expkey_cache);
		goto out_return;
	}
	victim->fsid_type = fsid_type;
	memcpy(victim->fsid, fsidv, klen);
	victim->ekcd = nn->svc_expkey_cache;
	victim->ek = ek;
	victim->exp = exp;
	victim->net = net;
	victim->client = client;
	victim->used = ++s->clock;
	s->mru = victim - s->ent;
	this_cpu_inc(nfsd_exp_borrow_pcpu.fill);
	*slotp = s;
	return exp;

out_return:
	nfsd_exp_slot_return(s);
	return exp;
skip:
	this_cpu_inc(nfsd_exp_borrow_pcpu.skip);
	return NULL;
}

/**
 * nfsd_exp_slot_return - return a borrow taken by nfsd_exp_borrow()
 * @s: the slot
 *
 * The only way a borrow ends: from fh_put(), from nfsd_set_fh_dentry()'s
 * error exit, and from nfsd_exp_borrow()'s fill error.  If a drain ran
 * while the export was lent, the slot's references are dropped here.
 * May sleep when it does.
 */
void nfsd_exp_slot_return(struct nfsd_exp_slot *s)
{
	spin_lock(&s->lock);
	if (!s->borrowed) {
		spin_unlock(&s->lock);
		this_cpu_inc(nfsd_exp_borrow_pcpu.bad_return);
		WARN_ON_ONCE(1);
		return;
	}
	if (s->dead) {
		s->dead = false;
		spin_unlock(&s->lock);
		/* still ->borrowed: only this owner touches the entries */
		nfsd_exp_slot_put_all(s);
		spin_lock(&s->lock);
	}
	s->borrowed = false;
	spin_unlock(&s->lock);
}

/**
 * nfsd_exp_slot_exit - drop a slot as its nfsd thread or rtc pool rqst goes
 * @s: the slot; no request is in flight on its owner
 *
 * The thread's nfsd() exits, and svc_rtc_unregister() frees the pool's
 * rqsts, before nfsd_export_shutdown() purges the net's caches, so no
 * slot outlives them.
 */
void nfsd_exp_slot_exit(struct nfsd_exp_slot *s)
{
	if (s->registered) {
		mutex_lock(&nfsd_exp_slots_mutex);
		list_del_init(&s->link);
		mutex_unlock(&nfsd_exp_slots_mutex);
		s->registered = false;
	}
	WARN_ON_ONCE(s->borrowed);
	nfsd_exp_slot_put_all(s);
	kvfree(s->fh);
	s->fh = NULL;
	s->nfh = 0;
	kfree(s->ent);
	s->ent = NULL;
	s->nr = 0;
	s->enabled = false;
}

/**
 * nfsd_exp_slots_drain - drop every nfsd thread's cached exports
 *
 * An idle slot's references are dropped here, with the slot claimed so
 * that its owner takes rqst_exp_find() meanwhile; a slot with a borrow
 * out is marked dead and its owner drops them when the borrow is
 * returned.  The unlinked files' dentries handed to the nfsd threads are
 * dropped too.  May be called with or without nn->nfsd_mutex held.
 */
void nfsd_exp_slots_drain(void)
{
	struct nfsd_exp_slot *s;
	LIST_HEAD(batch);

	this_cpu_inc(nfsd_exp_borrow_pcpu.drain);
	mutex_lock(&nfsd_exp_slots_mutex);
	list_for_each_entry(s, &nfsd_exp_slots, link) {
		spin_lock(&s->lock);
		if (s->borrowed) {
			s->dead = true;
			spin_unlock(&s->lock);
			continue;
		}
		s->borrowed = true;
		spin_unlock(&s->lock);
		nfsd_exp_slot_put_all(s);
		spin_lock(&s->lock);
		s->borrowed = false;
		spin_unlock(&s->lock);
	}
	mutex_unlock(&nfsd_exp_slots_mutex);
	/* and the dentries handed to the threads, with their mounts */
	nfsd_dispose_take(&nfsd_fh_dispose_lock, &nfsd_fh_dispose_list, &batch,
			  UINT_MAX);
	nfsd_fh_dispose_put(&batch);
}

static __always_inline bool
nfsd_fh_ent_match(const struct nfsd_fh_slot_ent *f,
		  const struct svc_export *exp, int fileid_type,
		  const u32 *fid, int len)
{
	return f->dentry && f->fid[0] == fid[0] && f->len == len &&
	       f->fileid_type == fileid_type && f->exp == exp &&
	       !memcmp(f->fid, fid, len * sizeof(u32));
}

/*
 * The only entries that may keep this file id under @exp: @ways of them,
 * from the one returned.
 */
static __always_inline struct nfsd_fh_slot_ent *
nfsd_fh_slot_set(const struct nfsd_exp_slot *s, const struct svc_export *exp,
		 const u32 *fid, int len, unsigned int *ways)
{
	unsigned int w = min(s->nfh, NFSD_FH_SLOT_WAYS);
	u32 h = jhash2(fid, len, (u32)((unsigned long)exp >> 6));

	*ways = w;
	return &s->fh[reciprocal_scale(h, s->nfh / w) * w];
}

/**
 * nfsd_fh_borrow - a kept dentry for a file handle under a lent export
 * @s: the slot that lent @exp, still held by the caller
 * @exp: the lent export, no_subtree_check and not signing its handles
 * @fileid_type: the handle's file id type
 * @fid: the handle's file id
 * @len: words of @fid
 *
 * Return: the kept dentry, lent: no reference is taken for the caller,
 * and it stays the slot's until the slot is returned, which the caller
 * does after its last use; NULL on a miss, when the caller decodes the
 * handle and offers the result to nfsd_fh_borrow_fill().
 */
struct dentry *nfsd_fh_borrow(struct nfsd_exp_slot *s,
			      const struct svc_export *exp, int fileid_type,
			      const u32 *fid, int len)
{
	struct nfsd_fh_slot_ent *f, *set;
	unsigned int i, idx, ways;

	if (!s->nfh || len <= 0 || len > NFSD_FH_SLOT_WORDS)
		return NULL;
	idx = s->fh_mru;
	f = &s->fh[idx];
	if (nfsd_fh_ent_match(f, exp, fileid_type, fid, len))
		goto found;
	set = nfsd_fh_slot_set(s, exp, fid, len, &ways);
	for (i = 0; i < ways; i++) {
		f = &set[i];
		if (nfsd_fh_ent_match(f, exp, fileid_type, fid, len)) {
			idx = f - s->fh;
			goto found;
		}
	}
	this_cpu_inc(nfsd_exp_borrow_pcpu.fh_miss);
	return NULL;

found:
	/* a decode refuses an unlinked file's handle as stale: so a hit */
	if (unlikely(!d_inode(f->dentry)->i_nlink)) {
		nfsd_fh_ent_put(f);
		this_cpu_inc(nfsd_exp_borrow_pcpu.fh_stale);
		return NULL;
	}
	f->used = ++s->clock;
	f->last = seconds_since_boot();
	s->fh_mru = idx;
	this_cpu_inc(nfsd_exp_borrow_pcpu.fh_hit);
	return f->dentry;
}

/**
 * nfsd_fh_borrow_fill - keep a file handle's decoded dentry in the slot
 * @s: the slot that lent @exp, still held by the caller
 * @exp: the lent export, as given to nfsd_fh_borrow()
 * @fileid_type: the handle's file id type
 * @fid: the handle's file id
 * @len: words of @fid
 * @dentry: what exportfs_decode_fh_raw() returned for it; the caller keeps
 *	its reference, and the slot takes one of its own
 *
 * Only a regular file is kept, in an empty entry of its set or the set's
 * least recently used.  May sleep, when the entry it replaces held the
 * last reference.
 */
void nfsd_fh_borrow_fill(struct nfsd_exp_slot *s, struct svc_export *exp,
			 int fileid_type, const u32 *fid, int len,
			 struct dentry *dentry)
{
	struct nfsd_fh_slot_ent *f, *set, *victim = NULL;
	unsigned int i, ways;

	if (!s->nfh || len <= 0 || len > NFSD_FH_SLOT_WORDS ||
	    !d_is_reg(dentry))
		return;
	set = nfsd_fh_slot_set(s, exp, fid, len, &ways);
	for (i = 0; i < ways; i++) {
		f = &set[i];
		if (!f->dentry) {
			victim = f;
			break;
		}
		if (!victim || f->used < victim->used)
			victim = f;
	}
	if (victim->dentry) {
		this_cpu_inc(nfsd_exp_borrow_pcpu.fh_evict);
		nfsd_fh_ent_put(victim);
	}
	victim->exp = exp;
	victim->dentry = dget(dentry);
	memcpy(victim->fid, fid, len * sizeof(u32));
	victim->len = len;
	victim->fileid_type = fileid_type;
	victim->used = ++s->clock;
	victim->last = seconds_since_boot();
	s->fh_mru = victim - s->fh;
	this_cpu_inc(nfsd_exp_borrow_pcpu.fh_fill);
}

/* The entry an svc_fh's lent dentry came from, or NULL. */
static struct nfsd_fh_slot_ent *nfsd_fh_lent_ent(const struct svc_fh *fhp)
{
	struct nfsd_exp_slot *s = fhp->fh_exp_slot;
	struct nfsd_fh_slot_ent *f;

	if (!fhp->fh_dentry_lent || !s || !s->nfh)
		return NULL;
	/* a hit made it the most recent; only the slot's owner moves it */
	f = &s->fh[s->fh_mru];
	return f->dentry == fhp->fh_dentry ? f : NULL;
}

/**
 * nfsd_fh_borrow_file - the open file kept with an svc_fh's lent dentry
 * @fhp: an svc_fh whose dentry is lent (fh_dentry_lent), its slot held
 *
 * Return: the kept nfsd_file, lent: no reference is taken for the
 * caller, and it stays the slot's until @fhp's slot is returned.  The
 * caller checks that it still serves (nfsd_file_lookup_cached()).  NULL
 * when none is kept or @fhp's dentry is not lent.
 */
struct nfsd_file *nfsd_fh_borrow_file(const struct svc_fh *fhp)
{
	struct nfsd_fh_slot_ent *f = nfsd_fh_lent_ent(fhp);

	return f ? f->nf : NULL;
}

/**
 * nfsd_fh_borrow_keep_file - keep an open file with an svc_fh's lent dentry
 * @fhp: an svc_fh whose dentry is lent (fh_dentry_lent), its slot held
 * @nf: the file to keep, the caller's reference left to it; NULL to keep
 *	none
 *
 * The entry takes a reference of its own on @nf and drops the one on
 * the file it kept before.  May sleep, when that was the last.
 */
void nfsd_fh_borrow_keep_file(const struct svc_fh *fhp, struct nfsd_file *nf)
{
	struct nfsd_fh_slot_ent *f = nfsd_fh_lent_ent(fhp);
	struct nfsd_file *old;

	if (!f || f->nf == nf)
		return;
	old = f->nf;
	f->nf = nf ? nfsd_file_get(nf) : NULL;
	if (old)
		nfsd_file_put(old);
}

/*
 * The sweep: every fh_borrow_ttl seconds while any slot is registered,
 * each idle slot is claimed as a drain claims it, and its kept file
 * handles unused for @ttl seconds at @now, or whose file is unlinked, are
 * dropped: an unlinked file's dentry is handed to the nfsd threads.  A
 * slot in use is left to the next sweep.  Under nfsd_exp_slots_mutex, so
 * it never runs beside a drain.  Returns whether any slot is still
 * registered.
 */
VISIBLE_IF_KUNIT bool nfsd_fh_slots_sweep(time64_t now, unsigned int ttl)
{
	struct nfsd_fh_slot_ent *f;
	struct nfsd_exp_slot *s;
	unsigned int i;
	bool more;

	mutex_lock(&nfsd_exp_slots_mutex);
	list_for_each_entry(s, &nfsd_exp_slots, link) {
		if (!s->nfh)
			continue;
		spin_lock(&s->lock);
		if (s->borrowed) {
			spin_unlock(&s->lock);
			continue;
		}
		s->borrowed = true;
		spin_unlock(&s->lock);
		for (i = 0; i < s->nfh; i++) {
			f = &s->fh[i];
			if (f->dentry && (now - f->last >= ttl ||
					  !d_inode(f->dentry)->i_nlink)) {
				if (d_inode(f->dentry)->i_nlink ||
				    !nfsd_fh_ent_dispose(f))
					nfsd_fh_ent_put(f);
				this_cpu_inc(nfsd_exp_borrow_pcpu.fh_aged);
			}
		}
		spin_lock(&s->lock);
		s->borrowed = false;
		spin_unlock(&s->lock);
	}
	more = !list_empty(&nfsd_exp_slots);
	mutex_unlock(&nfsd_exp_slots_mutex);
	return more;
}

static void nfsd_fh_slots_age(struct work_struct *work)
{
	unsigned int ttl = nfsd_fh_ttl();

	/* a slot registered meanwhile queues the work itself */
	if (nfsd_fh_slots_sweep(seconds_since_boot(), ttl))
		queue_delayed_work(system_dfl_wq, &nfsd_fh_age_work, ttl * HZ);
}

#if IS_ENABLED(CONFIG_KUNIT)
/* Set fh_borrow_ttl, so that the suites keep the sweep out of a case. */
unsigned int nfsd_fh_borrow_kunit_ttl(unsigned int ttl)
{
	return xchg(&fh_borrow_ttl, ttl);
}

/* Set fh_borrow_slots, read by the next nfsd_exp_slot_init(). */
unsigned int nfsd_fh_borrow_kunit_slots(unsigned int nr)
{
	return xchg(&fh_borrow_slots, nr);
}
#endif

/**
 * nfsd_exp_borrow_shutdown - stop the file handle sweep as nfsd unloads
 *
 * Every slot is gone by then, so the sweep does not queue itself again.
 */
void nfsd_exp_borrow_shutdown(void)
{
	cancel_delayed_work_sync(&nfsd_fh_age_work);
}

struct svc_export *
rqst_exp_parent(struct svc_rqst *rqstp, struct path *path)
{
	struct dentry *saved = dget(path->dentry);
	struct svc_export *exp = rqst_exp_get_by_name(rqstp, path);

	while (PTR_ERR(exp) == -ENOENT && !IS_ROOT(path->dentry)) {
		struct dentry *parent = dget_parent(path->dentry);
		dput(path->dentry);
		path->dentry = parent;
		exp = rqst_exp_get_by_name(rqstp, path);
	}
	dput(path->dentry);
	path->dentry = saved;
	return exp;
}

struct svc_export *rqst_find_fsidzero_export(struct svc_rqst *rqstp)
{
	u32 fsidv[2];

	mk_fsid(FSID_NUM, fsidv, 0, 0, 0, NULL);

	return rqst_exp_find(&rqstp->rq_chandle, SVC_NET(rqstp),
			     rqstp->rq_client, rqstp->rq_gssclient,
			     FSID_NUM, fsidv);
}

/*
 * Called when we need the filehandle for the root of the pseudofs,
 * for a given NFSv4 client.   The root is defined to be the
 * export point with fsid==0
 */
__be32
exp_pseudoroot(struct svc_rqst *rqstp, struct svc_fh *fhp)
{
	struct svc_export *exp;
	__be32 rv;

	exp = rqst_find_fsidzero_export(rqstp);
	if (IS_ERR(exp))
		return nfserrno(PTR_ERR(exp));
	rv = fh_compose(fhp, exp, exp->ex_path.dentry, NULL);
	exp_put(exp);
	return rv;
}

static struct flags {
	int flag;
	char *name[2];
} expflags[] = {
	{ NFSEXP_READONLY, {"ro", "rw"}},
	{ NFSEXP_INSECURE_PORT, {"insecure", ""}},
	{ NFSEXP_ROOTSQUASH, {"root_squash", "no_root_squash"}},
	{ NFSEXP_ALLSQUASH, {"all_squash", ""}},
	{ NFSEXP_ASYNC, {"async", "sync"}},
	{ NFSEXP_GATHERED_WRITES, {"wdelay", "no_wdelay"}},
	{ NFSEXP_NOREADDIRPLUS, {"nordirplus", ""}},
	{ NFSEXP_SECURITY_LABEL, {"security_label", ""}},
	{ NFSEXP_SIGN_FH, {"sign_fh", ""}},
	{ NFSEXP_NOHIDE, {"nohide", ""}},
	{ NFSEXP_NOSUBTREECHECK, {"no_subtree_check", ""}},
	{ NFSEXP_NOAUTHNLM, {"insecure_locks", ""}},
	{ NFSEXP_CROSSMOUNT, {"crossmnt", ""}},
	{ NFSEXP_V4ROOT, {"v4root", ""}},
	{ NFSEXP_PNFS, {"pnfs", ""}},
	{ 0, {"", ""}}
};

static void show_expflags(struct seq_file *m, int flags, int mask)
{
	struct flags *flg;
	int state, first = 0;

	for (flg = expflags; flg->flag; flg++) {
		if (flg->flag & ~mask)
			continue;
		state = (flg->flag & flags) ? 0 : 1;
		if (*flg->name[state])
			seq_printf(m, "%s%s", first++?",":"", flg->name[state]);
	}
}

static void show_secinfo_flags(struct seq_file *m, int flags)
{
	seq_printf(m, ",");
	show_expflags(m, flags, NFSEXP_SECINFO_FLAGS);
}

static bool secinfo_flags_equal(int f, int g)
{
	f &= NFSEXP_SECINFO_FLAGS;
	g &= NFSEXP_SECINFO_FLAGS;
	return f == g;
}

static int show_secinfo_run(struct seq_file *m, struct exp_flavor_info **fp, struct exp_flavor_info *end)
{
	int flags;

	flags = (*fp)->flags;
	seq_printf(m, ",sec=%d", (*fp)->pseudoflavor);
	(*fp)++;
	while (*fp != end && secinfo_flags_equal(flags, (*fp)->flags)) {
		seq_printf(m, ":%d", (*fp)->pseudoflavor);
		(*fp)++;
	}
	return flags;
}

static void show_secinfo(struct seq_file *m, struct svc_export *exp)
{
	struct exp_flavor_info *f;
	struct exp_flavor_info *end = exp->ex_flavors + exp->ex_nflavors;
	int flags;

	if (exp->ex_nflavors == 0)
		return;
	f = exp->ex_flavors;
	flags = show_secinfo_run(m, &f, end);
	if (!secinfo_flags_equal(flags, exp->ex_flags))
		show_secinfo_flags(m, flags);
	while (f != end) {
		flags = show_secinfo_run(m, &f, end);
		show_secinfo_flags(m, flags);
	}
}

static void exp_flags(struct seq_file *m, int flag, int fsid,
		kuid_t anonu, kgid_t anong, struct nfsd4_fs_locations *fsloc)
{
	struct user_namespace *userns = m->file->f_cred->user_ns;

	show_expflags(m, flag, NFSEXP_ALLFLAGS);
	if (flag & NFSEXP_FSID)
		seq_printf(m, ",fsid=%d", fsid);
	if (!uid_eq(anonu, make_kuid(userns, (uid_t)-2)) &&
	    !uid_eq(anonu, make_kuid(userns, 0x10000-2)))
		seq_printf(m, ",anonuid=%u", from_kuid_munged(userns, anonu));
	if (!gid_eq(anong, make_kgid(userns, (gid_t)-2)) &&
	    !gid_eq(anong, make_kgid(userns, 0x10000-2)))
		seq_printf(m, ",anongid=%u", from_kgid_munged(userns, anong));
	if (fsloc && fsloc->locations_count > 0) {
		char *loctype = (fsloc->migrated) ? "refer" : "replicas";
		int i;

		seq_printf(m, ",%s=", loctype);
		seq_escape(m, fsloc->locations[0].path, ",;@ \t\n\\");
		seq_putc(m, '@');
		seq_escape(m, fsloc->locations[0].hosts, ",;@ \t\n\\");
		for (i = 1; i < fsloc->locations_count; i++) {
			seq_putc(m, ';');
			seq_escape(m, fsloc->locations[i].path, ",;@ \t\n\\");
			seq_putc(m, '@');
			seq_escape(m, fsloc->locations[i].hosts, ",;@ \t\n\\");
		}
	}
}

static int e_show(struct seq_file *m, void *p)
{
	struct cache_head *cp = p;
	struct svc_export *exp = container_of(cp, struct svc_export, h);
	struct cache_detail *cd = m->private;
	bool export_stats = is_export_stats_file(m);

	if (p == SEQ_START_TOKEN) {
		seq_puts(m, "# Version 1.1\n");
		if (export_stats)
			seq_puts(m, "# Path Client Start-time\n#\tStats\n");
		else
			seq_puts(m, "# Path Client(Flags) # IPs\n");
		return 0;
	}

	if (cache_check_rcu(cd, &exp->h, NULL))
		return 0;
	/*
	 * sunrpc_cache_update() leaves a replaced entry hashed, with an
	 * expiry_time of zero, until cache_clean() removes it. It shares
	 * export_stats with its replacement, so showing it would count the
	 * same traffic twice.
	 */
	if (export_stats && !exp->h.expiry_time)
		return 0;

	return svc_export_show(m, cd, cp);
}

const struct seq_operations nfs_exports_op = {
	.start	= cache_seq_start_rcu,
	.next	= cache_seq_next_rcu,
	.stop	= cache_seq_stop_rcu,
	.show	= e_show,
};

/*
 * Initialize the exports module.
 */
int
nfsd_export_init(struct net *net)
{
	int rv;
	struct nfsd_net *nn = net_generic(net, nfsd_net_id);

	dprintk("nfsd: initializing export module (net: %x).\n", net->ns.inum);

	spin_lock_init(&nn->export_stats_lock);
	hash_init(nn->export_stats_hash);
	INIT_DELAYED_WORK(&nn->export_stats_reaper, export_stats_reap);

	nn->svc_export_cache = cache_create_net(&svc_export_cache_template, net);
	if (IS_ERR(nn->svc_export_cache))
		return PTR_ERR(nn->svc_export_cache);
	rv = cache_register_net(nn->svc_export_cache, net);
	if (rv)
		goto destroy_export_cache;

	nn->svc_expkey_cache = cache_create_net(&svc_expkey_cache_template, net);
	if (IS_ERR(nn->svc_expkey_cache)) {
		rv = PTR_ERR(nn->svc_expkey_cache);
		goto unregister_export_cache;
	}
	rv = cache_register_net(nn->svc_expkey_cache, net);
	if (rv)
		goto destroy_expkey_cache;
	return 0;

destroy_expkey_cache:
	cache_destroy_net(nn->svc_expkey_cache, net);
unregister_export_cache:
	cache_unregister_net(nn->svc_export_cache, net);
destroy_export_cache:
	cache_destroy_net(nn->svc_export_cache, net);
	/* Entries purged above drop their export_stats from an RCU callback */
	export_stats_shutdown(nn);
	return rv;
}

/*
 * Flush exports table - called when last nfsd thread is killed
 */
void
nfsd_export_flush(struct net *net)
{
	struct nfsd_net *nn = net_generic(net, nfsd_net_id);

	nfsd_exp_slots_drain();
	cache_purge(nn->svc_expkey_cache);
	cache_purge(nn->svc_export_cache);
}

/*
 * Shutdown the exports module.
 */
void
nfsd_export_shutdown(struct net *net)
{
	struct nfsd_net *nn = net_generic(net, nfsd_net_id);

	dprintk("nfsd: shutting down export module (net: %x).\n", net->ns.inum);

	cache_unregister_net(nn->svc_expkey_cache, net);
	cache_unregister_net(nn->svc_export_cache, net);
	cache_destroy_net(nn->svc_expkey_cache, net);
	cache_destroy_net(nn->svc_export_cache, net);
	export_stats_shutdown(nn);
	svcauth_unix_purge(net);

	dprintk("nfsd: export shutdown complete (net: %x).\n", net->ns.inum);
}
