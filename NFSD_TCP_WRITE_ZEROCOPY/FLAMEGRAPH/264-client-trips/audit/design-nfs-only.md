T2 SYNTHESIS (HEAD 4da3091961aea, kernel-7.3/canary). Read-only: nothing built, loaded, mounted or run. The proposed patch passes `git apply --check` against HEAD but has NOT been compiled. No audit ran the LOCALIO loopback check; it is still owed (section 3).

Verdict: T2 as in trip-test.patch (`hdr->dreq` => `workqueue = NULL`) must not be committed. A narrowed form is safe by code reading: non-pNFS, non-swap O_DIRECT READs sent by the generic code, with the header's open-context reference handed to nfsiod when it is the last.

======================================================================
1. CONSOLIDATED HAZARDS
======================================================================

Where the release can run (all 16 audits agree after review; I re-read net/sunrpc/sched.c:1344-1394 and fs/nfs/pagelist.c:912-923):
- R: `rpc_release_task()` at the end of `__rpc_execute()`, on an rpciod kworker, or an xprtiod kworker when the leg was woken off `xprt->sending` (xprt.c:390,405). memalloc_nofs is set; PF_MEMALLOC is still set on swapper transports (sched.c:1040-1042, restored at 1101 after the release).
- S: the submitter's `rpc_put_task_async()` at pagelist.c:923, whenever the task finished first. No memalloc_nofs.
- Never atomic, never under a lock of rpciod's.

H1. Final open-context put on rpciod/xprtiod — CONFIRMED, must fix (all 16).
- Chain: `nfs_direct_complete()` runs `ki_complete`/`complete()` (direct.c:439-442), then `nfs_direct_req_free()` puts `dreq->l_ctx` and `dreq->ctx` (direct.c:314-323), then `hdr->release` -> `nfs_pgio_data_destroy()` -> `put_nfs_open_context(hdr->args.context)` (pagelist.c:715-718).
- A last put runs `nfs_free_open_context()` (inode.c:1495-1514): `close_context`, `dput` (v4 evict waits on an async DELEGRETURN and LAYOUTRETURN), `nfs_close_local_fh()` (wait_var_event), `nfs_sb_deactive()` -> `deactivate_super` -> `rpc_shutdown_client`.
- Deterministic trigger: SIGKILL a synchronous O_DIRECT reader with RPCs in flight (`nfs_direct_wait` is killable), then umount. Racy trigger: close right after an aio/io_uring completion.
- Reviewers agree it is not a certain deadlock (the task has left `cl_tasks`, sched.c:1378; cmwq replaces a sleeping worker), but it hangs on the rescuer or at the pwq's `max_active`. It reverses 32bfb5c0f495d and 101070ca2fe67.
- The fix must cover every put, including `nfs_put_lock_context()` (inode.c:1398-1418), which has no async form. Resolved in the diff by holding the header's reference across the whole completion and dropping it last with `put_nfs_open_context_async()`.

H2. pNFS headers caught by the `hdr->dreq` test — CONFIRMED, blocker; excluded.
- `ff_layout_read_release` resends from the release (flexfilelayout.c:2048-2058): LAYOUTGET with `rpc_wait_for_completion_task` (nfs4proc.c:10200), wait_on_bit on layout bits, `ssleep(1)` loops.
- `pnfs_generic_rw_release` -> `nfs_put_client(ds_clp)`; `pnfs_*hdr_free` -> `pnfs_put_lseg`.
- Reverses 42f86b44a4d35, 7b0df92ac1214, d527e5c15de8d.
- One reviewer correction accepted: pNFS is never NOWAIT (v3 only).

H3. Sleeping releases consume the per-CPU rpciod pwq's `max_active` — CONFIRMED as the mechanism that makes H1/H2 a hang without memory pressure. Gone once the release never waits.

H4. Release on xprtiod — CONFIRMED. After H1/H2 it is latency only. Comments and tests must say "rpciod or xprtiod".

