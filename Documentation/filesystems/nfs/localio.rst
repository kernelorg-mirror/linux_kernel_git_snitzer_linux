===========
NFS LOCALIO
===========

Overview
========

The LOCALIO auxiliary RPC protocol allows the Linux NFS client and
server to reliably handshake to determine if they are on the same
host. Select "NFS client and server support for LOCALIO auxiliary
protocol" in menuconfig to enable CONFIG_NFS_LOCALIO in the kernel
config (both CONFIG_NFS_FS and CONFIG_NFSD must also be enabled).

Once an NFS client and server handshake as "local", the client will
bypass the network RPC protocol for read, write and commit operations.
Due to this XDR and RPC bypass, these operations will operate faster.

The LOCALIO auxiliary protocol's implementation, which uses the same
connection as NFS traffic, follows the pattern established by the NFS
ACL protocol extension.

The LOCALIO auxiliary protocol is needed to allow robust discovery of
clients local to their servers. In a private implementation that
preceded use of this LOCALIO protocol, a fragile sockaddr network
address based match against all local network interfaces was attempted.
But unlike the LOCALIO protocol, the sockaddr-based matching didn't
handle use of iptables or containers.

The robust handshake between local client and server is just the
beginning, the ultimate use case this locality makes possible is the
client is able to open files and issue reads, writes and commits
directly to the server without having to go over the network. The
requirement is to perform these loopback NFS operations as efficiently
as possible, this is particularly useful for container use cases
(e.g. kubernetes) where it is possible to run an IO job local to the
server.

The performance advantage realized from LOCALIO's ability to bypass
using XDR and RPC for reads, writes and commits can be extreme, e.g.:

fio for 20 secs with directio, qd of 8, 16 libaio threads:
  - With LOCALIO:
    4K read:    IOPS=979k,  BW=3825MiB/s (4011MB/s)(74.7GiB/20002msec)
    4K write:   IOPS=165k,  BW=646MiB/s  (678MB/s)(12.6GiB/20002msec)
    128K read:  IOPS=402k,  BW=49.1GiB/s (52.7GB/s)(982GiB/20002msec)
    128K write: IOPS=11.5k, BW=1433MiB/s (1503MB/s)(28.0GiB/20004msec)

  - Without LOCALIO:
    4K read:    IOPS=79.2k, BW=309MiB/s  (324MB/s)(6188MiB/20003msec)
    4K write:   IOPS=59.8k, BW=234MiB/s  (245MB/s)(4671MiB/20002msec)
    128K read:  IOPS=33.9k, BW=4234MiB/s (4440MB/s)(82.7GiB/20004msec)
    128K write: IOPS=11.5k, BW=1434MiB/s (1504MB/s)(28.0GiB/20011msec)

fio for 20 secs with directio, qd of 8, 1 libaio thread:
  - With LOCALIO:
    4K read:    IOPS=230k,  BW=898MiB/s  (941MB/s)(17.5GiB/20001msec)
    4K write:   IOPS=22.6k, BW=88.3MiB/s (92.6MB/s)(1766MiB/20001msec)
    128K read:  IOPS=38.8k, BW=4855MiB/s (5091MB/s)(94.8GiB/20001msec)
    128K write: IOPS=11.4k, BW=1428MiB/s (1497MB/s)(27.9GiB/20001msec)

  - Without LOCALIO:
    4K read:    IOPS=77.1k, BW=301MiB/s  (316MB/s)(6022MiB/20001msec)
    4K write:   IOPS=32.8k, BW=128MiB/s  (135MB/s)(2566MiB/20001msec)
    128K read:  IOPS=24.4k, BW=3050MiB/s (3198MB/s)(59.6GiB/20001msec)
    128K write: IOPS=11.4k, BW=1430MiB/s (1500MB/s)(27.9GiB/20001msec)

FAQ
===

1. What are the use cases for LOCALIO?

   a. Workloads where the NFS client and server are on the same host
      realize improved IO performance. In particular, it is common when
      running containerised workloads for jobs to find themselves
      running on the same host as the knfsd server being used for
      storage.

