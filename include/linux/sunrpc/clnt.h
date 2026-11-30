/* SPDX-License-Identifier: GPL-2.0 */
/*
 *  linux/include/linux/sunrpc/clnt.h
 *
 *  Declarations for the high-level RPC client interface
 *
 *  Copyright (C) 1995, 1996, Olaf Kirch <okir@monad.swb.de>
 */

#ifndef _LINUX_SUNRPC_CLNT_H
#define _LINUX_SUNRPC_CLNT_H

#include <linux/cache.h>
#include <linux/types.h>
#include <linux/socket.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/refcount.h>
#include <linux/smp.h>

#include <linux/sunrpc/msg_prot.h>
#include <linux/sunrpc/sched.h>
#include <linux/sunrpc/xprt.h>
#include <linux/sunrpc/auth.h>
#include <linux/sunrpc/stats.h>
#include <linux/sunrpc/xdr.h>
#include <linux/sunrpc/timer.h>
#include <linux/sunrpc/rpc_pipe_fs.h>
#include <asm/signal.h>
#include <linux/path.h>
#include <net/ipv6.h>
#include <linux/sunrpc/xprtmultipath.h>

struct rpc_inode;
struct rpc_sysfs_client {
	struct kobject kobject;
	struct net *net;
	struct rpc_clnt *clnt;
	struct rpc_xprt_switch *xprt_switch;
};

/*
 * An rpc_task is linked on one shard of its rpc_clnt's task list when it
 * is bound to the clnt (rpc_task_set_client(), in the same critical
 * section that counts it), and stays linked, with or without a request
 * slot, until rpc_task_release_client().  rpc_killall_tasks(),
 * rpc_cancel_tasks(), rpc_shutdown_client() and debugfs find tasks there.
 * The shard is chosen by the CPU that binds the task to the clnt, and its
 * index is kept in task->tk_shard so that the task can be unlinked from
 * any CPU.  Splitting the list keeps concurrent RPCs on
 * one rpc_clnt from serializing on a single lock.
 *
 * The shard also holds the rest of the per-task client state, so that tasks
 * submitted from different CPUs do not write one lock or counter: the
 * number of tasks bound to the clnt from the shard's CPUs (plus, on shard
 * 0, the rpc_pin_client() pins, also counted in @pins) and the task PID
 * counter.  A task binds to the shard of the CPU that runs
 * rpc_task_set_client() and is listed on that shard's list.  @dying is set
 * once, under @lock, by rpc_clnt_set_dying(); from then on every bind and
 * release on this shard also counts in the clnt's cl_drain.
 *
 * A clnt has one shard per CPU id, rounded up to a power of two, up to
 * RPC_CLNT_MAX_TASK_SHARDS.  That must be a power of two that fits in
 * tk_shard, and 1 << RPC_CLNT_TASK_SHARD_SHIFT.
 *
 * Its iostats (cl_metrics) are sharded separately, at most
 * RPC_CLNT_IOSTATS_SHARDS ways (a power of two): an iostats shard is
 * cl_maxproc entries, so one per task shard would cost MiBs per clnt.
 */
#define RPC_CLNT_TASK_SHARD_SHIFT	8
#define RPC_CLNT_MAX_TASK_SHARDS	(1U << RPC_CLNT_TASK_SHARD_SHIFT)
#define RPC_CLNT_IOSTATS_SHARDS		16U

struct rpc_task_shard {
	spinlock_t		lock;		/* protects all below */
	bool			dying;
	unsigned int		count;		/* tasks bound from this shard */
	unsigned int		pins;		/* of @count, rpc_pin_client() */
	unsigned int		pid;		/* task PID counter */
	struct list_head	tasks;		/* tasks bound to the clnt */
} ____cacheline_aligned_in_smp;

/*
 * The high-level client handle
 */
struct rpc_clnt {
	refcount_t		cl_count;	/* Number of own references */
	unsigned int		cl_clid;	/* client id */
	struct list_head	cl_clients;	/* Global list of clients */
	struct rpc_task_shard	*cl_task_shards; /* Task list, sharded */
	unsigned int		cl_task_nshards; /* Number of shards (2^n) */
	spinlock_t		cl_lock;	/* serializes cl_xprt changes */
	struct rpc_xprt __rcu *	cl_xprt;	/* transport */
	const struct rpc_procinfo *cl_procinfo;	/* procedure info */
	u32			cl_prog,	/* RPC program number */
				cl_vers,	/* RPC version number */
				cl_maxproc;	/* max procedure number */

