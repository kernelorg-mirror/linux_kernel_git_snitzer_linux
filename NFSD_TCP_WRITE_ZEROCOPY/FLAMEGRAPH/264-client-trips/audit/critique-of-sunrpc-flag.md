VERDICT: SHIP WITH THESE CHANGES (list at the end). Read-only review of HEAD 4da3091961aea: nothing was built, loaded, mounted or run, and the diff has not been compiled.

## 1. Does the diff do what it says

Yes, by reading.

**It should compile.**
- `struct rpc_task_setup` ends `workqueue; flags; priority;` (include/linux/sunrpc/sched.h:113-124), as the diff assumes.
- The runstate enum ends at `RPC_TASK_MSG_PIN_WAIT` (sched.h:159-160).
- `rpc_show_runstate` ends as the diff's context shows (include/trace/events/sunrpc.h:357-364). The existing bits have no `TRACE_DEFINE_ENUM`, so the new one needs none.
- `nfs_pgio_common_ops` is forward-declared at fs/nfs/pagelist.c:34, so the helper placed above `nfs_initiate_pgio()` resolves.
- `hdr->rw_mode`, `hdr->lseg` and `hdr->task` are unconditional members (include/linux/nfs_xdr.h:1687, 1688, 1709).
- The assignment lands after the LOCALIO return (pagelist.c:883-889) and beside the INLINE_OK test (pagelist.c:912).

**The "always a worker" claim holds.**
- `rpc_run_task()` takes the second reference before `rpc_execute()` (net/sunrpc/clnt.c:1544-1545).
- An async task that sleeps leaves `__rpc_execute()` without reaching `rpc_release_task()`.
- The only non-worker `__rpc_execute()` of an async task is the inline leg (sched.c:1142-1153), where the count is 2.
- All three interleavings of the submitter's put with `rpc_release_task()` (sched.c:1385-1392) leave the zero-crossing either on the worker or in the submitter's `rpc_put_task_async()`, which still queues to nfsiod (sched.c:1368-1371, unchanged).
- The one other `rpc_execute()` caller is the backchannel one (clnt.c:1646), which never sets the flag.

**The bit is reliable.**
- `rpc_init_task()` does `memset(task, 0, …)` first (sched.c:1238), so `__set_bit` after it is right.
- No code writes `tk_runstate` wholesale: every user is a bit operation (grep over net/sunrpc, include, fs).
- For a LOCALIO header the bit reads 0, because headers are zero-allocated (fs/nfs/write.c:94-108 zalloc or memset; read side zalloc per the audits) and LOCALIO never runs `rpc_init_task()`.
- DS headers reach `nfs_pgio_release()` through `pnfs_generic_rw_release` with the bit clear.

**The pin is sufficient.**
- All three puts in the completion end in the synchronous `put_nfs_open_context()` of one context:
  - `nfs_clear_request` → `nfs_put_lock_context` (pagelist.c:594-603; inode.c:1398-1418, embedded and separate cases alike);
  - `nfs_direct_req_free` (direct.c:314-323);
  - `nfs_pgio_data_destroy` (pagelist.c:715-720).
- It is one context because requests are created from `dreq->l_ctx` (direct.c:673, localio.c:776) and `hdr->args.context` comes from the request (pagelist.c:758).
- `ctx` is read before the completion frees `hdr`, and nothing touches `hdr` afterwards.
- `put_nfs_open_context_async()` (inode.c:1548-1554) is one refcount decrement plus `queue_work`. It does not wait, so H9's "nothing waits after the header is freed" still holds with the put placed last.
- `queue_work` on nfsiod is safe: the context still holds `nfs_sb_active` until the queued work runs.
- A side benefit the design does not claim: the pin keeps the dentry and inode alive across `inode_dio_end()` and `ki_complete`.

**Other callers are unchanged.**
- `release_inline` defaults to 0 in every designated initializer. No `struct rpc_task_setup x;` without an initializer exists in fs, net or include.
- The costs are one `test_bit` in `rpc_release_task()` and one in `nfs_pgio_release()` per pgio, on lines already hot.

## 2. Is any included header class unsafe

I found none.

- **Plain MDS READ release** (direct.c:454-509): `dreq->lock`, `i_lock` (`nfs_update_delegated_atime`), `set_page_dirty`, unpin, `rpc_wake_up` on the UNLOCK path, `inode_dio_end`, `ki_complete`/`complete()`, slab frees. Nothing sleeps on an RPC or a work item.
- **REDO**: reaches the release only through `nfs_pgio_error`, not through an RPC.
- **Batched headers** (direct.c:689, localio.c:791 with `localio == NULL`): use `desc->pg_rpc_callops`, which is `nfs_pgio_common_ops`, and the read completion.
- **MDS resends from filelayout's call_done**: also flagged, and safe now that no release runs in a submitter.
- **pNFS**: only filelayout and flexfiles call `nfs_initiate_pgio()` with other ops (grep: filelayout.c:490, 532; flexfilelayout.c:2502, 2606). The call_ops test excludes them.
- **Not re-read by me**: the flexfiles, NFSv4 evict and LAYOUTGET chains. I rely on the sixteen audits for those; the design excludes or pins them.

## 3. Hazards left open, and exclusions

- **In-kernel `ki_complete` users are neither excluded nor tested.** loop, nvmet, LIO, cachefiles and overlayfs backing files now complete on the per-CPU rpciod worker or on xprtiod instead of unbound nfsiod. This is latency only (same kind of context), but H8 covers only the page loops.
- **No exclusion is costing measured gain.**
  - `!hdr->lseg` is redundant with the call_ops test; keep it as documentation.
  - Swap and WRITE exclusions cost nothing that round 264 measured.
  - Including NFSv4 is right once the pin is in.
