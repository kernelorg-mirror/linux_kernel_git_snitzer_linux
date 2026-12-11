# KUnit test plan: the canary with David Flynn's 10M-IOPS work (10 December)

Mike, 10 December: "build a new kernel so we can run the
NFSD_TCP_WRITE_ZEROCOPY Kunit tests; which now includes new tests because
of changes added to the kernel-7.3/10M-IOPS-canary topic branch", and
"update the test plan so that it takes into consideration any new testing
that David Flynn added or documented in this tarball:
`mike-canary-overlays-20261209.tar.gz`".

This plan replaces the suite list of round 175's every-suite run
(`HANDOFF-kunit-all.md`, `FLAMEGRAPH/175-xfs-ilock/kunit-all.sh`, 22
November) for kernels from `kernel-7.3/canary` on.  That run had 14
suites in 11 modules and nfsd.ko; this one has 28 modules and 4 nfsd.ko
loads.

## The kernel

- Source: `kernel-7.3/canary` at `bd4a7f253b282` (tag
  `v7.3.8-24.canary.1`), which carries `kernel-7.3/10M-IOPS-canary`
  through "configs: enable the 10M-IOPS Kunit tests" (`db4810a78773c`).
- Built on this host (the aarch64 dev box, 8 CPUs, one NUMA node, 4 KiB
  pages) in `/root/kernel/worktrees/main73-dcv12` with
  `build-kernel-on-host.sh --build-number 474 --scratch c10m`:
  `7.3.8-24.hs.474.c10m.el9.aarch64+`, no warnings (log
  `/root/kernel/build-474-c10m.log`), nfsd srcversion
  `22FD6F1222F9DC9B8B7498F`.  Installed with stripped modules; dcv11
  stays the GRUB default and c10m is set for the next boot only
  (`grub2-reboot`).
- Config: the canary's own `redhat/configs/kernel-7.3.8-aarch64.config`
  (from `make -C redhat dist-configs`), reduced to this host's loaded
  modules (`localmodconfig`), with the modules of the earlier dcv kernels
  kept and every KUnit option below set `=m` again, then `olddefconfig`.
  Saved as `kernel-aarch64-7.3.8-canary-localmod-kunit.config` in the
  session's scratchpad.  `CONFIG_KUNIT=m`, `CONFIG_KPROBES=y`,
  `CONFIG_PANIC_ON_OOPS=y`.

## The suites

New = a module, or an nfsd.ko suite, not in round 175's run; suites
inside the other modules have gained cases since (the slot table, the
NFSv4 export borrow, the rtc v4 and slot suites, among others).  The 13 options that `db4810a78773c`
adds to `redhat/configs` are the 13 marked "new, 10M".

| module | config | suites | cases | |
|---|---|---|---|---|
| `xdr_kunit` | `SUNRPC_XDR_KUNIT_TEST` | sunrpc-xdr-bvec | 10 | |
| `cache_kunit` | `SUNRPC_CACHE_KUNIT_TEST` | sunrpc_cache | 3 | |
| `svcauth_unix_kunit` | `SUNRPC_SVCAUTH_UNIX_KUNIT_TEST` | svcauth_unix_borrow | 12 | |
| `auth_unix_kunit` | `SUNRPC_AUTH_UNIX_KUNIT_TEST` | sunrpc_auth_unix | 11 | new, 10M |
| `svc_reply_recycle_kunit` | `SUNRPC_REPLY_RECYCLE_KUNIT_TEST` | sunrpc_reply_recycle | 14 | new |
| `sched_kunit` | `SUNRPC_SCHED_KUNIT_TEST` | sunrpc_rpciod | 6 | new, 10M |
| `xprt_slot_kunit` | `SUNRPC_XPRT_SLOT_KUNIT_TEST` | sunrpc_xprt_slot_trim | 4 | new, 10M |
| `dio_nowait_kunit` | `IOMAP_DIO_NOWAIT_KUNIT_TEST` | iomap-dio-nowait | 14 | |
| `rx_loan_kunit` | `RX_LOAN_KUNIT_TEST` | rx_loan | 95 | |
| `nfs_v3_trunkaddr_kunit` | `NFS_V3_TRUNKADDR_KUNIT_TEST` | nfs_v3_trunkaddr | 36 | new, 10M |
| `nfs4_trunk_kunit` | `NFS_V4_TRUNK_KUNIT_TEST` | nfs4-trunk-discovery, nfs4-trunk-cap | 20 | new, 10M |
| `nfs_ds_inline_kunit` | `NFS_DS_INLINE_KUNIT_TEST` | nfs-ds-no-inline | 2 | new, 10M |
| `nfs_direct_dsync_kunit` | `NFS_DIRECT_DSYNC_KUNIT_TEST` | nfs-direct-dsync | 13 | new, 10M; 2 cases moved to `dsync-real.sh` |
| `nfs_nowait_auto_kunit` | `NFS_NOWAIT_AUTO_KUNIT_TEST` | nfs-nowait-auto | 6 | new, 10M |
| `nfs_fsync_commit_kunit` | `NFS_FSYNC_COMMIT_KUNIT_TEST` | nfs-fsync-commit | 16 | new, 10M |
| `nfs_fsync_deleg_time_kunit` | `NFS_FSYNC_DELEG_TIME_KUNIT_TEST` | nfs-fsync-deleg-time | 6 | new, 10M |
| `nfs_direct_wcc_kunit` | `NFS_DIRECT_WCC_KUNIT_TEST` | nfs-direct-write-wcc | 3 | new, 10M |
| `localio_cpu_kunit` | `NFS_LOCALIO_KUNIT_TEST` | nfs-localio-completion-cpu, -write-stable, -copies, nfs-client-grow | 50 | |
| `nfs4_slot_kunit` | `NFS_V4_SLOT_KUNIT_TEST` | nfs4-slot-table, nfs4-slot-table-stress | 161 | new: split out of `localio_cpu_kunit` on 11 December |
| `xprt_kunit` | `SUNRPC_XPRT_KUNIT_TEST` | sunrpc_xprt_tcp_send, sunrpc_inline_first_leg, sunrpc_xprt_tcp_recv | 89 | new, 10M |
| `nfsd_bvec_kunit` | `NFSD_BVEC_KUNIT_TEST` | nfsd-receive-bvec | 20 | |
| `nfsd4_bvec_kunit` | `NFSD4_BVEC_KUNIT_TEST` | nfsd4-receive-bvec | 10 | |
| `svc_pool_kunit` | `SUNRPC_SVC_POOL_KUNIT_TEST` | sunrpc-svc-pool | 30 | |
| `svcsock_kunit` | `SUNRPC_SVCSOCK_KUNIT_TEST` | sunrpc-svcsock-rx, sunrpc-svcauth-modref, sunrpc-clnt-shards | 195 | |
| nfsd.ko | `NFSD_EXPORT_BORROW_KUNIT_TEST` | sunrpc-nfsd-export-borrow | 52 | |
| nfsd.ko | `NFSD4_FSLOCS_KUNIT_TEST` | sunrpc-nfsd4-fs-locations | 11 | new, 10M |
| nfsd.ko | `NFSD_RTC_KUNIT_TEST` | sunrpc-nfsd-rtc, -rtc-lru, -rtc-v4, -rtc-v4-slot; sunrpc-nfsd-threads | 165 | |
| `svc_rtc_kunit` | `SUNRPC_SVC_RTC_KUNIT_TEST` | sunrpc_svc_rtc | 70 | last |