	struct rpc_auth *	cl_auth;	/* authenticator */
	struct rpc_stat *	cl_stats;	/* per-program statistics */
	struct rpc_iostats *	cl_metrics;	/* per-client statistics */

	unsigned int		cl_softrtry : 1,/* soft timeouts */
				cl_softerr  : 1,/* Timeouts return errors */
				cl_discrtry : 1,/* disconnect before retry */
				cl_noretranstimeo: 1,/* No retransmit timeouts */
				cl_autobind : 1,/* use getport() */
				cl_chatty   : 1,/* be verbose */
				cl_shutdown : 1,/* rpc immediate -EIO */
				cl_netunreach_fatal : 1;
						/* Treat ENETUNREACH errors as fatal */
	struct xprtsec_parms	cl_xprtsec;	/* transport security policy */

	struct rpc_rtt *	cl_rtt;		/* RTO estimator data */
	const struct rpc_timeout *cl_timeout;	/* Timeout strategy */

	atomic_t		cl_swapper;	/* swapfile count */
	int			cl_nodelen;	/* nodename length */
	char 			cl_nodename[UNX_MAXNODENAME+1];
	struct rpc_pipe_dir_head cl_pipedir_objects;
	struct rpc_clnt *	cl_parent;	/* Points to parent of clones */
	struct rpc_rtt		cl_rtt_default;
	struct rpc_timeout	cl_timeout_default;
	const struct rpc_program *cl_program;
	const char *		cl_principal;	/* use for machine cred */
#if IS_ENABLED(CONFIG_SUNRPC_DEBUG)
	struct dentry		*cl_debugfs;	/* debugfs directory */
#endif
	struct rpc_sysfs_client *cl_sysfs;	/* sysfs directory */
	/* cl_work is only needed after cl_xpi is no longer used,
	 * and that are of similar size
	 */
	union {
		struct rpc_xprt_iter	cl_xpi;
		struct work_struct	cl_work;
	};
	const struct cred	*cl_cred;
	unsigned int		cl_max_connect; /* max number of transports not to the same IP */
	struct super_block *pipefs_sb;

	/*
	 * Set by the final cl_count put or by rpc_shutdown_client().  From
	 * then on cl_drain counts the tasks still bound, plus one until the
	 * final cl_count put; whoever takes cl_drain to zero frees the clnt.
	 */
	bool			cl_dying;
	atomic_t		cl_drain;
};

/*
 * The task shard of the running CPU; preemption only picks another.  Any
 * shard is correct for every user.
 */
static inline unsigned int rpc_clnt_shard_id(const struct rpc_clnt *clnt)
{
	return raw_smp_processor_id() & (clnt->cl_task_nshards - 1);
}

/* Number of iostats shards of @clnt: min(cl_task_nshards, 16). */
static inline unsigned int rpc_clnt_iostats_nshards(const struct rpc_clnt *clnt)
{
	return min(clnt->cl_task_nshards, RPC_CLNT_IOSTATS_SHARDS);
}

/*
 * The iostats shard of the running CPU.  Masking the task shard id keeps
 * it below rpc_clnt_iostats_nshards() for every cl_task_nshards: a clnt
 * with fewer than RPC_CLNT_IOSTATS_SHARDS task shards has ids below that.
 */
static inline unsigned int rpc_clnt_iostats_shard_id(const struct rpc_clnt *clnt)
{
	BUILD_BUG_ON_NOT_POWER_OF_2(RPC_CLNT_IOSTATS_SHARDS);
	return rpc_clnt_shard_id(clnt) & (RPC_CLNT_IOSTATS_SHARDS - 1);
}

/*
 * The tk_pid of the @seq'th bind on task shard @shard.  The shard index
 * is in the low RPC_CLNT_TASK_SHARD_SHIFT bits and the shard's bind
 * counter above them, so with 256 shards a shard's pids repeat every
 * 256 binds.  tk_pid is a debugging aid only (dprintk, debugfs,
 * rpc_show_task(), tracepoints); nothing keys on it.
 */
static inline unsigned short rpc_task_shard_pid(unsigned int seq,
						unsigned int shard)
{
	return (unsigned short)((seq << RPC_CLNT_TASK_SHARD_SHIFT) | shard);
}

/* For diagnostics only: a racy sum of the tasks bound to @clnt. */
static inline unsigned int rpc_clnt_nr_tasks(const struct rpc_clnt *clnt)
{
	unsigned int i, n = 0;

	for (i = 0; i < clnt->cl_task_nshards; i++)
		n += READ_ONCE(clnt->cl_task_shards[i].count);
	return n;
}

