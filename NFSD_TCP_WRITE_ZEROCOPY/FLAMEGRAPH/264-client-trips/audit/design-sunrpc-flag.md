T2 should not go in as the test patch has it. All 16 reviews agree on that, and I re-read the code that decides it.

The test patch (`if (hdr->dreq) task_setup_data.workqueue = NULL;`) does two separate things:
- **The intended one:** the release runs on the worker that ends the reply's leg.
- **A side effect:** `rpc_put_task_async()` at `fs/nfs/pagelist.c:923` becomes a plain `rpc_put_task()`. With a NULL workqueue, `rpc_do_put_task(task, NULL)` frees in place (`net/sunrpc/sched.c:1368-1371`). That undoes f6d91ab42a7b8 for every dreq header, pNFS and WRITE included.

The safe form is narrower:
- **Scope:** only plain MDS O_DIRECT READs.
- **Where it applies:** only at the final put in `rpc_release_task()`. The submitter's put still queues to nfsiod.
- **Context put:** the release pins the open context and drops that pin with `put_nfs_open_context_async()`, so close, dput/iput and deactivate_super stay on nfsiod.

This was a read-only step: nothing was built, loaded, mounted or run. The LOCALIO completion check you asked for is still owed; part 3 gives the plan.

---

## 1. Hazards, deduplicated

**H1. The last open-context put can run on rpciod or xprtiod. CONFIRMED. Must change before any commit.**
- Chain: `__rpc_execute` (sched.c:1099) → `rpc_release_task` (1374-1394) → `rpc_final_put_task(task, NULL)` → `rpc_free_task` → `nfs_pgio_release` (pagelist.c:943-947) → `nfs_direct_read_completion`. That runs, in order:
  - each request's lock-context put: `nfs_release_request` → `nfs_clear_request` → `nfs_put_lock_context` (pagelist.c:594-603, inode.c:1398-1418);
  - `put_dreq` → `nfs_direct_complete`, which calls `ki_complete`/`complete()` (direct.c:439-442) and then `nfs_direct_req_free` (direct.c:314-323: `dreq->l_ctx`, `dreq->ctx`);
  - last, `hdr->release` → `nfs_pgio_data_destroy` → `put_nfs_open_context(hdr->args.context)` (pagelist.c:715-720).
- So the file can be closed before the header's put, and `nfs_free_open_context` (inode.c:1495-1514) then runs on the worker: close_context, dput, `nfs_close_local_fh` (with a `wait_var_event` at nfslocalio.c:464), `nfs_sb_deactive` → `deactivate_super` → `nfs_kill_super` → `rpc_shutdown_client` (clnt.c:1209-1235).
- On NFSv4, eviction goes `nfs4_evict_inode` → `nfs_do_return_delegation(...,1)`, which waits on an async DELEGRETURN (nfs4proc.c:7177-7179), then `pnfs_return_layout` (nfs4super.c:62-74).
- It happens every time, not by chance, when a synchronous O_DIRECT caller is SIGKILLed: `nfs_direct_wait` is killable (direct.c:381-388) and the RPCs stay in flight. A plain umount after the close is enough, because the context holds `nfs_sb_active` (inode.c:1464).
- Sleeping on a kworker is allowed. The problem is the worker waiting on RPCs that rpciod has to run:
  - with rpciod down to its WQ_MEM_RECLAIM rescuer, it deadlocks;
  - it also deadlocks once 1024 such waiters fill one CPU's pwq `max_active` slots (workqueue.c:1795-1797, WQ_DFL_ACTIVE).
- This is the rule set by 32bfb5c0f495d, 5746006f1d17d and 101070ca2fe67 (all in HEAD).
- Mitigations the reviewers confirmed:
  - The task has left its client before the release (sched.c:1378), so `rpc_shutdown_client` does not wait for the task doing the release.
  - Upstream already does a final iput or context put on rpciod in `nfs4_delegreturn_release` (nfs4proc.c:7064), `nfs4_layoutreturn_release` (10327) and `nfs4_layoutget_release`.
