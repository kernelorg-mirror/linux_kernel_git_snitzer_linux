// SPDX-License-Identifier: GPL-2.0-only
/*
 * NFS client support for local clients to bypass network stack
 *
 * Copyright (C) 2014 Weston Andros Adamson <dros@primarydata.com>
 * Copyright (C) 2019 Trond Myklebust <trond.myklebust@hammerspace.com>
 * Copyright (C) 2024 Mike Snitzer <snitzer@hammerspace.com>
 * Copyright (C) 2024 NeilBrown <neilb@suse.de>
 */

#include <linux/module.h>
#include <linux/errno.h>
#include <linux/vfs.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/inet.h>
#include <linux/sunrpc/addr.h>
#include <linux/inetdevice.h>
#include <net/addrconf.h>
#include <linux/nfs_common.h>
#include <linux/nfslocalio.h>
#include <linux/bvec.h>
#include <linux/sched/mm.h>
#include <linux/cpumask.h>
#include <linux/sched/isolation.h>
#include <linux/topology.h>
#include <linux/smp.h>
#include <linux/preempt.h>
#include <linux/rcupdate.h>
#include <linux/task_work.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/percpu.h>
#include <linux/magic.h>
#include <linux/blkdev.h>
#include <linux/pagemap.h>

#include <linux/nfs.h>
#include <linux/nfs_fs.h>
#include <linux/nfs_xdr.h>
#include <linux/nfs_page.h>

#include "internal.h"
#include "netns.h"
#include "pnfs.h"
#include "nfstrace.h"
#include "localio_cpu.h"
#include <linux/nfs_dio.h>

#define NFSDBG_FACILITY		NFSDBG_VFS

struct nfs_local_kiocb {
	struct kiocb		kiocb;
	struct bio_vec		*bvec;
	struct nfs_pgio_header	*hdr;
	struct work_struct	work;
	struct work_struct	submit_work;
	struct callback_head	completion_work;
	void (*aio_complete)(struct nfs_local_kiocb *iocb);
	struct nfsd_file	*localio;
	/* Begin mostly DIO-specific members */
	short int		end_iter_index;
	atomic_t		n_iters;
	struct nfs_dio_split	split;
	/* A synchronous write is persisted once, after all its segments */
	bool			sync;
	bool			datasync;
	bool			bvec_is_inline;
	bool			write_hold;
	/* A deferrable read tried inline with IOCB_NOWAIT; see nfs_local_do_read() */
	bool			internal_nowait;
	/* ... and refused: the n_iters zero-winner restarts it */
	bool			refused;
	/* For nfs_local_count_io(): bytes moved, and why any were copied */
	bool			moved;
	u8			copy_causes;
	/* End mostly DIO-specific members */
};

struct nfs_local_fsync_ctx {
	struct nfsd_file	*localio;
	struct nfs_commit_data	*data;
	struct work_struct	work;
};

static bool localio_enabled __read_mostly = true;

static void nfs_local_probe_all(void);

/*
 * localio_enabled is checked on every I/O, so turning it off stops LOCALIO
 * at once and turning it back on resumes it for clients that use it.  A
 * client that probed while it was off was disabled, and nothing probes it
 * again: turning it on probes every client that does not use LOCALIO.
 */
static int localio_enabled_set(const char *val, const struct kernel_param *kp)
{
	bool was = READ_ONCE(localio_enabled);
	int ret;

	ret = param_set_bool(val, kp);
	if (!ret && !was && READ_ONCE(localio_enabled))
		nfs_local_probe_all();
	return ret;
}

static const struct kernel_param_ops localio_enabled_ops = {
	.set = localio_enabled_set,
	.get = param_get_bool,
};
module_param_cb(localio_enabled, &localio_enabled_ops, &localio_enabled, 0644);

/*
 * Seconds the LOCALIO probe waits for each reply.  With 0, the probe uses
 * the NFS client's timeouts instead.
 */
static unsigned int localio_timeout __read_mostly = 10;

static int localio_timeout_set(const char *val, const struct kernel_param *kp)
{
	return param_set_uint_minmax(val, kp, 0, 600);
}

static const struct kernel_param_ops localio_timeout_ops = {
	.set = localio_timeout_set,
	.get = param_get_uint,
};
module_param_cb(localio_timeout, &localio_timeout_ops, &localio_timeout, 0644);
MODULE_PARM_DESC(localio_timeout,
		 "LOCALIO probe timeout in seconds (default 10), 0 to use the mount's default");

bool nfs_localio_optimized_completion __read_mostly = true;
module_param_named(localio_optimized_completion,
		   nfs_localio_optimized_completion, bool, 0444);
MODULE_PARM_DESC(localio_optimized_completion,
		 "Enable optimized LOCALIO completion routing (default on; load-time only). Does not resolve the inherited LOCALIO/XFS/MM lock-order risk; see kernel documentation.");

bool localio_direct_request_batching __read_mostly;
module_param(localio_direct_request_batching, bool, 0444);
MODULE_PARM_DESC(localio_direct_request_batching,
		 "Enable experimental LOCALIO direct request batching (default off)");

enum nfs_local_direct_write_policy {
	NFS_LOCAL_DIRECT_WRITE_SYNC = 0,
	NFS_LOCAL_DIRECT_WRITE_DSYNC = 1,
	NFS_LOCAL_DIRECT_WRITE_UNSTABLE = 2,
};

static unsigned int localio_direct_write_policy __read_mostly =
	NFS_LOCAL_DIRECT_WRITE_DSYNC;

static int param_set_localio_direct_write_policy(const char *val,
						 const struct kernel_param *kp)
{
	unsigned int policy;
	int ret;

	ret = kstrtouint(val, 0, &policy);
	if (ret)
		return ret;
	if (policy > NFS_LOCAL_DIRECT_WRITE_UNSTABLE)
		return -EINVAL;
	*(unsigned int *)kp->arg = policy;
	return 0;
}

static const struct kernel_param_ops localio_direct_write_policy_ops = {
	.set = param_set_localio_direct_write_policy,
	.get = param_get_uint,
};
module_param_cb(localio_direct_write_policy, &localio_direct_write_policy_ops,
		&localio_direct_write_policy, 0444);
MODULE_PARM_DESC(localio_direct_write_policy,
		 "LOCALIO direct write stability: 0=sync, 1=dsync (default), 2=unstable plus COMMIT");

static void nfs_local_do_read(struct nfs_local_kiocb *iocb,
			      const struct rpc_call_ops *call_ops);
static void nfs_local_do_write(struct nfs_local_kiocb *iocb,
			       const struct rpc_call_ops *call_ops);

static inline bool nfs_client_is_local(const struct nfs_client *clp)
{
	return !!rcu_access_pointer(clp->cl_uuid.net);
}

bool nfs_server_is_local(const struct nfs_client *clp)
{
	return nfs_client_is_local(clp) && localio_enabled;
}
EXPORT_SYMBOL_GPL(nfs_server_is_local);

bool nfs_local_dsync_enabled(void)
{
	return localio_direct_write_policy == NFS_LOCAL_DIRECT_WRITE_DSYNC;
}

int nfs_local_direct_write_flush(struct kiocb *iocb)
{
	if (localio_direct_write_policy == NFS_LOCAL_DIRECT_WRITE_SYNC ||
	    !nfs_server_is_local(NFS_SERVER(file_inode(iocb->ki_filp))->nfs_client))
		return FLUSH_COND_STABLE;
	if (nfs_local_dsync_enabled() && (iocb->ki_flags & IOCB_SYNC))
		return FLUSH_STABLE;
	/* DSYNC is selected at dispatch; unstable requests commit on completion. */
	return 0;
}

/*
 * Data copies LOCALIO O_DIRECT I/O still makes, counted by the bytes each
 * segment actually transferred, as it completes: a direct segment's bytes
 * are direct_bytes, unless the backing mapping bounces direct I/O
 * (mapping_stable_writes(), the stable_writes cause); a buffered one's are
 * copied, under the cause nfs_local_seg_copy_cause() gives.  A restarted
 * I/O (short transfer, stateid or READ_PLUS retry) adds the segments of its
 * own re-split; a NOWAIT I/O that is refused, or that moves nothing,
 * counts nothing.  ios and copied_ios are counted once per I/O (one
 * nfs_pgio_header), at its final completion, if it moved any byte:
 * copied_ios is the number of I/Os with any copied byte, and
 * <cause>_ios the number with any byte copied for that cause, so one I/O
 * can count under more than one cause.  bytes is what was transferred,
 * not what was asked for: after a stateid or READ_PLUS retry it can exceed
 * the requested size, since both attempts' transfers are counted.
 *
 * Known blind spot: a backing file system that falls back to buffered I/O
 * inside ->write_iter() (-ENOTBLK, e.g. XFS for a reflinked inode or a
 * failed page cache invalidation) copies bytes counted here as direct.
 *
 * The stable_writes classification matches XFS, the product's backing file
 * system, which bounces direct I/O exactly when the mapping has stable
 * writes.  Other file systems differ: btrfs bounces checksummed direct
 * writes whatever the mapping says (counted here as direct), and ext4 does
 * not bounce on a stable-writes device (counted here as copied).
 *
 * Scope: the LOCALIO client only.  NFSD's own nfs_dio_split() callers are
 * not counted.
 *
 * The counters are per-CPU u64s, so counting costs a few local adds, with
 * no lock, shared atomic or allocation.  /sys/kernel/debug/nfs_localio_copies
 * sums them unsynchronised: a 32-bit kernel can read a torn value, and the
 * reset done by a write to the file is not an exact cut.
 */
struct nfs_local_copy_stats {
	u64	ios;
	u64	bytes;
	u64	direct_bytes;
	u64	copied_ios;
	u64	copy_ios[NFS_LOCAL_COPY_NR];
	u64	copy_bytes[NFS_LOCAL_COPY_NR];
};

enum { NFS_LOCAL_COPY_WRITE, NFS_LOCAL_COPY_READ, NFS_LOCAL_COPY_DIRS };

static DEFINE_PER_CPU(struct nfs_local_copy_stats,
		      nfs_local_copy_stats[NFS_LOCAL_COPY_DIRS]);

static const char * const nfs_local_copy_names[NFS_LOCAL_COPY_NR] = {
	[NFS_LOCAL_COPY_MERGE_TAIL]	= "merge_tail",
	[NFS_LOCAL_COPY_SMALL]		= "small",
	[NFS_LOCAL_COPY_PRP_GAP]	= "prp_gap",
	[NFS_LOCAL_COPY_MEM_MISALIGNED]	= "mem_misaligned",
	[NFS_LOCAL_COPY_NO_MIDDLE]	= "no_middle",
	[NFS_LOCAL_COPY_NO_ALIGNMENT]	= "no_alignment",
	[NFS_LOCAL_COPY_STABLE_WRITES]	= "stable_writes",
};