- **"Keeps the gain" is correctly listed as unproven.** By reading it should hold:
  - NOWAIT: the first leg is queued to the submitter's own CPU pool, so the submitter's put precedes the worker.
  - INLINE_OK: the put follows the send by a few instructions.
  - The plan's stack count decides it.

## 4. Changes to make before committing

1. **Rebuild scope.** The new field sits in padding, so the struct size is unchanged, but `rpc_run_task`'s prototype type changes. With modversions, stale modules should refuse to load rather than misbehave; I could not read this host's kernel config to confirm.
   - The client's `cbuild136.sh` set of 17 modules is enough only for the remote client.
   - A loopback host also needs nfsd, lockd, auth_rpcgss and the rest of the stack built against the new sunrpc, as `build-svcstack.sh` does.
   - The design's "the whole stack" should name this.
2. **Wording.**
   - Commit and comment text should say "the worker that ran the last leg (rpciod, or xprtiod)". The NFS draft's subject and pin comment say only rpciod.
   - Recheck the "9%" on the narrowed build before it goes in a message.
   - Cite 78eaad1ce7893 and 430c0f73171c5, as the design already notes.
   - Put the caller's contract (release neither starts nor waits on an RPC, no last context, mount or superblock put, frees its header last) in the sched.h comment beside the field, not only in the message.
3. **Rewrite the comment at pagelist.c:922.** It should say the submitter's put stays queued for every header, including flagged ones.
4. **Optional: steal the header's reference instead of pinning.** In `nfs_pgio_release()`, take `ctx = hdr->args.context; hdr->args.context = NULL;` before the completion and `put_nfs_open_context_async(ctx)` after.
   - `nfs_pgio_data_destroy()` already tests for NULL (pagelist.c:717).
   - Nothing in pagelist.c, direct.c or read.c reads `args.context` after rpc_call_done (grep).
   - Same guarantee, no added atomics on the context's shared refcount line. This matters when many CPUs complete READs on one fd.
5. **Optional, separate from T2.** The INLINE_OK comment at pagelist.c:903-908 is false for swap-in. Take `IS_SWAPFILE` out of INLINE_OK too, or fix the comment, in its own commit.

## 5. Test plan gaps

- **A lockdep and DEBUG_ATOMIC_SLEEP pass.** The plan says "no debug kernel", but several audits made this a precondition. Either run cases (1) and (4) once on a debug build, or record that it was not done.
- **A kernel-iocb case.** A loop device with direct I/O on an NFS file, with rpciod execute-latency sampled.
- **Swap.** Show a swap-file READ carries no RELEASE_INLINE, and run an ordinary direct READ on a swap-enabled transport (release under PF_MEMALLOC).
- **A pNFS mount, if one is available.** Show DS headers never carry the bit and MDS-fallback READs do.
- **Probe names.**
  - `nfs_free_open_context` is static, may be inlined, and was absent from this host's kallsyms. Confirm with `bpftrace -l` or probe `nfs_close_local_fh`, `nfs_sb_deactive` and `deactivate_super` instead.
  - Prefer fexit to a kretprobe on `nfs_pgio_release` (maxactive under load).
  - Split `@where` by worker comm so rpciod and xprtiod are told apart, and force the xprtiod case (few connections, many tasks).
- **Coverage not in the matrix.**
  - `rpciod_per_cpu=N`.
  - Suspend/freeze with I/O in flight (rpciod is freezable).
  - Many threads on one fd (context refcount line).
  - An rmmod loop after umount (H10).
  - Memory pressure during the SIGKILL case.
- **Rig rules.**
  - The nfsd restart and stopped-nfsd cases undo the settled setting. Run them through `step.sh` and finish with `settled.sh apply`.
  - Check `df -h /` before building the whole stack.
  - No trims.
  - The round's README is written as runs come in.
  - Installing the stack in the client's `updates/` needs Mike's word.

SHIP WITH THESE CHANGES:
1. Name the full rebuild set for a loopback host (nfsd, lockd, auth_rpcgss as well as the 17 client modules).
2. Say "rpciod or xprtiod" in comments and messages; put the caller's contract in sched.h; rewrite the pagelist.c:922 comment; recheck the 9% figure; use the HEAD SHAs.
3. Add the test cases in section 5 and fix the probe names.
4. Decide explicitly on the debug-kernel pass.
5. Optional: steal the header's context reference instead of get and put; fix the swap-in INLINE_OK comment in its own commit.

Files read:
- /home/serviceadmin/snitm/kernel/linux/net/sunrpc/sched.c
- /home/serviceadmin/snitm/kernel/linux/net/sunrpc/clnt.c
- /home/serviceadmin/snitm/kernel/linux/include/linux/sunrpc/sched.h
- /home/serviceadmin/snitm/kernel/linux/include/trace/events/sunrpc.h
- /home/serviceadmin/snitm/kernel/linux/fs/nfs/pagelist.c
- /home/serviceadmin/snitm/kernel/linux/fs/nfs/direct.c
- /home/serviceadmin/snitm/kernel/linux/fs/nfs/inode.c
- /home/serviceadmin/snitm/kernel/linux/fs/nfs/localio.c
- /home/serviceadmin/snitm/kernel/linux/fs/nfs/write.c
- /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/FLAMEGRAPH/264-client-trips/trip-test.patch