- A fix that only covers the header's and the dreq's puts is incomplete, because `nfs_put_lock_context` has no async form. The proposed fix pins one context reference across the whole completion instead.

**H2. pNFS headers get T2 too. CONFIRMED BLOCKER.**
- flexfiles (flexfilelayout.c:2502, 2606) and filelayout (filelayout.c:490, 532) call `nfs_initiate_pgio`, and their headers carry `hdr->dreq`.
- `ff_layout_read_release` (2048-2058) resends: → `pnfs_read_resend_pnfs` (pnfs.c:4004-4019) → `pnfs_update_layout`. That path can:
  - `wait_on_bit` NFS_LAYOUT_DRAIN or NFS_LAYOUT_RETURN (pnfs.c:2520, 2571, 2383-2391);
  - send an async LAYOUTGET and wait for it with `rpc_wait_for_completion_task` (nfs4proc.c:10196-10200);
  - sit in `ssleep(1)` loops (flexfilelayout.c:1039-1047), unbounded on a hard mount with NO_IO_THRU_MDS.
- `ff_layout_write_release` (2275-2286) sends LAYOUTERROR, does LAYOUTCOMMIT and resends.
- `pnfs_generic_rw_release` → `nfs_put_client(ds_clp)` (pnfs_nfs.c:26-32) can be the last put. That reference is pinned only by the deviceid's ds, so linger 0 or deviceid removal makes it last.
- 42f86b44a4d35, 7b0df92ac1214 and d527e5c15de8d moved exactly this work into `rpc_release` because `rpc_release` ran on nfsiod.
- Corrections from the reviews:
  - filelayout's release does not resend; its exposure is only the `ds_clp`, lseg and deviceid puts.
  - pNFS is never NOWAIT (NOWAIT is v3-only, direct.c:711).

