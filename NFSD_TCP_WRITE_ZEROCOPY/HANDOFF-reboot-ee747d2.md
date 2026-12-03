# Handoff (21 November): tardis2's reboot into the kernel built at `ee747d2`

Mike pushed the cleaned-up tip, built the kernel on gitlab and is
installing it on tardis2 (server, aarch64 16 KiB).  The client
(106, x86_64) is not rebooted; it stays on build 545 with its
`updates/` as `AGENTS.md` says.

## What the kernel carries

The tip `ee747d2be4576` (`kernel-7.3/canary`).  Its code since build
545's source, all in the kernel (FLAMEGRAPH round 173's README,
"Cleaned up for the gitlab build"):

| commit | what |
|---|---|
| `2b90adb0e871a` | SUNRPC: Send an rtc drain's replies in one sendmsg (round 172, always on) |
| `df587446572da` | mm: Add flush_dcache_needed() |
| `c30f7b2619cc2` | arm64: mm: Make flush_dcache_page() free when I/D caches are coherent |
| `a7b247c54df4a` | SUNRPC: Skip the receive loops that only flush when flushing is free |

No A/B switch is left: `sunrpc.svc_rtc_send_batch_ab` and
`sunrpc.rpc_flush_dcache_skip_ab` do not exist on this kernel, and no
rig script sets them.

## The boots

- **21 November, 16:52, first boot into build 546
  (`7.3.3-16.hs.546.canary`):** the kernel checks of step 1 pass
  (`__flush_dcache_folio` present, no exported `flush_dcache_page` or
  `flush_dcache_folio`, no `batch_ab` or `skip_ab`, `updates/` empty).
  Port b was dead before `bringup.sh` (35 frames received, 64 dropped,
  neighbour INCOMPLETE; the client pings a and not b), port a answered.
  Nothing run; handed to Mike for a power reset
  (`PORT-DEAD-AFTER-BOOT.md`, `port-dead/546-boot1/`).
- **21 November, 17:02, second boot (after the power reset):** both
  ports answer, 3 of 3 from the server and from the client on each,
  both neighbours REACHABLE (`port-dead/546-boot2/`).  Kdump not yet
  armed (`kexec_crash_loaded` 0): `bringup.sh` is next.
  Then `bringup.sh 32768 256` and the settled setting; round 174's
  passes: WRITE `t2-r1328` 78.07 GB/s, READ `t2-r1329` 83.11, both
  PASS, and one IOPS run, `t2-r1330`, 3.69 M
  (`FLAMEGRAPH/174-kernel-ee747d2/`).  The next run number is
  `t2-r1331`.
- **Next boot (round 175):** the default entry since 21 November,
  19:55 (no longer a one-shot: a boot that loses a port is booted
  again into it) `ofp-rocky-546-xfs175.conf`, build 546 with an initramfs carrying
  round 175's `xfs.ko` and its A/B switch `xfs.read_skip_ili_ab`
  (root is on XFS, so the module is the boot's).  **Start at "The
  boot (as of 21 November, 20:40" in `FLAMEGRAPH/175-xfs-ilock/README.md`,
  then its `ab-ili.sh` (`t2-r1351` to r1361), judged against
  `t2-r1345` to r1350.**  The NFSD changes of round 175 are settled
  (Mike).  The sections below, from "The new session's job", are
  the boot of 21 November into build 546 and are history.
  `updates/` holds round 175's `sunrpc.ko` (`90dc57ab3a9b7`, srcversion
  `37B9A8B49BA729DC4DCCB16`, since rebuilt with gcc 14.4.1 as
  `AAC8D247BDF5AB573764F3A` with `0a4bf91a050b1`) and `nfsd.ko`
  (`f5aaf9ce1908c` to `c1a42d25c553a`, `9D4F20021EC42BD62FA30DF`), loaded
  by every boot of build 546.

## The new session's job

**Nothing is built or swapped in: the new kernel's own modules are the
code to measure.**  Its `updates/` must be empty.  Build 545's
`updates/` (round 173's stack, sunrpc `4E70F5DB493C8E09EB11127`) stays
where it is, for build 545 only.

1. **Which kernel booted.**  `uname -r` must be a build newer than
   545.  If it is 545 again, the new kernel did not boot: say so and
   stop.  Check the code is in it:
   - `grep -w __flush_dcache_folio /proc/kallsyms` finds it, and
     `grep -wE 'flush_dcache_(page|folio)' /proc/kallsyms` finds no
     exported function of those names;
   - `ls /sys/module/sunrpc/parameters/ | grep -E 'batch_ab|skip_ab'`
     prints nothing;
   - `ls /lib/modules/$(uname -r)/updates/` is empty or absent.
2. **Bring-up**, as "2. Bring-up" of `HANDOFF-reboot-5dff696.md`:
   ping both ports before anything (`PORT-DEAD-AFTER-BOOT.md`, and
   record the outcome there), `xeu-rig/bringup.sh` (kdump armed,
   `kexec_crash_loaded` 1, the kernel copied to `/var/lib/kdump/boot/`),
   the eight drives mounted, kmod-xsight Release 17 for the new kernel
   (`xeu-rig/build-kmod.sh` if the rpm set has no `extra/xsight/xeu.ko`;
   tell Mike before loading it), `./settled.sh apply` ending in "the
   settled setting".  Commit the boot's outcome before any run.
3. **Runs, each committed before it runs** (round 174's README, a new
   `FLAMEGRAPH/174-kernel-ee747d2/`):
   - an IOPS run at `settled-iops.sh` (`../FLAMEGRAPH/108-4k-randread/nfs4k.sh`,
     iodepth 96, nconnect 12), several of them, against round 173's
     `ab-loops.sh` Y on build 545 (3.60 to 3.76 M, mean 3.71;
     `t2-r1317` to `r1324`);
   - a profile (`profile-net.sh` as `t2-r1325`): nothing under
     `flush_dcache_*` or `svc_tcp_flush_pages` (0.0077 µs a READ at Y
     on build 545, 0.075 without), and none in NFS's or iomap's frames;
   - the WRITE pass (`write-check.sh`, 77.6 GB/s) and the READ pass
     (`read-check.sh`, 77.6 GB/s), framed against fio's 104.58 and
     iperf3's 98.31.  Build 545 at Y: 77.90 and 82.75.
4. **Open, after that:** the slow X runs (round 172: a slow run moves
   every connection down, so something they share, most likely the
   client); incremental gains for X (a larger send budget:
   budget_exhausted is about 3% of passes).

The next run number was `t2-r1328` (now `t2-r1331`).

## Rules that bite here

- Never `pgrep -f`/`pkill -f` a pattern your own command contains.
- Never compile on tardis2 while a run is going; never edit a rig
  script during a run.
- `svc_rtc_kunit` is not run on tardis2.
- Commit at the tip, `git commit -s`, one Signed-off-by and no other
  trailer, 72 columns; `sync` after every commit.
- Mike does every push; never push.