2. What are the requirements for LOCALIO?

   a. Bypass use of the network RPC protocol as much as possible. This
      includes bypassing XDR and RPC for open, read, write and commit
      operations.
   b. Allow client and server to autonomously discover if they are
      running local to each other without making any assumptions about
      the local network topology.
   c. Support the use of containers by being compatible with relevant
      namespaces (e.g. network, user, mount).
   d. Support all versions of NFS. NFSv3 is of particular importance
      because it has wide enterprise usage and pNFS flexfiles makes use
      of it for the data path.

3. Why doesn’t LOCALIO just compare IP addresses or hostnames when
   deciding if the NFS client and server are co-located on the same
   host?

   Since one of the main use cases is containerised workloads, we cannot
   assume that IP addresses will be shared between the client and
   server. This sets up a requirement for a handshake protocol that
   needs to go over the same connection as the NFS traffic in order to
   identify that the client and the server really are running on the
   same host. The handshake uses a secret that is sent over the wire,
   and can be verified by both parties by comparing with a value stored
   in shared kernel memory if they are truly co-located.

4. Does LOCALIO improve pNFS flexfiles?

   Yes, LOCALIO complements pNFS flexfiles by allowing it to take
   advantage of NFS client and server locality.  Policy that initiates
   client IO as closely to the server where the data is stored naturally
   benefits from the data path optimization LOCALIO provides.

5. Why not develop a new pNFS layout to enable LOCALIO?

   A new pNFS layout could be developed, but doing so would put the
   onus on the server to somehow discover that the client is co-located
   when deciding to hand out the layout.
   There is value in a simpler approach (as provided by LOCALIO) that
   allows the NFS client to negotiate and leverage locality without
   requiring more elaborate modeling and discovery of such locality in a
   more centralized manner.

6. Why is having the client perform a server-side file OPEN, without
   using RPC, beneficial?  Is the benefit pNFS specific?

   Avoiding the use of XDR and RPC for file opens is beneficial to
   performance regardless of whether pNFS is used. Especially when
   dealing with small files its best to avoid going over the wire
   whenever possible, otherwise it could reduce or even negate the
   benefits of avoiding the wire for doing the small file I/O itself.
   Given LOCALIO's requirements the current approach of having the
   client perform a server-side file open, without using RPC, is ideal.
   If in the future requirements change then we can adapt accordingly.

7. Why is LOCALIO only supported with UNIX Authentication (AUTH_UNIX)?

   Strong authentication is usually tied to the connection itself. It
   works by establishing a context that is cached by the server, and
   that acts as the key for discovering the authorisation token, which
   can then be passed to rpc.mountd to complete the authentication
   process. On the other hand, in the case of AUTH_UNIX, the credential
   that was passed over the wire is used directly as the key in the
   upcall to rpc.mountd. This simplifies the authentication process, and
   so makes AUTH_UNIX easier to support.

8. How do export options that translate RPC user IDs behave for LOCALIO
   operations (eg. root_squash, all_squash)?

   Export options that translate user IDs are managed by nfsd_setuser()
   which is called by nfsd_setuser_and_check_port() which is called by
   __fh_verify().  So they get handled exactly the same way for LOCALIO
   as they do for non-LOCALIO.

9. How does LOCALIO make certain that object lifetimes are managed
   properly given NFSD and NFS operate in different contexts?

   See the detailed "NFS Client and Server Interlock" section below.

RPC
===

The LOCALIO auxiliary RPC protocol consists of a single "UUID_IS_LOCAL"
RPC method that allows the Linux NFS client to verify the local Linux
NFS server can see the nonce (single-use UUID) the client generated and
made available in nfs_common. This protocol isn't part of an IETF
standard, nor does it need to be considering it is Linux-to-Linux
auxiliary RPC protocol that amounts to an implementation detail.

The UUID_IS_LOCAL method encodes the client generated uuid_t in terms of
the fixed UUID_SIZE (16 bytes). The fixed size opaque encode and decode
XDR methods are used instead of the less efficient variable sized
methods.