**H3. The release can run in the submitter (and pNFS resends can nest there). CONFIRMED as a mechanism.**
- `rpc_run_task` takes a second reference (clnt.c:1544). If the task finishes first (an inline leg that exits, or a loopback reply that beats the submitter), `rpc_release_task` only completes it (sched.c:1385-1388), and the submitter's put is the last one.
- For plain MDS direct I/O this is safe:
  - the submitter holds a dreq I/O reference (get_dreq at direct.c:723/1801/1146; the nowait issuer's at 1653), so no `ki_complete` and no last context put happen there;
  - the release takes no lock the submitter holds;
  - LOCALIO already runs this completion in the submitter (localio.c:1249-1253, 1873-1880).
- For pNFS it nests resends and LAYOUTGET inside the outer descriptor, which still holds `pg_lseg` (pnfs.c:3855-3866). No bound on the nesting has been proved.
- It runs without `memalloc_nofs` (`rpc_async_release` sets it at sched.c:1325-1331).
- It also falsifies the comment at pagelist.c:922.
- Resolved by design: keep `rpc_put_task_async` queueing to nfsiod.

**H4. The release can run on xprtiod as well as rpciod. CONFIRMED.**
- Tasks waiting for the transport lock are woken onto xprtiod (`rpc_wake_up_first_on_wq(xprtiod_workqueue, …)`, xprt.c:390, 405).
- If the reply is already in (`xprt_request_wait_receive` returns at once, xprt.c:1378), the whole leg, release included, runs there.
- Harmless once H1 and H2 are fixed (spinlocks, unpin, `ki_complete`). The comment and commit text should say "the worker that ran the last leg", not "rpciod".

**H5. UNSTABLE direct WRITE completion takes `nfsi->commit_mutex` on rpciod. CONFIRMED.**
- Path: direct.c:1494-1508 → write.c:812-818, or pnfs_nfs.c:1453.
- No holder waits on an RPC (write.c:896, 1009; direct.c:1126), but `pnfs_bucket_alloc_ds_commits` allocates under it (pnfs_nfs.c:422-431).
- On MDS mounts this is latency: per-CPU pwq workers parked, and 430c0f73171c5 measured heavy contention on this mutex. Round 259's batched WRITEs are UNSTABLE.
- The tree's own comment (direct.c:1364-1368) keeps commit-mutex work out of RPC completion.
- Resolved by keeping WRITEs out.

**H6. Inline `nfs_direct_write_finish` on rpciod. CONFIRMED latency.**
- Path: direct.c:1379-1400, 1033-1044. The kworker passes the `preemptible()`/`task_is_running()` test, so a stable batched WRITE unpins every batch of the dreq with no `cond_resched`.
- About 8-20 ms for 1 GiB at 4 KiB pages (estimated).
- Resolved by keeping WRITEs out.

**H7. Swap. CONFIRMED.**
- Swap I/O is dreq I/O (file.c:601-623).
- PF_MEMALLOC is set inside the loop and restored only after `rpc_release_task` (sched.c:1040-1042, 1099-1101), and it also applies to any task on a swap-enabled transport (`xprt_needs_memalloc`, sched.c:997-1004).
- `RPC_TASK_SWAPPER` is set on swap WRITEs only (write.c:1377), so testing it does not cover swap reads.
- Swap gains nothing from T2. Exclude it with `IS_SWAPFILE(hdr->inode)`.
- The read release allocates nothing, so PF_MEMALLOC on a swap-enabled transport is benign.

**H8. Per-CPU rpciod latency for large READ headers. OPEN.**
- Per header: up to 256 `set_page_dirty` calls plus one unpin when batched, or 256 `nfs_release_request` calls when not (direct.c:471-501).
- Estimated at tens of microseconds; never measured above 4 KiB.
- The READ pass and a 1 MiB test decide it.

**H9. The header and its work item are freed inside the running work function. CONFIRMED benign.**
- `rpc_free_task` saves `tk_flags` first (sched.c:1316). Nothing after the free touches the task or waits.
- A recycled header can collide and queue behind this worker (Tejun's note, sched.c:1296-1313). That is harmless as long as nothing in the release waits after `rw_free_header`. Keep that ordering and state the rule.

**H10. Module-unload tail. OPEN, theoretical.**
- `exit_nfs_fs` never drains rpciod (inode.c:3268-3284). Its `synchronize_rcu_tasks` exists only with CONFIG_NFS_LOCALIO.
- With the fix, the last superblock reference is dropped on nfsiod, which is drained. What remains is a few instructions on rpciod after `queue_work`, the same window upstream already has for `nfs4_layoutreturn_release`.

**H11. LOCALIO. CONFIRMED inert for local headers; RPC fallbacks are exposed.**
- `nfs_initiate_pgio` returns into `nfs_local_doio` before `rpc_run_task` (pagelist.c:883-889). `task_setup_data` never reaches LOCALIO, and `tk_workqueue` is read only at sched.c:1249/1370/1393.
- LOCALIO calls `rpc_call_done`/`rpc_release` itself, from task_work, the backing fs's `s_dio_done_wq`, nfsiod or nfslocaliod (localio.c:1114-1142, 1176-1219). It never does so from irq context, and a restart stays local.
- On a `localio_enabled=Y` loopback mount, direct I/O that goes by RPC still gets T2:
  - I/O before the probe completes;
  - when `nfs_local_open_fh` returns NULL (localio.c:683-696);
  - batched direct I/O, because `localio_direct_request_batching` defaults to N and the batch functions pass `localio=NULL` (direct.c:689, 1071);
  - NOWAIT_RPC writes;
  - after `localio_enabled` is flipped. NOWAIT I/O on files already open stays local (pagelist.c:845-847).
- One dreq can mix local and RPC completions. The reviews found no lock-order problem: `dreq->lock` and the atomic I/O count cover it.
- With LOCALIO on, the 264 gain should not appear for 4 KiB READs: the A/B ran with LOCALIO off (264 README:211).

**H12. Rare paths. Benign.**
- `rpc_sleep_check_activated`'s WARN-path put (sched.c:421-430) is unreachable for an activated task.
- `IS_ERR(rpc_run_task())` cannot happen for an embedded task.

**Pre-existing, not caused by T2 (OPEN, outside scope):**
- Swap-in reads get `RPC_TASK_INLINE_OK` while the fault holds the mmap or VMA lock, which contradicts the comment at pagelist.c:903-908.
- An async LAYOUTRETURN still does `nfs_iput_and_deactive` on rpciod.
- filelayout's MDS resend runs from `rpc_call_prepare` in the submitter.

**Citation fixes for the commit messages:**
- 50eee8803afc5 is not in HEAD; HEAD's commit is 78eaad1ce7893 ("SUNRPC: let NFS pgio and commit run the first RPC leg in the caller").
- 32faf45611a7d is not in HEAD; use 430c0f73171c5.

## 2. The change as it should be committed

The condition is a plain O_DIRECT READ to the MDS: `hdr->dreq && hdr->rw_mode == FMODE_READ && call_ops == &nfs_pgio_common_ops && !hdr->lseg && !IS_SWAPFILE(hdr->inode)`.
- NFSv3 and NFSv4 are both in; with the pin, the NFSv4 close, delegation and layout work stays on nfsiod.
- Sync, aio, io_uring and NOWAIT are all in.
- Batched headers (LOCAL_PAGES/PINNED_PAGES) are in; they use `nfs_pgio_common_ops` and never pNFS.
- WRITEs, pNFS and swap files are out.

How it works:
- The decision is made in sunrpc and only at the final put in `rpc_release_task()`.
- An async task's final put there always happens on the worker that ran its last leg: rpciod, xprtiod, or the inline leg under the submitter's extra reference, which can never be last. `rpc_async_schedule` provides `memalloc_nofs` (sched.c:1163-1168).
- The submitter's `rpc_put_task_async` still goes to `tk_workqueue` (nfsiod), so f6d91ab42a7b8 and the pagelist.c:922 comment stay true. No submitter-side release, no new memalloc scope needed.
- `tk_flags` has no free bit (sched.h:130-145), so the flag is a `tk_runstate` bit set from a new `rpc_task_setup` field. It goes in the padding after `priority`, but every user of `rpc_task_setup` must be rebuilt with sunrpc: on the client that is the whole stack, as `cbuild136.sh` does.
- `nfs_pgio_release()` pins `hdr->args.context` across the completion and drops the pin with `put_nfs_open_context_async()` (inode.c:1548). None of the three puts inside the completion can then be the last one, and the only possibly-last put is queued to nfsiod. That covers H1, the `nfs_put_lock_context` route and LOCALIO's `nfs_close_local_fh`.
- No module parameter.
- Two code commits (SUNRPC, then NFS). Compiled nowhere yet.

```diff
diff --git a/include/linux/sunrpc/sched.h b/include/linux/sunrpc/sched.h
--- a/include/linux/sunrpc/sched.h
+++ b/include/linux/sunrpc/sched.h
@@ struct rpc_task_setup {
 	struct workqueue_struct *workqueue;
 	unsigned short flags;
 	signed char priority;
+	bool release_inline;	/* free where the last leg ends */
 };
@@ enum {
 	RPC_TASK_NEED_XMIT,
 	RPC_TASK_NEED_RECV,
 	RPC_TASK_MSG_PIN_WAIT,
+	RPC_TASK_RELEASE_INLINE,
 };
diff --git a/include/trace/events/sunrpc.h b/include/trace/events/sunrpc.h
--- a/include/trace/events/sunrpc.h
+++ b/include/trace/events/sunrpc.h
@@
 		{ (1UL << RPC_TASK_NEED_RECV), "NEED_RECV" },		\
-		{ (1UL << RPC_TASK_MSG_PIN_WAIT), "MSG_PIN_WAIT" })
+		{ (1UL << RPC_TASK_MSG_PIN_WAIT), "MSG_PIN_WAIT" },	\
+		{ (1UL << RPC_TASK_RELEASE_INLINE), "RELEASE_INLINE" })
diff --git a/net/sunrpc/sched.c b/net/sunrpc/sched.c
--- a/net/sunrpc/sched.c
+++ b/net/sunrpc/sched.c
@@ static void rpc_init_task(struct rpc_task *task, const struct rpc_task_setup *task_setup_data)
 	/* Initialize workqueue for async tasks */
 	task->tk_workqueue = task_setup_data->workqueue;
+	if (task_setup_data->release_inline)
+		__set_bit(RPC_TASK_RELEASE_INLINE, &task->tk_runstate);
 
@@ static void rpc_release_task(struct rpc_task *task)
 		if (!atomic_dec_and_test(&task->tk_count))
 			return;
 	}
-	rpc_final_put_task(task, task->tk_workqueue);
+	/*
+	 * An async task's last put here is on the worker that ran its
+	 * last leg (rpciod, or xprtiod for a task woken off the send
+	 * queue): rpc_run_task()'s reference keeps an inline first leg
+	 * from getting here.  A task that asked for it is freed on that
+	 * worker; a put from anywhere else still queues its release to
+	 * tk_workqueue.
+	 */
+	rpc_final_put_task(task,
+			   test_bit(RPC_TASK_RELEASE_INLINE, &task->tk_runstate) ?
+			   NULL : task->tk_workqueue);
 }
diff --git a/fs/nfs/pagelist.c b/fs/nfs/pagelist.c
--- a/fs/nfs/pagelist.c
+++ b/fs/nfs/pagelist.c
@@ static bool nfs_pgio_goes_local(const struct nfs_client *clp,
 }
 
+/*
+ * Whether a header's task may be freed on the worker that ran its last
+ * leg instead of on nfsiod.  Only an O_DIRECT READ to the server: its
+ * completion takes spinlocks, unpins pages and completes the iocb, and
+ * nfs_pgio_release() leaves the last open-context put to nfsiod.  A
+ * pNFS release may resend and wait for a LAYOUTGET, a WRITE's takes
+ * nfsi->commit_mutex and may finish the whole request, and swap gains
+ * nothing: those stay on nfsiod.
+ */
+static bool nfs_pgio_release_inline(const struct nfs_pgio_header *hdr,
+				    const struct rpc_call_ops *call_ops)
+{
+	return hdr->dreq && hdr->rw_mode == FMODE_READ &&
+	       call_ops == &nfs_pgio_common_ops && !hdr->lseg &&
+	       !IS_SWAPFILE(hdr->inode);
+}
+
 int nfs_initiate_pgio(struct rpc_clnt *clnt, struct nfs_pgio_header *hdr,
@@ int nfs_initiate_pgio(...)
 	if (hdr->dreq && !test_bit(NFS_IOHDR_NOWAIT, &hdr->flags))
 		task_setup_data.flags |= RPC_TASK_INLINE_OK;
+	task_setup_data.release_inline = nfs_pgio_release_inline(hdr, call_ops);
 	task = rpc_run_task(&task_setup_data);
@@ static void nfs_pgio_release(void *calldata)
 {
 	struct nfs_pgio_header *hdr = calldata;
+	struct nfs_open_context *ctx = NULL;
+
+	/*
+	 * A release that may run on rpciod keeps the open context until
+	 * the completion has dropped its own references, then drops it
+	 * from nfsiod if it is the last one: closing it may dput, iput
+	 * and deactivate the superblock, which wait on RPCs.
+	 */
+	if (test_bit(RPC_TASK_RELEASE_INLINE, &hdr->task.tk_runstate))
+		ctx = get_nfs_open_context(hdr->args.context);
 	hdr->completion_ops->completion(hdr);
+	if (ctx)
+		put_nfs_open_context_async(ctx);
 }
```

What happens where:
- **Last put in the submitter:** unchanged; it still queues to nfsiod.
- **Pin when the release ends up on nfsiod anyway:** two extra atomics, harmless.
- **LOCALIO-completed headers:** the bit is never set, because `rpc_init_task` is never run for them; they are unchanged.
- **Memalloc:** the release runs under `rpc_async_schedule`'s nofs scope, plus PF_MEMALLOC on a swap-capable transport. That is benign: the read release allocates nothing, and `put_nfs_open_context_async` only calls `queue_work`.
- **Companion change, optional:** make `synchronize_rcu_tasks()` in `exit_nfs_fs` unconditional (H10).

Commit message drafts:

```
SUNRPC: Let an async task be freed where its last leg ends

An async task's final release is queued to tk_workqueue, nfsiod for
NFS, so that rpc_release() never runs on rpciod nor in a submitter
that may be writeback.  Each queued release costs a work item, a
wakeup and a migration of the task's cache lines to another CPU.

Add RPC_TASK_RELEASE_INLINE, set from rpc_task_setup.release_inline.
When rpc_release_task() drops the last reference of such a task, it
frees the task on the worker that ran its last leg, which holds no
lock and runs under memalloc_nofs.  That is always a worker: during
an inline first leg the caller of rpc_run_task() still holds its own
reference.  rpc_put_task_async() is unchanged, so a release reached
from the submitter is still queued to tk_workqueue.

A caller may set it only when its rpc_release() neither starts nor
waits on an RPC and drops no last reference to an open context,
mount or superblock.
```

```
NFS: Free an O_DIRECT READ's RPC task on the worker that ends it

The release of a direct READ only accounts the bytes, dirties and
unpins the user pages and completes the iocb.  Queueing it to nfsiod
costs a work item for every READ: on 4 KiB O_DIRECT random reads it
is 9% of the client's cycles a READ.

Have a plain direct READ to the server, without a layout and not to
a swap file, freed where its last RPC leg ends.  pNFS releases may
resend I/O and wait for a LAYOUTGET, which must not happen on rpciod
(42f86b44a4d35), and a WRITE's release takes nfsi->commit_mutex and
may finish the whole request, so those keep nfsiod.

The completion can drop the last reference to the open context once
the application has closed the file, and closing it may dput, iput
and deactivate the superblock, which nfsiod exists to keep off
rpciod (101070ca2fe67).  So nfs_pgio_release() holds a reference
across the completion and drops it with put_nfs_open_context_async(),
which leaves a last put to nfsiod.
```

The 9% line should be checked against what the narrowed version actually measures.

## 3. Still unproven, and the test plan

Unproven:
- **Whether the narrowed change keeps the gain.** The 264 counter (0.00 nfsiod items a READ) cannot tell which put was last. With `RPC_TASK_INLINE_OK` (libaio, sync), a fast loopback reply can make the submitter's put the last one, and that case now still goes to nfsiod.
- **Cost of large READ headers on per-CPU rpciod** (H8).
- **xprtiod as a release context, under load** (H4).
- **Recursion bound for pNFS submitter resends.** Moot here, since pNFS is excluded.
- **That nothing in the READ release sleeps.** Shown by reading only, apart from `kvfree` of a vmalloc'd pagevec.

Setup: one loopback host. Build the changed sunrpc and nfs stack, and rebuild every module that uses sunrpc together, because `rpc_task_setup` changed. Then:

1. **Where each release runs.** bpftrace, no debug kernel:
   - `kprobe:nfs_pgio_release { @where[kstack(8)] = count(); @wq[(curtask->flags & 0x20) ? "worker" : "process"] = count(); }`
     - Expect `__rpc_execute` in the stack for releases with the flag set; `rpc_async_release` means the release reached nfsiod (submitter put last).
     - Count `rpc_async_release` per READ (`kprobe:rpc_async_release`) against `nfs_initiate_read`.
   - Sleep and teardown guard:
     - `kprobe:nfs_pgio_release { @in[tid]=1 } kretprobe:nfs_pgio_release { delete(@in[tid]) }`
     - `tracepoint:sched:sched_switch /@in[tid] && args.prev_state != 0/ { @slept[kstack]=count() }` should be empty for READs.
     - `kprobe:nfs_free_open_context, kprobe:deactivate_super, kprobe:nfs_request_add_commit_list, kprobe:ff_layout_read_release /@in[tid]/ { @bad[probe,kstack]=count() }` must stay at zero under `__rpc_execute`.
     - `kprobe:nfs_free_open_context_work` counts the deferred final puts.
   - Also count `trace_rpc_task_end` runstate showing RELEASE_INLINE, to confirm the flag lands only on READ MDS headers (zero on WRITE and COMMIT).
2. **Matrix.** `nfs.localio_enabled=N` and `=Y`, NFSv3 and NFSv4.2, each with change on and off:
   - Engines: io_uring with fixed buffers (NOWAIT), io_uring without fixed buffers, libaio, sync pread/pwrite.
   - Sizes: 4 KiB, 64 KiB, 256 KiB, 1 MiB, with `direct_read_batching` 0/1 and `direct_write_batching` 0/1.
   - All with fio verify. WRITEs too, to show they are unchanged (still `rpc_async_release`).
3. **LOCALIO cases you asked for.** For every phase, record the route: mountstats READ/WRITE op deltas plus the `nfs_local_*` tracepoints. A phase claiming RPC coverage must show RPC ops above zero, and a local-only phase must show zero.
   - **Local only:** `localio_direct_request_batching` N and Y (module reload), `localio_optimized_completion` on and off. Expect no change from T2 and an unchanged `rpc_async_release` count.
   - **RPC fallback on the same mount:**
     - batched 256 KiB and 1 MiB direct I/O (goes by RPC with batching N);
     - `localio_enabled` flipped to 0 and back during a running verify job, then files reopened (NOWAIT I/O on open files stays local);
     - an nfsd restart mid-run, which exercises `nfs_uuid_put` and `nfs_close_local_fh`;
     - a NOWAIT write routed to RPC.
   - **Mixed dreqs:** a large sync READ where part goes local and part by RPC.
4. **Errors and lifetime:**
   - short read at EOF (local restart and RPC restart);
   - a soft mount against a stopped nfsd (ETIMEDOUT/EIO in the first leg; the release must land on nfsiod);
   - a NOWAIT `-EAGAIN` refused and re-issued by io-wq;
   - SIGKILL of a sync O_DIRECT reader against a paused server, then unlink and umount, then resume the server. Run it on NFSv3 and on NFSv4.1 with a read delegation (sillyrename). `@bad` must be empty, and `nfs_free_open_context_work` must fire.
   - io_uring and aio: close the fd immediately after the last CQE, in a loop; also `umount -l` with I/O in flight.
5. **Performance:**
   - the 264 4 KiB IOPS A/B for the narrowed change;
   - AGENTS.md READ pass (`read-check.sh`, at least 81.0) and WRITE pass (`write-check.sh`, at least 77.6) with the client running the new stack;
   - READ figures framed against fio and iperf3 per the hard rule;
   - rpciod run-queue latency (`workqueue:workqueue_execute_start`/`_end` on rpciod) at 1 MiB with batching off.

Any failing case in (1) or (4) means the patch is not kept; a failed pass gets one rerun, as the passes allow, and a second failure is a regression, so it is not kept either.