/*
 * General RPC program info
 */
#define RPC_MAXVERSION		4
struct rpc_program {
	const char *		name;		/* protocol name */
	u32			number;		/* program number */
	unsigned int		nrvers;		/* number of versions */
	const struct rpc_version **	version;	/* version array */
	struct rpc_stat *	stats;		/* statistics */
	const char *		pipe_dir_name;	/* path to rpc_pipefs dir */
};

struct rpc_version {
	u32			number;		/* version number */
	unsigned int		nrprocs;	/* number of procs */
	const struct rpc_procinfo *procs;	/* procedure array */
	unsigned int		*counts;	/* call counts */
};

/*
 * Procedure information
 */
struct rpc_procinfo {
	u32			p_proc;		/* RPC procedure number */
	kxdreproc_t		p_encode;	/* XDR encode function */
	kxdrdproc_t		p_decode;	/* XDR decode function */
	unsigned int		p_arglen;	/* argument hdr length (u32) */
	unsigned int		p_replen;	/* reply hdr length (u32) */
	unsigned int		p_timer;	/* Which RTT timer to use */
	u32			p_statidx;	/* Which procedure to account */
	const char *		p_name;		/* name of procedure */
};

struct rpc_create_args {
	struct net		*net;
	int			protocol;
	struct sockaddr		*address;
	size_t			addrsize;
	struct sockaddr		*saddress;
	const struct rpc_timeout *timeout;
	const char		*servername;
	const char		*nodename;
	const struct rpc_program *program;
	struct rpc_stat		*stats;
	u32			prognumber;	/* overrides program->number */
	u32			version;
	rpc_authflavor_t	authflavor;
	u32			nconnect;
	unsigned long		flags;
	char			*client_name;
	struct svc_xprt		*bc_xprt;	/* NFSv4.1 backchannel */
	const struct cred	*cred;
	unsigned int		max_connect;
	struct xprtsec_parms	xprtsec;
	unsigned long		connect_timeout;
	unsigned long		reconnect_timeout;
};

struct rpc_add_xprt_test {
	void (*add_xprt_test)(struct rpc_clnt *clnt,
		struct rpc_xprt *xprt,
		void *calldata);
	void *data;
};

/* Values for "flags" field */
#define RPC_CLNT_CREATE_HARDRTRY	(1UL << 0)
#define RPC_CLNT_CREATE_AUTOBIND	(1UL << 2)
#define RPC_CLNT_CREATE_NONPRIVPORT	(1UL << 3)
#define RPC_CLNT_CREATE_NOPING		(1UL << 4)
#define RPC_CLNT_CREATE_DISCRTRY	(1UL << 5)
#define RPC_CLNT_CREATE_QUIET		(1UL << 6)
#define RPC_CLNT_CREATE_INFINITE_SLOTS	(1UL << 7)
#define RPC_CLNT_CREATE_NO_IDLE_TIMEOUT	(1UL << 8)
#define RPC_CLNT_CREATE_NO_RETRANS_TIMEOUT	(1UL << 9)
#define RPC_CLNT_CREATE_SOFTERR		(1UL << 10)
#define RPC_CLNT_CREATE_REUSEPORT	(1UL << 11)
#define RPC_CLNT_CREATE_CONNECTED	(1UL << 12)
#define RPC_CLNT_CREATE_NETUNREACH_FATAL	(1UL << 13)

struct rpc_clnt *rpc_create(struct rpc_create_args *args);
struct rpc_clnt	*rpc_bind_new_program(struct rpc_clnt *,
				const struct rpc_program *, u32);
struct rpc_clnt *rpc_clone_client(struct rpc_clnt *);
struct rpc_clnt *rpc_clone_client_set_auth(struct rpc_clnt *,
				rpc_authflavor_t);
int		rpc_switch_client_transport(struct rpc_clnt *,
				struct xprt_create *,
				const struct rpc_timeout *);

void		rpc_shutdown_client(struct rpc_clnt *);
void		rpc_release_client(struct rpc_clnt *);
void		rpc_task_release_transport(struct rpc_task *);
void		rpc_task_release_client(struct rpc_task *);
struct rpc_xprt	*rpc_task_get_xprt(struct rpc_clnt *clnt,
		struct rpc_xprt *xprt);

int		rpcb_create_local(struct net *);
void		rpcb_put_local(struct net *);
int		rpcb_register(struct net *net, u32 prog, u32 vers, int prot,
			      unsigned short port);