Cases are `KUNIT_CASE` lines in the source; parameterised cases run more
than once.

## What David's tarball says to expect

`mike-canary-overlays-20261209.tar.gz` is 229 overlays on the canary of
`0068cf260bfb` (not rebased onto today's canary).  Matched by subject,
170 are in `kernel-7.3/canary`.  The 59 that are not are Hammerspace
product features (0001-0034) and the items under "Not in this plan".
Its own `build-results.txt`: no kernel was built for the package; the
replay of all 229 is its check.  What it documents about the suites:

- **Fairness of the lowest-first slot claim (0201, 0228):** KUnit with 8
  concurrent takers, worst q 0.018 against a model of about 0.019, both
  under the 0.025 limit.  This host has 8 CPUs: the same shape.  A worst
  q above 0.025 is a failure.
- **R5 shrink race (0187, 0219), `sunrpc-nfsd-rtc-v4-slot`:** runs until
  slot 0 has acknowledged, and forces one acknowledgement if none came
  in time, for slow (KASAN, 16 KiB page) hosts.  Expected `ok`.
- **K22 (0200), `nfs4-slot-table`:** raises the slot limit without
  sleeping in the claim's RCU section.  Expected `ok` with no
  "sleeping function called from invalid context" in dmesg.
- **The xprt kprobe cases (0210):** they skip without kprobes or
  function argument access.  This kernel has both, so they run.
- **`svc_pool_three_node_test` (0089):** skipped below three NUMA nodes.
  This host has one: expect `skip`, not `not ok`.  On tardis2 (round
  175) it failed, cause not found.
- **The rtc parked ceiling (0088), `sunrpc_svc_rtc`:** tests the ceiling
  below the counter's batch.  Round 175 predicted
  `rtc_e2e_pool_serv_ceiling` and `rtc_e2e_pool_grow_decay` to fail on
  the per-CPU count's lag; a `not ok` there is the known case, not a
  new one.
- **rx_loan's pool-carve case (0105, 0109):** runs beside another region
  consumer; with none it runs as before.
- **The real-socket fixtures (0062, 0064):** bring `lo` up themselves.
- **Slot reuse, idle trim and decay (0207), AUTH_UNIX per-CPU slot creds
  (0209):** the AUTH_UNIX suite skips its cases if the GFP_NOWAIT
  per-CPU count cannot be allocated: a `skip` there is not a failure.
- **Claimed-first-idle skip (0216):** `sunrpc-svc-pool`.  **Shrinker
  scan (0218), in-use slot pin (0221), rtc re-arm (0225), READ_PLUS on
  the rtc path (0227):** `sunrpc-nfsd-rtc-v4*`.  **NOWAIT direct writes
  on non-pNFS NFSv4 (0214):** `nfs-nowait-auto`.

## Not in this plan

- **`nvmet-tcp-rx-loan`** (`tcp_rx_loan_kunit.c`, 41 cases): its option
  needs `KUNIT=y`; the overlay that builds it with a modular KUnit
  (0043) and its tx-case fix (0103) are not in the canary.
- **The batched page cache insert** (0065, 0066, 0079-0081, mm/filemap
  KUnit): not in the canary.
- **idpf** (0130-0133, `idpf_kunit.c`): not in the canary, and no idpf
  here.
- **`open_nomode` selftest** (0086): its feature (0018, O_NOMODE) is a
  Hammerspace overlay not in the canary.
- `NFSD_STATE_KUNIT_TEST` and `SUNRPC_KUNIT_TEST`: off in
  `redhat/configs`; not part of the series.

## Running it

After the boot into the c10m kernel: `uname -r` names `c10m`, kdump is
armed (`/sys/kernel/kexec_crash_loaded` 1), no NFS mount, no client.
Then, from this directory:

    ./run.sh /var/tmp/kunit-10m-$(date +%m%d)

It stops the NFS units, loads kunit `enable=1` with a filter that
matches nothing, and runs each module of the table in its order with
`filter_glob='*'`, copying `/sys/kernel/debug/kunit/*/results` to
`results/<tag>.<suite>` before unloading.  The nfsd.ko suites run by
reloading nfsd with the filter naming them.  `svc_rtc_kunit` runs
last.  It writes `steps.log`, one `<step>.out` a step, `dmesg.txt` and
`summary.txt` (totals and every `not ok`).

## A real mount: `dsync-real.sh`

Mike, 10 December: "all the 'fake file' business is not a good pattern,
it encourages using fiction that doesn't actually reflect real usage of
the code".  The result of a synchronous O_DIRECT|O_DSYNC write is tested
on a real NFS mount instead of with a fake file
(`./dsync-real.sh OUTDIR`, after `run.sh`):

- NFSv3 over loopback, LOCALIO off, from an XFS image of its own in
  `/var/tmp`, exported to 127.0.0.1 only; all of it removed at the end.
- The export is filled up.  A buffered write on a second fd extends the
  file, and its writeback gets ENOSPC, which the client's mapping
  records.  An O_DSYNC write on an fd opened before the error then
  overwrites allocated blocks.  Its WRITE succeeds, so only its sync,
  `nfs_file_fsync_direct()`, can fail it.
- Four checks: a good sync returns the count; the failed sync fails the
  write with the writeback error; the next write returns its count (the
  error is reported once); the failed write's bytes are on the server.

On dcv11 (before "NFS: a synchronous O_DSYNC direct write returns its
sync error") it fails the second check, as it should: "pwrite returned
65536, the writeback error was not reported" (`/var/tmp/dsync-real-dcv11b/`).
The other three pass.

## Recording results

Each run's totals and every `not ok` go into "Results" below, in a docs
commit of its own, before anything is changed.  A `not ok` not named in
"What David's tarball says to expect" is new, and is Mike's to decide.

## If the host goes down

The last `kunit10m <step>: start` with no `done` in the previous boot's
log (`journalctl -b -1 -k | grep kunit10m`) names the step; the
`# Subtest` and `ok` lines before the oops name the case.  The dump is
in `/var/crash/`.  Commit what was found before running anything again,
and do not run that module again until the cause is understood; the
modules after it in the order can be run on their own.

## Results

### Run 1, 10 December 23:03: the host went down in `nfs-direct-dsync`

`/var/tmp/kunit-10m-1210/` on c10m; dump
`/var/crash/127.0.0.1-2026-12-10-23:03:34/`.  The first 14 suites, in
13 modules, passed, with no `not ok`, no skip and no warning:

| suite | pass/total |
|---|---|
| sunrpc-xdr-bvec | 10/10 |
| sunrpc_cache | 3/3 |
| svcauth_unix_borrow | 12/12 |
| sunrpc_auth_unix | 11/11 |
| sunrpc_reply_recycle | 14/14 |
| sunrpc_rpciod | 6/6 |
| sunrpc_xprt_slot_trim | 4/4 |
| iomap-dio-nowait | 14/14 |
| rx_loan | 122/122 |
| nfs_v3_trunkaddr | 36/36 |
| nfs4-trunk-cap | 15/15 |
| nfs4-trunk-discovery | 5/5 |
| nfs-ds-no-inline | 2/2 |

`nfs-direct-dsync` passed cases 1 to 13, then case 14,
`direct_sync_dsync_failed_sync_fails_write_test`, oopsed (NULL pointer
at 0x28, `panic_on_oops`): `nfs_direct_write_wait+0x54` from the test's
`sync_write_done()`.  Nothing after it ran.

**Cause: the test, not NFS.**  `sync_write_done()` (David's overlay 0166,
"NFS: KUnit tests of the synchronous O_DSYNC direct write result")
builds a `struct file` with `f_mapping` and a fake `->fsync` only: no
`f_inode`, and a bare `struct inode`, not an `nfs_inode`.  In David's
tree `nfs_direct_write_wait()` (overlay 0165) calls only
`generic_write_sync()`, which reaches the fake `->fsync`.  On the
canary, "NFS: a synchronous O_DSYNC direct write returns its sync
error" sits on "NFS: Don't wait for other direct I/O after an O_DSYNC
direct write" (ior-hard topic), so an O_DSYNC write takes
`IS_SYNC(file_inode(iocb->ki_filp))` and `nfs_file_fsync_direct()`
instead.  `file_inode()` is NULL: the load of `inode->i_sb` faults.
Case 15, `direct_sync_dsync_returns_count_test`, takes the same path.
Setting `f_inode` alone would not do: `__nfs_file_fsync()` then reads
the NFS inode the fixture does not have.  The fix is Mike's to decide
(the test adapted to the canary's O_DSYNC path, or the two cases
limited to what that path lets a fake file reach).

Mike: "fix the test to work with the canary's O_DSYNC path", then, on
the fake file, "it encourages using fiction".  Done on the canary:

- "NFS: drop the fake-file cases of the O_DSYNC direct write result"
  (`8a681c2a6ca18`) removes the two cases; nfs-direct-dsync has 13.
- "NFS: stop exposing nfs_direct_write_wait() for the KUnit suites"
  (`fd7ec920e1836`): no case calls it now, so it is static again.
- `dsync-real.sh` (above) tests the write's result on a real mount.
- c10m rebuilt from `fd7ec920e1836` in `main73-dcv12` (W=1, no
  warnings; `/root/kernel/build-474-c10m-2.log`) and installed again:
  nfs `F15A0871114448D8D691FCF`, nfs_direct_dsync_kunit
  `249B62B6D51D315EE76A8F0`.  c10m is the next boot only.

Run 2 runs every module again, `nfs_direct_dsync_kunit` included, then
`dsync-real.sh`.

### Run 2, 10 December 23:27: no crash, 15 cases failing in 7 suites

`/var/tmp/kunit-10m-1210b/` on c10m with the two fake-file cases gone
(nfs `F15A0871114448D8D691FCF`).  Every module ran; `svc_rtc_kunit` 70/70.
39 suites, each counted once: 1244 pass, 33 fail, 1 skip of 1278
(parameterised cases count each parameter).  The nfsd.ko suites ran six
times: each module that needs nfsd loads it with the filter open, so
`run.sh`'s own totals count them six times (2369 of 2418).

| suite | failing cases |
|---|---|
| sunrpc-svcsock-rx (262/284) | `svcsock_rx_gate_later_skb_copied_test` (all 19 params), `svcsock_rx_write_placement_copy_test`, `svcsock_rx_region_over_budget_test` |
| sunrpc_xprt_tcp_send (54/59) | `xk_tcp_nowait_nomem`, `_nomem_repeat`, `_restore`, `_grow`, `_partial` |
| nfsd-receive-bvec (17/19) | `nfsd_rx_target_place_test`, `nfsd_bvec_dio_segments_test` |
| nfsd4-receive-bvec (9/10) | `nfsd4_q35_session_replay_test` |
| sunrpc-nfsd-rtc-lru (8/9) | `nfsd_rtc_lru_write_threshold` |
| sunrpc-nfsd-rtc-v4-slot (90/92) | `nfsd_rtc_v4_slot_force_expire_race`, `nfsd_rtc_v4_slot_courtesy_count_force` |
| nfs-localio-copies (19/20) | `localio_frag_direct_test` |

- **`localio_frag_direct_test`:** the test predates "nfs_common: keep a
  direct write's middle on block boundaries".  Its write ends at a
  512-byte multiple inside a 4096-byte block of its shmem file, so the
  canary buffers the last 512 bytes (`MERGE_TAIL`, 2 segments), where
  David's tree sends the whole write direct.  Fixed in the test: "nfs/localio:
  test the fragment split against block-aligned ends".
- **`nfs-fsync-deleg-time` did not run:** its module loaded and unloaded
  with no KTAP and no debugfs results.  To find out.
- **`nfs4-slot-table-stress` skipped** its one case: it runs only with
  `localio_cpu_kunit.slot_stress_seconds` set.  `svcsock_rx_arena_bound_test`
  skips on 4 KiB pages, by design.
- **"Test should be marked slow"** for nine cases (`rx_loan` 1, nfs4-slot-table
  8, up to 50.6 s): declared `KUNIT_CASE_SLOW()` in "NFSv4.1: mark the long
  slot table KUnit cases slow" and "rx_loan: mark the carve-wait KUnit
  case slow".
- **One warning:** `WARN_ON_ONCE` in `svc_tcp_rx_publish()`
  (`svcsock.c:6556`, the arg length), in a KUnit thread.

**`dsync-real.sh` after it, on the same boot: the server's receive path
looped.**  Its first 1 MiB buffered write never finished writeback.  Each
pass of nfsd's run-to-completion receive (`svc_rtc_fast` ->
`svc_tcp_recvfrom` -> `svc_tcp_save_pages`) failed the check in
`svc_tcp_rx_exchange()` (`svcsock.c:3338`) with `-EINVAL`, and the hard
mount resent: 355 warnings in about a minute, `copies` and `copy_bytes`
rising (1.25 GB), with every budget at 0 (copy mode).  `umount -f` ended
it; the cleanup left nothing.  The log, the stats and the stuck task's
stack are in `/var/tmp/dsync-real-c10m/`.  sunrpc had stayed loaded
through every suite, so whether this is the code or state the svcsock and
rx_loan suites left behind is open: `dsync-real.sh` alone on a fresh boot
tells.  The check now warns once: "SUNRPC: warn once when a receive record
cannot be exchanged".

### Next boot (c10m from `d530cc9ba2389`): the receive failure first

Installed, the next boot only (dcv11 stays the default): sunrpc
`5DB373B2F3F93B500DD722A` with "SUNRPC: warn once when a receive record
cannot be exchanged", the slow cases marked, and the localio test fixed
(`localio_cpu_kunit` `E417FCCAE8729EECD6ADFDD`).  Build log
`/root/kernel/build-474-c10m-3.log`, no warnings.

Mike, on the `-EINVAL`: "what is the fix for whatever was causing that
failure?"  It is a failure, not an expected path made loud.  When a
record has not fully arrived after one receive pass, `svc_tcp_recvfrom()`
saves its state to the socket (`svc_tcp_save_pages()` ->
`svc_tcp_rx_exchange()`).  If that check fails, the record is aborted
and the connection closed.  A 1 MiB WRITE never arrives in one pass, so
each one takes this path: the client reconnects and resends, for ever.
The check joins seven conditions in one warning; which one failed is not
known.

1. **Before any KUnit**, `dsync-real.sh` alone, with `rx-exchange.bt`
   printing both states on each failure (their capacities, `arena_pages`,
   modes, counts and the stack):

       cd /root/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/kunit-10m
       O=/var/tmp/dsync-real-fresh; mkdir -p $O
       bpftrace rx-exchange.bt > $O/probe.txt 2>&1 & BP=$!; sleep 5
       ./dsync-real.sh $O; kill -INT $BP; wait $BP

   `dsync-real.sh` forces the mount off after `HANG_SECS` (120) if the
   server keeps rejecting the record.
2. It reproduces: a bug in the canary's receive path; the probe names
   the condition, and the fix follows from it.  It does not: the suites
   leave the server broken, also a bug; then `run.sh` and `dsync-real.sh`
   again in turn.
3. Then run 3: `run.sh` (with `rmmod` unloads now) and `dsync-real.sh`.

### The receive failure, found on a fresh boot and fixed (11 December)

`dsync-real.sh` alone on the fresh c10m boot, before any KUnit,
reproduced it: 5271 failed exchanges in 120 s, until the watchdog
forced the mount off (`/var/tmp/dsync-real-fresh/`).  So it is the code,
not the suites' state.  `rx-exchange.bt` named the condition: only the
two tables' capacities differ, the rqst's `rq_tcp_rx` 948 and the
connection's `sk_rx` 947 (`arena_pages` 516 on both, the connection's
state empty, the counts valid), from nfsd threads and the rtc kworker
alike.

