# Round 175: XFS's inode locks on a direct READ

Mike, 21 November: "yes, start round 175 with the look at the locks".
Chosen in round 174 ("Choosing round 175"): on build 546 the server
spends 0.70 µs a READ of nfsd's 13.06 in XFS's inode locks, never
given a round of its own (named in rounds 133, 150 and 171).

## What a 4 KiB direct READ takes in XFS

`xfs_file_dio_read()` → `iomap_dio_read_simple()` →
`xfs_read_iomap_begin()`, all with `IOCB_NOWAIT` (nfsd's direct
read):

1. `xfs_ilock_iocb(XFS_IOLOCK_SHARED)` in `xfs_file_dio_read()`:
   `down_read_trylock(&VFS_I(ip)->i_rwsem)`, held across the whole
   read and released by `xfs_iunlock()` at the end.  It keeps out
   truncate, fallocate and exclusive direct writes.
2. `xfs_ilock_for_iomap(XFS_ILOCK_SHARED)` in
   `xfs_read_iomap_begin()`: `down_read_trylock(&ip->i_lock)` around
   `xfs_bmapi_read()` (the extent lookup) and the sequence cookie.
3. `spin_lock(&iip->ili_lock)` in `xfs_bmbt_to_iomap()`, only to read
   `ili_datasync_seq` and set `IOMAP_F_DIRTY`, which matters only for
   O_DSYNC writes: since `c91d38b57f2c4` ("xfs: rework datasync
   tracking and execution") every iomap, reads included, takes it.

Four atomic read-modify-writes on two rwsem lines, and a lock and
unlock on a third, for every READ, from every nfsd CPU reading the
same file.

## Where the samples are (`t2-r1332`, round 174's server profile)

By leaf and the return addresses above it, µs a READ (raw samples,
nfsd's CPUs; 30.2 M READs in the 8 s):

| site | lock | µs |
|---|---|---|
| `down_read_trylock` ← `xfs_ilock_nowait` ← `xfs_file_dio_read` | IOLOCK, take | 0.118 |
| `__up_read` ← `xfs_iunlock` ← `xfs_file_dio_read` | IOLOCK, release | 0.178 |
| `down_read_trylock` ← `xfs_ilock_nowait` ← `xfs_read_iomap_begin` | ILOCK, take | 0.117 |
| `__up_read` ← `xfs_iunlock` ← `xfs_read_iomap_begin` | ILOCK, release | 0.042 |
| `_raw_spin_lock`, `_raw_spin_unlock` ← `xfs_bmbt_to_iomap` | `ili_lock` | 0.102 |

So the IOLOCK is 0.30, the ILOCK 0.16, `ili_lock` 0.10.  (The
profile shows the spin lock under `xfs_read_iomap_begin`: the return
address is the one after its call to `xfs_bmbt_to_iomap`, whose frame
the arm64 walk drops for a frameless leaf.)

`perf annotate`: in `down_read_trylock` 59% of the samples are on the
instruction after the `cas` and 29% after the first load of
`sem->count`; in `__up_read` 62% after the `ldadd`.  That is the
atomics waiting for a line last written by another CPU, not the
instructions' own cost.

## Next: the misses

Round 150's `breakdown.sh` as `t2-r1334`: one IOPS run at
`settled-iops.sh` (iodepth 96) with cycles, `l2d_cache_refill_rd` and
`ll_cache_miss_rd` sampled together (tardis2 has no SPE, so no perf
c2c), to confirm from the misses that the three sites' lines move
between CPUs.  Then what each lock could give up:

- `ili_lock` on a read: `IOMAP_F_DIRTY` is read by a direct write's
  FUA choice (`fs/iomap/direct-io.c`), a DAX write fault
  (`fs/dax.c`, `IOMAP_WRITE`) and swapfile activation, which maps
  through `xfs_read_iomap_ops` (`fs/xfs/xfs_aops.c:677`) and refuses a
  dirty extent (`fs/iomap/swapfile.c:110`).  So a plain read, neither
  `IOMAP_WRITE` nor `IOMAP_REPORT`, needs neither the lock nor the
  flag; a lockless read of the sequence is the other way.  The
  smallest change and the likeliest upstream.
- the ILOCK: needed for the extent list unless the lookup can be done
  under the fork's sequence counter.
- the IOLOCK: what keeps out truncate and exclusive writes; the
  largest, and the hardest.

## The misses (`t2-r1334`, 21 November, 17:46)

`breakdown.sh 1334`: 3.66 M IOPS (1.79 / 1.88 M), p99 3.72 / 3.03 ms,
the server 78% busy (busiest 100%), no new kernel warning; three perf
records at once, so the rate is below the unprofiled runs' 3.69 to
3.77.  Each event's samples by site, as a share of that event's
samples on the whole host (idle included):

| site | cycles | L2 refills (reads) | LL misses (reads) |
|---|---|---|---|
| IOLOCK take | 0.65% | 0.63% | 0.53% |
| IOLOCK release | 1.01% | 0.65% | 0.75% |
| ILOCK take | 0.65% | 0.56% | 0.64% |
| ILOCK release | 0.24% | 0.57% | 0.26% |
| `ili_lock` | 0.58% | 0.44% | 0.52% |
| **the locks** | **3.13%** | **2.85%** | **2.70%** |
| `xfs_iext_lookup_extent` | 1.18% | 1.73% | 0.86% |
| `nfsd_fh_borrow`, for contrast | 1.20% | **3.92%** | **3.26%** |

**The locks' misses do not outrun their cycles,** as
`nfsd_fh_borrow`'s do (three times its cycles' share in L2 refills).
Their samples stall after the `cas` and the `ldadd` (above), so their
cost is the atomics themselves on lines every nfsd CPU writes: an LSE
atomic on a contended line is carried out at the line's home in the
mesh, and its round trip is not a counted read refill.  So nothing
short of fewer atomics a READ removes it; moving or padding the lines
would not.

## What there is to do, by size and by how likely upstream

| change | µs a READ | where |
|---|---|---|
| no `ili_lock` on a plain read (neither `IOMAP_WRITE` nor `IOMAP_REPORT`) in `xfs_bmbt_to_iomap()` | 0.10 | `fs/xfs/xfs_iomap.c`, in `xfs.ko` |
| the ILOCK: the extent lookup without it, under the fork's sequence counter, retried on a change | 0.16 | XFS's extent tree; large |
| the IOLOCK: a direct read that does not take `i_rwsem` | 0.30 | XFS's exclusion of truncate and exclusive writes; largest, least likely |

The first is self-contained and goes in `updates/` as an `xfs.ko`
(the module only), so it can be A/B'd on this boot.  It waits on
Mike's word.

## The change and its A/B (Mike, 21 November: "write the ili_lock change and A/B it")

- `bc8ddcfc26ffc` "xfs: do not take the inode log item's lock to map
  a read" (code): `xfs_bmbt_to_iomap()` takes `ili_lock` and sets
  `IOMAP_F_DIRTY` only for `IOMAP_WRITE` or `IOMAP_REPORT`.  The
  callers that pass neither are the read paths, writeback and pNFS's
  layout, none of which reads the flag.
- `8e8d6257f331b` "DROP: xfs: A/B switch for FLAMEGRAPH round 175"
  (Mike: "add an explicit _ab modparam that can be changed at
  runtime"): `xfs.read_skip_ili_ab`, default Y, 0644.  N takes the
  lock as before.

**Why it needs a boot (Mike):** root is on XFS, so `xfs.ko` is loaded
from the initramfs and never unloaded; a module in `updates/` alone
would not be the one that runs.  With the switch the A/B is on one
boot, flipped between runs.

**What is installed (21 November, 18:15), nothing else changed:**

- `xfs.ko` built from the tree against build 546's `build/` (as
  `build-sunrpc.sh` builds), srcversion `9A7D8BF14466BCC1EC7D5E9`
  against the rpm's `09A967D5C61D501EFEFCC73`; its imports and their
  versions are the rpm module's, plus `param_ops_bool`, whose version
  is the kernel's; debug info stripped, `.BTF` kept.  In
  `/var/tmp/zc-run-logs/xfs-175/ko/`.
- `/boot/ofp-rocky/7.3.3-16.hs.546.canary.el10.aarch64+16k/initrd-xfs175`:
  dracut's initramfs for build 546 with that `xfs.ko` in its
  `updates/fs/xfs/` (`modules.dep` resolves `xfs` there).  It was made
  with the module in the host's `updates/` for the dracut run only;
  `updates/` is empty again and `/lib/modules` resolves `xfs` to the
  rpm's.
- `/boot/loader/entries/ofp-rocky-546-xfs175.conf`: build 546's kernel
  and command line with that initramfs, **set as the one-shot at
  18:40** (`bootctl status`: `OneShot Entry:
  ofp-rocky-546-xfs175.conf`).  The default entry and its initramfs are untouched, so a
  boot that falls back, or a power cycle after the one-shot is spent,
  runs the rpm's XFS.

**The boot (as of 21 November, 20:40; the one-shot text above is
history):** `ofp-rocky-546-xfs175.conf` is the default entry, so any
boot or power reset comes up on it; reboot until both ports answer.
Then as every boot: ping both ports before anything
(`PORT-DEAD-AFTER-BOOT.md`), `bringup.sh 32768 256` (kdump), `settled.sh
apply` ending in "the settled setting" (it now sets the unbound
workqueues on 8-55 too), and check: `/sys/module/xfs/srcversion` reads
`9A7D8BF14466BCC1EC7D5E9` and `/sys/module/xfs/parameters/read_skip_ili_ab`
exists (else the boot ran the rpm's XFS: say so and stop); sunrpc
`AAC8D247BDF5AB573764F3A` and nfsd `9D4F20021EC42BD62FA30DF` from
`updates/`.  Commit the boot's outcome, then `ab-ili.sh`.

**The NFSD changes are settled (Mike, 21 November, 20:40: "the NFSD
changes are settled"):** `f5aaf9ce1908c`, `7ab1e327db30c` and their
test `c1a42d25c553a` are kept, with `settled.sh`'s workqueue mask; the
nfsd built from them stays in `updates/` and is on both arms of the
A/B.

**`ab-ili.sh`:** Y N Y N Y N Y N, `t2-r1351` to r1358, one IOPS run
each (`settled-iops.sh`, `nfs4k.sh`, iodepth 96); `profile-net.sh` at Y
(`t2-r1359`), with what is left under `ili_lock`; the WRITE and READ
passes at Y (`t2-r1360`, r1361).  **Its N arm is judged against the
runs on the same nfsd and sunrpc on the rpm's XFS, `t2-r1345` to
r1350: 3.56 to 3.73 M (mean 3.64), 13.21 to 13.84 us of the server's
CPU a READ**, and its Y arm against its N arm; round 174 (3.69 to
3.77 M, 13.01 to 13.07 us) is on another nfsd.  Read each run's
slowest connections beside its rate: the spread between runs (about
4%) is as large as the change may be.

## Aside: the call to `svc_tcp_flush_pages()` (Mike, 21 November)

Mike: "there is no reason to do the DIV_ROUND_UP if
!flush_dcache_needed() ... OR ... move that test out to the single
svc_tcp_recvfrom() caller".  `perf annotate` of `t2-r1332`: the
compiler already does the division after the test (the branch at
`+0x1c`); every sample of the function's 0.019 µs a READ is in its
prologue (the ftrace site, `paciasp`, the frame), the cost of calling
a function that returns at once.  A static key would cost what the
test does: `flush_dcache_needed()` is `cache_is_idc_dic()`,
`alternative_has_cap_unlikely()` patched once at boot or module load,
with no load from memory.

`90dc57ab3a9b7` "SUNRPC: Test flush_dcache_needed() before calling
svc_tcp_flush_pages()" (code) moves the test to the caller.  Built
with `build-sunrpc.sh` into `/var/tmp/zc-run-logs/sunrpc-175-flushcall/`
(465 exports, none with another version): in `svc_tcp_recvfrom()` the
patched site (a `nop`, a branch on these CPUs) now jumps over the
`bl svc_tcp_flush_pages`.

**In `updates/` for the xfs boot (Mike, 21 November: "yes, put it in
updates/ and rebuild the one-shot initramfs (if it includes
sunrpc)"):** `/lib/modules/<kver>/updates/sunrpc.ko`, srcversion
`37B9A8B49BA729DC4DCCB16`, `depmod -a`, not loaded on the running
boot.  Neither initramfs carries `sunrpc.ko` (only
`etc/modprobe.d/sunrpc.conf`), so `initrd-xfs175` was not rebuilt:
sunrpc loads from the root's `/lib/modules` after the switch, and so
does every boot of build 546 from here, the default entry's too.
`ab-ili.sh` refuses to run without it.  So both arms of the A/B carry
it, and against round 174 the boot differs in this commit and the xfs
change at Y; the profile at Y (`t2-r1356`) is to show nothing under
`svc_tcp_flush_pages`.

**First, on this boot (Mike, 21 November: "I would like to test this
sunrpc change now, with an IOPS run"):** `swap-sunrpc.sh` with the
`sunrpc.ko` above, through `step.sh` (every NFS connection dropped,
nfsd restarted on the rpm's XFS), `settled.sh apply`, then one IOPS
run, round 174's `iops.sh 1335`, against its 3.69 to 3.77 M at 13.01
to 13.07 µs of the server's CPU a READ.  `ab-ili.sh` moves to
`t2-r1338` to r1348.

**`t2-r1335` (18:23), the first run after the swap:** 3.57 M IOPS
(1.74 / 1.83 M), p99 3.39 / 3.42 ms, the server 13.80 µs and the
client 10.62 µs of CPU a READ, 2.63 replies a pass, budget_exhausted
953833, send_nospace 0, no new kernel warning; the settled setting
before and after.  Below build 546's own sunrpc in round 174 (3.69 to
3.77 M, 13.01 to 13.07 µs).  The change takes a call away and cannot
add 0.7 µs a READ, so one run does not say it costs anything: it looks
like round 172's slow runs (few replies a pass, as `t2-r1330`'s 2.49),
and it is the first run after a swap, as round 173's `t2-r1317` (3.60
M, the slowest of its Y runs) was.

Then (Mike: "yes, do two more IOPS runs") `iops.sh 1336` and `iops.sh
1337` on the same sunrpc, one after the other.

**The three runs on the swapped-in sunrpc (18:23 to 18:34):**

| run | IOPS | a / b M | p99 ms a / b | server µs a READ | client µs | replies a pass |
|---|---|---|---|---|---|---|
| `t2-r1335` | 3.57 M | 1.74 / 1.83 | 3.39 / 3.42 | 13.80 | 10.62 | 2.63 |
| `t2-r1336` | 3.66 M | 1.84 / 1.82 | 3.39 / 3.46 | 13.64 | 10.49 | 3.04 |
| `t2-r1337` | 3.68 M | 1.83 / 1.85 | 3.00 / 2.90 | 13.74 | 10.57 | 3.26 |
| round 174, build 546's own sunrpc | 3.69 to 3.77 M | | | 13.01 to 13.07 | 10.41 to 10.44 | 2.49 to 3.24 |

No new kernel warning; the settled setting after each.  All three are
about 0.6 to 0.8 µs of the server's CPU a READ above round 174, and
the rate 1 to 4% below it, with the client the same: not the first
run's settling, and not the change, which only takes away a call that
returned at once (0.019 µs).

**What else differs:** the module was built here, with gcc 14.3.1
(`Red Hat 14.3.1-4`), where the kernel and its rpm modules were built
with gcc 14.4.1 (`/proc/version`; `build-sunrpc.sh`'s "the compiler
differs" warning); the text is 377 bytes smaller (600445 against
600822).  And a reload itself: nfsd's threads, the pools and the rtc
state are made again.  Round 173's Y, on a stack built here and
swapped in on build 545, ran 13.35 to 13.87 µs; build 546's own
modules ran 13.01 to 13.07.  Which of the two it is is not known: the
rpm's `sunrpc.ko` swapped back in the same way would tell (`SUNRPC_KO`
the rpm's module), and so does whether the xfs boot's A/B is to be
read against round 174 at all.

## gcc 14.4.1, and the modules rebuilt with it (21 November, 18:50)

Mike: "try to install gcc 14.4.1 with dnf", then "both modules meaning
xfs as well?  and rebuilding the initramfs for the oneshot boot?".

- `dnf upgrade gcc`: gcc, cpp, gcc-c++, libgcc, libgomp, libstdc++
  (and -devel), libgccjit and gcc-plugin-annobin 14.3.1-4.4.el10 to
  **14.4.1-5.el10_3**, `gcc (GCC) 14.4.1 20260724 (Red Hat 14.4.1-5)`.
  The kernel was built with `14.4.1 20260724 (Red Hat 14.4.1-4)`, so
  `build-sunrpc.sh` still warns that the compiler differs (the
  package release).
- **A module built here now carries the rpm's code:** `ee747d2`'s own
  `net/sunrpc` built with it (in
  `/var/tmp/zc-run-logs/sunrpc-ee747d2-gcc1441/`) has a `.text`
  byte for byte the rpm `sunrpc.ko`'s; only `.rodata` (400 bytes: the
  source paths in WARN strings, `clnt.c` here for `net/sunrpc/clnt.c`)
  and `.modinfo` differ.  So the 0.6 to 0.8 µs of `t2-r1335` to
  r1337 above were run on a module whose code was not the rpm's.
- **`updates/sunrpc.ko`** is now the tip's (`90dc57ab3a9b7` and
  `0a4bf91a050b1`, "SUNRPC: Test flush_dcache_needed() before calling
  xs_flush_bvec()") built with gcc 14.4.1, srcversion
  `AAC8D247BDF5AB573764F3A`, in
  `/var/tmp/zc-run-logs/sunrpc-175-gcc1441/`.  Not loaded: the
  running boot keeps the gcc 14.3.1 build (`37B9A8B49BA729DC4DCCB16`)
  until the reboot.  `ab-ili.sh` checks for `AAC8…`.
- **`xfs.ko`** rebuilt with gcc 14.4.1
  (`/var/tmp/zc-run-logs/xfs-175-gcc1441/`): the same srcversion
  `9A7D8BF14466BCC1EC7D5E9` (a hash of the source), the same imports;
  by function, only `xfs_bmbt_to_iomap` differs from the rpm's
  `xfs.ko` (0x1bc to 0x1e0 bytes).
- **`initrd-xfs175`** remade with it, as before (the module in
  `updates/fs/xfs/` for the dracut run only) and copied over the one
  in `/boot/ofp-rocky/<kver>/`; its `xfs.ko.xz` is the gcc 14.4.1
  build, it carries no `sunrpc.ko`.  `updates/` holds `sunrpc.ko`
  alone.  The one-shot stays armed (`OneShot Entry:
  ofp-rocky-546-xfs175.conf`).

**Then (Mike: "re-run the IOPS with the sunrpc built with latest
gcc"):** `swap-sunrpc.sh` with the gcc 14.4.1 `sunrpc.ko`
(`AAC8D247BDF5AB573764F3A`), through `step.sh`, `settled.sh apply`,
then three IOPS runs, `iops.sh 1338` to 1340, as `t2-r1335` to r1337
on the 14.3.1 build.  `ab-ili.sh` moves to `t2-r1341` to r1351.

**The three runs on the gcc 14.4.1 sunrpc (18:41 to 18:53):**

| run | IOPS | a / b M | server µs a READ | client µs | replies a pass | busiest ring CPU |
|---|---|---|---|---|---|---|
| `t2-r1338` | 3.73 M | 1.85 / 1.88 | 13.38 | 10.42 | 3.11 | 56, 100% |
| `t2-r1339` | 3.42 M | 1.62 / 1.80 | 14.60 | 10.67 | 2.26 | 0, 100% |
| `t2-r1340` | 3.68 M | 1.87 / 1.80 | 13.57 | 10.43 | 3.19 | |

No new kernel warning; the settled setting after each.

## Why the runs spread: XFS's inode GC on a ring CPU

Mike: "round 174 was after a fresh boot.  Could it be that the balance
is unfavorable on subsequent runs since the initial 174 runs?"  The
nfsd CPUs (8-55) are 96 to 99% busy in every run; what differs is the
ring CPUs (0-7, 56-63).  Busy on each, from the 10 s mpstat window:

| run | ring CPUs, % busy | |
|---|---|---|
| `t2-r1330` (fresh boot) | 20 11 13 7 13 12 15 9 12 9 11 6 9 6 11 11 | none above 20 |
| `t2-r1331` (fresh boot) | 22 8 13 10 9 7 11 7 11 8 9 **74** 12 6 11 14 | |
| `t2-r1332` (fresh boot) | 29 9 10 10 **100** 9 16 16 9 4 12 10 15 9 13 14 | |
| `t2-r1333` (fresh boot) | 25 8 12 9 15 9 14 13 11 11 11 10 10 8 **100** 11 | |
| `t2-r1334` (fresh boot) | 29 12 13 **97** 15 8 16 14 17 11 13 6 10 12 15 14 | |
| `t2-r1335` | 27 10 **100** 9 16 12 16 13 12 8 12 8 12 9 21 14 | |
| `t2-r1336` | 22 8 21 11 18 9 15 16 13 10 14 **72** 8 9 20 13 | |
| `t2-r1337` | 27 13 **100** 10 16 20 14 12 12 9 14 8 12 7 15 12 | |
| `t2-r1338` | 24 11 13 10 10 11 13 10 **100** 7 13 7 12 11 16 11 | |
| `t2-r1339` | **100** 9 13 9 12 9 21 11 11 5 12 7 11 10 15 12 | |

So not the reload: one ring CPU, a different one each run, is at 72
to 100% in every run but the first after the boot, fresh boot or not.
It is in sys (60 to 75%), not softirq: in `t2-r1332`'s profile, CPU 4's
samples are eight `kworker/4:N+xfs` in `xfs_inodegc_worker` →
`xfs_inactive` → `xfs_inactive_truncate` → `xfs_bunmapi_range` (rmap
and defer-finish): XFS freeing the extents of deleted files, on that
CPU's per-CPU inodegc queue, beside the ring it serves (its softirq
another 25 to 30%).

**What is deleted:** `twoport.sh`'s placement step (`PLACE`, line 445)
writes `bal-*` files with 16 writers a port, places the flows, then
`rm -f /mnt/rxr-*/bal-*` on the client, just before the warm-up.  The
inodes are released on the server later, off the nfsd CPUs, and their
inactivation runs into the load.  `t2-r1330` was the first run after
the passes, with nothing deleted before it (an assumption, not yet
checked).

**What it does to a run:** a ring CPU with a long XFS truncate has
little left for its ring, so that ring's connections fall behind:
`t2-r1339`, with CPU 0 at 100%, has port a at 1.62 M against b's
1.80, 2.26 replies a pass, and 14.60 µs a READ.  Round 172's slow
runs, where every connection moved down, may be this.  It is in both
arms of any A/B, at random, so it widens the spread of every
comparison, `ab-ili.sh`'s included.

**Not changed yet:** a fix belongs in `twoport.sh` (the rig), so it
waits on Mike: wait for the inactivation before the warm-up, or keep
the `bal-*` files and write them in place each run, as `KEEP_FILES`
does for `f-*`.  `sync -f` would not do: on this kernel
`xfs_fs_sync_fs()` only forces the log, and `statfs` pushes inodegc
without waiting (`xfs_super.c`, "We do not want to block here waiting
hours").  What waits is `XFS_IOC_FREE_EOFBLOCKS`:
`xfs_blockgc_free_space()` ends in `xfs_inodegc_flush()`; from the
shell, `xfs_spaceman -c 'prealloc -s' /hs/nvmeN`, after nfsd's file
cache has let the deleted files go (it closes them in its own time).

**The `bal-*` files kept (Mike, 21 November: "yes, keep the bal files
and rerun the IOPS"):** `twoport.sh` no longer deletes them, neither
after the placement load (line 445) nor at a run's end (with or
without `KEEP_FILES`); fio writes them in place each run, so nothing
is left for inodegc.  Then three IOPS runs on the same gcc 14.4.1
sunrpc, `iops.sh 1341` to 1343 (the first makes the files afresh; it
deletes nothing either), each read for its busiest ring CPU beside
its rate.  `ab-ili.sh` moves to `t2-r1344` to r1354.

**The three runs with the `bal-*` files kept (18:57 to 19:07), gcc
14.4.1 sunrpc:**

| run | IOPS | a / b M | p99 ms a / b | server µs a READ | client µs | replies a pass | busiest ring CPU |
|---|---|---|---|---|---|---|---|
| `t2-r1341` | 3.74 M | 1.90 / 1.84 | 2.97 / 3.13 | 13.01 | 10.52 | 3.14 | 21%, softirq |
| `t2-r1342` | 3.54 M | 1.69 / 1.85 | 3.69 / 3.26 | 13.74 | 10.58 | 2.23 | 19%, softirq |
| `t2-r1343` | 3.39 M | 1.71 / 1.69 | 4.29 / 4.55 | 14.16 | 10.76 | 2.20 | 17%, softirq |

No new kernel warning; the settled setting after each.  **No ring CPU
is held by XFS any more** (none above 21%, all of it softirq), so the
inodegc is gone from the runs.  `t2-r1341` is round 174's fresh-boot
run again (3.74 M at 13.01 µs) on the gcc 14.4.1 build.  But
`t2-r1342` and r1343 are slow without it, few replies a pass and the
server's CPU a READ up, r1343 on both ports and with the p99 at 4.3 to
4.6 ms: round 172's slow runs have another cause besides the inodegc,
still to be found.

## The trace: who hands a deleted file to inodegc on a ring CPU

Mike: "in general, this bleeding of XFS work onto ring CPUs needs to
be addressed ... we need to exert control such that XFS avoids ring
cpus somehow", then "yes, do the trace after the runs finish".

nfsd closes its cached files with `__fput_sync()` in an nfsd thread
(`nfsd_filp_close()`, `fs/nfsd/vfs.c`), on CPUs 8 to 55; the unbound
workqueue mask is all 64 CPUs and nothing is isolated.  So some other
holder drops the deleted inode's last reference on a ring CPU.
`trace-inodegc.sh` (`t2-r1344`): one IOPS run with the old deletion of
the `bal-*` files after the placement load (`twoport.sh`'s `BAL_RM=1`,
for this run only), and through it bpftrace: each
`xfs_inodegc_queue()` by CPU, task and kernel stack, and each
`xfs_inodegc_worker` and `xfs_inactive()` by CPU.  `ab-ili.sh` moves to
`t2-r1345` to r1355.

## What the records say of the slow runs `t2-r1342` and r1343

Mike: "do you have traces that you can review for t2-r1342 and r1343
to see why they were slower?"  No profile was taken; what each run
keeps (`run/`: the wire and drives a second, fio's JSON, both hosts'
mpstat, `ss` at the end, the rtc counters), against `t2-r1341`, the
fast run before them:

- **Slow from the second second to the last, at an even rate** (port a
  0.34 GB/s of calls a second in both, against 0.38 in r1341): fixed
  at the start of the run, not an event in it.
- **The rings are even in every run** (12 connections on each of a
  port's four, fast runs and slow alike, `place-*.txt`).
- **The server is the limit:** nfsd's CPUs 97.6 to 98.1% busy in all
  three; the client less busy in the slow ones (81.5, 78.4, 75.7%).
  The server's CPU a READ goes up (13.01, 13.74, 14.16 µs) with more
  send passes for the same replies: 319, 449 and 455 a thousand
  replies (2.23 replies a pass against 3.14).  Every other rtc counter
  is within a few a thousand.
- **A tail of slow connections** (`ss-server.txt`, bytes sent each):

| run | port | min MB | p10 | p50 | p90 | max | max / min |
|---|---|---|---|---|---|---|---|
| `t2-r1341` | a | 997 | 1405 | 1651 | 1795 | 2503 | 2.51 |
| `t2-r1341` | b | 1236 | 1323 | 1580 | 1740 | 1844 | 1.49 |
| `t2-r1342` | a | 636 | 860 | 1481 | 1644 | 2624 | 4.13 |
| `t2-r1342` | b | 635 | 1304 | 1487 | 1778 | 2898 | 4.56 |
| `t2-r1343` | a | 495 | 907 | 1430 | 1600 | 2816 | 5.69 |
| `t2-r1343` | b | 491 | 881 | 1454 | 1711 | 2874 | 5.85 |

  fio's requests go round the connections, so the slow ones hold its
  queue depth and the job's rate falls with them.

**Not recorded: which CPU each connection runs on**, on the server
(the rtc placement; `svc_rtc_balance` places by count, so the counts
should be even) or on the client (where its receive and rpciod work
run).  That is the next measurement: a run with both recorded a
connection, to set the slow ones against their CPUs.

## The trace (`t2-r1344`, 19:08): our fh borrow sweep, on a ring CPU

`trace-inodegc.sh 1344`: 3.53 M IOPS (1.63 / 1.89 M), 13.96 µs a READ,
2.01 replies a pass, no new kernel warning; CPU 1 at 66% (sys 50,
softirq 16) in the mpstat window, the deletion back for this run.
`$L/t2-r1344/inodegc.txt`.  The `bal-*` files' 96 inodes were handed
to inodegc by two paths, 48 each:

| who | CPU | stack (from `xfs_fs_destroy_inode`) |
|---|---|---|
| nfsd | nfsd's, spread over 8-55 | `iput` ← `nfsd_unlink` ← `nfsd3_proc_remove`: the REMOVE dropped the last reference |
| `kworker/u264:4` | **1, a ring CPU, all 48** | `iput` ← `dentry_unlink_inode` ← `dentry_kill` ← `dput` ← `nfsd_fh_ent_put` ← `nfsd_fh_slots_sweep` ← `nfsd_fh_slots_age` |

The second half were still held by **nfsd's file handle borrow slots**
(`0565c69f38733` "NFSD: Lend each thread's recently decoded NFSv3 file
handles", `fs/nfsd/export.c`): a slot keeps its entry's dentry until
the entry has been idle `fh_borrow_ttl` seconds (2).  The sweep that
drops them, `nfsd_fh_age_work`, is queued on `system_dfl_wq`, an
unbound workqueue, whose workers may run on any CPU in
`/sys/devices/virtual/workqueue/cpumask` (all 64 here).  So one sweep
dropped the last reference of 48 deleted files on one ring CPU, and
XFS, queueing inodegc on the releasing CPU, put all 48 inactivations
there: CPU 1's 52 `xfs_inactive()` calls.  The other `xfs_inactive()`
calls are one or two a CPU.  (The trace also caught this session's
own deletes on the root filesystem, the `Bun Pool`, `git` and
`bpftrace` tasks on ring CPUs; they are not the exports' and are left
out.)

**What would keep it off the rings:**

1. **The setting:** `/sys/devices/virtual/workqueue/cpumask` set to
   nfsd's CPUs (8-55) in `settled.sh`.  Every unbound worker, this
   sweep, the file cache's laundrette and the export stats reaper
   (also `system_dfl_wq`) and any other subsystem's, runs off the
   rings.  Per-CPU work still runs where it is queued.  The sweep's 48
   would then land on one nfsd CPU, beside that CPU's connections.
2. **The code:** a REMOVE (and RENAME over a file) drops the borrow
   slot's entry for the dentry it unlinks, in the nfsd thread, so the
   last reference goes in the REMOVE itself, on the CPU of the
   connection that asked, spread as the first 48 were.  Then a
   deleted file is not held up to 4 s by a slot either.
3. Both: (2) for the deletes, (1) for whatever else unbound work
   releases.

## Keeping XFS's freeing off the rings: what was done (21 November)

Mike: "yes, do both (1) and (2)", then option (c) for (2), its helpers
shared with the file cache as a follow-up ("if 1 is dropped we also
drop 2"), and the test in a commit of its own.

- `276a834b5b657` (docs): `settled.sh` holds
  `/sys/devices/virtual/workqueue/cpumask` at nfsd's CPUs on tardis2
  (`00ffffff,ffffff00`), sets it in `apply` and audits it
  (`EXP_WQ_CPUS` for another list or `all`).  Applied on this boot:
  "the settled setting".
- `f5aaf9ce1908c` (code) "NFSD: Hand the sweep's unlinked file handles
  to the nfsd threads": the sweep puts an unlinked file's kept dentry,
  with a reference on its export's mount, on a list and wakes a
  thread; each nfsd thread, beside `nfsd_file_net_dispose()`, takes
  eight and wakes another when more are left.  The list is global,
  as the slots and their drain are, and `nfsd_exp_slots_drain()` empties
  it, so a handed dentry never outlives an export flush or nfsd.  On
  no memory the sweep drops the dentry itself.  debugfs's
  `export_borrow` counts them as `fh_handed`.  Only
  `nfsd_fh_dispose()` is not static (nfsd's thread loop calls it).
- `7ab1e327db30c` (code) "NFSD: Share the dispose list helpers of the
  file cache and fh borrow": `nfsd_dispose_queue()` and
  `nfsd_dispose_take()` in `nfsd.h`, used by both; the file cache's
  batch of eight is now released in queue order (it was reversed).
  Dropped with `f5aaf9ce1908c`.
- No KUnit interface commit: the test needs only
  `nfsd_fh_slots_sweep()` (already `VISIBLE_IF_KUNIT`) and
  `nfsd_fh_dispose()`.
- `c1a42d25c553a` (KUnit tests): `ebt_fh_sweep_unlinked_handed`, and
  the fixture's teardown drains the slots before the inode and mounts
  go, which test 41 now needs too.
- `70f4f5e4765ad` (docs): AGENTS.md's hard rule "One change to a
  commit, within a group too".

**Built:** `build-nfsd.sh` at the tip
(`/var/tmp/zc-run-logs/nfsd-175-fhdispose3/`, gcc 14.4.1): no warning,
630 imports all versioned, the suite linked in.  **In `updates/` since
21 November, 19:40 (Mike: "install the new nfsd.ko in updates/ and
rebuild the initramfs (only if nfsd is in the initramfs, but it
shouldn't be)"):** `updates/nfsd.ko`, srcversion
`9D4F20021EC42BD62FA30DF`, beside `sunrpc.ko`; not loaded on this
boot (nfsd is the rpm's, `23C5A706EC192748630B902`).  Neither
initramfs carries `nfsd.ko`, so neither was rebuilt.  The rpm's nfsd
carries the same suites and depends on `kunit` as this one does; the
kernel boots with KUnit disabled (`kunit: disabled` at each load), so
loading it runs no suite.  `ab-ili.sh` checks for it.  The borrow suite is to be run on the host as on 18
November (round 111's README), each step through `step.sh`.

## The xfs entry made the default; the borrow suite run (21 November, 19:55)

Mike: "run the borrow KUnit suite through step.sh -- but there is risk
that the kernel could crash ... please don't make it a one shot.  Just
make it the default.. because sometimes it requires multiple boots to
get both ports up".

- **The boot entry:** `bootctl set-default ofp-rocky-546-xfs175.conf`,
  the one-shot cleared (`bootctl set-oneshot ''`), its title now "546
  with round 175's xfs.ko".  `bootctl status`: `Default Entry:
  ofp-rocky-546-xfs175.conf`, no `OneShot Entry`.  Its initramfs is
  `initrd-xfs175`, the gcc 14.4.1 `xfs.ko` (checked byte for byte
  against `/var/tmp/zc-run-logs/xfs-175-gcc1441/initrd-xfs175`).  Every
  boot from now, and every power reset, boots it, with `updates/`'s
  `sunrpc.ko` (`AAC8…`) and `nfsd.ko` (`9D4F…`).  To go back to the
  rpm's XFS: `bootctl set-default
  ofp-rocky-7.3.3-16.hs.546.canary.el10.aarch64+16k.conf`, or that
  entry from the console.
- **The suite:** `kunit-export.sh` (this directory; round 111's,
  adapted): builds a test nfsd from the tree with the rtc and bvec
  suites left out (`CONFIG_NFSD_RTC_KUNIT_TEST=` on make's command
  line; the rtc suite's hooks in `nfscache.c` stay, unused), refuses
  one that links `nfsd_rtc_suite` or lacks the new case, then through
  `step.sh`: nfs units stopped, nfsd unloaded, `kunit` reloaded
  `enable=1 filter_glob=sunrpc-nfsd-export-borrow`, the test nfsd
  loaded (the suite runs) and unloaded, `kunit` unloaded, and the stack
  put back from `updates/` with `swap-sunrpc.sh STACK=` and `settled.sh
  apply`.  So after it this boot runs `updates/`'s nfsd (`9D4F…`), the
  fh hand-off included.  Logs in `/var/tmp/zc-run-logs/kunit-export-175/`.
  No client connected, kdump armed.

**The suite passes (20:00):** `kunit-export.sh`, test nfsd
`250ED6E6C51C3F3B5B19436` (its one build warning the "compiler
differs" of the package release): **`sunrpc-nfsd-export-borrow` 43 of
43, no skip, no `WARNING:`, `BUG:` or `Oops` in its run**; `ok 41
ebt_fh_sweep_unlinked` (which now hands its dentry off, drained by the
fixture's teardown) and `ok 42 ebt_fh_sweep_unlinked_handed`, the new
case.  The host stayed up; the stack back from `updates/` (sunrpc
`AAC8D247BDF5AB573764F3A`, nfsd `9D4F20021EC42BD62FA30DF`) and
`settled.sh audit rest: the settled setting`; both ports answer, kdump
armed.  Logs and results in `/var/tmp/zc-run-logs/kunit-export-175/`.

**Three IOPS runs on this boot (Mike: "before I reboot to test the XFS
changes, please run 3 IOPS tests to test the nfsd change.. I want to
improve IOPS consistency"):** `iops.sh 1345` to 1347, on `updates/`'s
nfsd (`9D4F…`, the fh hand-off) and sunrpc (`AAC8…`), the unbound
workqueues on nfsd's CPUs, the `bal-*` files kept; each with its
ring CPUs and its connections' spread (`ss-server.txt`) beside its
rate.  The runs delete nothing, so the hand-off itself is not reached:
they show the spread with everything else in place.  `ab-ili.sh`
moves to `t2-r1348` to r1358 (then to `t2-r1351` to r1361, below).

**The three runs (20:02 to 20:12):** no new kernel warning, the
settled setting after each; busiest ring CPU 24 to 25%, all softirq.

| run | M IOPS | a / b | p99 ms a / b | server us a READ | replies a pass | slowest conn a / b MB | max/min a / b |
|---|---|---|---|---|---|---|---|
| t2-r1345 | 3.73 | 1.85 / 1.87 | 2.97 / 2.80 | 13.21 | 3.24 | 1300 / 1306 | 1.59 / 1.38 |
| t2-r1346 | 3.62 | 1.80 / 1.82 | 3.10 / 3.10 | 13.44 | 3.04 | 880 / 885 | 2.76 / 3.17 |
| t2-r1347 | 3.57 | 1.83 / 1.74 | 3.13 / 3.13 | 13.45 | 2.58 | 821 / 822 | 2.98 / 3.30 |

Mean 3.64 M, spread 3.57 to 3.73 (4.4%), against t2-r1341 to r1343's
3.39 to 3.74 (10%) before the workqueue mask: no run as slow as
t2-r1343 (slowest connection 495 MB, p99 4.3 to 4.6 ms).  The rate
still follows the slowest connections: r1345, with every connection
within 1.6x, is the fast one, and r1346 and r1347 have a tail at a
little over half the median.  Three runs a side do not settle that the
spread narrowed.  Not reached: the hand-off (no file is deleted).

**Three IOPS runs that delete files (Mike: "do runs that do trigger
delete of files, so that hand-off code is exercised.. hopefully the
spread is consistent with that workload too"):** `iops-delete.sh 1348`,
`t2-r1348` to r1350: `trace-inodegc.sh`'s run (`BAL_RM=1`, bpftrace on
`xfs_inodegc_queue`), with `fh_handed` before and after and where
inodegc was queued, ring CPUs or nfsd's.  t2-r1344, the run that found
the sweep, had it queued from `kworker`s on the ring CPUs; with the
hand-off it should be `nfsd` on 8-55.  `ab-ili.sh` moves to `t2-r1351`
to r1361.

**The runs that delete (20:13 to 20:25):** no new kernel warning, the
settled setting after each.

| run | M IOPS | a / b | p99 ms a / b | server us a READ | replies a pass | slowest conn a / b MB | max/min a / b | fh_handed | inodegc from nfsd: nfsd CPUs / ring CPUs |
|---|---|---|---|---|---|---|---|---|---|
| t2-r1348 | 3.56 | 1.75 / 1.81 | 3.13 / 3.03 | 13.84 | 2.68 | 845 / 842 | 2.80 / 3.20 | +22721 | 96 / 0 |
| t2-r1349 | 3.67 | 1.88 / 1.79 | 2.93 / 3.10 | 13.25 | 3.28 | 714 / 713 | 3.86 / 2.63 | +22413 | 48 / 0 |
| t2-r1350 | 3.66 | 1.84 / 1.82 | 3.03 / 3.03 | 13.46 | 3.13 | 858 / 859 | 2.24 / 3.02 | +22567 | 48 / 0 |

Mean 3.63 M, 3.56 to 3.67, against 3.64 (3.57 to 3.73) for t2-r1345
to r1347 that delete nothing: the deletes cost nothing measurable and
the spread is the same.  The hand-off runs: about 22,500 references
handed a run, and every inodegc queue from an nfsd thread is on 8-55.
What still queues on the ring CPUs: `rpc.mountd` and `exportfs` (18 to
30 a run, the export flushes of the run's setup and teardown, whose
drain drops the slots' references in their own context), the session's
own Bun process and bpftrace.  When in the run those come is not in
this trace (only the first and last queue, 5.5 s and 198 s).

## The xfs175 boot (21 November, 20:38)

Booted on the default entry `ofp-rocky-546-xfs175.conf` after a reset
(`initrd-xfs175` on the command line).  Both ports answered at once:
port a 192.168.1.106 and port b 192.168.0.106, 0% loss.  Kdump armed
(`kexec_crash_loaded` 1, `crashkernel=1G`).  `bringup.sh 32768 256`,
then `settled.sh apply` ending in "the settled setting".  Modules: xfs
`9A7D8BF14466BCC1EC7D5E9` with `read_skip_ili_ab` present, sunrpc
`AAC8D247BDF5AB573764F3A` and nfsd `9D4F20021EC42BD62FA30DF` from
`updates/`.  No NFS connection up.  The only warnings are the usual
nfsdcld and `rx_ip_align` lines.  Next, `ab-ili.sh` (`t2-r1351` to
r1361).

## `ab-ili.sh`'s runs (21 November, from 20:53)

Recorded as they come (Mike: "record the results in the README as
they come").  Each is one IOPS run at `settled-iops.sh` (`nfs4k.sh`,
iodepth 96, nconnect 12): no new kernel warning, `send_nospace` 0.
The slowest connection and max/min are from `run/ss-server.txt`
(`bytes_sent`), as for `t2-r1345` to r1350.

| run | arm | M IOPS | a / b | p99 ms a / b | server us a READ | client us a READ | replies a pass | slowest conn a / b MB | max/min a / b |
|---|---|---|---|---|---|---|---|---|---|
| t2-r1351 | Y | 3.68 | 1.87 / 1.81 | 3.16 / 3.36 | 13.22 | 10.57 | 2.92 | 943 / 936 | 2.68 / 2.19 |
| t2-r1352 | N | 3.78 | 1.88 / 1.90 | 2.93 / 3.00 | 12.70 | 10.41 | 3.02 | 912 / 903 | 2.01 / 2.53 |
| t2-r1353 | Y | 3.79 | 1.92 / 1.87 | 3.03 / 3.10 | 12.66 | 10.39 | 3.22 | 823 / 826 | 3.04 / 2.96 |
| t2-r1354 | N | 3.69 | 1.81 / 1.88 | 3.23 / 3.06 | 13.18 | 10.28 | 2.60 | 905 / 908 | 2.91 / 2.70 |
| t2-r1355 | Y | 3.49 | 1.80 / 1.68 | 3.23 / 3.36 | 13.75 | 10.73 | 2.20 | 968 / 967 | 2.81 / 2.79 |
| t2-r1356 | N | 3.59 | 1.77 / 1.82 | 3.29 / 3.19 | 13.37 | 10.56 | 2.80 | 874 / 926 | 2.67 / 2.93 |
| t2-r1357 | Y | 3.66 | 1.78 / 1.87 | 3.13 / 3.06 | 13.11 | 10.49 | 2.67 | 883 / 882 | 2.80 / 2.95 |
| t2-r1358 | N | 3.72 | 1.89 / 1.83 | 3.19 / 3.39 | 13.08 | 10.45 | 3.08 | 489 / 491 | 5.24 / 5.53 |

The eight runs: Y 3.68, 3.79, 3.49, 3.66 (mean 3.655 M, 13.19 us a
READ), N 3.78, 3.69, 3.59, 3.72 (mean 3.695 M, 13.08 us).  The switch
is lost in the spread; if anything N is ahead, by less than one
run's spread.  Replies a pass and the server's CPU a READ move
together across both arms: 3.02 to 3.22 at 12.66 to 13.08 us, 2.20
to 2.92 at 13.11 to 13.75 us.  `t2-r1358` has the widest
spread of connections yet (489 MB, max/min 5.2 to 5.5) at 3.72 M:
the slowest connection is no predictor of the rate on this boot.

**The profile at Y, `t2-r1359` (21:19):** 3.78 M IOPS (1.89 / 1.89),
p99 2.83 / 2.93 ms, no new kernel warning; slowest connection 1008 /
1041 MB, max/min 2.62 / 2.36.  `ili_lock` samples: 0.0000 us a READ,
against 0.102 at N in round 174: the change does what it says.  Its
stages beside round 174's `t2-r1332` (rpm XFS, another nfsd):

| stage | t2-r1332 nfsd / rings us | t2-r1359 nfsd / rings us |
|---|---|---|
| all | 13.06 / 2.85 (15.91) | 12.88 / 2.73 (15.61) |
| XFS | 1.03 / 0.18 | 0.92 / 0.00 |
| block, NVMe, iomap | 1.05 / 0.00 | 1.01 / 0.00 |
| TCP/IP send | 1.47 / 0.00 | 1.52 / 0.00 |
| sunrpc (rtc, dispatch) | 1.89 / 0.00 | 1.86 / 0.00 |

XFS on nfsd's CPUs is 0.11 us less, the lock's 0.10; XFS on the ring
CPUs is gone (0.18 to 0.00), the fh hand-off keeping inodegc off the
rings, which `t2-r1332` did not have.  The 0.10 us a READ is real but
under 1% of 13 us, well inside the 4% between runs, which is why the
eight runs cannot see it.

**The WRITE pass at Y, `t2-r1360` (21:27):** PASS, 77.79 GB/s, no
drive stepped down, no new kernel warning.

**The READ pass at Y, `t2-r1361` (21:33):** PASS, 82.76 GB/s, no new
kernel warning.  `ab-ili.sh` ended at 21:33 with the switch at Y and
the settled setting at rest; `profile-y.sh` (`t2-r1362` to r1367)
started after it.

**Kept, the switch dropped (Mike, 21 November, 21:25: "keep the
ili_lock change, drop the ab switch via rebase"):** `bc8ddcfc26ffc`
stays; "DROP: xfs: A/B switch for FLAMEGRAPH round 175"
(`8e8d6257f331b`) is gone from `kernel-7.3/canary` by `git rebase
--onto 8e8d6257f331b~1 8e8d6257f331b`, with no conflict.  The tree
differs from the tip before by exactly that commit's reverse; the tip
before is kept as `kernel-7.3/canary.pre-drop-ili-ab`.  The running
boot's `xfs.ko` still has `read_skip_ili_ab` (left at Y), so the runs
of this boot, `profile-y.sh`'s included, are unchanged by it.

So far the switch shows nothing: each arm has fast and slow runs, and
the two arms are within the spread.  What the rate follows is the
replies a pass: 3.02 and 3.22 on the fast runs (3.78 and 3.79 M,
12.66 to 12.70 us), 2.20 to 2.92 on the slow ones (3.49 to 3.69 M,
13.18 to 13.75 us).  The slowest connection does not tell them apart
here: `t2-r1353`, the fastest, has the lowest.

**Next (Mike: "we should do more profile runs with Y to catch whatever
the difference is between slow and fast"):** after `ab-ili.sh` ends,
more `profile-net.sh` runs at Y, each with its replies a pass beside
its profile, to set a fast run's stages against a slow one's.

## Fast against slow: `profile-y.sh`'s six profiles at Y (21:33 to 22:01)

Mike: "we should do more profile runs with Y to catch whatever the
difference is between slow and fast".  `profile-y.sh`, `t2-r1362` to
r1367, each a `profile-net.sh` run at Y; `t2-r1359` (`ab-ili.sh`'s
profile) beside them, though it has no rtc counters of its own.  No
new kernel warning, the settled setting at the end.  us a READ from
the samples, all CPUs; `put_cred_rcu` is every sample under it on
nfsd's CPUs.

| run | M IOPS | a / b | server us (mpstat) | profile all us | replies a pass | TCP/IP send | auth and creds | softirq (other) | `put_cred_rcu` |
|---|---|---|---|---|---|---|---|---|---|
| t2-r1359 | 3.78 | 1.89 / 1.89 | | 15.61 | | 1.52 | 0.67 | 1.40 | 0.041 |
| t2-r1366 | 3.73 | 1.89 / 1.84 | 13.04 | 15.77 | 3.09 | 1.54 | 0.71 | 1.43 | 0.058 |
| t2-r1367 | 3.69 | 1.84 / 1.85 | 13.18 | 16.22 | 2.83 | 1.69 | 0.70 | 1.46 | 0.045 |
| t2-r1363 | 3.60 | 1.77 / 1.83 | 13.51 | 16.33 | 2.66 | 1.72 | 0.70 | 1.47 | 0.044 |
| t2-r1362 | 3.47 | 1.78 / 1.69 | 14.02 | 17.20 | 1.97 | 2.07 | 0.71 | 1.51 | 0.044 |
| t2-r1365 | 3.43 | 1.76 / 1.67 | 14.37 | 17.55 | 2.63 | 1.79 | 1.06 | 1.61 | 0.292 |
| t2-r1364 | 3.40 | 1.79 / 1.61 | 14.31 | 17.38 | 2.40 | 1.89 | 0.89 | 1.57 | 0.167 |

nfsd's CPUs are 96 to 98% busy in every run of this boot, so the rate
is what the CPU a READ allows: whatever a slow run pays more, it pays
in IOPS.  The two fast profiles (`t2-r1359`, r1366) differ by no
stage or network path by 0.05 us or more.  The slow ones pay 1.6 to
1.9 us more a READ, in two ways that do not come together:

- **Fewer replies a pass (`t2-r1362`, 1.97):** TCP/IP send +0.55,
  most of it the reply's `tcp_sendmsg` (+0.33) and the RX on the nfsd
  CPU that comes back (+0.36), TX completion +0.13.  Through the
  middle runs it falls in line: 3.09, 2.83, 2.66 replies a pass at
  1.54, 1.69, 1.72 us of TCP/IP send.
- **`put_cred_rcu` (`t2-r1364`, r1365):** 0.04 to 0.06 us in the
  other five, 0.17 and 0.29 here, all of it `free_uid` ->
  `refcount_dec_not_one`, the RCU callback freeing a request's cred
  and dropping its `user_struct`'s count, from rcu softirq on nfsd's
  CPUs (at an idle exit or at `release_sock()` in `svc_rtc_work`).
  Every nfsd CPU drops the same uid's count, so the line moves between
  them; auth and creds +0.22 and +0.39, softirq (other) +0.17 and
  +0.21.  Their replies a pass, 2.40 and 2.63, are not the worst.

Beside either, the slow runs pay 0.05 to 0.15 more in most other
stages (block, XFS, RPC receive, nfsd READ, xeu): the cost of a run
that is behind.  Ring drops (1 to 5428 a port) and the client's
retransmits (214 to 621) are as high in fast runs as in slow, and the
slowest connection does not tell them apart.

What this leaves to find: why a run's replies a pass settle low, and
why the cred frees come together in some runs (when the callbacks
run, and whether one `user_struct` is shared by every request).

## `put_cred_rcu`: where the creds come from (Mike, 21 November: "look into the put_cred_rcu free_uid contention")

From the profiles above and the source, nothing run.  Every
`prepare_creds()` sample in all seven profiles is on a kworker, under
`__fh_verify()` -> `nfsd_set_fh_dentry()` -> `nfsd_raise_fh_creds()`
(the NOSUBTREECHECK raise for the decode), and every `__put_cred()`
sample is under the same caller.  `nfsd_setuser()` builds none: its
per-thread cred (`ntli_user_cred`) is reused.

| run | M IOPS | `prepare_creds` us | `put_cred_rcu` us | kworker samples in `prepare_creds` |
|---|---|---|---|---|
| t2-r1359 | 3.78 | 0.021 | 0.041 | 628 |
| t2-r1366 | 3.73 | 0.029 | 0.058 | 871 |
| t2-r1367 | 3.69 | 0.022 | 0.045 | 661 |
| t2-r1363 | 3.60 | 0.023 | 0.044 | 683 |
| t2-r1362 | 3.47 | 0.022 | 0.044 | 615 |
| t2-r1364 | 3.40 | 0.072 | 0.167 | 1982 |
| t2-r1365 | 3.43 | 0.114 | 0.292 | 3137 |

**Why the raise misses on the rtc path.**  `nfsd_raise_fh_creds()`
(`fabaf846c7f2f`) keeps the raised copy in the rqst's `ntli` and
reuses it only while `current_cred()` is the cred it was copied from
(`ntli_fh_base`).  On the rtc path `nfsd3_rtc_rqst_done()` reverts to
`current_real_cred()` at the end of every request ("a shared kworker
must not keep the client's credentials"), so the next decode's base is
the real cred of whichever kworker runs it.  kworkers are not
`CLONE_THREAD`, so `copy_creds()` gives each its own cred, and a pool
rqst (`svc_rtc_pool_get()`: this CPU's list, then the shared list,
then the other CPUs') runs on whatever kworker the work item gets.
Each time an rqst lands on another kworker than last time, the raise
builds a cred (`prepare_creds()`: `get_uid()`, `get_group_info()`,
`get_user_ns()`, `get_ucounts()`, all on lines every CPU shares, since
every kworker is root in `init_user_ns`) and drops the old copy and
its base, whose RCU callback (`put_cred_rcu()`: `free_uid()`,
`put_group_info()`, `put_ucounts()`, `put_user_ns()`) touches the same
lines from rcu softirq on nfsd's CPUs.

Not settled by the profiles: whether the slow runs miss more often or
each miss costs more for the shared lines bouncing (samples are time,
not calls).  Both would raise `prepare_creds` and `put_cred_rcu`
together, as here.  A count of the raise's misses a READ (bpftrace on
`prepare_creds` from `nfsd_set_fh_dentry`, by comm) during a fast and
a slow run would tell.

**What would remove it.**  The base on the rtc path is always some
kworker's real cred, and those are copies of one another (kthreadd's:
root, every capability, `init_user_ns`, the same LSM label).  So the
rtc rqst can keep one raised cred for all of them: build it once
(`nfsd3_rtc_rqst_init()`, from the kworker's real cred, or from
`prepare_kernel_cred(&init_task)`) and install it whenever the base is
the current kworker's real cred, rather than comparing pointers.
Then the raise never builds or frees a cred on that path, and neither
`get_uid()` nor `free_uid()` is reached a READ.  It waits on Mike's
word.

## The fix and its test (Mike, 21 November: "write the fix, then the KUnit test")

- `17e15cef202b3` "NFSD: Raise a kworker's real cred for a decode
  once, not per kworker" (code, `fs/nfsd/nfsfh.c`, `fs/nfsd/nfsd.h`):
  `ntli` notes whether its raised copy was made from the task's real
  cred (`ntli_fh_real`), and `nfsd_raise_fh_creds()` installs that copy
  for any task's real cred, as `nfsd_setuser()` already installs its
  cred across them.  A base that is not a real cred is still matched
  by pointer.  `Fixes: 0b97ed479dbbc` (the rtc READ path, whose
  `nfsd3_rtc_rqst_done()` reverts to the kworker's real cred).
- `3a57c3ea595b7` "NFSD: test the raised decode cred across real creds
  in the borrow suite" (KUnit tests): `ebt_fh_cred_other_real` (TAP 44),
  an rtc rqst whose task gets another real cred (`commit_creds()` of a
  copy) between two requests keeps its raised copy;
  `ebt_fh_cred_override` (TAP 45), a base that is not the real cred
  builds a new copy, and the same base again installs it.  No interface
  commit: the suite reaches all it needs already.

**Built, not run:** `build-nfsd.sh` against build 546, with the suites
(`/var/tmp/zc-run-logs/nfsd-fhreal-kunit/`): no warning, every import
at the version exported (631; `commit_creds` is the new one, from the
suite).  Neither the suite nor the nfsd has been loaded.  Next, on
Mike's word: the borrow suite on the host as on 18 November (no client
connected, through `step.sh`, committed first), then an nfsd built
without the suites in `updates/` and IOPS runs, with `prepare_creds`
and `put_cred_rcu` in a profile beside the rate.

**The suite passes with the new cases (22:17):** `kunit-fhcred.sh`
(`HANDOFF-kunit-fhcred.md` was the plan for a failure), test nfsd
`BF0F0086B928309413CBB9F` built from `c9ce7360ff527` (its one build
warning the "compiler differs"): **`sunrpc-nfsd-export-borrow` 45 of
45, no fail, no skip, no `WARNING:`, `BUG:` or `Oops` in its run**;
`ok 44 ebt_fh_cred_other_real`, `ok 45 ebt_fh_cred_override`, and
`ok 1` to `ok 43` as at 20:00.  The host stayed up; the stack back
from `updates/` (sunrpc `AAC8D247BDF5AB573764F3A`, nfsd
`9D4F20021EC42BD62FA30DF`, without the fix), `settled.sh audit rest:
the settled setting`, both ports answer, kdump armed, no client
connected.  Logs in `/var/tmp/zc-run-logs/kunit-fhcred-175/`.  Next,
on Mike's word: an nfsd from the tip without the suites in `updates/`
and IOPS runs with the profile beside each rate.

**The passes moved after the placement runs (Mike, 21 November,
22:45: "you can skip the passes, and just move on to the new profile
runs.. I have confidence that READ and WRITE passes will be fine, push
those until after the new profile runs"):** `iops-fhreal.sh` was
stopped (its own shell, PID checked by its command line) while
`profile-y.sh` ran `t2-r1373`, which went on to its end; the WRITE and
READ passes (`t2-r1374`, r1375) run after `profile-place.sh`'s six
runs (`t2-r1376` to r1381), on the same nfsd, into
`/var/tmp/zc-run-logs/546/passes-fhreal.log`.

## The six runs on the fixed nfsd (`t2-r1368` to r1373, 22:20 to 22:48)

`FDC929E3275B75DD934AAAC` in `updates/` (sunrpc `AAC8…`), the settled
setting; `profile-y.sh` runs at Y, no new kernel warning.  Against
`t2-r1362` to r1367 on `9D4F…`, the same in every other way:

| run | nfsd | M IOPS | a / b | server us a READ | profile all us | replies a pass | slowest conn MB | `prepare_creds` / `put_cred_rcu` us |
|---|---|---|---|---|---|---|---|---|
| t2-r1368 | fixed | 3.74 | 1.93 / 1.81 | 12.83 | 15.63 | 3.13 | 999 / 838 | 0.000 / 0.000 |
| t2-r1369 | fixed | 3.78 | 1.85 / 1.93 | 12.87 | 15.51 | 3.00 | 899 / 900 | 0.000 / 0.000 |
| t2-r1370 | fixed | 3.54 | 1.82 / 1.72 | 13.92 | 17.01 | 2.68 | 847 / 855 | 0.000 / 0.000 |
| t2-r1371 | fixed | 3.76 | 1.84 / 1.91 | 13.11 | 15.72 | 3.18 | 1038 / 1029 | 0.000 / 0.000 |
| t2-r1372 | fixed | 3.52 | 1.65 / 1.87 | 13.82 | 17.04 | 2.29 | 837 / 874 | 0.000 / 0.000 |
| t2-r1373 | fixed | 3.76 | 1.90 / 1.86 | 12.94 | 15.74 | 3.12 | 691 / 690 | 0.000 / 0.000 |

Mean 3.68 M (3.52 to 3.78) and 13.25 us of the server's CPU a READ,
against 3.55 M (3.40 to 3.73) and 13.74 us on `9D4F…`: four fast runs
of six against two.  No sample is left under `prepare_creds()` or
`put_cred_rcu()` in any run (0.02 to 0.11 and 0.04 to 0.29 before).
The two slow runs (`t2-r1370`, r1372) carry the other signature only:
replies a pass 2.68 and 2.29, TCP/IP send and the RX on nfsd's CPUs
up, and about 0.1 us more in most other stages.

**What the counters say of a slow run (cycles and instructions from
each run's `perf-stat-window.txt`, nfsd's CPUs 8-55):** the CPUs spend
the same cycles in every run (about 965 G in the window, saturated);
fast runs retire about 30.3 k instructions a READ at an IPC of 1.22 to
1.24.  `t2-r1362` (replies 1.97, no cred cost) retired about 7% more a
READ at a normal IPC (1.207): low batching is more work a READ, more
send passes and ACKs.  `t2-r1364` and r1365 (the cred contention) ran
at an IPC of 1.14: stalls.  `t2-r1370` (fixed) has some of each (3%
more, IPC 1.174).  Per-CPU busy on 8-55 (`srv-mpstat.txt`) does not
tell fast from slow: mean 97.4 to 98.7%, 1 to 3 CPUs under 90%, in
both.

**Next (Mike: "yes, add placement and cache-miss counters to the
profile runs"):** `profile-place.sh`, `t2-r1376` to r1381, then the
passes.

## Placement and cache counters: `profile-place.sh` (`t2-r1376` to r1381, 22:48 to 23:15)

On the fixed nfsd (`FDC9…`), as `profile-y.sh` with each run's rtc
placement (connections a CPU, 4 s into the profile window) and 8 s of
cache counters per CPU beside it.  No new kernel warning, no cred cost
in any run.  The counters ran beside `perf record` and were each
counted about 88% of the time (perf scales them), and they take
samples from the profile: its totals (13.8 to 14.3 us) compare with
one another, not with the 15.5 to 17.5 of the runs before.  nfsd's
CPUs (8-55), a READ:

| run | M IOPS | a / b | server us (mpstat) | replies a pass | CPUs with 1 / 2 / 3 conns | IPC | L2 refills | LLC reads | LLC read misses | memory-stalled |
|---|---|---|---|---|---|---|---|---|---|---|
| t2-r1376 | 3.77 | 1.88 / 1.89 | 12.73 | 2.91 | 3 / 42 / 3 | 1.241 | 323 | 635 | 144 | 30.6% |
| t2-r1377 | 3.71 | 1.80 / 1.91 | 13.11 | 2.72 | 3 / 42 / 3 | 1.236 | 327 | 629 | 138 | 29.6% |
| t2-r1378 | 3.73 | 1.90 / 1.83 | 13.21 | 3.20 | 1 / 46 / 1 | 1.226 | 335 | 648 | 144 | 30.7% |
| t2-r1379 | 3.71 | 1.89 / 1.82 | 13.11 | 2.46 | 2 / 44 / 2 | 1.246 | 314 | 618 | 146 | 30.2% |
| t2-r1380 | 3.75 | 1.92 / 1.83 | 12.97 | 2.63 | 2 / 44 / 2 | 1.250 | 318 | 617 | 138 | 29.5% |
| t2-r1381 | 3.68 | 1.90 / 1.78 | 13.22 | 2.69 | 2 / 44 / 2 | 1.228 | 331 | 636 | 140 | 30.1% |

The ring CPUs: IPC 0.953 to 0.974, 15 to 16 LLC read misses a READ,
22.3 to 22.8% memory-stalled, in every run.

**No slow run came:** 3.68 to 3.77 M (mean 3.725), the tightest six
of the boot, where `t2-r1368` to r1373 on the same nfsd had two at
3.52 and 3.54.  So the set cannot set a slow run's placement or misses
against a fast one's; what it does show:

- **Placement by count differs from run to run** (1 to 3 CPUs holding
  three connections, as many holding one) and goes with nothing: the
  most even, `t2-r1378`, is neither the fastest nor the cheapest.
- **The cache counters hardly move:** IPC 1.23 to 1.25, 138 to 146 LLC
  read misses a READ, 29.5 to 30.7% of cycles stalled on memory.
- **Low batching no longer makes a slow run by itself:** `t2-r1379`
  at 2.46 replies a pass ran 3.71 M, where 2.40 to 2.68 meant 3.40 to
  3.60 M on `9D4F…`.

Whether the counters running beside the load keep slow runs away (a
perturbation that changes timing) cannot be told from six runs;
`t2-r1368` to r1373 ran without them.  On the fixed nfsd, 10 of 12
runs are at 3.68 M or more.

**The passes on the fixed nfsd (after the placement runs):** WRITE
`t2-r1374` PASS, 77.76 GB/s, no drive stepped down, no new kernel
warning; READ `t2-r1375` PASS, 82.55 GB/s, no new kernel warning.
`FDC929E3275B75DD934AAAC` stays in `updates/`; round 175's passes at
Y on `9D4F…` were 77.79 and 82.76.

**Next (Mike: "do 6 IOPS runs without 'perf stat' to see if any are
slow"):** round 174's `iops.sh`, once for each of `t2-r1382` to r1387,
on the fixed nfsd: one IOPS run each at `settled-iops.sh` (`nfs4k.sh`,
iodepth 96), no `perf record` and no cache counters (twoport's own
count of cycles and instructions stays, as in every run since
`t2-r1345`), with the slowest connections from `ss-server.txt`
beside each rate.  Into `/var/tmp/zc-run-logs/546/iops6-fhreal.log`.

**The six runs without the counters (`t2-r1382` to r1387, 23:27 to
23:47):** `iops.sh` on the fixed nfsd, no new kernel warning.

| run | M IOPS | a / b | p99 ms a / b | server us a READ | client us a READ | replies a pass | slowest conn a / b MB |
|---|---|---|---|---|---|---|---|
| t2-r1382 | 3.72 | 1.85 / 1.87 | 3.23 / 3.00 | 12.90 | 10.45 | 3.11 | 947 / 949 |
| t2-r1383 | 3.76 | 1.86 / 1.90 | 2.90 / 2.93 | 12.94 | 10.47 | 3.19 | 909 / 868 |
| t2-r1384 | 3.80 | 1.86 / 1.94 | 3.00 / 2.87 | 12.97 | 10.36 | 3.20 | 945 / 1315 |
| t2-r1385 | 3.72 | 1.88 / 1.83 | 2.93 / 3.00 | 13.08 | 10.32 | 2.93 | 905 / 905 |
| t2-r1386 | 3.77 | 1.91 / 1.86 | 3.03 / 3.10 | 12.90 | 10.44 | 3.10 | 1008 / 989 |
| t2-r1387 | 3.81 | 1.92 / 1.89 | 2.93 / 2.97 | 12.77 | 10.33 | 3.19 | 903 / 900 |

**No slow run without the counters either:** 3.72 to 3.81 M (mean
3.76), 12.77 to 13.08 us of the server's CPU a READ.  So the counters
were not what kept slow runs away.  On the fixed nfsd, 16 of 18 runs
are at 3.68 M or more (mean 3.72); `t2-r1370` and r1372, at 3.54 and
3.52, are the only slow ones, against 4 of 6 profile runs on
`9D4F…` at 3.47 or less.

**What stands out in the fast profiles (`t2-r1376` to r1381, for the
next round):** XFS's IOLOCK, `down_read_trylock()` from
`xfs_ilock_nowait()` and `up_read()` from `xfs_iunlock()`, 0.41 us a
READ, the largest single item (48 files, each read through 12
connections on many CPUs, so each file's `i_rwsem` line moves between
them); 140 LLC read misses and 320 L2 refills a READ, about 9 KB from
memory for each 4 KiB READ, 30% of nfsd's cycles stalled on memory;
`nfsd_fh_borrow()` 0.18 and `nfsd_exp_borrow()` 0.14 us, our own
lookups; `ktime_get()` for the block layer's I/O accounting, 0.13 us
(`iostats`).  First, on Mike's word: a profile sampled on
`ll_cache_miss_rd`, to see which code and structures miss.

## Every KUnit suite: David Flynn's report checked (22 November)

Mike: "please run all Kunit test suites.. which may cause a crash.. so
please check this report against Kunit tests from David Flynn", then
"fix both tests first".  His report, checked against the tree:

- **`sunrpc_svc_rtc` real-service teardown calls address 0: holds,
  fixed in the test** (`c029c67a3f285`, KUnit tests).  `rtc_real_program`
  had no `pg_rpcbind_set`; its TCP listener carries `XPT_RPCB_UNREG`, so
  `svc_delete_xprt()` -> `svc_register()` calls the hook unconditionally
  at `rtc_real_free()`.  With `panic_on_oops=1` that panics tardis2:
  very likely 17 November's crash.  Set to `svc_generic_rpcbind_set()`;
  the version is hidden, so no rpcbind is asked.  The nfsd bvec suites'
  programs already set it; `rtc_program` (fake transports only, never
  `XPT_RPCB_UNREG`) is left as it is.
- **`rtc_place_task_no_mark`: holds, the test updated**
  (`97aadad89814a`, KUnit tests): `ad58b4c0a50b7` places a connection
  on a task-context receive, where line 481 expected -1.
- **The parked count's lag (`1b95494477f45`): holds by reading.**
  Batch 64 (`svc_xprt.c:3213`), `percpu_counter_read()` for the ceiling
  (`:3561`) and the high water (`:3228`), off by up to 4032 on 64 CPUs,
  against a ceiling of 32 a thread; decay (`:3841`) then misses the
  period's peak.  Not fixed here: David carries the fix in LK-117
  unless Mike prefers it in the base.
- **`svc_pool_three_node_test`'s far steal: the failure is to be seen,
  the stated cause does not hold as written.**  The wake walk tests the
  woken pool's bit in its own node's idle map, the steal walk the
  source's bit in the source node's map; the source (node 1) has no
  idle thread, so the steal would not skip it.  Something else stops
  it: the far chain from the woken pool's node, or the far ranges for
  nodes of 2, 9 and 3 pools.
- **`lo` down in built-in runs:** not this host's case (modules, `lo`
  up).

Built: `build-sunrpc.sh` from the tip
(`/var/tmp/zc-run-logs/sunrpc-kunit-fix/`): its `sunrpc.ko` is
`AAC8D247BDF5AB573764F3A`, the running one, so its six suite modules
load against it; nfsd's from `nfsd-175-fhreal` (`FDC9…`).  The run is
`kunit-all.sh` (this directory); what to do if a suite fails or the
host goes down is `HANDOFF-kunit-all.md`.

### The run: tardis2 went down in `sunrpc-nfsd-rtc` (22 November, 00:13)

Not in `svc_rtc_kunit`: the host went down at step 3's second nfsd
load, `modprobe nfsd` with the filter `sunrpc-nfsd-rtc`, right after
`1..26`, in case 1 (`nfsd_rtc_sync_hit`): `Unable to handle kernel
NULL pointer dereference at virtual address 00000000000000e8`, then
`Oops [#1]` and the panic (`panic_on_oops=1`).  The journal on disk
ends at the oops line; netconsole carried only the `zc-step` lines
that boot, none of the kernel's; kdump was armed but `/var/crash` is
empty and pstore holds nothing.  So there is no backtrace, and the
cause below is from the code and the objects of the loaded build
(`nfsd-175-fhreal`, `FDC9…`).

**Cause: the suite's READ requests have no export.**  `rtcn_prep()`
copies `t->fh` into the READ result, and `rtcn_init()` never sets
`t->fh.fh_export`; only the WRITE cases set it (`rtcn_wprep()`,
`resp->fh.fh_export = t->exp`).  Since `204bfe22d5562` ("NFSD: Apply
per-export I/O modes to READ and WRITE"), `nfsd_rtc_read_file()`
calls `nfsd_read_io_mode(fhp->fh_export)`, which reads `ex_read_io`
at offset 232 (0xe8) of `struct svc_export` (pahole on that nfsd.ko);
`vfs.o`'s `nfsd_rtc_read_file` has the two `ldrsb w0, [x0, #232]`.
The suite last passed, 26 of 26, on build 512, before that commit.
A test bug, not a kernel bug: nfsd's READ always has an export.

Not fixed here (a failure not predicted, so Mike's to decide).  The
fix would set `t->fh.fh_export = t->exp` in `rtcn_init()`, with
`ex_read_io` and `ex_write_io` set to `NFSD_IO_DEFAULT` (-1): the
`kunit_kzalloc()`'d export reads 0, `NFSD_IO_BUFFERED`, which also
overrides the suite's `nfsd_io_cache_write = NFSD_IO_DIRECT` on the
WRITE cases today.  Not run: `sunrpc-nfsd-rtc`'s 26 cases and step 4,
`svc_rtc_kunit`.

The suites before it (the journal of the boot that went down):

| suite | pass | fail | skip |
|---|---|---|---|
| `sunrpc-xdr-bvec` | 10 | 0 | 0 |
| `sunrpc_cache` | 3 | 0 | 0 |
| `svcauth_unix_borrow` | 12 | 0 | 0 |
| `overlong-symbol` | 1 | 0 | 0 |
| `rx_loan` | 36 | 0 | 25 |
| `iomap-dio-nowait` | 14 | 0 | 0 |
| `nfs-localio-completion-cpu` | 7 | 0 | 0 |
| `nfs-localio-copies` | 20 | 0 | 0 |
| `nfsd-receive-bvec` | 18 | 0 | 0 |
| `nfsd4-receive-bvec` | 9 | 1 | 0 |
| `sunrpc-svc-pool` | 28 | 0 | 0 |
| `sunrpc-svcauth-modref` | 2 | 0 | 0 |
| `sunrpc-svcsock-rx` | 92 | 21 | 34 |
| `sunrpc-nfsd-export-borrow` | 45 | 0 | 0 |

`rx_loan`'s skips need to make the region, which the running xeu
holds.  `nfsd4-receive-bvec`'s failure is case 7,
`nfsd4_q35_session_replay_test`.  `sunrpc-svcsock-rx` fails 95, 96,
98 to 100, 104 to 116, 118, 130 and 144, nearly all
`svcsock_rx_region_*`; not yet read.  `svc_pool_three_node_test`
passed, against David Flynn's report.

### `sunrpc-nfsd-rtc` again, with the fix (22 November, 00:50)

`dd3bc06091a0f` (KUnit tests) sets `t->fh.fh_export` in `rtcn_init()`
and gives the export `NFSD_IO_DEFAULT` for both directions.  Built
with `build-nfsd.sh` into `/var/tmp/zc-run-logs/nfsd-175-rtcfix/`
(nfsd `5412A4D9DDF2B6BE86CCCF3`, no warning, every import at the
running sunrpc's version), run with `kunit-rtc.sh` after `bringup.sh
32768 256` (both ports answer, kdump armed) and `settled.sh apply`:
**26 of 26 pass**, no kernel warning since the first step.  Then
`updates/`'s nfsd (`FDC9…`) back and the settled setting.  The log is
`/var/tmp/zc-run-logs/kunit-rtc-175/`.

Still not run: `svc_rtc_kunit`, kunit-all.sh's step 4.  The crash
left no backtrace: netconsole carried the kernel's lines up to the
step before, so the oops was most likely still unprinted when the
panic went to the kdump kernel, which saved nothing; pstore has no
backend (`/sys/module/pstore/parameters/backend` reads `(null)`).

### `svc_rtc_kunit`: the host went down in case 7 (22 November, 00:51)

`kunit-svcrtc.sh` (`b06ecefbd3879`) loaded the suite at 00:51:42 and
the host went down at once.  This time the journal on disk has more
than netconsole, which stops at case 4: cases 1 to 6 pass, then

    Unable to handle kernel NULL pointer dereference at virtual address 0000000000000030
    Internal error: Oops: 0000000096000004 [#1]  SMP

and nothing more, no backtrace, no dump in `/var/crash`, nothing in
pstore.  The run's steps and that boot's kernel journal from the first
step are in `/var/tmp/zc-run-logs/kunit-svcrtc-175.crash1/`.  Case 7 is `rtc_send_fifo_budget`, the first case to drain a
live send queue on `rtc_fixture_new()`'s bare transport, whose
`xpt_ops` is NULL.  Since `2b90adb0e871a` (20 November, the batch
send) `svc_rtc_drain_sends()` reads `xpt_ops->xpo_sendto_batch`, and
pahole puts that at offset 48 (0x30) of `struct svc_xprt_ops`.  On 17
November cases 1 to 39 passed because the batch send did not exist
yet.  Cases 8, 9 and 12 drain the bare transport too.

`4b9f23fcc42ea` (KUnit tests) gives the bare fixture an empty
`svc_xprt_ops`: the drain then sends one reply at a time through each
reply's `fn`, as the cases expect, and `svc_rtc_send_unlock()` drops
`xpt_mutex` itself.  The code is unchanged: real transports always
have ops.  Built with `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-kunit-fix2/` (sunrpc
`AAC8D247BDF5AB573764F3A`, the running one; suite
`20B275EAD22B3544105506D`), and `kunit-svcrtc.sh` now loads that
build.  It has not run yet: next are `bringup.sh` and `settled.sh
apply` on this boot, then `kunit-svcrtc.sh`.  The two cases expected
to fail on reading are unchanged.

The oops stopped printing after its first line, under
`panic_on_oops=1`, and kdump saved nothing, as on 17 November and on
build 506: why is still open.

The boot after it (build 546, 22 November, 00:57): kdump armed, both
ports answer the client, netconsole on, `bringup.sh 32768 256` and
`settled.sh apply` ending in "the settled setting".  Next is
`kunit-svcrtc.sh` with the fixed suite.

### `svc_rtc_kunit`: down again, in case 21 (22 November, 01:03)

`kunit-svcrtc.sh` with the fixed suite (`sunrpc-kunit-fix2`) went
further: cases 1 to 20 ran, 7 to 12 among them, so `4b9f23fcc42ea`
fixed the crash of 00:51.  Case 18, `rtc_place_conn_stable`, failed
(`Expected i != target`, both 32), and in case 21,
`rtc_e2e_read_reply_identical`, the first case on `rtc_e2e_new()`'s
transport, the host went down:

    Unable to handle kernel paging request at virtual address 0000004c00000179
    FSC = 0x04: level 0 translation fault
    Internal error: Oops: 0000000096000004 [#1]  SMP

and again nothing after it, no dump and nothing in pstore.  netconsole
stopped at case 13; the journal on disk has the rest.  The record is
`/var/tmp/zc-run-logs/kunit-svcrtc-175.crash2/` (`journal-k.txt` is
that boot's kernel journal from the first step).

The address says what it was.  The settled setting on tardis2 has
`svc_rtc_send_max` at 1572864, and with a bound `svc_rtc_sk_full()`
takes the transport as a `struct svc_sock`.  The e2e fixture's
`svc_xprt` sits at offset 8 of `struct rtc_e2e`, so the `sk_sk` it reads
(offset 544 of `svc_sock`) is the fixture's `capture` (1) and
`reply_len[0]` (76, 0x4c): 0x4c00000001, and `sk_wmem_queued` is at
0x178 in `struct sock`, so the load was at 0x4c00000179 (pahole on
the fix2 build).  On 17 November the bound was not yet set.  The code
is right as it is: only TCP transports have a work item.

Case 18 is the settled setting too: with `svc_rtc_cpus` 8-55 a receive
on the target (CPU 32) is not marked, as a receive steered to a work
CPU is not, so the re-pick finds the same CPU.  The suite assumes
sunrpc's defaults.

David Flynn's report of the same evening (KR's run under UML: the
batch send's `xpt_ops->xpo_sendto_batch` read without a check on a
transport with no ops, 62 of 62 with a check added) is the crash of
00:51, case 7, which `4b9f23fcc42ea` fixed in the fixture instead.
Under UML `svc_rtc_send_max` is 0, so this one did not show there.

`09e7cad64e9c7` (KUnit tests) sets `svc_rtc_send_max` to 0 in the
suite's `suite_init` and back in `suite_exit`; `rtc_real_new()` saves
and restores it on the real connection as before.  `kunit-svcrtc.sh`
now also puts `svc_rtc_cpus`, `svc_rtc_balance`, `svc_rtc_spill_cpus`,
`svc_rtc_send_more`, `svc_rtc_rebalance_ms` and `svc_rtc_send_max` at
sunrpc's defaults, one step each, before the suite loads; its restore
ends in `settled.sh apply` as before.  Built with `build-sunrpc.sh`
into `/var/tmp/zc-run-logs/sunrpc-kunit-fix3/` (sunrpc
`AAC8D247BDF5AB573764F3A`, the running one; suite
`829A2B23CC2EEAC17096740`), and the script loads that build.  Next:
`bringup.sh` and `settled.sh apply` on this boot (build 546, 01:14),
then `kunit-svcrtc.sh`.

The boot after it (build 546, 22 November, 01:14): kdump armed, both
ports answer the client, netconsole on, `bringup.sh 32768 256` and
`settled.sh apply` ending in "the settled setting".  Next is
`kunit-svcrtc.sh` with `sunrpc-kunit-fix3`.

### `svc_rtc_kunit` runs: 43 of 46 (22 November, 01:22)

`kunit-svcrtc.sh` (`f0cc071fa9305`, suite `829A2B23CC2EEAC17096740`
from `sunrpc-kunit-fix3`, the rtc parameters at sunrpc's defaults for
the run): the host stayed up, **43 of 46 pass**, no kernel warning
since the first step, and the restore ended in "the settled setting".
Case 18 passes on the default `svc_rtc_cpus`.  The log is
`/var/tmp/zc-run-logs/kunit-svcrtc-175/`.

Failed:

- `rtc_e2e_pool_serv_ceiling` (lines 1717 and 1719: the call fell back
  as `pool_empty`, not `serv_full`) and `rtc_e2e_pool_grow_decay`
  (line 1833, `sv_rtc_nr`): the two expected, the parked count's lag
  (`HANDOFF-kunit-all.md`).
- `rtc_real_send_full_resumed`, new: line 2434, one fallback reason
  rose by 1 over the run, where the case expects none.  The message
  does not name the reason.  Most likely `partial`
  (`SVC_RTC_FB_PARTIAL`, `513e6b52b0d20`, 18 November, newer than the
  case): over loopback a call header can arrive split, and the work
  item then waits for the rest rather than going to a thread.  Not
  confirmed; the case is otherwise as it expects (held back, the
  transport free, every call answered).

### The parked count's lag fixed in the code (22 November)

Mike: the two failures are not to be left.  Both are `1b95494477f45`
(18 November): the pool's parked count is a percpu_counter at batch
64, read with `percpu_counter_read()`, which lags by up to 64 x 64 =
4096 on tardis2.

- `680f709896fa2` (code): `svc_rtc_fast()` compares with
  `__percpu_counter_compare()` at that batch, so it sums the CPUs only
  within 4096 of the ceiling.  On tardis2 (512 threads, a ceiling of
  16384) that is past 12288 parked calls; in the suite (one thread,
  32) always.  For `rtc_e2e_pool_serv_ceiling`.
- `8f01273f6cefd` (code): `svc_rtc_pool_fill()` raises `pool->hw` from
  the exact sum it already takes, so the decay after a growth sees its
  peak.  For `rtc_e2e_pool_grow_decay`.
- `83bc6c532a977` (KUnit tests): `rtc_real_send_full_resumed` prints
  which fallback reason rose.

Built with `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-parked-fix/` (sunrpc
`AE79328B434B82A375A342A`, every export at the installed version;
suite `3B98DA7D24C2696AB55F4B4`), no warning.  Not run: the suite tests
the running sunrpc, so this needs that sunrpc loaded, and as a change
to a path READs and WRITEs take, the WRITE and READ passes before it is
kept.

Next (Mike: "swap it in and run svc_rtc_kunit"): `swap-sunrpc.sh
/var/tmp/zc-run-logs/sunrpc-parked-fix` puts sunrpc `AE79…` in
build 546's `updates/` beside `updates/`'s nfsd `FDC9…` (the
`updates/` before, sunrpc `AAC8…`, is kept in
`/var/tmp/zc-run-logs/updates-546-before-parked-fix/`), then
`settled.sh apply`, then `kunit-svcrtc.sh`, which now loads the suite
from `sunrpc-parked-fix`.  No client connected.

### `svc_rtc_kunit` on the parked-count fix: 45 of 46 (22 November, 01:28)

`swap-sunrpc.sh` put sunrpc `AE79328B434B82A375A342A` in place (nfsd
`FDC9…` from `updates/` loaded against it, 512 threads), `settled.sh
apply` ended in "the settled setting", and `kunit-svcrtc.sh`
(`339ae275e4ed9`, suite `3B98DA7D24C2696AB55F4B4`) ran: **45 of 46
pass**, no kernel warning, the settled setting restored.
`rtc_e2e_pool_serv_ceiling` and `rtc_e2e_pool_grow_decay` pass:
`680f709896fa2` and `8f01273f6cefd` fixed them.  The log is
`/var/tmp/zc-run-logs/kunit-svcrtc-175/` (its `dmesg.sunrpc_svc_rtc`
holds the 01:22 run too, before this one); the 01:22 run's own record
is `kunit-svcrtc-175.run0122/`.

`rtc_real_send_full_resumed` still fails, and now names the reason:
24, `SVC_RTC_FB_PARTIAL`.  Over loopback one call's header came in
split, and the work item waited for the rest (`513e6b52b0d20`), which
the case, older than that wait, counts as a fallback.  It is not one
to a thread.

The sunrpc in build 546's `updates/` is now `AE79…`, with
`updates/`'s nfsd `FDC9…`; the one before, `AAC8…`, is in
`/var/tmp/zc-run-logs/updates-546-before-parked-fix/`.  The WRITE and
READ passes on it have not run.

`5e8022d8a3f4d` (KUnit tests) leaves `SVC_RTC_FB_PARTIAL` out of
`rtc_real_send_full_resumed`'s check.  Built into
`/var/tmp/zc-run-logs/sunrpc-parked-fix2/` (sunrpc `AE79…`, the
running one; suite `E1192433F929F389664F2C8`); `kunit-svcrtc.sh` loads
it.  Next (Mike: "fix case 41 and rerun, then the passes"):
`kunit-svcrtc.sh`, then `write-check.sh` and `read-check.sh` on
this sunrpc.

### 46 of 46, and the passes on sunrpc `AE79…` (22 November, 01:31 to 01:40)

`kunit-svcrtc.sh` (`4c5dcac74d5cf`, suite `E1192433F929F389664F2C8`):
**46 of 46 pass**, no kernel warning, the settled setting restored.
Then on sunrpc `AE79328B434B82A375A342A` (the parked-count fix) with
`updates/`'s nfsd `FDC9…`, the client on build 545's stack (sunrpc
`3CECD056E5F3BA0A42D7359`):

- WRITE pass `t2-r1388`: **77.84 GB/s**, PASS (38.82 + 39.02), no
  drive stepped down, no new kernel warning.
- READ pass `t2-r1389`: **83.28 GB/s**, PASS (41.58 + 41.69), no new
  kernel warning.

Next (Mike: "then run 3 IOPS passes, and another IOPS pass with
profiling so that we can select the next round"): round 174's
`iops.sh 1390` to 1392, then round 165's `profile-net.sh 1393` and
round 161's `profile-client.sh 1394`, as round 174 did.

### Three IOPS runs and the profiles on sunrpc `AE79…` (22 November, 01:40 to 02:01)

Round 174's `iops.sh` (`settled-iops.sh`, `nfs4k.sh`, iodepth 96,
nconnect 12), then round 165's `profile-net.sh` and round 161's
`profile-client.sh`, each in a run of its own.  No new kernel warning
in any; the settled setting after each.

| run | what | IOPS | a / b M | server µs a READ | client µs a READ | replies a pass |
|---|---|---|---|---|---|---|
| `t2-r1390` | IOPS | 3.44 M | 1.65 / 1.79 | 14.14 | 10.60 | 2.04 |
| `t2-r1391` | IOPS | 3.64 M | 1.83 / 1.81 | 13.19 | 10.42 | 2.67 |
| `t2-r1392` | IOPS | 3.54 M | 1.80 / 1.75 | 13.56 | 10.58 | 2.29 |
| `t2-r1393` | server profiled | 3.62 M | 1.90 / 1.72 | | | |
| `t2-r1394` | client profiled | 3.65 M | 1.82 / 1.83 | | | |

The spread is this round's on build 546 before (3.39 to 3.74 M,
`t2-r1335` to r1343): the parked-count fix costs nothing seen.

**The server (`t2-r1393`):** 16.38 µs a READ from samples (nfsd's CPUs
13.53, the rings' 2.85), against round 174's 15.91 (`t2-r1332`):
sunrpc (rtc, dispatch) 1.94, nfsd READ and XDR 1.83, TCP/IP send 1.70
(1.47 in `t2-r1332`), TCP/IP receive 1.61, RPC receive 1.58, softirq
(other) 1.47, xeu 1.20, block, NVMe and iomap 1.08, skb and page free
1.06, XFS 0.89 (1.21), auth and creds 0.63, fh_verify, export and DRC
0.61.  By path: RX on the nfsd CPU (`process_backlog`) 2.11, the
reply's TX 1.57, the call's socket read 0.94, TX completion 0.91, RX on
the ring CPU 0.88.

The top leaves on nfsd's CPUs: `handle_softirqs` 0.44, then
**`percpu_counter_add_batch` 0.31 µs a READ (2.3%)**, `_raw_spin_lock`
0.27, `_raw_spin_unlock_irq` 0.27, `arch_counter_get_cntpct` 0.25,
`down_read_trylock` 0.24 and `__up_read` 0.21 (the ilock), and
`xfs_iext_lookup_extent` 0.21.  `percpu_counter_add_batch`'s callers:
`nfsd_finish_read` 34% (nfsd's and the export's read bytes),
`svc_xprt_recv_call` 29%, `nfsd_cache_lookup` 13% (the DRC's nocache
count), `svc_rtc_after_process` 11% and `svc_rtc_unpark` 11% (the
pool's parked count, `1b95494477f45`).  On arm64 every call is a
`this_cpu_try_cmpxchg()` loop, about 40 ns each at some eight a READ.

**The client (`t2-r1394`):** 10.63 µs a READ (fio 2.67, kworkers 7.38),
against round 174's 10.58: sunrpc client 2.93, NFS client 1.43, TCP/IP
receive 1.11, TCP/IP send 1.01, scheduler 1.00, workqueue 0.73, mlx5
0.62.  Unchanged.

## Choosing round 176

The list first written here put the per-CPU counters first, which
round 171 had already taken up and Mike had turned down (20 November:
"Not worth it"); their share has not moved since (0.30 then, 0.31
now).  What is left, by what was done before:

| candidate | µs a READ | before |
|---|---|---|
| server: the LLC-miss profile (`ll_cache_miss_rd`): 140 LLC read misses and 320 L2 refills a READ, about 9 KB from memory for each 4 KiB READ, 30% of nfsd's cycles stalled on memory | (a look, not a change) | asked for in this round ("What stands out in the fast profiles"), not run: the KUnit suites came first |
| client: `nfs_fattr_init` and `nfs_pgheader_init` on fio's CPU | 0.43 | never a round; round 174 put it next after XFS's locks |
| server: XFS's ILOCK (an extent lookup under the fork's sequence counter) and IOLOCK (a direct read without `i_rwsem`) | 0.16 and 0.30 to 0.41 | this round kept only the `ili_lock` change (0.10); both judged large, the IOLOCK least likely upstream |
| server: the reply's TX, `tcp_sendmsg` | 1.57 | rounds 166 (autocorking 0 kept, the page copy dropped) and 172 (one sendmsg a drain pass, kept); 0.23 above round 174, not yet told from the spread between runs |
| server: RX on nfsd's CPU, `process_backlog` | 2.11 | rounds 165 and 166 (rings on nfsd's CPUs: +5.4 µs, dropped) |
| server: clock reads | 0.25 | round 134 (block `iostats` 0: no change) |
| server: per-CPU counters | 0.31 | round 171, not pursued (Mike: "Not worth it"); the rtc pool's parked count, 0.07 of it, has been per CPU since round 123 |
