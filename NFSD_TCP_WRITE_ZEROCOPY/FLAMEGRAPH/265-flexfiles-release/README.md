# Round 265: a flexfiles data server READ released in place

Mike, 3 December: "implement the \"flexfiles data-server READs\" and
update FUTURE-SUBPROJECTS.md accordingly", after round 264's
`588beb43ebe51` ("NFS: Complete an O_DIRECT READ without a trip to
nfsiod") left out a layout driver's READs to a data server, and its
scope ("A flexfiles data server READ's release, split" in
[`FUTURE-SUBPROJECTS.md`](../../FUTURE-SUBPROJECTS.md)).

## The change

`016ddafa7e7eb` ("pNFS/flexfiles: Complete an O_DIRECT READ from a DS
without nfsiod"), code only:

- `fs/nfs/flexfilelayout/flexfilelayout.c`: `ff_layout_read_call_done()`
  chooses the release once the reply is handled
  (`ff_layout_read_choose_release()`): a done, succeeded O_DIRECT READ
  with no resend or REDO bit, not swap, by RPC, is marked
  `NFS_IOHDR_RELEASE_IN_PLACE` and its task's workqueue cleared
  (`WRITE_ONCE`, since the submitter's `rpc_put_task_async()` may read
  it).  `ff_layout_read_release()` then takes
  `ff_layout_read_release_in_place()`: the DS client, the device node
  and the layout segment dropped only if not the last, else the rest to
  nfsiod by the task's work item (`ff_layout_read_release_work()`, under
  `memalloc_nofs` as `rpc_async_release()`); the open context held
  across the completion and dropped with `put_nfs_open_context_async()`.
- `fs/nfs/pnfs.h`: `pnfs_put_ds_dev_not_last()`, `pnfs_put_lseg_not_last()`.
- `fs/nfs/inode.c`: `put_nfs_open_context_async()` exported.
- `include/linux/nfs_xdr.h`: `NFS_IOHDR_RELEASE_IN_PLACE`.
- `fs/nfs/pagelist.c`: two comments now name the layout driver's case.

Built on tardis2 with `W=1` into `/var/tmp/zc-run-logs/nfs-265-F`
(nfs `9836D769B05FA5F3ED6705B`, nfs_layout_flexfiles
`05E252BAE88941423023F41`): no warning; checkpatch quiet.

## The review (before the commit)

An independent Opus reader, given the diff and the questions but no
conclusions, read the code only.  **No correctness bug.**  What it
checked: every path to the release (retries, REDO, resends, errors,
killed tasks, LOCALIO to a DS, never IRQ or softirq); reusing the
task's work item from inside `rpc_free_task()` (`rpc_final_put_task()`
does the same); the not-last puts against `nfs_put_client()`,
`pnfs_put_lseg()` and `nfs4_put_deviceid_node()`, each reference put
exactly once on either path; the race on `tk_workqueue` with the
submitter's put; nothing on the in-place path that sleeps or takes a
lock its context holds; the build (exports, `CONFIG_NFS_V4`).  Its four
points, all taken before the commit:

1. A device node with `NFS_DEVICEID_NOCACHE` was always left to nfsiod,
   so on a server whose GETDEVICEINFO does not return exactly the
   notifications asked for, every READ would have fallen back, unseen.
   Such a node's put is a plain decrement above 2: the bar is 2 for it.
2. The comment above `nfs_initiate_pgio()`'s `rpc_put_task_async()`
   said only the MDS case has no workqueue.
3. A branch for a READ "retried" with the mark set cannot run (the mark
   is set only once the task is done); dropped.
4. `WRITE_ONCE` for the workqueue (KCSAN).

## Not run

There is no flexfiles server here: neither host's nfsd has
`CONFIG_NFSD_FLEXFILELAYOUT` (558, 559).  What running it takes is in
FUTURE-SUBPROJECTS.md under the same heading.  The change to `nfs.ko`
is two comments, an export and a flag bit, so round 264's results on
NFSv3, LOCALIO and NFSv4.2 are not affected; `nfs_layout_flexfiles.ko`
is loaded only by a flexfiles mount.