static_assert(NFS_LOCAL_COPY_NR <= BITS_PER_BYTE);

static struct dentry *nfs_local_copies_dentry;

static inline int nfs_local_copy_dir(const struct nfs_pgio_header *hdr)
{
	return hdr->rw_mode & FMODE_READ ? NFS_LOCAL_COPY_READ :
					   NFS_LOCAL_COPY_WRITE;
}

/**
 * nfs_local_count_seg - account the bytes one O_DIRECT segment transferred
 * @iocb: the I/O the segment belongs to
 * @seg: the segment
 * @status: what its ->read_iter() or ->write_iter() returned or completed
 *	with: the bytes transferred, or a negative errno
 */
static void nfs_local_count_seg(struct nfs_local_kiocb *iocb,
				const struct nfs_dio_seg *seg, long status)
{
	int dir = nfs_local_copy_dir(iocb->hdr);
	enum nfs_local_copy_cause cause;
	bool stable;

	if (status <= 0 || !test_bit(NFS_IOHDR_ODIRECT, &iocb->hdr->flags))
		return;
	stable = (seg->flags & IOCB_DIRECT) &&
		 mapping_stable_writes(iocb->kiocb.ki_filp->f_mapping);
	cause = nfs_local_seg_copy_cause(&iocb->split, seg, stable);

	iocb->moved = true;
	this_cpu_add(nfs_local_copy_stats[dir].bytes, status);
	if (cause == NFS_LOCAL_COPY_NONE) {
		this_cpu_add(nfs_local_copy_stats[dir].direct_bytes, status);
		return;
	}
	iocb->copy_causes |= BIT(cause);
	this_cpu_add(nfs_local_copy_stats[dir].copy_bytes[cause], status);
}

/**
 * nfs_local_count_io - account one O_DIRECT I/O at its final completion
 * @iocb: the I/O
 *
 * Counts it once, if any of its segments, restarts included, moved data.
 */
static void nfs_local_count_io(const struct nfs_local_kiocb *iocb)
{
	int dir = nfs_local_copy_dir(iocb->hdr);
	unsigned long causes = iocb->copy_causes;
	unsigned int c;

	if (!iocb->moved)
		return;
	this_cpu_inc(nfs_local_copy_stats[dir].ios);
	if (!causes)
		return;
	this_cpu_inc(nfs_local_copy_stats[dir].copied_ios);
	for_each_set_bit(c, &causes, NFS_LOCAL_COPY_NR)
		this_cpu_inc(nfs_local_copy_stats[dir].copy_ios[c]);
}

static void nfs_local_copies_sum(int dir, struct nfs_local_copy_stats *sum)
{
	unsigned int cpu, c;

	memset(sum, 0, sizeof(*sum));
	for_each_possible_cpu(cpu) {
		const struct nfs_local_copy_stats *s =
			per_cpu_ptr(&nfs_local_copy_stats[dir], cpu);

		sum->ios += READ_ONCE(s->ios);
		sum->bytes += READ_ONCE(s->bytes);
		sum->direct_bytes += READ_ONCE(s->direct_bytes);
		sum->copied_ios += READ_ONCE(s->copied_ios);
		for (c = 0; c < NFS_LOCAL_COPY_NR; c++) {
			sum->copy_ios[c] += READ_ONCE(s->copy_ios[c]);
			sum->copy_bytes[c] += READ_ONCE(s->copy_bytes[c]);
		}
	}
}

static int nfs_local_copies_show(struct seq_file *m, void *v)
{
	static const char * const prefix[NFS_LOCAL_COPY_DIRS] = {
		[NFS_LOCAL_COPY_WRITE]	= "",
		[NFS_LOCAL_COPY_READ]	= "read_",
	};
	struct nfs_local_copy_stats sum;
	u64 copy_bytes;
	int dir, c;

	for (dir = 0; dir < NFS_LOCAL_COPY_DIRS; dir++) {
		const char *p = prefix[dir];

		nfs_local_copies_sum(dir, &sum);
		copy_bytes = 0;
		for (c = NFS_LOCAL_COPY_NONE + 1; c < NFS_LOCAL_COPY_NR; c++)
			copy_bytes += sum.copy_bytes[c];
		seq_printf(m, "%sios: %llu\n", p, sum.ios);
		seq_printf(m, "%sbytes: %llu\n", p, sum.bytes);
		seq_printf(m, "%sdirect_bytes: %llu\n", p, sum.direct_bytes);
		seq_printf(m, "%scopied_ios: %llu\n", p, sum.copied_ios);
		seq_printf(m, "%scopied_bytes: %llu\n", p, copy_bytes);
		for (c = NFS_LOCAL_COPY_NONE + 1; c < NFS_LOCAL_COPY_NR; c++) {
			seq_printf(m, "%s%s_ios: %llu\n", p,
				   nfs_local_copy_names[c], sum.copy_ios[c]);
			seq_printf(m, "%s%s_bytes: %llu\n", p,
				   nfs_local_copy_names[c], sum.copy_bytes[c]);
		}
	}
	return 0;
}

static int nfs_local_copies_open(struct inode *inode, struct file *file)
{
	return single_open(file, nfs_local_copies_show, NULL);
}

/*
 * Any write resets the counters.  An I/O counted concurrently may be lost
 * or kept in part, or count its I/O without its bytes; the reset marks the
 * start of a measurement, not an exact cut.
 */
static ssize_t nfs_local_copies_write(struct file *file,
				      const char __user *buf, size_t count,
				      loff_t *ppos)
{
	unsigned int cpu;
	int dir;

	for_each_possible_cpu(cpu)
		for (dir = 0; dir < NFS_LOCAL_COPY_DIRS; dir++)
			memset(per_cpu_ptr(&nfs_local_copy_stats[dir], cpu), 0,
			       sizeof(struct nfs_local_copy_stats));
	return count;
}