H5. Release in the submitter — CONFIRMED mechanism; benign for the restricted set.
- REFUTED: the claim that the release runs inside the inline leg under memalloc_nofs. `rpc_release_task` sees `tk_count == 2` and only completes (sched.c:1385-1388); the free is always the put at pagelist.c:923.
- Why it is safe for a non-pNFS direct READ: the only submitter is `nfs_direct_read_schedule_iovec()` (including `nfs_direct_read_batch` and the localio.c:791 fallback). It holds `get_dreq` (direct.c:723, put at 806), a dreq kref and the file. So no `ki_complete`, no dreq free and no last context put happen there.
- What runs there: dreq->lock, i_lock, `set_page_dirty`, unpin, frees. None is a lock the submitter holds (i_rwsem shared, or invalidate_lock for NOWAIT).
- OPEN by run: lockdep confirmation, and that a NOWAIT submitter never blocks in it.

H6. WRITE completion takes `commit_mutex` (write.c:812-818) and unpins a whole dreq's batches inline — CONFIRMED latency/contention, unmeasured. WRITE excluded.
- REFUTED: the claim (opus localio) that no commit_mutex is taken on rpciod.

H7. Swap — CONFIRMED mechanism, downgraded to benign by review. Swap READs do not carry RPC_TASK_SWAPPER (only write.c:1377 sets it), so the diff excludes by `IS_SWAPFILE(hdr->inode)`.
- Left OPEN, outside T2: `RPC_TASK_INLINE_OK` for swap-in under the mmap/VMA lock contradicts the comment at pagelist.c:903-908.

H8. PF_MEMALLOC inherited at R on swapper transports — CONFIRMED, benign: the READ release allocates nothing and the last context put is deferred.

H9. Header (and its work item) freed inside its own rpciod work function — CONFIRMED, benign, provided nothing waits after the free. The diff's only post-free action is `queue_work()`.

H10. nfs.ko text running on rpciod after the last superblock pin, with no drain at module exit — OPEN, theoretical.
- Same exposure as `nfs4_delegreturn_release` and `nfs4_layoutreturn_release` today.
- The diff narrows it (the header is freed before the context is dropped) but does not close it. Closing it needs `synchronize_rcu_tasks()` made unconditional in `exit_nfs_fs` (inode.c:3270), as a separate commit if wanted.

H11. MDS resends submitted from another task's `rpc_call_done` (filelayout) or from blocklayout work, nested release — CONFIRMED, benign. Excluded anyway by `!pnfs_enabled_sb()`.

H12. `rpc_sleep_check_activated()` WARN path (sched.c:421-430) — CONFIRMED, bug-on-bug, benign.

H13. In-kernel `ki_complete` users (loop, nvmet, cachefiles, overlayfs backing) on per-CPU rpciod — OPEN (latency). Nobody read the callbacks.

H14. LOCALIO — CONFIRMED inert for local headers. `nfs_local_doio()` returns before `rpc_run_task()` (pagelist.c:883-889) and `tk_workqueue` is read only at sched.c:1370,1393. T2 reaches a LOCALIO mount only through RPC headers:
- every batched non-NOWAIT direct READ when `localio_direct_request_batching=N` (direct.c:714-751);
- I/O before the probe completes, or after `nfs_local_open_fh()` returns NULL;
- I/O after `localio_enabled` is flipped to N.
- A plain loopback run passes vacuously unless the route is counted.

H15. REFUTED or unproven details:
- "aio fputs synchronously on rpciod": a kthread's fput is deferred.
- "SOFTCONN connect failure ends the inline leg": unproven, moot.
- 50eee8803afc5 and 32faf45611a7d are not ancestors of HEAD. HEAD's commits are 78eaad1ce7893 and 430c0f73171c5.
- "0.00 nfsiod items shows the reply leg does the last put": the counter cannot tell R from S.

======================================================================
2. SAFE SHAPE
======================================================================

Condition, decided in `nfs_initiate_pgio()` after the LOCALIO branch, beside `RPC_TASK_INLINE_OK`:

  hdr->dreq && hdr->rw_mode == FMODE_READ && call_ops == &nfs_pgio_common_ops
  && !pnfs_enabled_sb(NFS_SERVER(hdr->inode)) && !IS_SWAPFILE(hdr->inode)

