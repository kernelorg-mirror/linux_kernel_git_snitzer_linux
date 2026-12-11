# Handoff: tardis2 after the crash of 22 November

Written 22 November, 23:05, before Mike's power reset of tardis2.

## What happened

- **22:26: tardis2 went down.**  An agent made a git worktree
  (`/var/tmp/zc-run-logs/wt-177-nocount`) on the root volume, which
  had 2.5G free, and the host fell over.  The crash also emptied
  `.git/index` and `.git/config` in the kernel tree (both 0 bytes,
  written at 22:26:02).
- **New hard rule (Mike):** no git worktrees on tardis2 until he says
  otherwise.  It is in `AGENTS.md`, "No git worktrees on tardis2"
  (`d18c6dd32830c`).
- **22:52: build 546 came back with both E1 ports dead.**  Each port
  sent frames and received none, and both neighbours read FAILED.  The
  record is in `PORT-DEAD-AFTER-BOOT.md` (`46ccd211d5bb5`), with the
  counters in `port-dead/546-after-crash-1122/`.  Nothing was tried:
  the host waits for the power reset.

## What was repaired, and what is still missing

- **`.git/index`** was rebuilt from HEAD (`git read-tree HEAD`).  The
  working tree matched HEAD, apart from the untracked
  `hammerspace-nfsd-read-confinement-20261116/`, which was there
  before.
- **`.git/config`** was written again: `user.name`/`user.email` (Mike
  Snitzer, snitzer@kernel.org), the standard `[core]` settings, and the
  two remotes, `origin`
  (`ssh://git@gitlab.lab.hammer.space:2222/engineering/linux.git`) and
  `snitzer`
  (`git://git.kernel.org/pub/scm/linux/kernel/git/snitzer/linux.git`).
  Still missing: branch upstreams (`kernel-7.3/canary` has none) and
  any other settings the old file held.  `HEAD` and the
  `kernel-7.3/canary` reflogs have an entry (`0931c431ada9`) whose
  object is gone; `git fsck` says so, and nothing depends on it.
- **The old worktree `wt-177-no-8f01` is removed.**  Its commit
  `a158e50b44e5c` (Revert "SUNRPC: Raise the rtc pool's high water from
  the growth's exact count", on `040b68d34fa8b`) is kept as the branch
  `kernel-7.3/canary-177-nocount`.  It is not the counters revert
  below.
- **Root space:** 8.3G free, from 2.5G.  `wt-177-nocount` (658M) and
  every build's objects (`*.o`, `.*.cmd`, `*.mod.c`, `*.mod`, `*.a`,
  about 5.4G) under `/var/tmp` were deleted, with Mike's approval; the
  `.ko` files and every run's record stay.  Still on root and not
  touched: `/root/nvme0-backup-2026-10-17` (13G, thayne's), and about
  1.5G of `*.folded` profile stacks.

## The state of the rig at the reset

- Build 546 (`7.3.3-16.hs.546.canary.el10.aarch64+16k`), default
  entry `ofp-rocky-546-xfs175.conf`, no one-shot pending.
- `updates/` holds sunrpc **F1BC** (`F1BC30107C68CFF14BCCBAF`, round
  177's rebalance by count, `sunrpc-177-rbcount`) and nfsd **FDC9**
  (`FDC929E3275B75DD934AAAC`).  Leave them: they are side A of the
  A/B below.
- The client (10.20.12.106, build 545) was up the whole time, with no
  NFS mount.
- The last run is **t2-r1468**.  Nothing from the plan below ran.

## After the reset

1. **The boot's checks** before anything else:
   - kdump armed (`/sys/kernel/kexec_crash_loaded` reads 1);
   - both ports ping the client and the client pings both, 3 of 3
     each way (`PORT-DEAD-AFTER-BOOT.md`, "On every boot");
   - `xeu-rig/bringup.sh 32768 256`, which also runs `crashlog.sh`;
   - `xeu-rig/settled.sh apply` ending in "the settled setting";
   - `df -h /`.

   Add this boot's outcome to "The cases" and commit it before any
   run.  If a port is dead, record it and stop: it needs another
   power reset.
2. **Coalescing A/B** (Mike, 22 November: "do the counters-reverted
   A/B with profile runs, but after trying coalescing at 3 and 6 (A/B,
   twice each)").  Plain IOPS runs at the new defaults, through
   `FLAMEGRAPH/174-kernel-ee747d2/iops.sh <n>`, with the per-second
   diskstats, interrupts and rtc_stats samplers that
   `FLAMEGRAPH/177-aac8-iops/iops-rbdefault.sh` takes:
   - t2-r1469 at 3, r1470 at 6, r1471 at 3, r1472 at 6;
   - 3 is `settled-iops.sh`'s default (`EXP_NVME_COAL=0x0102`), and
     6 is `EXP_NVME_COAL=0x0105`, which `settled-iops.sh` respects.

   Write the script in round 177's directory and commit it before
   running it.
3. **The counters-reverted sunrpc**, built in the main checkout, with
   no worktree:
   - `git revert --no-commit 8be1170c5b9cd bf7f6b82e238d`.  Both touch
     only `net/sunrpc/svc_xprt.c`, so no export moves and
     `build-sunrpc.sh` is enough; check that its `Module.symvers`
     matches F1BC's.
   - Build into `/var/tmp/zc-run-logs/sunrpc-177-nocounters`.
   - Then `git checkout HEAD -- net/sunrpc/svc_xprt.c` and
     `git revert --quit`, so the tree is back at the tip with no
     revert state left.
   - Delete the build's objects once its `sunrpc.ko` is kept, and
     check `df -h /`.
4. **Counters A/B** with profile runs, through
   `FLAMEGRAPH/175-xfs-ilock/profile-place.sh` (`RTC_SNAP=1`,
   `SUNRPC_SV` the running side):
   - t2-r1473 F1BC, r1474 reverted, r1475 F1BC, r1476 reverted;
   - each swap through `swap-sunrpc.sh` under `xeu-rig/step.sh`;
   - F1BC goes back in `updates/` at the end.
5. **Read and report.**  The question is whether nfsd µs per READ
   stays at about 12.0 without the counters:
   - if it does, the counters are cleared and the next suspect is what
     AE79 changed against AAC8;
   - if it falls toward AAC8's 11.37 to 11.85, the counters cost it.

   Set the runs against this table and in the fio and iperf3 frame
   (`AGENTS.md`):

| sunrpc | runs | nfsd µs per READ | IOPS |
|---|---|---|---|
| AAC8 (no counters, before AE79) | r1376–1381, r1400–1402 | 11.37–11.85 | 3.64–3.77 M |
| B350 (AE79 + counters), placement uneven | r1452–1454 | 12.25–12.46 | 3.41–3.48 M |
| F1BC (B350 + count rebalance), placement even | r1468 | 12.00 | 3.63 M |

   AAC8 was fast 9 of 9 times through the profile path, B350 only 1 of
   3.

## Done (22 to 23 November)

The plan above ran on the boot after the reset; nothing of it is
left.  Both ports came up (`PORT-DEAD-AFTER-BOOT.md`).  Coalescing at
6 bought nothing over 3 (t2-r1469 to r1472), and the drain counters
cost nothing (t2-r1473 to r1476, sunrpc 0EA5 in
`/var/tmp/zc-run-logs/sunrpc-177-nocounters`): both are in round 177's
README, its last two sections.  `updates/` holds F1BC and FDC9 again,
the settled setting audits clean, and the last run is t2-r1476.  The
handoff's revert order conflicts; the newer commit goes first.