Cause: David's "SUNRPC: fit TCP receive loan tables to 9000-byte MTU
frames" sizes `rq_tcp_rx` from `rq_maxbvecs` and `sk_rx` from
`svc_serv_maxbvecs()`.  The rebase onto v7.3.8 and cel/nfsd-next brought
Chuck's "SUNRPC: Reserve a leading rq_bvec slot and add
svc_rqst_res_to_bvec()", so `rq_maxbvecs` is `svc_serv_maxbvecs()` plus
`RPCSVC_BVEC_HEADROOM` (1, the reply's record marker).  A record that
takes more than one receive pass, every 1 MiB WRITE, cannot be saved:
it is aborted, the connection closed, the WRITE resent for ever.

Fix: "SUNRPC: size an rqst's TCP receive table as its connection's"
(`df7de21c4ca78`, `Fixes: 6164030ab3cf`): `rq_tcp_rx` sized with
`svc_serv_maxbvecs()`.  W=1 and the full build clean
(`/root/kernel/build-474-c10m-4.log`).  **Kept as its own commit for now
(Mike); at the next restack, fold it into 6164030ab3cfc with a
`[snitzer: v7.3.8-24: ...]` note.**

The failed save leaves a second, smaller inconsistency: the abort empties
both states but `sk_datalen` stays set, so the connection's teardown
(`svc_tcp_clear_pages()` -> `svc_tcp_rx_abort_active()`) warns once
(`svcsock.c:3412`).  The fix makes this case unreachable; the error
path's bookkeeping is a follow-up.

The KUnit suites did not catch the mismatch: their fixtures size both
states alike.

### Next boot (c10m from `df7de21c4ca78`): check the fix, then run 3

Installed for the next boot only (dcv11 stays the default): sunrpc
`2A7CC6C0C5444303C555FB3`, with the fix.

1. `dsync-real.sh` with `rx-exchange.bt`, as above, into
   `/var/tmp/dsync-real-fixed`: expect no failed exchange, no warning and
   all four checks passing.
2. Run 3: `run.sh` (with `rmmod` unloads), then `dsync-real.sh` again,
   on the same boot.

### The fix checked: `dsync-real.sh` passes on c10m (11 December)

On the c10m with "SUNRPC: size an rqst's TCP receive table as its
connection's" (sunrpc `2A7CC6C0C5444303C555FB3`), fresh boot, no KUnit:
`rx-exchange.bt` saw 24 exchanges and 0 failures, and no warning.

The first run (`/var/tmp/dsync-real-fixed/`) passed "good sync returns
the count" but set up no writeback error: the 1 MiB fill left 1 MiB
free, and the 1 MiB extension fitted.  "kunit-10m: fill the export to
4 KiB" fills to 4 KiB chunks and extends by 8 MiB.  Then
(`/var/tmp/dsync-real-fixed2/`, 20480 bytes free after the fill):

| check | dcv11 | c10m with the fix |
|---|---|---|
| good sync returns the count | PASS | PASS |
| failed sync fails the write | FAIL (returned 65536) | PASS (ENOSPC) |
| the error is reported once | PASS | PASS |
| the failed write's data is on the server | PASS | PASS |

### Run 3, 11 December 00:07: no crash, `dsync-real.sh` passes after it

`/var/tmp/kunit-10m-1211/` on c10m with the receive table fix (sunrpc
`2A7CC6C0C5444303C555FB3`), `run.sh` with `rmmod` unloads: kunit stayed
loaded, the filter held, and nfsd.ko's suites ran once each.  40 suites:
1251 pass, 33 fail, 1 skip of 1285.  `svc_rtc` 70/70.  One warning, as
in run 2: `WARN_ON_ONCE` in `svc_tcp_rx_publish()` (`svcsock.c:6556`), in
a KUnit thread.

| suite | failing cases | vs run 2 |
|---|---|---|
| sunrpc-svcsock-rx (262/284) | `svcsock_rx_gate_later_skb_copied_test` (19 params), `svcsock_rx_write_placement_copy_test`, `svcsock_rx_region_over_budget_test` | same |
| sunrpc_xprt_tcp_send (54/59) | `xk_tcp_nowait_nomem`, `_nomem_repeat`, `_restore`, `_grow`, `_partial` | same |
| nfsd-receive-bvec (17/19) | `nfsd_rx_target_place_test`, `nfsd_bvec_dio_segments_test` | same |
| nfsd4-receive-bvec (9/10) | `nfsd4_q35_session_replay_test` | same |
| sunrpc-nfsd-rtc-lru (8/9) | `nfsd_rtc_lru_write_threshold` | same |
| sunrpc-nfsd-rtc-v4-slot (90/92) | `nfsd_rtc_v4_slot_force_expire_race`, `nfsd_rtc_v4_slot_courtesy_count_force` | same |
| nfs4-slot-table (158/159) | `slot_top_lowest_tend_test` | new |

- **Fixed since run 2:** `nfs-localio-copies` 21/21 (the new
  end-in-block case too); `nfs-fsync-deleg-time` runs, 6/6.
- **`slot_top_lowest_tend_test`** (David, "NFSv4.1: slot table: take the
  lowest free id inside a TB-S+RF window"): one claim got slot 704 with
  `tb_t` read as 640 after it (`localio_cpu_kunit.c:7917`).  It passed in
  run 2.  Since "NFSv4.1: bound the slot take's excess with a
  count-bounded T and an asymmetric drift flush" T may move between the
  claim and the check: timing, likely, but not shown.
- **Slow notes:** `slot_k16_lower_parked_test` 15.8 s and
  `slot_tb_lockdep_nws_max_test` 26.5 s, both under a second in run 2:
  declared slow in "NFSv4.1: mark two more slot table KUnit cases slow"
  (built in the next kernel).  The nine marked before gave no note.
- **`dsync-real.sh` after the suites (`/var/tmp/dsync-real-run3/`): all
  four checks pass**, nothing left behind.

The 14 cases that failed in both runs are open: each is a test whose
expectation, or a fixture, the canary's code has moved past, or a real
regression.  Each is to be read against the code it tests.

### sunrpc-svcsock-rx on a real svc_rqst (11 December)

Mike, on the suite's hand-built request: "suspiciously like 'fake'
crap".  It was the cause.  The fixture `kzalloc`s a `struct svc_rqst` and
sets `rq_arg` to one page of head and `page_len` 0.  No server thread has
such a request.  Since Chuck's "SUNRPC: Add svc_rqst_set_arg_len()",
`svc_tcp_rx_publish()` checks a record against `rq_arg`'s capacity, so
every record of more than a page failed to publish (`-EMSGSIZE`, the
one-time warning at `svcsock.c:6556`).  The warning then failed
`svcsock_rx_region_over_budget_test`'s no-warning check.

Commits (code, then KUnit interface, then KUnit tests):

- "SUNRPC: expose svc_alloc_arg() for the KUnit suites".
- "SUNRPC: test the copied WRITE placement on a real svc_rqst":
  `svcsock_rx_real_fixture()` (a real service, a request from
  `svc_rqst_alloc()` with `rq_arg` from `svc_alloc_arg()`, the
  connection's state sized as `svc_setup_socket()` sizes it; the svc_sock
  holds no socket yet), and the two failing cases moved to it.
- "SUNRPC: empty a stopped record before freeing the real test request".
- "SUNRPC: drop the past-arena case of the WRITE placement test": a real
  request's arena is `sv_max_mesg` in pages plus three, and the receive
  refuses a longer record, so a padded record never overflows it.  The
  case needed the fake's four pages.
- "SUNRPC: check the over-budget case's taint only if the suite set it":
  `TAINT_WARN` lasts until reboot, whatever set it.

`svcsock_kunit` alone on c10m (sunrpc `032E8DAA94775C3556FAF44`, the
module built from `d95a0a2cb8bf8`): sunrpc-svcsock-rx 282/283, the skip
`svcsock_rx_arena_bound_test` on 4 KiB pages; clnt-shards 8/8,
svcauth-modref 2/2.  Was 262/284.

Next (Mike: "then 3"): move the suite's other cases off the hand-built
request, a few to a commit, running the suite after each.  45 uses: 28
at 4 pages (the smallest real service has 5), 10 at 8 (`bufsize` 16384),
2 at 16 (49152), 1 at 2 (no real request is so small), 2 sized by hand;
and 9 second requests built by hand.

### Step 3, batch 1: the host went down (11 December 00:30)

Batch 1 swapped the 12 fixtures of 8 and 16 pages for
`svcsock_rx_real_fixture_pages()` (bufsize = (pages - 4) * PAGE_SIZE),
by text, unreviewed, and loaded the suite: `svc_tcp_rx_exchange()` warned
once from `svc_tcp_restore_pages()` after case 88
(`svcsock_rx_park_loaned_test`), then case 112
(`svcsock_rx_region_read_unsplit_test`) oopsed in its teardown:
`svc_destroy()` -> `percpu_counter_destroy_many()`, "list_del
corruption", `panic_on_oops`.  Dump `/var/crash/127.0.0.1-2026-12-11-00:30:28/`.

Cause: the swap, not the code under test.  `svcsock_region_alloc()` takes
the fixture's request and rewires it: `rq_rx_region_pages`, `_saved` and
`_map` replaced by `kunit_kcalloc()` memory, `rq_maxpages`,
`rq_respages`, `rq_server` and `sv_max_payload` set.  On the hand-built
request that was harmless; on a real one `svc_rqst_free()` `kfree()`s
KUnit's memory and releases its pages, the real arrays leak, and KUnit
frees them again.  The heap corruption shows at `svc_destroy()`.

Batch 1 was never committed; the file is back at `d95a0a2cb8bf8`.  A
case moves only when nothing in it rewires the request or the service.
Of the 43 functions that build the hand-built fixture:

- 34 never set a request or service field after building it, nor build
  a second request: they can move as they are, a few at a time.
- 9 cannot: `svcsock_region_alloc()` (and through it every region
  case), `svcsock_rx_region_share_rule_test` and
  `svcsock_rx_region_share_conns_test` (`sv_max_payload`),
  `svcsock_rx_park_loaned_test` and
  `svcsock_rx_multifragment_fresh_request_test` (`rq_pages`; the second
  also builds a second request by hand), and four more that build a
  second request by hand (`svcsock_rx_two_records_one_skb_test`,
  `svcsock_rx_park_copied_test`, `svcsock_rx_region_park_other_thread_test`,
  `svcsock_rx_complete_arrival_test`):
  their second request needs `svc_rqst_alloc()` on the fixture's
  service, and the rest needs rework, not a swap.

### Step 3, batch A (committed, not run yet)

Mike: "do the 34 first in batches of 5".  A scan now finds 32 clean
functions; two of them (`svcsock_rx_tcp_init`, `svcsock_rx_empty_alloc`)
are helpers whose callers are reviewed with them later.  Batch A, "SUNRPC:
move five svcsock receive cases to a real svc_rqst": the five whose
hand-built request held 8 or 16 pages, each reviewed with the helpers it
calls (none writes the request, the connection or the service).  W=1
clean.  To run on c10m: `./svcsock-one.sh /var/tmp/svcsock-A` (builds
`svcsock_kunit.ko` in the build tree, loads it alone with kunit's filter
open, writes `summary.txt`).

### Batch C took the host down twice (11 December, 00:3x and 00:55)

Batch C ("SUNRPC: move a third batch of svcsock receive cases to a real
svc_rqst") went down twice.  The first time kdump had no room to save a
dump (the old dumps filled `/var/crash`; Mike removed them).  The second
dump (`/var/crash/127.0.0.1-2026-12-11-00:55:50/`) has the same oops as
batch 1: "list_del corruption" in `svc_destroy()` ->
`percpu_counter_destroy_many()`, this time in
`svcsock_rx_small_record_split_test`, a case batch B had run clean.

Cause: `svcsock_rx_append_fault_outer_close_test`, moved in batch C,
calls `svcsock_rx_prepare_outer_receive()` -> `svcsock_rx_test_pool()`,
which sets `fixture->rqstp->rq_server->sv_pools` to a pool built by hand.
On a real service `svc_destroy()` destroys the hand pool's counter (which
KUnit also destroys) and frees the real pool with its three counters
still on the global percpu-counter list; a later service's teardown
walks into the freed memory.  The batch-C review missed it: the write is
two `->` levels deep, in a helper of a helper.  Every moved case is now
scanned through all its helpers, at any depth: this was the only one.

Fix: "SUNRPC: keep the outer-close fault case on the hand-built
svc_rqst".  It joins the rework list: the outer-receive helpers should use
the real service's own pool, not replace it.

### Batch C, third crash (11 December 01:01): back to batch B's state

With "SUNRPC: keep the outer-close fault case on the hand-built svc_rqst",
batch C went down again (`/var/crash/127.0.0.1-2026-12-11-01:01:40/`, kernel
log kept as `/var/tmp/batchC2-vmcore-dmesg.txt`):
`svcsock_rx_append_fault_outer_close_test`, on the hand-built request,
failed its `after-2` parameter (no `XPT_CLOSE`, nothing queued, the loan
counts off by 2), and the next case's `percpu_counter_init()` found the
global counter list corrupt: "list_add corruption", the entry at offset
152 of a `kmalloc-256` object, which is `svc_pool.sp_sockets_queued`
(pahole: `svc_pool` is 256 bytes, the counter at 136, its list at +16).
Batch C's first dump had offset 208, `svc_pool.sp_threads_woken`.

The same case passed after batch B.  So one of batch C's four other
cases (`actor_split`, `prefix_only_then_loan`, `socket_owned_clear`,
`gate_midpage_joint_copied`) leaves state that changes the outer-close
path; which one, the dump does not tell.  "SUNRPC: move the third svcsock batch
back to the hand-built rqst" puts the file back as it was
after batch B (identical to `df62dbd964d38`), which ran clean.  Next: that
state run again to confirm it, then the four moved one per run.

### Batch C, one case per run (11 December)

On batch B's state, run again: 282/283, clean (`/var/tmp/svcsock-B2/`).
Then each batch-C case moved and run on its own, all clean (282/283, no
warning, no `W` taint):

| run | case moved | commit |
|---|---|---|
| C1 | `svcsock_rx_gate_midpage_joint_copied_test` | "SUNRPC: move the mid-page joint gate case to a real svc_rqst" |
| C2 | `svcsock_rx_actor_split_test` | "SUNRPC: move the actor split case to a real svc_rqst" |
| C3 | `svcsock_rx_prefix_only_then_loan_test` | "SUNRPC: move the prefix-then-loan case to a real svc_rqst" |

So `svcsock_rx_socket_owned_clear_test` is the batch-C case that broke the
outer-close case.  It is not run on the real request: after the save it
calls `kunit_remove_action(test, svcsock_rx_free_page, sk_pages[i])` for
the record's pages, taking them to be pages the hand-built fixture
allocated and gave to KUnit.  On a real request they come from
`svc_alloc_arg()`; the saved pages belong to the connection and
`svc_tcp_clear_pages()` releases them.  It joins the rework list with
`svcsock_rx_append_fault_outer_close_test` (the outer-receive helpers'
hand-built pool), the spare cases (`svcsock_rx_spare_park()` places
`rq_pages[0]` by hand), the region cases and the cases that build a
second request.

### Batches D, E and F (11 December): clean

Each moved after a scan of the case and every helper it reaches, at any
depth, for a write to the request or the service, a `kunit_remove_action()`
for the request's pages, or a replaced pool; each run alone with
`svcsock-one.sh`: sunrpc-svcsock-rx 282/283, no warning, no `W` taint.

| batch | cases | commit |
|---|---|---|
| D | `bounce_arena`, `bounce_region_credit`, `bounce_consumer`, `bounce_credit_short`, `bounce_region_short` | "SUNRPC: move five bounce cases to a real svc_rqst" |
| E | `bounce_reserve` (both fixtures), `exclusion_table`, `locked_head_then_materialize`, `bounce_stocked`, `gate_tiled_write_loaned` | "SUNRPC: move five more receive cases to a real svc_rqst" |
| F | `credit_collapsed_unwaits` | "SUNRPC: move the collapsed-credit case to a real svc_rqst" |

26 functions now build their request with `svcsock_rx_real_fixture()`.
18 still use the hand-built one, each for a reason found in review:

- replaced or hand-placed pages: `svcsock_rx_spare_none_test`,
  `svcsock_rx_spare_kept_test` (`svcsock_rx_spare_park()` sets
  `rq_pages[0]`), `svcsock_rx_park_loaned_test`,
  `svcsock_rx_multifragment_fresh_request_test` (`rq_pages`);
- KUnit's ownership of the request's pages:
  `svcsock_rx_socket_owned_clear_test`;
- a hand-built pool: `svcsock_rx_append_fault_outer_close_test`,
  `svcsock_rx_materialize_fault_outer_close_test`;
- a second request built by hand: `svcsock_rx_two_records_one_skb_test`,
  `svcsock_rx_park_copied_test`, `svcsock_rx_region_park_other_thread_test`,
  `svcsock_rx_complete_arrival_test`;
- the region helper and its cases (`svcsock_region_alloc()`,
  `svcsock_rx_region_share_rule_test`, `svcsock_rx_region_share_conns_test`):
  the request's region arrays and response pages replaced;
- a size no real request has: `svcsock_rx_capacity_plus_one_test` (2
  pages); a table sized by hand: `svcsock_rx_loan_1m_mtu9000_test`;
- helpers whose callers are still to be read: `svcsock_rx_tcp_init`,
  `svcsock_rx_empty_alloc`.

Each needs rework rather than a swap: pages and second requests from
`svc_alloc_arg()` and `svc_rqst_alloc()` on the fixture's service, the
service's own pool, and no hand-replaced request arrays.

### The rework of the remaining 18 (11 December): 16 done, all clean

Mike: "start on the rework with the second-request cases, do your best to
fix all of the remaining 18 without crashing, commit as you go and be
sure there is space to allow for a kdump".  No crash: every run below on
c10m with `svcsock-one.sh`, 13 GB free before each, sunrpc-svcsock-rx
282/283, no warning, no `W` taint.

| run | change | commit |
|---|---|---|
| G0 | the real fixture frees the connection's state as it is at teardown (a save and restore across two requests would have freed one state twice) | "SUNRPC: free the real fixture's connection state as it is at teardown" |
| G | `svcsock_rx_real_request()`; `two_records_one_skb`, `park_copied`, `multifragment_fresh_request` take their second request from it; `park_loaned` refills with `svc_alloc_arg()` | "SUNRPC: take the svcsock suite's second requests from svc_rqst_alloc()", "SUNRPC: refill the park-loaned case's request with svc_alloc_arg()" |
| H | `svcsock_rx_spare_park()` refills with `svc_alloc_arg()`: `spare_none`, `spare_kept` | "SUNRPC: refill the spare cases' request with svc_alloc_arg()" |
| I | `loan_1m_mtu9000` on a real 1 MiB service; `capacity_plus_one` on the smallest real request | "SUNRPC: size the 1 MiB MTU 9000 loan case with a real service", "SUNRPC: test one fragment past capacity on the smallest real request" |
| J | `svcsock_rx_empty_alloc()` (5 cases) on a real service and its own pool; `complete_arrival`'s second request | "SUNRPC: run the empty-socket receive cases on a real service" |
| K | `share_rule`, `share_conns` and `svcsock_rx_tcp_init()` on real services of the payload each needs | "SUNRPC: size the region share cases with real services" |
| L | `svcsock_rx_test_pool()` returns the service's own pool; `append_fault_outer_close`, `materialize_fault_outer_close` | "SUNRPC: run the outer-close fault cases on a real service's pool" |
| M | `socket_owned_clear`, without removing KUnit actions for the request's pages | "SUNRPC: run the socket-owned clear case on a real svc_rqst" |

`after-2` of the outer-close case, which failed before, passes: the
failure came from mixing the hand-built pool with a real service.

Left: `svcsock_region_alloc()` and `svcsock_rx_region_park_other_thread_test`,
which builds on it (about 50 region cases).  Not a swap: the cases model
READs of up to 10 response pages (most 3 to 5) on a service whose
`sv_max_payload` they set to 4 pages, with the share rule's R = 5 taken
from it.  A real service of that payload gives its requests 8 pages, and
no READ reply on it is 10 pages.  The fixture also builds its own
response array, region arrays and `rq_arg` head, and a stub `auth_ops`.
Making it real changes what the cases model and their expected numbers:
Mike's to decide.

### The region fixture, faithful; no hand-built request left (11 December)

Mike: "do option 1, the faithful version".  Done, with no crash; every run
sunrpc-svcsock-rx 282/283, no warning, no `W` taint, 13 GB free.

| run | change | commit |
|---|---|---|
| N | `svcsock_region_alloc()` on a real service of a nine-page payload (R = 10, the largest READ the cases make), with the request's own `rq_respages`, region arrays and size, the call in its first page and `rq_arg` laid out over its pages, the AUTH_UNIX ops a real call gets (`svcauth_unix_kunit_ops()`, already in sunrpc, so no reboot), and a teardown step that clears any stand-in region page left in a reply slot before `svc_rqst_free()`; `park_other_thread`'s second request real | "SUNRPC: build the region cases on a real service and svc_rqst" |
| O | with R ten, only `share_many_conns` changed meaning (12 pages over 4 and over 2 were both under R): partition 24, READs of 6 | "SUNRPC: rescale the many-connections share case for R of ten pages" |
| P | `svcsock_rx_bounce_env()` and `svcsock_rx_lazy_hold_setup()`, missed by the earlier listing, moved; the hand-built fixture removed | "SUNRPC: drop the svcsock suite's hand-built svc_rqst" |

Every request in the svcsock suite now comes from `svc_rqst_alloc()` and
`svc_alloc_arg()` on a real service.  What is still built by hand: the
`svc_sock` (no socket behind most cases, or a socket with test proto
ops), and, for the region cases, the transport's `svc_xprt_ops`.

### The other failing suites (11 December)

Mike: "start on the other failing suites".  Each run alone on c10m, no
crash, no warning; the test modules with `kunit-one.sh`, the suites
linked into nfsd.ko with `nfsd-suite.sh` (the build tree's nfsd.ko, the
NFS server stopped).

| suite | cause | fix | now |
|---|---|---|---|
| sunrpc_xprt_tcp_send | five `nowait` cases need `CONFIG_FAILSLAB` (`current->fail_nth`), off in the non-debug config | skip with the reason ("SUNRPC: skip the xprt fail_nth cases without CONFIG_FAILSLAB"); Mike: no fault injection in our configs | 54/59, 5 skip |
| nfsd-receive-bvec | three `dio_segments` params and `rx_target_place` took a sector inside a shmem block to be aligned: the block rule of "nfs_common: keep a direct write's middle on block boundaries" | expectations to the rule, params renamed ("NFSD: test the WRITE split and placement against block-aligned ends") | 19/19 |
| nfsd4-receive-bvec | `nfsd4_q35_session_replay_test` needs nfsd running | skip without it ("NFSD: skip the q35 session replay case when nfsd is not up"); `run.sh` starts nfs-server around the module | 10/10 with nfsd up, 9/10 + 1 skip without |
| sunrpc-nfsd-rtc-lru | the test file's blocks are a page, its writes in 512-byte units: the block rule again | the file declares 512-byte blocks, its alignment ("NFSD: give the rtc LRU test file blocks of its alignment unit") | 9/9 |
| sunrpc-nfsd-rtc-v4-slot | `force_expire_race`, `courtesy_count_force`: `NFS4ERR_STALE_CLIENTID`.  Chuck's "NFSD: Serialize forced client expiry with state shutdown" (a fix, by design) has `force_expire_client()` proceed only while `NFSD_NET_UP` is set; `nfsd4_kunit_state_up()` made the state without it, so the expiry left the client hashed | the KUnit state helpers set and clear `NFSD_NET_UP` as `nfsd_startup_net()` and `nfsd_shutdown_net()` do ("nfsd: set NFSD_NET_UP in the KUnit state helpers for the KUnit suites", `Fixes:` David's commit that added them, to fold at the restack) | 92/92 |

Every nfsd.ko suite from the new nfsd.ko: fs-locations 11/11,
export-borrow 52/52, rtc 51/51, rtc-lru 9/9, rtc-v4 4/4, rtc-v4-slot
92/92, threads 9/9.

Left from run 3: `slot_top_lowest_tend_test` in nfs4-slot-table (failed in
run 3 only, passed in run 2); next section.

### `slot_top_lowest_tend_test`: the check read T too late (11 December)

Run 3: a FAST take got id 704 with `tb_t` 640 after it.  The pick is
right; the test read T after the claim.  `slot_test_free()` takes the
stripe's drift down by one a free and never flushes, so after the
test's 512 frees the drift is about -511.  The first claim of round 0
picks under the old, high T; its own counter step (`nfs4_slot_tb_cnt()`,
+1) then sees the drift at or below -BN, flushes it, and
`nfs4_slot_tb_store_t()` lowers T to the formula of the count, the
take itself and little more: roundup(1 + K 512, Q 128) = 640.  A probe
that took an id in (640, old T] fails the check; one in [0, 640] (most
of them) passes, so it is intermittent.  Fix: read T before each claim, the T the pick reads (the
table has no other user) ("NFSv4.1: check a FAST take against the T it
picked under", `Fixes:` David's commit that added the case).  No code
change.

Run alone with `kunit-one.sh` on c10m (`/var/tmp/localio-tend-1`): no
crash, no warning; nfs4-slot-table 159/159, nfs-client-grow 18/18,
nfs-localio-completion-cpu 7/7, nfs-localio-copies 21/21,
nfs-localio-write-stable 3/3.  One pass does not prove an intermittent
failure gone; the cause above does.

These changes are in test modules and nfsd.ko only; the installed c10m
still has the old ones until the next kernel build.

### The slot table's suites in a module of their own (11 December)

Mike: "split the slot-table suites into their own module".  The two
suites test `nfs4session.c`, not LOCALIO, and built only with
`NFS_LOCALIO_KUNIT_TEST` (`depends on NFS_LOCALIO`).

- "NFSv4.1: move the slot table's KUnit suites to a module of their own"
  (KUnit tests): `fs/nfs/nfs4_slot_kunit.c`, the block moved unchanged
  but for the stress parameter's name, now
  `nfs4_slot_kunit.slot_stress_seconds`; `NFS_V4_SLOT_KUNIT_TEST`,
  `depends on NFS_V4 && KUNIT`.  `localio_cpu_kunit.c` keeps the LOCALIO
  and nfs-client-grow suites; the latter's NFSv4 cases build a session,
  so it keeps `nfs4session.h`.
- "configs: enable the NFSv4.1 slot table KUnit tests":
  `redhat/configs/common/generic/CONFIG_NFS_V4_SLOT_KUNIT_TEST=m`, so the
  next c10m build has the module.
- `run.sh` runs `nfs4_slot_kunit` after `localio_cpu_kunit`.

Both build with W=1 and no warning in the build tree, which has
`CONFIG_NFS_V4_SLOT_KUNIT_TEST=m` set in its `.config`; the installed
c10m has neither module's new form until the next build.

Run alone with `kunit-one.sh` on c10m, no crash, no warning:
`localio_cpu_kunit` (`/var/tmp/split-localio`): nfs-client-grow 18/18,
nfs-localio-completion-cpu 7/7, nfs-localio-copies 21/21,
nfs-localio-write-stable 3/3; `nfs4_slot_kunit` (`/var/tmp/split-slot`):
nfs4-slot-table 159/159, nfs4-slot-table-stress skipped (no
`slot_stress_seconds`), no "Test should be marked slow".  The longest
cases, all `KUNIT_CASE_SLOW()`: `slot_k17_lockdep_max_stripes_test`
99.5 s, the two `slot_k13_*_crossing` cases 15 s each.

### Next boot: c10m from `777281dd09d40`, every fix in (11 December)

Mike: "build a new c10m kernel with all the fixes, enable new Kconfig
knob".  Built in `main73-dcv12` at `kernel-7.3/canary` `777281dd09d40`
with the session's config plus `CONFIG_NFS_V4_SLOT_KUNIT_TEST=m`:
`7.3.8-24.hs.474.c10m.el9.aarch64+` again, no warnings (log
`/root/kernel/build-474-c10m-2.log`).  nfsd srcversion
`CD328E5C62F7C3DB571AEB6` (`NFSD_NET_UP` in the KUnit state helpers);
sunrpc `032E8DAA94775C3556FAF44`, the same as the c10m it replaces,
built after the last sunrpc change.  Installed with stripped modules
over the running kernel's: load nothing on the old boot.  dcv11 stays
the GRUB default, c10m boots once (`grub2-reboot 0`).

After the boot: run 4, the whole `run.sh` (now with `nfs4_slot_kunit`),
then `dsync-real.sh`.