- Included: NFSv3 and NFSv4 (no pNFS layout driver on the server), sync, aio and io_uring dreqs, NOWAIT and not, batched (LOCAL_PAGES/PINNED_PAGES) and one nfs_page per page.
- Excluded, keep nfsiod: all WRITEs (KEPT_PAGES, `nfs_direct_write_batch*`), all headers on a pNFS-enabled server (DS, MDS fallback and resends), swap, buffered I/O.
- LOCALIO headers are untouched: the ops swap happens after `nfs_local_doio()` has been passed the caller's `call_ops`.

Mechanism: such a task gets `workqueue = NULL` and its own `rpc_call_ops`, whose release moves `hdr->args.context` into a local, runs the completion (which frees the header), then calls `put_nfs_open_context_async()`.
- The header's reference therefore outlives every other put in the release (request lock contexts, `dreq->l_ctx`, `dreq->ctx`), so none of them can be the last.
- It costs no extra atomic per READ and needs no `nfs_put_lock_context` variant.
- No sunrpc change, no module parameter.

Last put in the submitter: allowed (H5). memalloc scope: unchanged at R; none at S, which is acceptable because the READ release allocates nothing.

Fallback if the guarantee of pagelist.c:922 is wanted intact (three audits preferred it): export a put that takes an explicit queue from sunrpc, so the submitter's put still goes to nfsiod.
- `tk_flags` has no free bit (include/linux/sunrpc/sched.h:130-145), so a task flag is not available without widening it.
- It forgoes the saving whenever S is the last put, which is the common case on loopback.

Proposed diff, also at (the patch, now 36cec58f5e8ea) (the pnfs.h stub is there because `pnfs_enabled_sb()` has none under !CONFIG_NFS_V4):

--- a/fs/nfs/pagelist.c
+++ b/fs/nfs/pagelist.c
@@ -32,6 +32,7 @@
 
 static struct kmem_cache *nfs_page_cachep;
 static const struct rpc_call_ops nfs_pgio_common_ops;
+static const struct rpc_call_ops nfs_pgio_direct_read_ops;
 
 struct nfs_page_iter_page {
 	const struct nfs_page *req;
@@ -847,6 +848,31 @@
 				       rcu_access_pointer(ctx->nfl.nfs_uuid))));
 }
 
+/*
+ * Whether a header's RPC task is released where its last reference is
+ * dropped, rather than from nfsiod: an O_DIRECT READ sent to the MDS by
+ * the generic code, on a server with no layout driver, and not swap.
+ *
+ * That is normally the rpciod or xprtiod worker that handled the reply.
+ * It is the submitter if the task ended first, and the submitter of such
+ * a header is nfs_direct_read_schedule_iovec() alone, which holds an I/O
+ * reference on the request, so nothing is completed under its locks.
+ * Everything nfs_direct_read_completion() does is then safe on those
+ * workers but for dropping the last reference to the open context, and
+ * nfs_pgio_direct_read_release() leaves that to nfsiod.
+ *
+ * A WRITE's release takes the inode's commit_mutex, a layout driver's
+ * may send a LAYOUTGET and wait for it, and both keep nfsiod.
+ */
+static bool nfs_pgio_release_in_place(const struct nfs_pgio_header *hdr,
+				      const struct rpc_call_ops *call_ops)
+{
+	return hdr->dreq && hdr->rw_mode == FMODE_READ &&
+	       call_ops == &nfs_pgio_common_ops &&
+	       !pnfs_enabled_sb(NFS_SERVER(hdr->inode)) &&
+	       !IS_SWAPFILE(hdr->inode);
+}
+
 int nfs_initiate_pgio(struct rpc_clnt *clnt, struct nfs_pgio_header *hdr,
 		      const struct cred *cred, const struct nfs_rpc_ops *rpc_ops,
 		      const struct rpc_call_ops *call_ops, int how, int flags,
@@ -911,6 +937,10 @@
 	 */
 	if (hdr->dreq && !test_bit(NFS_IOHDR_NOWAIT, &hdr->flags))
 		task_setup_data.flags |= RPC_TASK_INLINE_OK;
+	if (nfs_pgio_release_in_place(hdr, call_ops)) {
+		task_setup_data.callback_ops = &nfs_pgio_direct_read_ops;
+		task_setup_data.workqueue = NULL;
+	}
 	task = rpc_run_task(&task_setup_data);
 	if (IS_ERR(task)) {
 		if (test_bit(NFS_IOHDR_NOWAIT, &hdr->flags)) {
@@ -919,7 +949,12 @@
 		}
 		return PTR_ERR(task);
 	}
-	/* The caller may be writeback: don't run rpc_release() here */
+	/*
+	 * The caller may be writeback: don't run rpc_release() here.  Only
+	 * a task of nfs_pgio_release_in_place() has no workqueue, and its
+	 * submitter is never writeback: if this is the last reference, the
+	 * release runs here.
+	 */
 	rpc_put_task_async(task);
 	return 0;
 }
