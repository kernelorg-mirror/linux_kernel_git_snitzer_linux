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

## A flexfiles server, for one run

There was no flexfiles server here: neither host's nfsd has
`CONFIG_NFSD_FLEXFILELAYOUT` (558, 559).  Mike, 3 December: "yes, build
nfsd with flexfiles and test it on loopback".  The change to `nfs.ko` is
two comments, an export and a flag bit, so round 264's results on
NFSv3, LOCALIO and NFSv4.2 are not affected; `nfs_layout_flexfiles.ko`
is loaded only by a flexfiles mount.

**The nfsd:** 558's own source (HEAD's `fs/nfsd` is
`origin/kernel-7.3/hs-7.3.7-18.canary`'s), built as `build-nfsd.sh`
does with `CONFIG_NFSD_FLEXFILELAYOUT=y` on the make line, into
`/var/tmp/zc-run-logs/nfsd-265-ff`: nfsd `B16CEA1A97DBEF2024C0DB4`, no
warning, its 630 imports all at the running kernel's versions.  Loaded
for the run only, in place of 558's own (`154985D0C9EE8377311DDEF`), by
`swap-sunrpc.sh` (`NFSD_KO=`, with `SUNRPC_KO=` the FEAD already
running), which puts it in `updates/` for the run and takes it out after
(`NFSD_KO=none`).  The first attempt (19:50) unloaded nfsd by hand,
which `/proc/fs/nfsd`'s mount refused; it put everything back but left
nfs-server stopped, restarted by hand at once (512 threads, the
settled setting); nothing ran against it.

**The plan, [`ff265.sh`](ff265.sh):** the flexfiles nfsd loaded and
NFSv4 served (as round 264's NFSv4.2 arm: the v3-only drop-in aside,
`settled.sh apply` with `EXP_NFSD_V4=on`), `/hs/nvme0/zc265` exported
to 127.0.0.1 with `pnfs` (knfsd its own NFSv3 data server), the client
on NFSv4.2 with LOCALIO off.  XFS on NVMe also offers the SCSI layout,
which the client prefers, so `/etc/modprobe.d/zc265-noblock.conf` keeps
`blocklayoutdriver` from loading for the run.  Then, on the commit's
build (F, `nfs-265-F`):

1. The layout in use (flexfiles in mountstats, DS READs counted), and
   4 KiB and 256 KiB files written with crc32c and read back verified on
   the four engines, probed: where each completion ran, the DS READs
   released in place and those left to nfsiod by a put that would have
   been last, whether the in-place release slept, and no last put of an
   open context, DS client, device node or layout segment in a release
   on an RPC worker.
2. Readers killed with RPCs in flight, 80 times, probed the same.
3. The trips counted on 4 KiB random READs on H259's build (P,
   `nfs-259-W`, neither round) and F, then P F F P: IOPS and the whole
   host's cycles a READ.

After it, everything undone: 558's own nfsd, NFSv3 only, the override
removed, `settled.sh apply`.  Not covered: a resend forced through
another mirror or the MDS (knfsd's layout has one mirror; a data server
failing mid-READ is not staged here).