static const struct file_operations nfs_local_copies_fops = {
	.owner		= THIS_MODULE,
	.open		= nfs_local_copies_open,
	.read		= seq_read,
	.write		= nfs_local_copies_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

/**
 * nfs_local_copies_init - create /sys/kernel/debug/nfs_localio_copies
 *
 * Without debugfs the counters still run but cannot be read.
 */
void __init nfs_local_copies_init(void)
{
	nfs_local_copies_dentry = debugfs_create_file("nfs_localio_copies",
						      0600, NULL, NULL,
						      &nfs_local_copies_fops);
}

/**
 * nfs_local_copies_exit - remove /sys/kernel/debug/nfs_localio_copies
 */
void nfs_local_copies_exit(void)
{
	debugfs_remove(nfs_local_copies_dentry);
	nfs_local_copies_dentry = NULL;
}

/*
 * UUID_IS_LOCAL XDR functions
 */

static void localio_xdr_enc_uuidargs(struct rpc_rqst *req,
				     struct xdr_stream *xdr,
				     const void *data)
{
	const u8 *uuid = data;

	encode_opaque_fixed(xdr, uuid, UUID_SIZE);
}

static int localio_xdr_dec_uuidres(struct rpc_rqst *req,
				   struct xdr_stream *xdr,
				   void *result)
{
	/* void return */
	return 0;
}

static const struct rpc_procinfo nfs_localio_procedures[] = {
	[LOCALIOPROC_UUID_IS_LOCAL] = {
		.p_proc = LOCALIOPROC_UUID_IS_LOCAL,
		.p_encode = localio_xdr_enc_uuidargs,
		.p_decode = localio_xdr_dec_uuidres,
		.p_arglen = XDR_QUADLEN(UUID_SIZE),
		.p_replen = 0,
		.p_statidx = LOCALIOPROC_UUID_IS_LOCAL,
		.p_name = "UUID_IS_LOCAL",
	},
};

static unsigned int nfs_localio_counts[ARRAY_SIZE(nfs_localio_procedures)];
static const struct rpc_version nfslocalio_version1 = {
	.number			= 1,
	.nrprocs		= ARRAY_SIZE(nfs_localio_procedures),
	.procs			= nfs_localio_procedures,
	.counts			= nfs_localio_counts,
};

static const struct rpc_version *nfslocalio_version[] = {
       [1]			= &nfslocalio_version1,
};

extern const struct rpc_program nfslocalio_program;
static struct rpc_stat		nfslocalio_rpcstat = { &nfslocalio_program };

const struct rpc_program nfslocalio_program = {
	.name			= "nfslocalio",
	.number			= NFS_LOCALIO_PROGRAM,
	.nrvers			= ARRAY_SIZE(nfslocalio_version),
	.version		= nfslocalio_version,
	.stats			= &nfslocalio_rpcstat,
};

/*
 * nfs_init_localioclient - Initialise an NFS localio client connection
 *
 * A server that does not support LOCALIO may not answer its RPCs at all.
 * The probe shares the NFS client's transport and runs beside its RPCs.
 * With localio_timeout set, it gets a quiet, soft timeout of that many
 * seconds of its own, whatever timeouts the mount uses.  With 0, it uses
 * the NFS client's timeouts, as an NFS RPC would.
 */
static struct rpc_clnt *nfs_init_localioclient(struct nfs_client *clp)
{
	unsigned int timeout_secs = READ_ONCE(localio_timeout);
	struct rpc_clnt *parent = clp->cl_rpcclient;
	struct rpc_clnt *probe = NULL, *rpcclient_localio;

	/*
	 * rpc_bind_new_program() pings the new program with the timeout of
	 * the client it clones, so set the probe's timeout on a private
	 * clone first.  The clone's cl_timeout points at the transport's
	 * timeout: give it its own copy rather than write through it.
	 */
	if (timeout_secs) {
		probe = rpc_clone_client(parent);
		if (IS_ERR(probe))
			return probe;
		probe->cl_timeout_default = (struct rpc_timeout) {
			.to_initval	= timeout_secs * HZ,
			.to_maxval	= timeout_secs * HZ,
			.to_retries	= 0,
		};
		probe->cl_timeout = &probe->cl_timeout_default;
		probe->cl_softrtry = 1;
		probe->cl_noretranstimeo = 0;
		probe->cl_chatty = 0;
		parent = probe;
	}

	rpcclient_localio = rpc_bind_new_program(parent, &nfslocalio_program, 1);
	/* The new client holds a reference to its parent, the probe clone */
	if (probe)
		rpc_shutdown_client(probe);

	dprintk_rcu("%s: server (%s) %s NFS LOCALIO.\n",
		__func__, rpc_peeraddr2str(clp->cl_rpcclient, RPC_DISPLAY_ADDR),
		(IS_ERR(rpcclient_localio) ? "does not support" : "supports"));

	return rpcclient_localio;
}

static bool nfs_server_uuid_is_local(struct nfs_client *clp)
{
	u8 uuid[UUID_SIZE];
	struct rpc_message msg = {
		.rpc_argp = &uuid,
	};
	struct rpc_clnt *rpcclient_localio;
	int status;

	rpcclient_localio = nfs_init_localioclient(clp);
	if (IS_ERR(rpcclient_localio))
		return false;

	export_uuid(uuid, &clp->cl_uuid.uuid);

	msg.rpc_proc = &nfs_localio_procedures[LOCALIOPROC_UUID_IS_LOCAL];
	status = rpc_call_sync(rpcclient_localio, &msg, 0);
	dprintk("%s: NFS reply UUID_IS_LOCAL: status=%d\n",
		__func__, status);
	rpc_shutdown_client(rpcclient_localio);

	/* Acquire pairs with nfs_uuid_is_local's session publication. */
	if (status || !smp_load_acquire(&clp->cl_uuid.net))
		return false;

	return true;
}

/*
 * nfs_local_probe - probe local i/o support for an nfs_server and nfs_client
 * - called after alloc_client and init_client (so cl_rpcclient exists)
 * - this function is idempotent, it can be called for old or new clients
 */
static void nfs_local_probe(struct nfs_client *clp)
{
	/* Disallow localio if disabled via sysfs or AUTH_SYS isn't used */
	if (!localio_enabled ||
	    clp->cl_rpcclient->cl_auth->au_flavor != RPC_AUTH_UNIX) {
		nfs_localio_disable_client(clp);
		return;
	}

	if (nfs_client_is_local(clp))
		return;

	if (!nfs_uuid_begin(&clp->cl_uuid))
		return;
	if (nfs_server_uuid_is_local(clp))
		nfs_localio_enable_client(clp);
	nfs_uuid_end(&clp->cl_uuid);
}

void nfs_local_probe_async_work(struct work_struct *work)
{
	struct nfs_client *clp =
		container_of(work, struct nfs_client, cl_local_probe_work);

	nfs_local_probe(clp);
	/* The reference nfs_local_probe_async() took for this work */
	nfs_put_client(clp);
}

/*
 * The work is part of the client, so it holds a reference on the client
 * from when it is queued until it has run: the last nfs_put_client()
 * cannot free the client under a queued probe.
 */
void nfs_local_probe_async(struct nfs_client *clp)
{
	if (!refcount_inc_not_zero(&clp->cl_count))
		return;
	if (!queue_work(nfsiod_workqueue, &clp->cl_local_probe_work))
		nfs_put_client(clp);	/* already queued, with its reference */
}
EXPORT_SYMBOL_GPL(nfs_local_probe_async);

/* Probe every client, in every namespace, that does not use LOCALIO. */
static void nfs_local_probe_all(void)
{
	struct nfs_client *clp;
	struct net *net;

	/* Set on the module command line: there are no clients yet. */
	if (!nfs_net_id)
		return;

	down_read(&net_rwsem);
	for_each_net(net) {
		struct nfs_net *nn = net_generic(net, nfs_net_id);

		spin_lock(&nn->nfs_client_lock);
		list_for_each_entry(clp, &nn->nfs_client_list, cl_share_link)
			if (clp->cl_cons_state == NFS_CS_READY &&
			    !nfs_client_is_local(clp))
				nfs_local_probe_async(clp);
		spin_unlock(&nn->nfs_client_lock);
	}
	up_read(&net_rwsem);
}

/*
 * The NFSv4 client ID of @state_clp, so that nfsd doesn't recall that
 * client's own delegations, or 0 if there is none. nfs_open_local_fh()
 * only passes it on if @state_clp talks to the server it opens the file
 * on, since client IDs are only unique within one server.
 */
static u64 nfs_local_clientid(const struct nfs_client *state_clp)
{
#if IS_ENABLED(CONFIG_NFS_V4)
	if (!state_clp || state_clp->rpc_ops->version != 4)
		return 0;
	return state_clp->cl_clientid;
#else
	return 0;
#endif
}

/*
 * __nfs_local_open_fh - open a local filehandle in terms of nfsd_file.
 *
 * Returns a pointer to a struct nfsd_file or ERR_PTR.
 * Caller retains its cache owner and releases admission with
 * nfs_release_local_fh().
 */
static struct nfsd_file *
__nfs_local_open_fh(struct nfs_client *clp, const struct nfs_client *state_clp,
		    const struct cred *cred, struct nfs_fh *fh,
		    struct nfs_file_localio *nfl, struct nfsd_file __rcu **pnf,
		    const fmode_t mode)
{
	int status = 0;
	struct nfsd_file *localio;

	localio = nfs_open_local_fh(&clp->cl_uuid, clp->cl_rpcclient,
				    cred, fh, nfl, pnf, mode,
				    state_clp ? &state_clp->cl_uuid : NULL,
				    nfs_local_clientid(state_clp));
	if (IS_ERR(localio)) {
		status = PTR_ERR(localio);
		switch (status) {
		case -ENOMEM:
		case -ENXIO:
		case -ENOENT:
			/* Revalidate localio */
			nfs_localio_disable_client(clp);
			nfs_local_probe(clp);
		}
	}
	trace_nfs_local_open_fh(fh, mode, status);
	return localio;
}

/*
 * nfs_local_open_fh - open a local filehandle in terms of nfsd_file.
 * First checking if the open nfsd_file is already cached, otherwise
 * must __nfs_local_open_fh and insert the nfsd_file in nfs_file_localio.
 *
 * @clp is the client the I/O is done through. @state_clp is the NFSv4
 * client whose open state covers it, if any: the same client for NFSv4
 * I/O, the metadata server's client for pNFS I/O to a data server.
 *
 * Returns a pointer to a struct nfsd_file or NULL.
 */
struct nfsd_file *
nfs_local_open_fh(struct nfs_client *clp, const struct nfs_client *state_clp,
		  const struct cred *cred, struct nfs_fh *fh,
		  struct nfs_file_localio *nfl, const fmode_t mode)
{
	struct nfsd_file *nf, __rcu **pnf;

	if (!nfs_server_is_local(clp))
		return NULL;
	if (mode & ~(FMODE_READ | FMODE_WRITE))
		return NULL;

	if (mode & FMODE_WRITE)
		pnf = &nfl->rw_file;
	else
		pnf = &nfl->ro_file;

	nf = __nfs_local_open_fh(clp, state_clp, cred, fh, nfl, pnf, mode);
	if (IS_ERR(nf))
		return NULL;
	return nf;
}
EXPORT_SYMBOL_GPL(nfs_local_open_fh);

/*
 * Send up to rsize or wsize bytes of @iter by LOCALIO as one header holding
 * the pages, instead of an nfs_page for each page.  A zero return takes
 * nothing from the iterator, and the caller builds the I/O the usual way, an
 * nfs_page a page.  Once a header owns the pages, its normal direct
 * completion owns accounting, including an immediate LOCALIO submission
 * failure.
 */
ssize_t nfs_local_direct_pgio(struct nfs_pageio_descriptor *desc,
			      struct iov_iter *iter, loff_t pos)
{
	struct nfs_direct_req *dreq = desc->pg_dreq;
	struct inode *inode = desc->pg_inode;
	struct nfs_client *clp = NFS_SERVER(inode)->nfs_client;
	struct nfs_open_context *ctx = dreq->ctx;
	struct nfs_pgio_header *hdr;
	struct nfsd_file *localio;
	struct nfs_page *req;
	struct page **pages;
	size_t pgbase, iosize;
	ssize_t bytes, ret;
	unsigned int npages;
	bool write = iov_iter_rw(iter) == WRITE;
	bool nowait = desc->pg_nowait;
	bool pinned;
	gfp_t gfp = nowait ? GFP_NOWAIT : nfs_io_gfp_mask();
	size_t count = iov_iter_count(iter);

	/*
	 * A local MDS does not authorize bypassing a selected pNFS layout.  An
	 * I/O of no more than a page is one request either way, and a batch
	 * would add the array to it.
	 */
	if (desc->pg_ops != &nfs_pgio_rw_ops || count <= PAGE_SIZE)
		return 0;

	if (nowait) {
		/*
		 * A NOWAIT READ is batched from a bvec only and only whole,
		 * as nfs_direct_read_batch() batches one.  The local file is
		 * not opened, which may sleep: nfs_local_doio() uses the one
		 * published for NOWAIT I/O (ctx->nfl.nowait_file), as it does
		 * for a NOWAIT READ built an nfs_page a page.
		 */
		if (write || !iov_iter_is_bvec(iter))
			return 0;
		localio = NULL;
	} else {
		localio = nfs_local_open_fh(clp, clp, ctx->cred, NFS_FH(inode),
					    &ctx->nfl, ctx->mode);
		if (!localio)
			return 0;
	}

	/*
	 * A batch is at most rsize or wsize, as a READ or WRITE built an
	 * nfs_page a page is, so EOF and a short I/O fall where they would.
	 */
	iosize = max_t(size_t, write ? NFS_SERVER(inode)->wsize :
				     NFS_SERVER(inode)->rsize, PAGE_SIZE);
	bytes = nfs_direct_batch_pages(iter, iosize, &pages, &pgbase, &pinned,
				       gfp);
	if (bytes < 0) {
		ret = bytes;
		goto out_file;
	}
	npages = DIV_ROUND_UP(bytes + pgbase, PAGE_SIZE);
	if (nowait && bytes < count) {
		ret = 0;
		goto out_pages;
	}
	req = nfs_page_create_from_page(dreq->l_ctx, pages[0], false,
					pgbase, pos,
					min_t(size_t, bytes, PAGE_SIZE - pgbase),
					gfp);
	if (IS_ERR(req)) {
		ret = PTR_ERR(req);
		goto out_pages;
	}
	if (write)
		nfs_lock_request(req);
	hdr = nfs_pgio_header_from_pages(desc, req, pages, npages, bytes,
					 pinned);
	if (IS_ERR(hdr)) {
		ret = PTR_ERR(hdr);
		if (write)
			nfs_unlock_request(req);
		nfs_release_request(req);
		goto out_pages;
	}

	ret = nfs_initiate_pgio(NFS_CLIENT(inode), hdr, hdr->cred,
				NFS_PROTO(inode), desc->pg_rpc_callops,
				desc->pg_ioflags, RPC_TASK_CRED_NOREF, localio);
	/*
	 * A NOWAIT header refused when it is issued is completed with that
	 * error, so its bytes are reported as sent and the READ ends with
	 * -EAGAIN.
	 */
	return ret < 0 && !nowait ? ret : bytes;

out_pages:
	iov_iter_revert(iter, bytes);
	nfs_direct_release_batch(pages, npages, pinned);
	kvfree(pages);
out_file:
	if (!nowait)
		nfs_release_local_fh(&clp->cl_uuid);
	return nowait && ret == -ENOMEM ? -EAGAIN : ret;
}

/*
 * Ensure all page cache allocations are done from GFP_NOFS context to
 * prevent direct reclaim recursion back into NFS via nfs_writepages.
 */
static void
nfs_local_mapping_set_gfp_nofs_context(struct address_space *m)
{
	gfp_t gfp_mask = mapping_gfp_mask(m);

	mapping_set_gfp_mask(m, (gfp_mask & ~(__GFP_FS)));
}

void nfs_local_open_prepare(struct file *file)
{
	struct inode *inode = file_inode(file);
	struct nfs_open_context *ctx = nfs_file_open_context(file);
	struct nfs_client *clp = NFS_SERVER(inode)->nfs_client;
	struct nfsd_file *localio;

	localio = nfs_local_open_fh(clp, clp, ctx->cred, NFS_FH(inode),
				    &ctx->nfl, ctx->mode);
	if (localio) {
		struct file *backing = nfs_to->nfsd_file_file(localio);

		sb_init_dio_done_wq(file_inode(backing)->i_sb);
		if (!WARN_ON_ONCE(ctx->nfl.nowait_file)) {
			struct nfs_dio_policy policy;

			nfs_to->nfsd_file_dio_policy(localio, ITER_SOURCE, &policy);
			ctx->nfl.nowait_mem_align = policy.mem_align;
			ctx->nfl.nowait_offset_align = policy.offset_align;
			ctx->nfl.nowait_seg_boundary = policy.seg_boundary;
			nfs_to->nfsd_file_dio_policy(localio, ITER_DEST, &policy);
			ctx->nfl.nowait_read_offset_align = policy.offset_align;
			nfs_local_mapping_set_gfp_nofs_context(backing->f_mapping);
			get_file(backing);
			/* Publish the alignment fields with the retained file. */
			smp_store_release(&ctx->nfl.nowait_file, backing);
		}
		nfs_release_local_fh(&NFS_SERVER(inode)->nfs_client->cl_uuid);
	}
}
static void
nfs_local_iocb_free(struct nfs_local_kiocb *iocb)
{
	if (!iocb->bvec_is_inline)
		kfree(iocb->bvec);
	kfree(iocb);
}

static struct nfs_local_kiocb *
nfs_local_iocb_alloc(struct nfs_pgio_header *hdr,
		     gfp_t flags)
{
	struct nfs_local_kiocb *iocb;
	bool nowait = test_bit(NFS_IOHDR_NOWAIT, &hdr->flags);
	size_t alloc_size;

	alloc_size = sizeof(*iocb);
	if (nowait && hdr->page_array.npages == 1)
		alloc_size += sizeof(struct bio_vec);
	iocb = kzalloc(alloc_size, flags);
	if (iocb == NULL)
		return NULL;

	if (nowait && hdr->page_array.npages == 1) {
		iocb->bvec = (struct bio_vec *)(iocb + 1);
		iocb->bvec_is_inline = true;
	} else {
		iocb->bvec = kmalloc_objs(struct bio_vec,
					  hdr->page_array.npages, flags);
		if (!iocb->bvec) {
			kfree(iocb);
			return NULL;
		}
	}

	iocb->hdr = hdr;
	iocb->end_iter_index = -1;

	return iocb;
}

/*
 * Report a split through the tracepoints that predate the shared helper:
 * the geometry whenever one was computed, and "misaligned" when the payload
 * memory, its alignment or where its fragments' gaps fall, ruled the direct
 * middle out.
 */
static void
nfs_local_dio_trace(struct nfs_local_kiocb *iocb, int rw, loff_t offset,
		    size_t len, const struct nfs_dio_policy *policy)
{
	const struct nfs_dio_split *split = &iocb->split;
	enum nfs_dio_disposition disposition = split->disposition;
	struct nfs_local_dio local_dio = {
		.mem_align = policy->mem_align,
		.offset_align = policy->offset_align,
		.middle_offset = offset + split->prefix,
		.end_offset = offset + split->prefix + split->middle,
		.start_len = split->prefix,
		.middle_len = split->middle,
		.end_len = split->suffix,
	};
	struct inode *inode = iocb->hdr->inode;

	if (disposition == NFS_DIO_NO_ALIGNMENT ||
	    disposition == NFS_DIO_TOO_SMALL)
		return;
	if (rw == ITER_DEST)
		trace_nfs_local_dio_read(inode, offset, len, &local_dio);
	else
		trace_nfs_local_dio_write(inode, offset, len, &local_dio);
	if (disposition == NFS_DIO_MEM_MISALIGNED ||
	    disposition == NFS_DIO_GAP_MISALIGNED)
		trace_nfs_local_dio_misaligned(inode, local_dio.middle_offset,
					       local_dio.middle_len, &local_dio);
}

static noinline_for_stack void
nfs_local_iters_init(struct nfs_local_kiocb *iocb, int rw)
{
	struct nfs_pgio_header *hdr = iocb->hdr;
	struct file *file = iocb->kiocb.ki_filp;
	struct page **pagevec = hdr->page_array.pagevec;
	struct nfs_dio_seg *seg = &iocb->split.segs[0];
	unsigned long v, total;
	unsigned int base;
	size_t len;

	if (test_bit(NFS_IOHDR_FRAGMENTED, &hdr->flags)) {
		/*
		 * Kernel bvec fragments: the page array has one entry per
		 * request, and the requests carry the geometry.
		 */
		len = hdr->args.count;
		v = nfs_local_bvec_from_reqs(iocb->bvec,
					     hdr->page_array.npages,
					     &hdr->pages,
					     nfs_local_frag_skip(hdr), &len);
		goto split;
	}

	v = 0;
	total = hdr->args.count;
	base = hdr->args.pgbase;
	pagevec += base >> PAGE_SHIFT;
	base &= ~PAGE_MASK;
	while (total && v < hdr->page_array.npages) {
		len = min_t(size_t, total, PAGE_SIZE - base);
		bvec_set_page(&iocb->bvec[v], *pagevec, len, base);
		total -= len;
		++pagevec;
		++v;
		base = 0;
	}
	len = hdr->args.count - total;
split:
	/*
	 * A direct I/O is split the way nfsd_vfs_write() splits one, by the
	 * policy the server applies to this file: the aligned middle goes
	 * direct, a misaligned start or end is buffered (DONTCACHE, with its
	 * shared page held, for a write), and an I/O that cannot be direct at
	 * all is one buffered segment.  iocb->n_iters is the number of
	 * segments; the I/O completes after the last one, see
	 * nfs_local_pgio_done().
	 */
	iocb->end_iter_index = -1;
	if (test_bit(NFS_IOHDR_ODIRECT, &hdr->flags)) {
		struct nfs_dio_policy policy = {};
		bool nowait = test_bit(NFS_IOHDR_NOWAIT, &hdr->flags);

		if (nowait) {
			struct nfs_file_localio *nfl = &hdr->args.context->nfl;

			policy.mem_align = READ_ONCE(nfl->nowait_mem_align);
			policy.offset_align = rw == ITER_DEST ?
				READ_ONCE(nfl->nowait_read_offset_align) :
				READ_ONCE(nfl->nowait_offset_align);
			policy.seg_boundary = READ_ONCE(nfl->nowait_seg_boundary);
		} else {
			nfs_to->nfsd_file_dio_policy(iocb->localio, rw, &policy);
		}
		nfs_dio_split(file, &policy, rw, iocb->bvec, v,
			      hdr->args.offset, len, iocb->kiocb.ki_flags,
			      &iocb->split);
		nfs_local_dio_trace(iocb, rw, hdr->args.offset, len, &policy);
		if (iocb->split.disposition == NFS_DIO_DIRECT) {
			/*
			 * AIO completion is used when the direct middle is
			 * the last segment; see nfs_local_call_{read,write}.
			 */
			iocb->end_iter_index = iocb->split.nsegs - 1;
			/* Ensure DIO WRITE's IO on stable storage upon completion */
			if (!nowait && rw == ITER_SOURCE &&
			    localio_direct_write_policy == NFS_LOCAL_DIRECT_WRITE_SYNC)
				iocb->kiocb.ki_flags |= IOCB_DSYNC|IOCB_SYNC;
		}
		/* One additional token protects the submitter until its last file use. */
		atomic_set(&iocb->n_iters, iocb->split.nsegs + !nowait);
		return;
	}

	/* Buffered I/O: one segment, as the caller asked for it */
	iov_iter_bvec(&seg->iter, rw, iocb->bvec, v, len);
	seg->flags = iocb->kiocb.ki_flags;
	iocb->split.nsegs = 1;
	atomic_set(&iocb->n_iters,
		   test_bit(NFS_IOHDR_NOWAIT, &hdr->flags) ? 1 : 2);
}

static void
nfs_local_hdr_release(struct nfs_pgio_header *hdr,
		const struct rpc_call_ops *call_ops)
{
	call_ops->rpc_call_done(&hdr->task, hdr);
	call_ops->rpc_release(hdr);
}

static void
nfs_local_pgio_init(struct nfs_pgio_header *hdr,
		const struct rpc_call_ops *call_ops)
{
	hdr->task.tk_ops = call_ops;
	if (!hdr->task.tk_start)
		hdr->task.tk_start = ktime_get();
}

static bool nfs_local_pgio_done(struct nfs_local_kiocb *iocb, long status)
{
	struct nfs_pgio_header *hdr = iocb->hdr;

	/* Must handle partial completions */
	if (status >= 0) {
		hdr->res.count += status;
		/* @hdr was initialized to 0 (zeroed during allocation) */
		if (hdr->task.tk_status == 0)
			hdr->res.op_status = NFS4_OK;
	} else {
		hdr->res.op_status = nfs_localio_errno_to_nfs4_stat(status);
		hdr->task.tk_status = status;
	}

	BUG_ON(atomic_read(&iocb->n_iters) <= 0);
	return atomic_dec_and_test(&iocb->n_iters);
}

static void
nfs_local_iocb_release(struct nfs_local_kiocb *iocb)
{
	if (iocb->localio) {
		struct nfs_pgio_header *hdr = iocb->hdr;
		struct nfs_client *clp = hdr->ds_clp ?:
			NFS_SERVER(hdr->inode)->nfs_client;

		nfs_release_local_fh(&clp->cl_uuid);
	}
	nfs_local_iocb_free(iocb);
}

static void nfs_local_pgio_restart(struct nfs_local_kiocb *iocb,
				   struct nfs_pgio_header *hdr)
{
	int status = 0;

	iocb->kiocb.ki_pos = hdr->args.offset;
	iocb->kiocb.ki_flags &= ~(IOCB_DSYNC | IOCB_SYNC | IOCB_DIRECT |
				  IOCB_DONTCACHE | IOCB_NOWAIT);
	clear_bit(NFS_IOHDR_NOWAIT, &hdr->flags);
	iocb->kiocb.ki_complete = NULL;
	iocb->aio_complete = NULL;

	switch (hdr->rw_mode) {
	case FMODE_READ:
		nfs_local_iters_init(iocb, ITER_DEST);
		nfs_local_do_read(iocb, hdr->task.tk_ops);
		break;
	case FMODE_WRITE:
		nfs_local_iters_init(iocb, ITER_SOURCE);
		nfs_local_do_write(iocb, hdr->task.tk_ops);
		break;
	default:
		status = -EOPNOTSUPP;
	}

	if (unlikely(status != 0)) {
		nfs_local_iocb_release(iocb);
		hdr->task.tk_status = status;
		nfs_local_hdr_release(hdr, hdr->task.tk_ops);
	}
}

static void nfs_local_pgio_restart_work(struct work_struct *work)
{
	struct nfs_local_kiocb *iocb =
		container_of(work, struct nfs_local_kiocb, work);
	unsigned int nofs_flags = memalloc_nofs_save();

	nfs_local_pgio_restart(iocb, iocb->hdr);
	memalloc_nofs_restore(nofs_flags);
}

static void nfs_local_pgio_release(struct nfs_local_kiocb *iocb)
{
	struct nfs_pgio_header *hdr = iocb->hdr;
	struct rpc_task *task = &hdr->task;

	task->tk_action = NULL;
	task->tk_ops->rpc_call_done(task, hdr);

	if (task->tk_action == NULL) {
		nfs_local_count_io(iocb);
		nfs_local_iocb_release(iocb);
		task->tk_ops->rpc_release(hdr);
		return;
	}

	/*
	 * A restarted call (a short read or write, an NFSv4 stateid retry, the
	 * READ_PLUS to READ fallback) is re-issued.  Re-issuing it from here
	 * would nest another submission and completion beneath this frame for
	 * each restart, and a backing file that transfers a page per call then
	 * overflows the stack.  Re-issue from the LOCALIO workqueue: the depth
	 * stays constant and the remainder still starts only once the prefix
	 * has completed.  The caller may be running iocb->work; it is reused
	 * here because no caller touches the iocb after its release, and
	 * nothing else can queue iocb->work until the restarted I/O completes.
	 */
	INIT_WORK(&iocb->work, nfs_local_pgio_restart_work);
	queue_work(nfslocaliod_workqueue, &iocb->work);
}

static void nfs_local_pgio_complete(struct nfs_local_kiocb *iocb)
{
	unsigned int nofs_flags = memalloc_nofs_save();

	iocb->aio_complete(iocb);
	memalloc_nofs_restore(nofs_flags);
}

static void nfs_local_pgio_complete_work(struct work_struct *work)
{
	struct nfs_local_kiocb *iocb =
		container_of(work, struct nfs_local_kiocb, work);

	nfs_local_pgio_complete(iocb);
}

static void nfs_local_pgio_complete_task(struct callback_head *work)
{
	struct nfs_local_kiocb *iocb =
		container_of(work, struct nfs_local_kiocb, completion_work);

	nfs_local_pgio_complete(iocb);
}

static void nfs_local_pgio_complete_nfsiod(struct work_struct *work)
{
	struct nfs_local_kiocb *iocb =
		container_of(work, struct nfs_local_kiocb, work);

	nfs_local_pgio_complete(iocb);
}

/* rpc_call_done(), release and post-op getattr require sleepable context. */
static inline void nfs_local_pgio_aio_complete(struct nfs_local_kiocb *iocb)
{
	struct workqueue_struct *wq;

	/* A post-segment fsync must stay off reclaimable completion queues. */
	if (iocb->sync || !nfs_localio_optimized_completion_enabled())
		goto nfsiod;

	if (iocb->hdr->dreq) {
		init_task_work(&iocb->completion_work, nfs_local_pgio_complete_task);
		if (nfs_direct_queue_task_work(iocb->hdr->dreq,
					       &iocb->completion_work))
			return;
	}

	/* Async iomap creates this queue before submitting its first bio. */
	wq = READ_ONCE(file_inode(iocb->kiocb.ki_filp)->i_sb->s_dio_done_wq);
	/* RT cleanup tails may sleep after the last client reference is put. */
	if (!IS_ENABLED(CONFIG_PREEMPT_RT) && wq) {
		unsigned int cpu;

		preempt_disable();
		rcu_read_lock();
		cpu = raw_smp_processor_id();
		cpu = nfs_local_completion_cpu(cpu, cpumask_of_node(cpu_to_node(cpu)),
					       cpu_online_mask,
					       housekeeping_cpumask(HK_TYPE_WQ),
					       housekeeping_cpumask(HK_TYPE_DOMAIN));
		rcu_read_unlock();
		preempt_enable();
		/* End selection before transferring completion ownership. */
		if (cpu < nr_cpu_ids) {
			INIT_WORK(&iocb->work, nfs_local_pgio_complete_work);
			queue_work_on(cpu, wq, &iocb->work);
			return;
		}
	}

nfsiod:
	INIT_WORK(&iocb->work, nfs_local_pgio_complete_nfsiod);
	queue_work(iocb->sync ? nfslocaliod_workqueue : nfsiod_workqueue,
		   &iocb->work);
}

static void nfs_local_read_done(struct nfs_local_kiocb *iocb)
{
	struct nfs_pgio_header *hdr = iocb->hdr;
	struct file *filp = iocb->kiocb.ki_filp;
	long status = hdr->task.tk_status;

	if ((iocb->kiocb.ki_flags & IOCB_DIRECT) && status == -EINVAL) {
		/* Underlying FS will return -EINVAL if misaligned DIO is attempted. */
		pr_info_ratelimited("nfs: Unexpected direct I/O read alignment failure\n");
	}

	/*
	 * Must clear replen otherwise NFSv3 data corruption will occur
	 * if/when switching from LOCALIO back to using normal RPC.
	 */
	hdr->res.replen = 0;

	/* nfs_readpage_result() handles short read */

	if (hdr->args.offset + hdr->res.count >= i_size_read(file_inode(filp)))
		hdr->res.eof = true;

	dprintk("%s: read %ld bytes eof %d.\n", __func__,
			status > 0 ? status : 0, hdr->res.eof);
}

static inline void nfs_local_read_iocb_done(struct nfs_local_kiocb *iocb)
{
	nfs_local_read_done(iocb);
	nfs_local_pgio_release(iocb);
}

/*
 * The internal NOWAIT attempt of nfs_local_do_read() is refused by -EAGAIN,
 * or by -EOPNOTSUPP when a REQ_NOWAIT bio meets a device without NOWAIT
 * support (submit_bio_noacct()).  A refusal records nothing; a real error
 * recurs on the blocking retry.
 */
static inline bool nfs_local_read_refusal(const struct nfs_local_kiocb *iocb,
					  long ret)
{
	return (ret == -EAGAIN || ret == -EOPNOTSUPP) && iocb->internal_nowait;
}

/*
 * The refused attempt's last token is dropped: re-issue it, blocking, from
 * nfslocaliod, where nfs_local_do_read() does not try inline again.  The
 * refusal recorded nothing, so the hdr is as it was before the attempt.
 */
static noinline void nfs_local_read_restart_refused(struct nfs_local_kiocb *iocb)
{
	WARN_ON_ONCE(iocb->hdr->res.count || iocb->hdr->task.tk_status);
	iocb->refused = false;
	INIT_WORK(&iocb->work, nfs_local_pgio_restart_work);
	queue_work(nfslocaliod_workqueue, &iocb->work);
}

/*
 * The two refusal sites are separate noinline functions so that a kprobe
 * can count each.  Immediate: read_iter() returned the refusal, and the
 * submitter still holds its token.
 */
static noinline void nfs_local_read_refused_now(struct nfs_local_kiocb *iocb)
{
	iocb->refused = true;
	BUG_ON(atomic_dec_and_test(&iocb->n_iters));
}

/*
 * Late: iomap returned -EIOCBQUEUED and the bio was refused afterwards.  The
 * restart is left to whichever of this callback and the submitter drops the
 * last token, so it cannot race with read_iter().
 */
static noinline void nfs_local_read_refused_late(struct nfs_local_kiocb *iocb)
{
	iocb->refused = true;
	if (atomic_dec_and_test(&iocb->n_iters))
		nfs_local_read_restart_refused(iocb);
}

static void nfs_local_read_aio_complete(struct kiocb *kiocb, long ret)
{
	struct nfs_local_kiocb *iocb =
		container_of(kiocb, struct nfs_local_kiocb, kiocb);

	if (unlikely(nfs_local_read_refusal(iocb, ret))) {
		nfs_local_read_refused_late(iocb);
		return;
	}

	/* Only the last segment, a direct one, completes here. */
	nfs_local_count_seg(iocb, &iocb->split.segs[iocb->end_iter_index], ret);

	/* The submitter token also protects read_iter() from early completion. */
	if (unlikely(!nfs_local_pgio_done(iocb, ret)))
		return;

	nfs_local_pgio_aio_complete(iocb);
}

static void nfs_local_call_read(struct work_struct *work)
{
	struct nfs_local_kiocb *iocb =
		container_of(work, struct nfs_local_kiocb, submit_work);
	struct file *filp = iocb->kiocb.ki_filp;
	unsigned int nofs_flags = memalloc_nofs_save();
	bool queued = false;
	ssize_t status;
	int n_iters;

	if (iocb->kiocb.ki_flags & IOCB_NOWAIT) {
		iocb->kiocb.ki_flags |= IOCB_DIRECT;
		iocb->kiocb.ki_complete = nfs_local_read_aio_complete;
		iocb->aio_complete = nfs_local_read_iocb_done;
		scoped_with_creds(filp->f_cred)
			status = filp->f_op->read_iter(&iocb->kiocb, &iocb->split.segs[0].iter);
		if (status != -EIOCBQUEUED) {
			nfs_local_count_seg(iocb, &iocb->split.segs[0], status);
			nfs_local_pgio_done(iocb, status);
		}
		memalloc_nofs_restore(nofs_flags);
		return;
	}

	/* Capture the segment count before a callback can consume its token. */
	n_iters = atomic_read(&iocb->n_iters) - 1;
	for (int i = 0; i < n_iters ; i++) {
		struct nfs_dio_seg *seg = &iocb->split.segs[i];
		size_t expected;

		iocb->kiocb.ki_flags = seg->flags;
		/* Only use AIO completion if the direct segment is last */
		if ((seg->flags & IOCB_DIRECT) && i == iocb->end_iter_index) {
			iocb->kiocb.ki_complete = nfs_local_read_aio_complete;
			iocb->aio_complete = nfs_local_read_iocb_done;
		}

		/* read_iter() advances the iterator: measure it beforehand */
		expected = iov_iter_count(&seg->iter);
		scoped_with_creds(filp->f_cred)
			status = filp->f_op->read_iter(&iocb->kiocb, &seg->iter);

		if (status == -EIOCBQUEUED) {
			BUG_ON(i != n_iters - 1);
			queued = true;
			break;
		}
		if (unlikely(nfs_local_read_refusal(iocb, status))) {
			/* Record nothing; the restart follows below. */
			nfs_local_read_refused_now(iocb);
			break;
		}
		nfs_local_count_seg(iocb, seg, status);
		/* The submitter token prevents synchronous terminal release. */
		BUG_ON(nfs_local_pgio_done(iocb, status));
		if (status < 0 || (size_t)status < expected) {
			atomic_sub(n_iters - i - 1, &iocb->n_iters);
			break;
		}
	}
	if (atomic_dec_and_test(&iocb->n_iters)) {
		if (unlikely(iocb->refused))
			nfs_local_read_restart_refused(iocb);
		else if (queued)
			nfs_local_pgio_aio_complete(iocb);
		else
			nfs_local_read_iocb_done(iocb);
	}
	/* Only saved task state may be accessed after releasing submission. */
	memalloc_nofs_restore(nofs_flags);
}

/*
 * Decide whether LOCALIO must defer submission to the dedicated
 * !WQ_MEM_RECLAIM nfslocaliod_workqueue rather than issue the IO inline.
 *
 * LOCALIO issues IO directly into a stacked local filesystem (e.g. XFS),
 * which may in turn flush its own !WQ_MEM_RECLAIM workqueue.  Doing so from a
 * memory-reclaim context -- either a WQ_MEM_RECLAIM worker (most importantly
 * writeback's wb_workfn running on bdi_wq) or an explicit reclaim task
 * (PF_MEMALLOC) -- would trip check_flush_dependency() and risks a
 * forward-progress deadlock; see commit b9f5dd57f4a5 ("nfs/localio: use
 * dedicated workqueues for filesystem read and write").  In that case defer
 * to nfslocaliod_workqueue.
 *
 * Otherwise (ordinary application/task context, e.g. O_DIRECT or fsync-driven
 * submission) issue the IO inline: this preserves the NFS client's inherent
 * application-context parallelism and avoids the per-IO workqueue hop.
 */
static inline bool nfs_local_defer_io(void)
{
	return (current->flags & PF_MEMALLOC) ||
		current_is_workqueue_mem_reclaim();
}

/*
 * A read that nfs_local_defer_io() defers only because it is issued from a
 * WQ_MEM_RECLAIM worker (PF_MEMALLOC clear) is first tried inline with
 * IOCB_NOWAIT when it is one direct segment of an XFS file.  The defer exists
 * for a stacked filesystem flushing a !WQ_MEM_RECLAIM workqueue; XFS does
 * that (xfs_flush_inodes()) only on its buffered write paths, never on a
 * direct read, and under IOCB_NOWAIT iomap allocates only with GFP_NOWAIT.
 * The file must also pass the gate nvmet applies before its own NOWAIT
 * reads (file_nowait_read): a NOWAIT-capable device, and no stable-writes
 * mapping or encrypted inode, which XFS and iomap always refuse; nor an
 * integrity-checksum device (IOMAP_F_INTEGRITY), refused likewise.  Like
 * nvmet's, the device test reads the data device (s_bdev): a file in an XFS
 * realtime section on a device without NOWAIT is refused every time, with
 * an iomap fserror report for each -EOPNOTSUPP.  Every
 * refusal is re-issued, blocking, from nfslocaliod
 * (nfs_local_read_restart_refused()).
 *
 * The s_magic test is XFS-specific on purpose: no filesystem flag says that
 * a NOWAIT read never flushes a workqueue.  Writes always defer: an XFS
 * direct write can fall back to the buffered path.
 */
static bool nfs_local_read_try_inline(struct nfs_local_kiocb *iocb)
{
	struct file *filp = iocb->kiocb.ki_filp;
	struct inode *inode = file_inode(filp);
	struct block_device *bdev = inode->i_sb->s_bdev;

	/* 0 only for one direct segment of an O_DIRECT read (iters_init). */
	return !(current->flags & PF_MEMALLOC) &&
		iocb->end_iter_index == 0 &&
		inode->i_sb->s_magic == XFS_SUPER_MAGIC &&
		(filp->f_mode & FMODE_NOWAIT) && bdev && bdev_nowait(bdev) &&
		!bdev_has_integrity_csum(bdev) &&
		!mapping_stable_writes(filp->f_mapping) && !IS_ENCRYPTED(inode);
}

static void nfs_local_do_read(struct nfs_local_kiocb *iocb,
			      const struct rpc_call_ops *call_ops)
{
	struct nfs_pgio_header *hdr = iocb->hdr;

	dprintk("%s: vfs_read count=%u pos=%llu\n",
		__func__, hdr->args.count, hdr->args.offset);

	nfs_local_pgio_init(hdr, call_ops);
	hdr->res.eof = false;

	INIT_WORK(&iocb->submit_work, nfs_local_call_read);
	iocb->internal_nowait = false;
	if (!test_bit(NFS_IOHDR_NOWAIT, &hdr->flags) && nfs_local_defer_io()) {
		if (!nfs_local_read_try_inline(iocb)) {
			queue_work(nfslocaliod_workqueue, &iocb->submit_work);
			return;
		}
		/* Through the general loop, which keeps the submitter token. */
		iocb->internal_nowait = true;
		iocb->split.segs[0].flags |= IOCB_NOWAIT;
	}
	nfs_local_call_read(&iocb->submit_work);
}

static void
nfs_copy_boot_verifier(struct nfs_write_verifier *verifier, struct inode *inode)
{
	struct nfs_client *clp = NFS_SERVER(inode)->nfs_client;
	u32 *verf = (u32 *)verifier->data;
	unsigned int seq;

	do {
		seq = read_seqbegin(&clp->cl_boot_lock);
		verf[0] = (u32)clp->cl_nfssvc_boot.tv_sec;
		verf[1] = (u32)clp->cl_nfssvc_boot.tv_nsec;
	} while (read_seqretry(&clp->cl_boot_lock, seq));
}

static void
nfs_reset_boot_verifier(struct inode *inode)
{
	struct nfs_client *clp = NFS_SERVER(inode)->nfs_client;

	write_seqlock(&clp->cl_boot_lock);
	ktime_get_real_ts64(&clp->cl_nfssvc_boot);
	write_sequnlock(&clp->cl_boot_lock);
}

static void
nfs_set_local_verifier(struct inode *inode,
		struct nfs_writeverf *verf,
		enum nfs3_stable_how how)
{
	nfs_copy_boot_verifier(&verf->verifier, inode);
	verf->committed = how;
}

/* Factored out from fs/nfsd/vfs.h:fh_getattr() */
static int __vfs_getattr(const struct path *p, struct kstat *stat, int version)
{
	u32 request_mask = STATX_BASIC_STATS;

	if (version == 4)
		request_mask |= (STATX_BTIME | STATX_CHANGE_COOKIE);
	return vfs_getattr(p, stat, request_mask, AT_STATX_SYNC_AS_STAT);
}

/* Copied from fs/nfsd/nfsfh.c:nfsd4_change_attribute() */
static u64 __nfsd4_change_attribute(const struct kstat *stat,
				    const struct inode *inode)
{
	u64 chattr;

	if (stat->result_mask & STATX_CHANGE_COOKIE) {
		chattr = stat->change_cookie;
		if (S_ISREG(inode->i_mode) &&
		    !(stat->attributes & STATX_ATTR_CHANGE_MONOTONIC)) {
			chattr += (u64)stat->ctime.tv_sec << 30;
			chattr += stat->ctime.tv_nsec;
		}
	} else {
		chattr = time_to_chattr(&stat->ctime);
	}
	return chattr;
}

static void nfs_local_vfs_getattr(struct nfs_local_kiocb *iocb)
{
	struct kstat stat;
	struct file *filp = iocb->kiocb.ki_filp;
	struct nfs_pgio_header *hdr = iocb->hdr;
	struct nfs_fattr *fattr = hdr->res.fattr;
	int version = NFS_PROTO(hdr->inode)->version;

	if (unlikely(!fattr) || __vfs_getattr(&filp->f_path, &stat, version))
		return;

	fattr->valid = (NFS_ATTR_FATTR_FILEID |
			NFS_ATTR_FATTR_CHANGE |
			NFS_ATTR_FATTR_SIZE |
			NFS_ATTR_FATTR_ATIME |
			NFS_ATTR_FATTR_MTIME |
			NFS_ATTR_FATTR_CTIME |
			NFS_ATTR_FATTR_SPACE_USED);

	fattr->fileid = stat.ino;
	fattr->size = stat.size;
	fattr->atime = stat.atime;
	fattr->mtime = stat.mtime;
	fattr->ctime = stat.ctime;
	if (version == 4) {
		fattr->change_attr =
			__nfsd4_change_attribute(&stat, file_inode(filp));
	} else
		fattr->change_attr = nfs_timespec_to_change_attr(&fattr->ctime);
	fattr->du.nfs3.used = stat.blocks << 9;
}

/*
 * Persist a synchronous write once all of its segments are written; see
 * nfs_local_call_write().  Runs at completion, in process context, whether
 * the last segment completed inline or through AIO.
 */
static void nfs_local_write_sync(struct nfs_local_kiocb *iocb)
{
	struct nfs_pgio_header *hdr = iocb->hdr;
	loff_t start = hdr->args.offset;
	int status;

	if (!iocb->sync || hdr->task.tk_status < 0 || !hdr->res.count)
		return;
	status = vfs_fsync_range(iocb->kiocb.ki_filp, start,
				 start + hdr->res.count - 1, iocb->datasync);
	if (status < 0) {
		hdr->res.op_status = nfs_localio_errno_to_nfs4_stat(status);
		hdr->task.tk_status = status;
	}
}

static void nfs_local_write_done(struct nfs_local_kiocb *iocb)
{
	struct nfs_pgio_header *hdr = iocb->hdr;
	long status = hdr->task.tk_status;

	dprintk("%s: wrote %ld bytes.\n", __func__, status > 0 ? status : 0);

	if ((iocb->kiocb.ki_flags & IOCB_DIRECT) && status == -EINVAL) {
		/* Underlying FS will return -EINVAL if misaligned DIO is attempted. */
		pr_info_ratelimited("nfs: Unexpected direct I/O write alignment failure\n");
	}

	/* A zero-byte NOWAIT refusal does not change the stability epoch. */
	if (status < 0 &&
	    !(test_bit(NFS_IOHDR_NOWAIT, &hdr->flags) &&
	      status == -EAGAIN && hdr->res.count == 0))
		nfs_reset_boot_verifier(hdr->inode);
}

static inline void nfs_local_write_iocb_done(struct nfs_local_kiocb *iocb)
{
	nfs_local_write_sync(iocb);
	nfs_local_write_done(iocb);
	if (test_bit(NFS_IOHDR_ODIRECT, &iocb->hdr->flags))
		iocb->hdr->fattr.valid = 0;
	else
		nfs_local_vfs_getattr(iocb);
	/* Hold write protection until async completion releases the request. */
	if (iocb->write_hold) {
		iocb->write_hold = false;
		kiocb_end_write(&iocb->kiocb);
	}
	nfs_local_pgio_release(iocb);
}

static void nfs_local_write_aio_complete(struct kiocb *kiocb, long ret)
{
	struct nfs_local_kiocb *iocb =
		container_of(kiocb, struct nfs_local_kiocb, kiocb);

	/* Only the last segment, a direct one, completes here. */
	nfs_local_count_seg(iocb, &iocb->split.segs[iocb->end_iter_index], ret);

	/* The submitter token also protects write_iter() and write_hold. */
	if (unlikely(!nfs_local_pgio_done(iocb, ret)))
		return;

	nfs_local_pgio_aio_complete(iocb);
}

/*
 * A direct segment that is not the last of its write must complete before the
 * next segment is issued, so that the segments go out in file offset order.
 * Issuing it synchronously would do that, but a file system may hold a lock
 * across a synchronous direct write, device time included: XFS holds its
 * IOLOCK shared, and the buffered ends of the writes around it wait for that
 * lock exclusively.  So issue it as an async kiocb, which lets go of the lock
 * once the I/O is queued, and wait for its completion here.
 */
struct nfs_local_dio_wait {
	struct kiocb		iocb;
	struct completion	done;
	long			res;
};

static void nfs_local_dio_wait_complete(struct kiocb *kiocb, long res)
{
	struct nfs_local_dio_wait *w =
		container_of(kiocb, struct nfs_local_dio_wait, iocb);

	w->res = res;
	complete(&w->done);
}

static ssize_t nfs_local_dio_write_wait(struct file *filp, struct kiocb *kiocb,
					struct iov_iter *iter)
{
	struct nfs_local_dio_wait w;
	ssize_t ret;

	w.iocb = *kiocb;
	w.iocb.ki_complete = nfs_local_dio_wait_complete;
	init_completion(&w.done);
	scoped_with_creds(filp->f_cred)
		ret = filp->f_op->write_iter(&w.iocb, iter);
	if (ret == -EIOCBQUEUED) {
		wait_for_completion(&w.done);
		ret = w.res;
	}
	/* the file system advanced w.iocb.ki_pos by what it wrote */
	kiocb->ki_pos = w.iocb.ki_pos;
	return ret;
}

static void nfs_local_call_write(struct work_struct *work)
{
	struct nfs_local_kiocb *iocb =
		container_of(work, struct nfs_local_kiocb, submit_work);
	struct file *filp = iocb->kiocb.ki_filp;
	unsigned int flags;
	bool queued = false;
	ssize_t status;
	int n_iters, stable;

	if (iocb->kiocb.ki_flags & IOCB_NOWAIT) {
		iocb->kiocb.ki_flags |= IOCB_DIRECT;
		iocb->kiocb.ki_complete = nfs_local_write_aio_complete;
		iocb->aio_complete = nfs_local_write_iocb_done;
		status = -EAGAIN;
		if (file_start_write_trylock(filp)) {
			if (S_ISREG(file_inode(filp)->i_mode)) {
				/* Completion inherits the hold through kiocb_end_write(). */
				__sb_writers_release(file_inode(filp)->i_sb, SB_FREEZE_WRITE);
				iocb->write_hold = true;
			}
			scoped_with_creds(filp->f_cred)
				status = filp->f_op->write_iter(&iocb->kiocb,
							     &iocb->split.segs[0].iter);
		}
		if (status != -EIOCBQUEUED) {
			nfs_local_count_seg(iocb, &iocb->split.segs[0], status);
			if (nfs_local_pgio_done(iocb, status))
				nfs_local_pgio_aio_complete(iocb);
		}
		return;
	}

	flags = memalloc_flags_save(PF_LOCAL_THROTTLE | PF_MEMALLOC_NOIO);

	if (S_ISREG(file_inode(filp)->i_mode)) {
		kiocb_start_write(&iocb->kiocb);
		iocb->write_hold = true;
	}
	/*
	 * A synchronous write (client FILE_SYNC/DATA_SYNC, or the stability a
	 * direct write is given in nfs_local_iters_init()) that was split is
	 * persisted once, after all of its segments, by
	 * nfs_local_write_sync(), rather than by generic_write_sync() after
	 * each of them: one cache flush and log force instead of up to three.
	 * That sync writes back the buffered DONTCACHE segments, so they do
	 * not kick DONTCACHE writeback.  An unsplit write keeps its stability
	 * flags, see nfs_dio_sync_flags().
	 */
	stable = iocb->kiocb.ki_flags & (IOCB_DSYNC | IOCB_SYNC);
	/* Capture the segment count before a callback can consume its token. */
	n_iters = atomic_read(&iocb->n_iters) - 1;
	iocb->sync = nfs_dio_sync_flags(&iocb->split, stable) & IOCB_DSYNC;
	iocb->datasync = !(stable & IOCB_SYNC);
	for (int i = 0; i < n_iters ; i++) {
		struct nfs_dio_seg *seg = &iocb->split.segs[i];
		bool wait_async = false;
		size_t expected;

		iocb->kiocb.ki_flags = seg->flags & ~(IOCB_DSYNC | IOCB_SYNC);
		if (!iocb->sync)
			iocb->kiocb.ki_flags |= stable;
		iocb->kiocb.ki_flags = nfs_dio_dontcache_flags(iocb->kiocb.ki_flags,
							       iocb->sync);
		/* write_iter() advances the iterator: measure it beforehand */
		expected = iov_iter_count(&seg->iter);
		/*
		 * Only use AIO completion if the direct segment is last, and
		 * then only if it shares no page with a buffered write, see
		 * nfs_dio_write_shares_page(), and ends within EOF, see
		 * nfs_dio_write_extends_eof().
		 */
		if ((seg->flags & IOCB_DIRECT) && i == iocb->end_iter_index &&
		    !nfs_dio_write_shares_page(iocb->kiocb.ki_pos, expected) &&
		    !nfs_dio_write_extends_eof(filp, iocb->kiocb.ki_pos,
					       expected)) {
			iocb->kiocb.ki_complete = nfs_local_write_aio_complete;
			iocb->aio_complete = nfs_local_write_iocb_done;
		} else if ((seg->flags & IOCB_DIRECT) &&
			   !nfs_dio_write_shares_page(iocb->kiocb.ki_pos, expected) &&
			   !nfs_dio_write_extends_eof(filp, iocb->kiocb.ki_pos,
						      expected)) {
			/*
			 * Issue a direct segment that is not last async so that
			 * XFS drops its IOLOCK while the I/O is in flight.  One
			 * that starts or ends mid-page stays synchronous, which
			 * keeps a buffered write to that page out until the I/O
			 * completes, and so does one that ends beyond EOF.
			 */
			wait_async = true;
		}

		if (wait_async)
			status = nfs_local_dio_write_wait(filp, &iocb->kiocb,
							  &seg->iter);
		else
			scoped_with_creds(filp->f_cred)
				status = filp->f_op->write_iter(&iocb->kiocb,
								&seg->iter);

		if (status == -EIOCBQUEUED) {
			BUG_ON(i != n_iters - 1);
			queued = true;
			break;
		}
		nfs_local_count_seg(iocb, seg, status);
		/* The submitter token prevents synchronous terminal release. */
		BUG_ON(nfs_local_pgio_done(iocb, status));
		if (status < 0 || (size_t)status < expected) {
			atomic_sub(n_iters - i - 1, &iocb->n_iters);
			if (status >= 0 && (size_t)status < expected) {
				struct nfs_lock_context *ctx =
					iocb->hdr->req->wb_lock_context;

				set_bit(NFS_CONTEXT_WRITE_SYNC,
					&ctx->open_context->flags);
			}
			break;
		}
	}
	/*
	 * Completion drops the freeze protection before it restarts a short
	 * write, which calls back into this function in this same task.
	 */
	if (atomic_dec_and_test(&iocb->n_iters)) {
		if (queued)
			nfs_local_pgio_aio_complete(iocb);
		else
			nfs_local_write_iocb_done(iocb);
	}
	/* The zero winner may already have freed the iocb and file owner. */
	memalloc_flags_restore(flags);
}

static void nfs_local_do_write(struct nfs_local_kiocb *iocb,
			       const struct rpc_call_ops *call_ops)
{
	struct nfs_pgio_header *hdr = iocb->hdr;
	enum nfs3_stable_how committed = hdr->args.stable;

	dprintk("%s: vfs_write count=%u pos=%llu %s\n",
		__func__, hdr->args.count, hdr->args.offset,
		(hdr->args.stable == NFS_UNSTABLE) ?  "unstable" : "stable");

	if (test_bit(NFS_CONTEXT_WRITE_SYNC,
		     &hdr->req->wb_lock_context->open_context->flags))
		hdr->args.stable = NFS_FILE_SYNC;
	if (nfs_local_dsync_enabled() &&
	    test_bit(NFS_IOHDR_ODIRECT, &hdr->flags) &&
	    hdr->args.stable == NFS_UNSTABLE)
		hdr->args.stable = NFS_DATA_SYNC;
	switch (hdr->args.stable) {
	default:
		break;
	case NFS_DATA_SYNC:
		iocb->kiocb.ki_flags |= IOCB_DSYNC;
		break;
	case NFS_FILE_SYNC:
		iocb->kiocb.ki_flags |= IOCB_DSYNC|IOCB_SYNC;
	}

	/*
	 * Report the stability the write will actually have.  A DIO WRITE
	 * is persisted before it completes whatever was asked for, see
	 * nfs_local_iters_init(), and a caller told so has no reason to
	 * COMMIT data that is already on stable storage.
	 */
	if (iocb->kiocb.ki_flags & IOCB_SYNC)
		committed = NFS_FILE_SYNC;
	else if (iocb->kiocb.ki_flags & IOCB_DSYNC)
		committed = NFS_DATA_SYNC;

	nfs_local_pgio_init(hdr, call_ops);

	nfs_set_local_verifier(hdr->inode, hdr->res.verf, committed);

	INIT_WORK(&iocb->submit_work, nfs_local_call_write);
	if (test_bit(NFS_IOHDR_NOWAIT, &hdr->flags) ||
	    nfs_local_defer_io())
		queue_work(nfslocaliod_workqueue, &iocb->submit_work);
	else
		nfs_local_call_write(&iocb->submit_work);
}

static struct nfs_local_kiocb *
nfs_local_iocb_init(struct nfs_pgio_header *hdr, struct nfsd_file *localio)
{
	struct file *file;
	struct nfs_local_kiocb *iocb;
	gfp_t gfp_mask;
	int rw;
	bool nowait = test_bit(NFS_IOHDR_NOWAIT, &hdr->flags);

	if (nowait && nfs_local_defer_io())
		return ERR_PTR(-EAGAIN);

	if (hdr->rw_mode & FMODE_READ) {
		gfp_mask = GFP_KERNEL;
		rw = ITER_DEST;
	} else {
		gfp_mask = GFP_NOIO;
		rw = ITER_SOURCE;
	}

	if (!nowait) {
		file = nfs_to->nfsd_file_file(localio);
		if (rw == ITER_DEST ? !file->f_op->read_iter : !file->f_op->write_iter)
			return ERR_PTR(-EOPNOTSUPP);
	}
	iocb = nfs_local_iocb_alloc(hdr, nowait ? GFP_NOWAIT : gfp_mask);
	if (iocb == NULL)
		return ERR_PTR(nowait ? -EAGAIN : -ENOMEM);
	if (nowait) {
		/* Observe the alignment fields published with this file. */
		file = smp_load_acquire(&hdr->args.context->nfl.nowait_file);
		if (!file) {
			nfs_local_iocb_free(iocb);
			return ERR_PTR(-EAGAIN);
		}
	}
	iocb->localio = localio;
	if (!nowait)
		nfs_local_mapping_set_gfp_nofs_context(file->f_mapping);
	init_sync_kiocb(&iocb->kiocb, file);
	iocb->kiocb.ki_pos = hdr->args.offset;
	iocb->kiocb.ki_flags &= ~IOCB_APPEND;
	if (nowait)
		iocb->kiocb.ki_flags |= IOCB_NOWAIT;
	iocb->kiocb.ki_complete = NULL;
	iocb->aio_complete = NULL;

	nfs_local_iters_init(iocb, rw);
	/*
	 * A NOWAIT write always completes asynchronously, so it must not
	 * share a page with a buffered write; see nfs_dio_write_shares_page().
	 */
	if (nowait && (!(file->f_mode & FMODE_NOWAIT) ||
		       (rw == ITER_DEST ? !file->f_op->read_iter : !file->f_op->write_iter) ||
		       atomic_read(&iocb->n_iters) != 1 ||
		       !(iocb->split.segs[0].flags & IOCB_DIRECT) ||
		       (rw == ITER_SOURCE &&
			nfs_dio_write_shares_page(hdr->args.offset,
						  hdr->args.count))))
		hdr->task.tk_status = -EAGAIN;

	return iocb;
}

int nfs_local_doio(struct nfs_client *clp, struct nfsd_file *localio,
		   struct nfs_pgio_header *hdr,
		   const struct rpc_call_ops *call_ops)
{
	struct nfs_local_kiocb *iocb;
	int status = 0;
	bool nowait = test_bit(NFS_IOHDR_NOWAIT, &hdr->flags);

	clp = hdr->ds_clp ?: NFS_SERVER(hdr->inode)->nfs_client;
	if (!hdr->args.count) {
		if (!nowait)
			nfs_release_local_fh(&clp->cl_uuid);
		return 0;
	}

	iocb = nfs_local_iocb_init(hdr, localio);
	if (IS_ERR(iocb)) {
		status = PTR_ERR(iocb);
		if (nowait) {
			nfs_set_pgio_error(hdr, status, hdr->io_start);
			hdr->completion_ops->completion(hdr);
		} else {
			nfs_local_pgio_init(hdr, call_ops);
			hdr->task.tk_status = status;
			nfs_release_local_fh(&clp->cl_uuid);
			nfs_local_hdr_release(hdr, call_ops);
		}
		return status;
	}
	if (nowait && hdr->task.tk_status < 0) {
		nfs_local_pgio_init(hdr, call_ops);
		iocb->aio_complete = hdr->rw_mode == FMODE_READ ?
			nfs_local_read_iocb_done : nfs_local_write_iocb_done;
		atomic_set(&iocb->n_iters, 2);
		nfs_local_pgio_done(iocb, hdr->task.tk_status);
		goto out_nowait;
	}
	if (nowait)
		atomic_inc(&iocb->n_iters);

	switch (hdr->rw_mode) {
	case FMODE_READ:
		nfs_local_do_read(iocb, call_ops);
		break;
	case FMODE_WRITE:
		nfs_local_do_write(iocb, call_ops);
		break;
	default:
		dprintk("%s: invalid mode: %d\n", __func__,
			hdr->rw_mode);
		status = -EOPNOTSUPP;
	}

	if (nowait) {
		if (WARN_ON_ONCE(status != 0)) {
			nfs_local_pgio_init(hdr, call_ops);
			iocb->aio_complete = nfs_local_write_iocb_done;
			nfs_local_pgio_done(iocb, status);
		}
		goto out_nowait;
	}
	if (unlikely(status != 0)) {
		nfs_local_iocb_release(iocb);
		hdr->task.tk_status = status;
		nfs_local_hdr_release(hdr, call_ops);
	}
	return status;
out_nowait:
	/* The I/O decrement publishes tk_status before leaving only our ref. */
	if (atomic_read_acquire(&iocb->n_iters) == 1)
		status = hdr->task.tk_status;
	if (atomic_dec_and_test(&iocb->n_iters))
		nfs_local_pgio_aio_complete(iocb);
	return status;
}

static void
nfs_local_init_commit(struct nfs_commit_data *data,
		const struct rpc_call_ops *call_ops)
{
	data->task.tk_ops = call_ops;
}

static int
nfs_local_run_commit(struct file *filp, struct nfs_commit_data *data)
{
	loff_t start = data->args.offset;
	loff_t end = LLONG_MAX;

	if (data->args.count > 0) {
		end = start + data->args.count - 1;
		if (end < start)
			end = LLONG_MAX;
	}

	dprintk("%s: commit %llu - %llu\n", __func__, start, end);
	return vfs_fsync_range(filp, start, end, 0);
}

static void
nfs_local_commit_done(struct nfs_commit_data *data, int status)
{
	if (status >= 0) {
		nfs_set_local_verifier(data->inode,
				data->res.verf,
				NFS_FILE_SYNC);
		data->res.op_status = NFS4_OK;
		data->task.tk_status = 0;
	} else {
		nfs_reset_boot_verifier(data->inode);
		data->res.op_status = nfs_localio_errno_to_nfs4_stat(status);
		data->task.tk_status = status;
	}
}

static void
nfs_local_release_commit_data(struct nfs_commit_data *data,
			      const struct rpc_call_ops *call_ops)
{
	struct nfs_client *clp = data->ds_clp ?: NFS_SERVER(data->inode)->nfs_client;

	nfs_release_local_fh(&clp->cl_uuid);
	call_ops->rpc_call_done(&data->task, data);
	call_ops->rpc_release(data);
}

static void nfs_local_commit_release_work(struct work_struct *work)
{
	struct nfs_commit_data *data =
		container_of(work, struct nfs_commit_data, task.u.tk_work);

	data->task.tk_ops->rpc_call_done(&data->task, data);
	data->task.tk_ops->rpc_release(data);
}

/*
 * The release of a COMMIT releases its write requests and, with them, what
 * may be the last reference to an open context.  The caller may be
 * writeback, which must not release the context itself, so release from
 * nfsiod, as the release of an RPC COMMIT is.  The commit's task is not an
 * RPC task here, so its work item is free.
 */
static void nfs_local_commit_release_async(struct nfs_commit_data *data,
					   const struct rpc_call_ops *call_ops)
{
	struct nfs_client *clp = data->ds_clp ?: NFS_SERVER(data->inode)->nfs_client;

	nfs_release_local_fh(&clp->cl_uuid);
	data->task.tk_ops = call_ops;
	INIT_WORK(&data->task.u.tk_work, nfs_local_commit_release_work);
	queue_work(nfsiod_workqueue, &data->task.u.tk_work);
}

static void
nfs_local_fsync_ctx_free(struct nfs_local_fsync_ctx *ctx)
{
	nfs_local_release_commit_data(ctx->data, ctx->data->task.tk_ops);
	kfree(ctx);
}

static void
nfs_local_fsync_work(struct work_struct *work)
{
	unsigned int flags;
	struct nfs_local_fsync_ctx *ctx;
	int status;

	ctx = container_of(work, struct nfs_local_fsync_ctx, work);

	flags = memalloc_flags_save(PF_LOCAL_THROTTLE | PF_MEMALLOC_NOIO);

	status = nfs_local_run_commit(nfs_to->nfsd_file_file(ctx->localio),
				      ctx->data);
	nfs_local_commit_done(ctx->data, status);
	nfs_local_fsync_ctx_free(ctx);

	memalloc_flags_restore(flags);
}

static struct nfs_local_fsync_ctx *
nfs_local_fsync_ctx_alloc(struct nfs_commit_data *data,
			  struct nfsd_file *localio, gfp_t flags)
{
	struct nfs_local_fsync_ctx *ctx = kmalloc_obj(*ctx, flags);

	if (ctx != NULL) {
		ctx->localio = localio;
		ctx->data = data;
		INIT_WORK(&ctx->work, nfs_local_fsync_work);
	}
	return ctx;
}

int nfs_local_commit(struct nfsd_file *localio,
		     struct nfs_commit_data *data,
		     const struct rpc_call_ops *call_ops)
{
	struct nfs_local_fsync_ctx *ctx;

	ctx = nfs_local_fsync_ctx_alloc(data, localio, GFP_NOIO);
	if (!ctx) {
		nfs_local_commit_done(data, -ENOMEM);
		nfs_local_commit_release_async(data, call_ops);
		return -ENOMEM;
	}

	nfs_local_init_commit(data, call_ops);

	/*
	 * Run the commit (fsync) inline when not in a memory-reclaim context,
	 * rather than bouncing through nfslocaliod_workqueue; see
	 * nfs_local_defer_io().  Completion (nfs_commit_release_pages ->
	 * nfs_commit_end) then runs synchronously, which higher layers cope
	 * with: __nfs_commit_inode() dispatches async and waits via
	 * wait_on_commit().
	 */
	if (nfs_local_defer_io())
		queue_work(nfslocaliod_workqueue, &ctx->work);
	else
		nfs_local_fsync_work(&ctx->work);

	return 0;
}