The RPC program number for the NFS_LOCALIO_PROGRAM is 400122 (as assigned
by IANA, see https://www.iana.org/assignments/rpc-program-numbers/ ):
Linux Kernel Organization       400122  nfslocalio

The LOCALIO protocol spec in rpcgen syntax is::

  /* raw RFC 9562 UUID */
  #define UUID_SIZE 16
  typedef u8 uuid_t<UUID_SIZE>;

  program NFS_LOCALIO_PROGRAM {
      version LOCALIO_V1 {
          void
              NULL(void) = 0;

          void
              UUID_IS_LOCAL(uuid_t) = 1;
      } = 1;
  } = 400122;

LOCALIO uses the same transport connection as NFS traffic. As such,
LOCALIO is not registered with rpcbind.

NFS Common and Client/Server Handshake
======================================

fs/nfs_common/nfslocalio.c provides interfaces that enable an NFS client
to generate a nonce (single-use UUID) and associated short-lived
nfs_uuid_t struct, register it with nfs_common for subsequent lookup and
verification by the NFS server and if matched the NFS server populates
members in the nfs_uuid_t struct. The NFS client then uses nfs_common to
transfer the nfs_uuid_t from its nfs_uuids to the nn->nfsd_serv
clients_list from the nfs_common's uuids_list.  See:
fs/nfs/localio.c:nfs_local_probe()

nfs_common's nfs_uuids list is the basis for LOCALIO enablement, as such
it has members that point to nfsd memory for direct use by the client
(e.g. 'net' is the server's network namespace, through it the client can
access nn->nfsd_serv with proper rcu read access). It is this client
and server synchronization that enables advanced usage and lifetime of
objects to span from the host kernel's nfsd to per-container knfsd
instances that are connected to nfs client's running on the same local
host.

NFS Client and Server Interlock
===============================

LOCALIO provides the nfs_uuid_t object and associated interfaces to
allow proper network namespace (net-ns) and NFSD object refcounting.

LOCALIO required the introduction and use of NFSD's percpu nfsd_net_ref
to interlock nfsd_shutdown_net() and nfsd_open_local_fh(), to ensure
each net-ns is not destroyed while in use by nfsd_open_local_fh(), and
warrants a more detailed explanation:

    nfs_open_local_fh() admits the operation through the client's per-CPU
    UUID reference and takes one nfsd_net_ref before calling NFSD. A
    successful call borrows the cached nfsd_file; it does not increment
    the shared file reference for each IO. The open context or flexfiles
    layout retains the cache, whose installed file and net references
    are released together on close or invalidation. The cache is linked
    into the UUID's file list before its file pointer is published.

    Each admitted operation holds its UUID and net references through
    its last file use. Read and write completion also wait for submission
    to finish, including write-freeze accounting, before releasing these
    references. Commit's fsync worker owns them until its final release,
    even when a synchronous caller has already been awakened.

    Invalidation stops UUID admission and drains existing operations
    before closing cached files. The module, domain and session remain
    alive during the drain. After clearing the published net, an RCU
    grace period excludes observers of the old session before admission
    can be reinitialized. Concurrent probes, closes, export invalidation
    and client destruction share the existing UUID and server-list
    serialization. This also allows a later handshake after NFSD restarts.

    The UUID reference is allocated when the NFS client is constructed
    and freed by its final destructor. If that allocation fails, this
    client uses ordinary RPC without enabling LOCALIO.

    This interlock working relies heavily on nfsd_open_local_fh() being
    afforded the ability to safely deal with the possibility that the
    NFSD's net-ns (and nfsd_net by association) may have been destroyed
    by nfsd_destroy_serv() via nfsd_shutdown_net().

This interlock of the NFS client and server has been verified to fix an
easy to hit crash that would occur if an NFSD instance running in a
container, with a LOCALIO client mounted, is shutdown. Upon restart of
the container and associated NFSD, the client would go on to crash due
to NULL pointer dereference that occurred due to the LOCALIO client's
attempting to nfsd_open_local_fh() without having a proper reference on
NFSD's net-ns.

NFS Client issues IO instead of Server
======================================

Because LOCALIO is focused on protocol bypass to achieve improved IO
performance, alternatives to the traditional NFS wire protocol (SUNRPC
with XDR) must be provided to access the backing filesystem.

See fs/nfs/localio.c:nfs_local_open_fh() and
fs/nfsd/localio.c:nfsd_open_local_fh() for the interface that makes
focused use of select nfs server objects to allow a client local to a
server to open a file pointer without needing to go over the network.

The client's fs/nfs/localio.c:nfs_local_open_fh() will call into the
server's fs/nfsd/localio.c:nfsd_open_local_fh() and carefully access
both the associated nfsd network namespace and nn->nfsd_serv in terms of
RCU. If nfsd_open_local_fh() finds that the client no longer sees valid
nfsd objects (be it struct net or nn->nfsd_serv) it returns -ENXIO
to nfs_local_open_fh() and the client will try to reestablish the
LOCALIO resources needed by calling nfs_local_probe() again. This
recovery is needed if/when an nfsd instance running in a container were
to reboot while a LOCALIO client is connected to it.

Once the client has an open nfsd_file pointer it will issue reads,
writes and commits directly to the underlying local filesystem (normally
done by the nfs server). As such, for these operations, the NFS client
is issuing IO to the underlying local filesystem that it is sharing with
the NFS server. See: fs/nfs/localio.c:nfs_local_doio() and
fs/nfs/localio.c:nfs_local_commit().

LOCALIO establishes task-local reclaim scopes instead of changing an active
server inode's mapping allocation mask. Read submission and process-context
completion use memalloc_nofs_save()/memalloc_nofs_restore(); write submission
and fsync retain their existing PF_MEMALLOC_NOIO scope. These scopes prevent
synchronous page-cache allocation from recursing through filesystem reclaim
into NFS. They include buffered fallback and terminal processing. Separate
lower-filesystem workers retain responsibility for their own allocation
context; a submitter's task flags are not inherited by arbitrary workers.

With LOCALIO, an application's O_DIRECT extends down to the underlying
local filesystem. LOCALIO splits a misaligned O_DIRECT read or write the
way NFSD splits a misaligned WRITE in NFSD_IO_DIRECT mode. It issues the
DIO-aligned middle as O_DIRECT, and a misaligned start or end as
buffered IO. It issues an IO that cannot use O_DIRECT at all as buffered
IO, so misaligned application IO does not fail.

For writes, NFSD's direct_misaligned_min_bytes and
direct_misaligned_dontcache debugfs knobs apply to LOCALIO too. NFSD's
io_cache_read and io_cache_write knobs and the read_io= and write_io=
export options do not apply: only the application's O_DIRECT selects
the direct path. See "LOCALIO" in
Documentation/filesystems/nfs/nfsd-io-modes.rst for the details.

Security
========

LOCALIO is only supported when UNIX-style authentication (AUTH_UNIX, aka
AUTH_SYS) is used.

Care is taken to ensure the same NFS security mechanisms are used
(authentication, etc) regardless of whether LOCALIO or regular NFS
access is used. The auth_domain established as part of the traditional
NFS client access to the NFS server is also used for LOCALIO.

Relative to containers, LOCALIO gives the client access to the network
namespace the server has. This is required to allow the client to access
the server's per-namespace nfsd_net struct. With traditional NFS, the
client is afforded this same level of access (albeit in terms of the NFS
protocol via SUNRPC). No other namespaces (user, mount, etc) have been
altered or purposely extended from the server to the client.

Module Parameters
=================

/sys/module/nfs/parameters/localio_enabled (bool)
controls if LOCALIO is enabled, defaults to Y. If client and server are
local but 'localio_enabled' is set to N then LOCALIO will not be used.
It is checked on every I/O: setting it to N sends the next I/O of every
client over the network, and setting it back to Y resumes LOCALIO.  A
client that probed while it was N is probed again when it is set to Y.

/sys/module/nfs/parameters/localio_timeout (uint)
sets how many seconds the LOCALIO probe waits for each reply from the
server, defaults to 10, at most 600.  A server that does not support
LOCALIO may not answer the probe at all.  If no reply comes in time,
the probe gives up without a log message.  The client then does not use
LOCALIO.  The mount's timeouts do not apply to the probe.  Set to 0, the
probe uses the mount's timeouts instead, as an NFS RPC would.  A change
applies to the next probe.

/sys/module/nfs/parameters/localio_direct_write_policy (uint, read-only)
selects the stability policy for LOCALIO direct writes. Set it when loading
``nfs``, for example ``modprobe nfs localio_direct_write_policy=2``, or use
``nfs.localio_direct_write_policy=2`` on the kernel command line for a
built-in client. The value cannot change while the module is loaded.

- 0 (sync): preserves the existing conditional FILE_SYNC scheduling
  and forces each DIO write segment to use full synchronous IO.
- 1 (dsync, default): ordinary LOCALIO direct writes use NFS_DATA_SYNC and IOCB_DSYNC.
  File data and metadata needed to retrieve it are stable at completion;
  nonessential metadata such as timestamps can wait for a full fsync. Eligible
  lower filesystems/devices can use FUA write-through without a full sync per
  header. Application O_SYNC, swap, and recovery FILE_SYNC remain fully synced.
- 2 (unstable): schedules ordinary LOCALIO direct writes as NFS_UNSTABLE and
  honors each request's stability argument. The direct-write completion path
  collects unstable headers after all of an application write's headers
  finish. For ordinary writes through the metadata server, one existing
  whole-file COMMIT performs a full fsync of the backing file before reporting
  application completion. Existing pNFS COMMIT routing is unchanged.

Other values are rejected. Buffered NFS writes, reads, and non-LOCALIO write
scheduling are unchanged. Swap writes and
recovery requiring FILE_SYNC continue to use full synchronous IO. Error
handling and verifier-driven replay can require additional durability work.

Under dsync, a successful full fsync issues a whole-file COMMIT even with no
pending client pages. It uses the ordinary LOCALIO or RPC COMMIT path, so the
metadata boundary survives close/reopen, inode eviction, disabling LOCALIO, or
nfsd restart. Because the policy is global, this applies to full fsync
on RPC-only mounts too. NFSv2 is excluded because all its writes are FILE_SYNC.
The existing writeback-error reporting and killable COMMIT wait remain in use.
A full fsync sends one COMMIT when its pass already sent a whole-file COMMIT for
the open file (dirty or unstable pages): that COMMIT also makes the timestamps of
earlier DATA_SYNC writes durable, so the fsync waits for it (a concurrent
thread's COMMIT on the same open file counts too) instead of sending the
page-less one. It is still sent when nothing was committed in the pass, for
example after DATA_SYNC-only direct writes. It is not sent when every WRITE
reply to the inode since the last successful whole-file COMMIT was FILE_SYNC,
which already made data and metadata stable: a synchronous O_SYNC direct write
is one FILE_SYNC WRITE and no COMMIT. A freshly instantiated inode does not
know its earlier replies, so its first full fsync still sends the COMMIT. Under
pNFS that page-less COMMIT goes to the MDS and is taken to cover data-server
replies it does not reach, as before. Existing writeback or protocol
retries can add more. O_DSYNC and fdatasync do not
request the extra metadata COMMIT. A crash after DATA_SYNC completion but before
full fsync can lose timestamp changes, while completed data remains stable.

All policies preserve data durability, including O_SYNC and O_DSYNC.
The unstable policy does not provide the weaker durability of native unsynced
O_DIRECT: an acknowledged write has already passed the full COMMIT. A crash
before completion can lose uncommitted data; the client retains the requests
until COMMIT or error recovery finishes. An explicit fsync after a successful
unstable-policy write need not issue another device operation because the
preceding COMMIT already made that write durable. One logical COMMIT can
translate into multiple physical FLUSH or FUA commands in the filesystem.

/sys/module/nfsv3/parameters/nfs3_localio_probe_throttle (uint)
controls if NFSv3 read and write IOs will trigger (re)enabling of
LOCALIO every N (nfs3_localio_probe_throttle) IOs, defaults to 0
(disabled). Must be power-of-2, admin keeps all the pieces if they
misconfigure (too low a value or non-power-of-2).

Optimized completion policy
===========================

LOCALIO optimized completion is enabled by default.
The NFS client boolean ``localio_optimized_completion`` selects completion
execution and CPU placement. It is independent of ``localio_enabled`` and
``localio_direct_write_policy``: it does not enable LOCALIO, change write
durability, change inline submission or reclaim deferral, or detect unsafe
filesystem compositions.

For modular NFS, opt out when loading the client::

    modprobe nfs localio_optimized_completion=0

For persistent modprobe configuration, use::

    options nfs localio_optimized_completion=0

For built-in NFS, use ``nfs.localio_optimized_completion=0`` on the kernel
command line. Omitting the option is equivalent to specifying ``1``.
The standard kernel boolean parser is used; an invalid boolean is rejected.
The effective value is readable as ``Y`` or ``N`` at
``/sys/module/nfs/parameters/localio_optimized_completion``. Its permission
is 0444: it cannot be changed after load. To select another value, fully drain
I/O, unmount client users, and normally reload the complete matching client
module set. Built-in NFS requires a reboot. Do not force module unload.
When ``CONFIG_NFS_LOCALIO`` is disabled, this parameter is absent and the
completion policy is disabled.

With the option off, callback-owned LOCALIO finalization queues to the existing
``nfsiod`` workqueue before considering a waiter or a backing completion CPU.
Synchronous direct I/O uses the original killable completion wait, without
registering or draining a completion task. The existing direct-write
path still finishes stable terminal writes inline; COMMIT and resubmission
continue on ``nfsiod``.

With the option on, callback-owned finalization first tries a registered
synchronous waiter. Otherwise, a non-RT request with a backing DIO queue uses
the existing finite scan of its origin's NUMA node, restricted to online
workqueue and domain housekeeping CPUs. Reads and writes start after the
origin and try it last. With per-CPU block queues the origin is usually the
submitter's CPU, and finishing there can preempt the submitter. Retained
measurements rejected same-CPU placement for the large asynchronous write
tail, and reads use the same rule. Missing or ineligible targets use
``nfsiod``. Terminal direct writes finish directly only in a permitted task
context with no COMMIT or resubmission remaining; other cases stay queued.
This terminal direct-write gate also applies to ordinary NFS direct writes,
with their existing result and durability semantics.

Both settings retain submission references that prevent early completion from
releasing a request before its VFS call and write tail return. A submitter that
owns finalization after an early callback can therefore finish directly even
with this option off. Both settings also retain final backing-file protection,
client-context cleanup ordering, and module-exit synchronization. The option
controls placement, not these lifetime fixes.

Inherited LOCALIO/XFS/MM lock-order risk
--------------------------------------

Disabling optimized completion does **not** remove the inherited
LOCALIO/XFS/MM lock-order risk. A native XFS operation using an NFS-mapped user
buffer can fault while holding XFS IOLOCK and wait for a LOCALIO read that
needs that same lock. A real recursive wait remains possible. There is no
automatic detector or escape path. Queuing completion alone does not repair
this dependency, and the option does not reject otherwise valid file-backed
user buffers.

With or without optimized completion, lockdep can record a dependency between
NFS ``mapping.invalidate_lock#3``, XFS IOLOCK, ``mmap_lock`` and ``vm_lock``.
Optimized completion, on by default, leaves this known inherited
warning in place. It is neither a correctness repair nor a general lockdep
exemption. New warnings, data errors, hangs, lifetime failures and invalid
completion contexts remain failures. Once the known warning disables
lockdep, later silence does not establish locking correctness.

To avoid this LOCALIO path, disable LOCALIO itself with ``localio_enabled=N``
(or ``nfs.localio_enabled=N`` for built-in NFS) and verify the intended RPC
path. This is operational avoidance, not a repair of the inherited cycle.
Optimized completion is on by default. Its performance improvements are
not a guarantee for every workload.

Testing
=======

The LOCALIO auxiliary protocol and associated NFS LOCALIO read, write
and commit access have proven stable against various test scenarios:

- Client and server both on the same host.

- All permutations of client and server support enablement for both
  local and remote client and server.

- Testing against NFS storage products that don't support the LOCALIO
  protocol was also performed.

- Client on host, server within a container (for both v3 and v4.2).
  The container testing was in terms of podman managed containers and
  includes successful container stop/restart scenario.

- Formalizing these test scenarios in terms of existing test
  infrastructure is on-going. Initial regular coverage is provided in
  terms of ktest running xfstests against a LOCALIO-enabled NFS loopback
  mount configuration, and includes lockdep and KASAN coverage, see:
  https://evilpiepirate.org/~testdashboard/ci?user=snitzer&branch=snitm-nfs-next
  https://github.com/koverstreet/ktest

- Various kdevops testing (in terms of "Chuck's BuildBot") has been
  performed to regularly verify the LOCALIO changes haven't caused any
  regressions to non-LOCALIO NFS use cases.

- All of Hammerspace's various sanity tests pass with LOCALIO enabled
  (this includes numerous pNFS and flexfiles tests).