@@ -945,6 +980,31 @@
 	hdr->completion_ops->completion(hdr);
 }
 
+/*
+ * nfs_pgio_direct_read_release - Release an O_DIRECT READ in place
+ * @calldata: The pageio header to release
+ *
+ * This runs on rpciod or xprtiod, which must not release an open context:
+ * that closes NFSv4 state and may drop the last reference to the dentry,
+ * the inode and the superblock, each of which can wait for an RPC.  The
+ * completion tells the application its I/O is done before the header and
+ * the request drop their references, so the file may be closed by then.
+ * Hold the header's reference across the completion, so that no reference
+ * dropped in it is the last, and hand a last one to nfsiod.
+ *
+ * The completion frees @hdr, which holds the work item this may be
+ * running from: nothing after it may wait.
+ */
+static void nfs_pgio_direct_read_release(void *calldata)
+{
+	struct nfs_pgio_header *hdr = calldata;
+	struct nfs_open_context *ctx = hdr->args.context;
+
+	hdr->args.context = NULL;
+	hdr->completion_ops->completion(hdr);
+	put_nfs_open_context_async(ctx);
+}
+
 static void nfs_pageio_mirror_init(struct nfs_pgio_mirror *mirror,
 				   unsigned int bsize)
 {
@@ -1782,6 +1842,12 @@
 	.rpc_release = nfs_pgio_release,
 };
 