int		rpcb_v4_register(struct net *net, const u32 program,
				 const u32 version,
				 const struct sockaddr *address,
				 const char *netid);
void		rpcb_getport_async(struct rpc_task *);

void rpc_prepare_reply_pages(struct rpc_rqst *req, struct page **pages,
			     unsigned int base, unsigned int len,
			     unsigned int hdrsize);
void		rpc_call_start(struct rpc_task *);
int		rpc_call_async(struct rpc_clnt *clnt,
			       const struct rpc_message *msg, int flags,
			       const struct rpc_call_ops *tk_ops,
			       void *calldata);
int		rpc_call_sync(struct rpc_clnt *clnt,
			      const struct rpc_message *msg, int flags);
struct rpc_task *rpc_call_null(struct rpc_clnt *clnt, struct rpc_cred *cred,
			       int flags);
int		rpc_restart_call_prepare(struct rpc_task *);
int		rpc_restart_call(struct rpc_task *);
void		rpc_setbufsize(struct rpc_clnt *, unsigned int, unsigned int);
struct net *	rpc_net_ns(struct rpc_clnt *);
size_t		rpc_max_payload(struct rpc_clnt *);
size_t		rpc_max_bc_payload(struct rpc_clnt *);
unsigned int	rpc_num_bc_slots(struct rpc_clnt *);
void		rpc_force_rebind(struct rpc_clnt *);
size_t		rpc_peeraddr(struct rpc_clnt *, struct sockaddr *, size_t);
const char	*rpc_peeraddr2str(struct rpc_clnt *, enum rpc_display_format_t);
int		rpc_localaddr(struct rpc_clnt *, struct sockaddr *, size_t);

int 		rpc_clnt_iterate_for_each_xprt(struct rpc_clnt *clnt,
			int (*fn)(struct rpc_clnt *, struct rpc_xprt *, void *),
			void *data);

/*
 * Setup-callback data for rpc_clnt_test_and_add_xprt().  Passing NULL keeps
 * the historic behaviour: the cap comes from clnt->cl_max_connect and the
 * transport accounts for its destination address.
 *
 * count_addr is false for the second and subsequent connections to a
 * destination address that has already been accounted for.  Those still get
 * the same trunking test as the first one; they just do not consume another
 * max_connect slot, because max_connect limits unique destination addresses
 * and nconnect connections are explicitly outside that budget - see commit
 * 7e134205f629 ("NFSv4 introduce max_connect mount options").
 */
struct rpc_add_xprt_ctl {
	int	max_connect;
	bool	count_addr;
};

int 		rpc_clnt_test_and_add_xprt(struct rpc_clnt *clnt,
			struct rpc_xprt_switch *xps,
			struct rpc_xprt *xprt,
			void *ctl);
int		rpc_clnt_add_xprt(struct rpc_clnt *, struct xprt_create *,
			int (*setup)(struct rpc_clnt *,
				struct rpc_xprt_switch *,
				struct rpc_xprt *,
				void *),
			void *data);
void		rpc_set_connect_timeout(struct rpc_clnt *clnt,
			unsigned long connect_timeout,
			unsigned long reconnect_timeout);

int		rpc_clnt_setup_test_and_add_xprt(struct rpc_clnt *,
			struct rpc_xprt_switch *,
			struct rpc_xprt *,
			void *);
void		rpc_clnt_manage_trunked_xprts(struct rpc_clnt *);
void		rpc_clnt_probe_trunked_xprts(struct rpc_clnt *,
			struct rpc_add_xprt_test *);

const char *rpc_proc_name(const struct rpc_task *task);

void rpc_clnt_xprt_switch_add_xprt(struct rpc_clnt *, struct rpc_xprt *);
void rpc_clnt_xprt_switch_remove_xprt(struct rpc_clnt *, struct rpc_xprt *);
bool rpc_clnt_xprt_switch_has_addr(struct rpc_clnt *clnt,
			const struct sockaddr *sap);
void rpc_clnt_xprt_set_online(struct rpc_clnt *clnt, struct rpc_xprt *xprt);
void rpc_clnt_disconnect(struct rpc_clnt *clnt);
void rpc_cleanup_clids(void);

static inline int rpc_reply_expected(struct rpc_task *task)
{
	return (task->tk_msg.rpc_proc != NULL) &&
		(task->tk_msg.rpc_proc->p_decode != NULL);
}

static inline void rpc_task_close_connection(struct rpc_task *task)
{
	if (task->tk_xprt)
		xprt_force_disconnect(task->tk_xprt);
}
#endif /* _LINUX_SUNRPC_CLNT_H */