+static const struct rpc_call_ops nfs_pgio_direct_read_ops = {
+	.rpc_call_prepare = nfs_pgio_prepare,
+	.rpc_call_done = nfs_pgio_result,
+	.rpc_release = nfs_pgio_direct_read_release,
+};
+
 const struct nfs_pageio_ops nfs_pgio_rw_ops = {
 	.pg_test = nfs_generic_pg_test,
 	.pg_doio = nfs_generic_pg_pgios,
--- a/fs/nfs/pnfs.h
+++ b/fs/nfs/pnfs.h
@@ -836,6 +836,11 @@
 #endif /* NFS_DEBUG */
 #else  /* CONFIG_NFS_V4 */
 
+static inline int pnfs_enabled_sb(struct nfs_server *nfss)
+{
+	return 0;
+}
+
 static inline bool nfs_have_layout(struct inode *inode)
 {
 	return false;

Checked for the diff:
- `nfs_pgio_data_destroy()` tolerates a NULL `args.context` (pagelist.c:717).
- No code compares `tk_ops` or `callback_ops` against `nfs_pgio_common_ops` (grep).
- `hdr->args.context` is not read by `nfs_direct_read_completion`; its other readers (localio.c:983,1820) are on local headers only.
- `put_nfs_open_context_async` is declared in fs/nfs/internal.h:1013.

Commit message draft (one code commit; per AGENTS.md commit with `git commit -s -F`, no other trailer):

NFS: Release an O_DIRECT READ's RPC task where its reply is handled

Every READ and WRITE task is released from nfsiod: the worker that
handled the reply queues the release, and an nfsiod worker, usually
on another CPU, is woken to run the completion.  For an O_DIRECT READ
that is a work item, a wakeup and a context switch per RPC, and the
task, the header and the request move to another CPU's cache only to
be freed there.

The release is on nfsiod for good reasons.  Commit 32bfb5c0f495d
("SUNRPC: Allow the rpc_release() callback to be run on another
workqueue") and commit 101070ca2fe67 ("NFS: Ensure that the
asynchronous RPC calls complete on nfsiod") keep the last reference to
an open context, and with it a CLOSE, the last dput() and iput() and
the unmount, off rpciod, which those may wait on.  Commit
42f86b44a4d35 ("pNFS/flexfiles: Don't tie up all the rpciod threads in
resends") relies on it to resend from the release, where waiting for a
LAYOUTGET is allowed.  And nfs_initiate_pgio() drops its own reference
with rpc_put_task_async() so that writeback never runs the release.

None of them applies to an O_DIRECT READ sent to the MDS by the
generic code when the server has no layout driver, but for the open
context.  nfs_direct_read_completion() takes two spinlocks, dirties
and unpins the user's pages, completes the iocb or wakes the waiter
and frees the request: it sends nothing, takes no sleeping lock and
waits for nothing.  Its submitter is nfs_direct_read_schedule_iovec()
alone, which is not writeback and holds an I/O reference on the
request, so a release that runs in the submitter completes nothing
under its locks.

So give such a task no workqueue: it is released where its last
reference is dropped, normally by the rpciod or xprtiod worker as the
reply's leg ends, and by the submitter if the task has ended first.
The open context is the exception.  The completion tells the
application that its I/O is done before the header and the request
drop their references, so the file may be closed, or its owner
killed, by then, and one of them may hold the last reference.  Give
these tasks a release of their own that keeps the header's reference
across the completion and drops it last with
put_nfs_open_context_async(), which leaves a last reference to nfsiod
as before.  The header holds the work item the release may be running
from, and nothing after it is freed waits.

WRITEs keep nfsiod: their completion takes the inode's commit_mutex
and may finish a whole request's batches.  So do all I/O to a server
with a layout driver, swap, and the page cache.  A header that
LOCALIO takes never becomes an RPC task and is not changed.

======================================================================
3. UNPROVEN, AND THE TEST PLAN
======================================================================

Unproven:
- (a) The patch compiles, with and without CONFIG_NFS_V4.
- (b) The gain on this shape. Round 264 measured NULL for all dreq headers with LOCALIO off, and its counter cannot split R from S.
- (c) H5 under lockdep.
- (d) H10 and H13.
- (e) Large-READ cost on per-CPU rpciod: 256 `set_page_dirty` plus an unpin per 1 MiB header, or 256 nfs_page frees unbatched.
- (f) Mixed LOCALIO+RPC dreqs racing task_work against rpciod.
- (g) The nfsiod per-CPU alternative (IOPS.md TODO 2, round 112 option 2) was never measured as a comparison arm.
- (h) The AGENTS.md WRITE and READ passes; WRITE code is untouched, but the client's pgio path is shared.

Loopback on one host, each case with patch off and on, `fio --verify`, and a clean dmesg (hung task, WARN, lockdep if a debug kernel exists).

Route accounting — a pass criterion for every case:
- mountstats READ/WRITE op deltas give the RPC count; the `nfs_local_*` tracepoints give the local count.
- A phase meant to exercise the patch must show RPC READs > 0; a local-only phase must show 0.

A. `nfs.localio_enabled=N` (control; every direct READ is an RPC).
- Engines: io_uring with fixedbufs (bvec, not dirtied), io_uring non-fixed, io_uring NOWAIT (v3), libaio, psync pread/pwrite.
- Sizes: 4 KiB, 256 KiB, 1 MiB, with `direct_read_batching` 0 and 1; NFSv3 and NFSv4.2.

B. `nfs.localio_enabled=Y`.
- B1, local-only: 4 KiB all engines, NOWAIT fixedbufs, `localio_direct_request_batching=Y`, `localio_optimized_completion` on and off. Expect the completion's stacks and `rpc_async_release` counts identical with patch off and on.
- B2, RPC headers on the LOCALIO mount (where the patch runs):
  - 256 KiB and 1 MiB batched READs with `localio_direct_request_batching=N`.
  - I/O started immediately after mount, before the probe.
  - `localio_enabled` flipped Y->N->Y mid-run, reopening files (NOWAIT stays local on already-open files, pagelist.c:845-847).
  - nfsd restarted mid-run.
  - One large sync READ whose first chunk goes local and the rest by RPC.

C. Errors and edge cases.
- Short read at EOF (restart): RPC and local.
- NOWAIT -EAGAIN, then the blocking re-issue.
- Soft mount with the server stopped (first-leg exit, release in the submitter).
- EIO/ESTALE.
- A LOCALIO-to-RPC fallback inside one dreq.

D. Lifetime (H1), on v3 and on v4.x with a delegation.
- SIGKILL a psync O_DIRECT reader with nfsd paused (SIGSTOP or iptables), unlink the file (sillyrename), `umount` and `umount -l`, then resume nfsd.
- A close()-immediately-after-CQE loop.
- With B2 active, so the context holds LOCALIO files.
- Under memory pressure (cgroup limit).

E. WRITE regression: psync/libaio/io_uring WRITE with `direct_write_batching=1`, UNSTABLE plus COMMIT, and the forced verifier-change resend. Expect stacks and counts unchanged, since WRITEs are not opted in.

bpftrace checks (no debug kernel needed):

1. Where the READ completion runs.
   - `kprobe:nfs_direct_read_completion { @[comm, kstack(8)] = count(); }`
   - Every stack must root in one of: `rpc_async_schedule` (rpciod or xprtiod), `nfs_initiate_pgio` -> `rpc_put_task_async` (submitter), `rpc_async_release` (nfsiod: excluded headers), or the LOCALIO paths (`nfs_local_pgio_release` from task_work, s_dio_done_wq, nfsiod, nfslocaliod).
   - Any stack with `irq`, `softirq`, `do_softirq` or `handle_irq` frames is a failure.
   - Report the R:S split per engine; that settles (b).

2. The nfsiod trip is gone only where intended.
   - Count `kprobe:rpc_async_release` keyed by `((struct rpc_task *)(arg0 - offsetof u.tk_work))->tk_ops` (or by kstack into `nfs_direct_read_completion`, `nfs_direct_write_completion`, `nfs_read_completion`).
   - Expect 0 per direct RPC READ in A and B2.
   - Expect it unchanged per direct WRITE, per buffered READ/WRITE, per COMMIT, and for LOCALIO completions that use nfsiod.
   - Also count `kprobe:nfs_pgio_direct_read_release` against `kprobe:nfs_pgio_release`.

3. The last context put never runs on an RPC worker.
   - `kprobe:nfs_free_open_context { @[kstack(10)] = count(); }` (if it is inlined, probe `nfs_sb_deactive` and `nfs_close_local_fh`).
   - No stack may contain `__rpc_execute` or `rpc_async_schedule` beneath `nfs_pgio_direct_read_release`.
   - In D the stack must be `nfs_free_open_context_work` on nfsiod, at least once per killed reader; otherwise the case did not hit the window.

4. Nothing blocks in the release.
   - `kprobe:nfs_pgio_direct_read_release { @in[tid] = 1; }`, `kretprobe:... { delete(@in[tid]); }`
   - `tracepoint:sched:sched_switch /@in[tid] && args->prev_state != 0/ { @slept[kstack] = count(); }`
   - Must stay empty; this covers the NOWAIT submitter and the rule "nothing waits after the free".
   - Add a histogram of the function's duration at 4 KiB, 256 KiB and 1 MiB for (e).

5. Release in the submitter while a NOWAIT submitter holds invalidate_lock: the stacks from check 1 under `io_read`/`nfs_file_direct_read`, combined with check 4.

6. rpciod health during D and B2: `cat /sys/kernel/debug/workqueue` or `echo t > /proc/sysrq-trigger` on a hang; no rpciod or xprtiod worker parked in `rpc_wait_bit_killable`, `wait_var_event` or `deactivate_super`.

Then the project's gates:
- 4 KiB IOPS A/B: this shape against nfsiod per-CPU as a third arm.
- `read-check.sh` and `write-check.sh` with the client on the new stack.
- A round README written as it runs.