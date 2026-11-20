# Handoff (20 November): the reboot into a kernel built at `5dff696`

Mike is rebooting tardis2 (server, aarch64 16 KiB) and the client
(106, x86_64) into new kernels.  The kernel basis of both is
`5dff696b2c0b545ee667c077303187f52df99964` ("round 164, the XID table
kept").  Mike also said the kernel is "synced through
`f999646b2c0b545ee667c077303187f52df99964`".  This tree has no such
object (as of 20 November, 07:30) and its last 34 hex digits are the
same as `5dff696`'s, so it may be a slip.  Step 1 settles it.

The job of the new session:

1. Bring both hosts up.
2. Work out what code the new kernels lack.
3. Build only that, and install it in `updates/` on each host.
4. Run the passes and an IOPS run, so the new boot has a known
   starting point.

Run nothing else until Mike says.

## Where it stands (20 November, 08:15): read this first

This supersedes steps 1 and 3 below.  Steps 2 and 4 still hold for the
server.

**The commit:**

- `f999646…` does not exist.
- Mike rebuilt `kernel-7.3/canary` on
  `origin/kernel-7.3/hs-7.3.3-16.canary` (`193e54d5f2918`), with
  rounds 165 to 168 cherry-picked on top.
- The tip and `origin/kernel-7.3/canary-WIP` (07:37) have the same
  code as `193e54d5f2918`: round 166's code commits are all reverted.
- Both hosts run **build 545**, `7.3.3-16.hs.545.canary`, built
  20 November at 04:38 UTC.

**The client is done (round 168):**

- It runs build 545.  Its `updates/` holds the tip's 17 NFS client
  modules (sunrpc `3CECD056E5F3BA0A42D7359`), built with
  `cbuild136.sh` in `/root/zc-ckern/T0474c66d0e5fc`.
- `settled.sh` audits the client at build 545, with
  `nconnect_percpu` N and `xprt_numa_map` N (Mike: "keep the
  settled.sh change").
- Its passes, with the server still on build 541:

  | Run | What | Result |
  |---|---|---|
  | `t2-r1273` | WRITE | 77.85 GB/s |
  | `t2-r1274` | READ | 83.06 GB/s |
  | `t2-r1275` | IOPS | 3.45 M, 14.10 µs server and 10.71 µs client CPU per READ |

**Build 545 vs the tip:**

- Seven of build 545's client modules have other srcversions than the
  tip's build: sunrpc, lockd, nfs, nfsv3, nfsv4, nfsidmap and
  nfs_localio.
- Their code is the same.  sunrpc's 3917 functions, lockd's 514 and
  nfs's 2152 have the same instruction counts, and the parameters and
  symbols are the same.  So the difference is text that is not code.
  The tip's modules stay in the client's `updates/` all the same.

**The server: expect nothing in `updates/`.**

- Build 545's aarch64 sunrpc has the same srcversion as the x86 one
  (`05B22055F4D6F32EBB42B89`), so it is the same source.  That source
  is code-identical to the tip on the client paths.
- The server-side differences between `5dff696` and the tip are the
  canary commits.  Build 545's changelog carries them, as it does the
  rtc fixes the old stack had (`cae2f2ea…` and `efe70d06…`'s
  subjects):
  - nfsd's `io_cache_write` modes that persist each direct WRITE;
  - the updated `stable_how`;
  - the NFSD_IO_DIRECT interlock;
  - the per-CPU transport choice.
- Build 545's nfsd is `23C5A706EC192748630B902`.  Its `updates/` is
  empty.  The old stack (`FF88…`, `78F2…`) is in build 541's
  `updates/` and does not load on build 545.

**Check after the boot, before the passes:**

1. Run `xeu-rig/build-svcstack.sh`, which builds for `uname -r`.
2. Compare each module with build 545's own, function by function:
   `objdump -d --no-show-raw-insn -r`, with addresses and constants
   masked, then each function's length joined by name, under
   `LC_ALL=C` sort.  This is how round 168 compared the client's.
3. Install the stack with `swap-sunrpc.sh STACK=…` only if code
   differs.
4. If the code is the same, run on build 545's own modules and record
   that.

**kmod-xsight Release 17 for build 545 is installed:**

- `kmod-16k-xsight-…545.canary-17`.  modinfo resolves `xeu` through
  `weak-updates/xsight/xeu.ko`, which no package owns.
- So `settled.sh`'s `xeu_release` may read "not from an RPM" instead
  of 17.  If it does, check that the module is Release 17's, then fix
  the lookup in `settled.sh` (new file, then `mv`).  Do not get past
  the BAD item by hand.

**Then:**

- The server's bring-up, step 2.
- `settled.sh apply`, which must end in "the settled setting".
- The WRITE and READ passes, and one IOPS run, as in step 4, against
  `t2-r1273` to r1275.
- The next run number is `t2-r1276`.

## The first boot into 545 (20 November, 08:35): port a dead

The server came up on build 545 (the default entry, up since 08:10).
Before `bringup.sh`, as `PORT-DEAD-AFTER-BOOT.md` step 0 asks, both
ports were pinged as the boot left them:

| Port | Ping | Frames received | Dropped | Sent | Neighbour |
|---|---|---|---|---|---|
| a, `enp161s0f0` to 192.168.1.106 | 0 of 3 | 79 | 143 | 23 | FAILED |
| b, `enp164s0f0` to 192.168.0.106 | 3 of 3 | | | | REACHABLE |

- The client's `ens3np0` (192.168.1.106) is up and cannot ping
  192.168.1.213 either, so this is not a fault at the client.
- `port_rx_fifo_tc0_packets` reads 0 on port a.
- The counters, `ip -s link`, the neighbours and dmesg are in
  `/var/tmp/zc-run-logs/t2-514-canary/port-dead/545-boot1/`.
- Nothing else was run: no `bringup.sh` (so kdump is not armed yet),
  no `settled.sh`, no build.
- xeu is kmod-xsight Release 17 for 545, resolving through
  `extra/xsight/xeu.ko` this boot (not `weak-updates/`), srcversion
  `4FE2E7FF217385CDB5D4BB2`, `num_rings` 4.  The server's `updates/`
  is empty.
- The client runs build 545 with the tip's 17 modules in `updates/`.

The host needs a hard power reset.  545 is the default entry, so there
is no one-shot to set again.  After the reset, start again at "Check
after the boot" above, pinging both ports before `bringup.sh`.

## The second boot into 545 (20 November, 08:45): both ports dead

After the power reset the server came up on build 545 again (up since
08:38).  Two things were found:

**The git tree was damaged by the reset.**

- The docs commit made at 08:35 for the first boot was being written
  when the power was cut.  Its commit object, the branch ref
  `kernel-7.3/canary` and `.git/index` were left at 0 bytes, so git
  called the branch broken.
- Its parent `f8fe2d31773d1` and the two edited files were intact.
- The ref was set back to `f8fe2d31773d1`, the index rebuilt with
  `git reset`, and the commit made again from `COMMIT_EDITMSG`.  The
  empty files are kept in `/var/tmp/zc-run-logs/git-crash-545-boot1/`.

**Both ports are dead before `bringup.sh`:**

| Port | Ping | Frames received | Dropped | Sent | Neighbour |
|---|---|---|---|---|---|
| a, `enp161s0f0` to 192.168.1.106 | 0 of 3 | 185 | 296 | 21 | FAILED |
| b, `enp164s0f0` to 192.168.0.106 | 0 of 3 | 39 | 95 | 20 | FAILED |

- The client (build 545, up 1:11, its 17 modules in `updates/`) has
  `ens3np0` and `ens6np0` up and its management address answers; it
  cannot ping the server on either port.
- `port_rx_fifo_tc0_packets` reads 0 on both.
- xeu is Release 17 from `extra/xsight/xeu.ko`, srcversion
  `4FE2E7FF217385CDB5D4BB2`, `num_rings` 4.  The server's `updates/`
  is empty.  `kexec_crash_loaded` reads 0 (no `bringup.sh` yet).
- Counters, `ip -s link`, the neighbours and dmesg are in
  `/var/tmp/zc-run-logs/t2-514-canary/port-dead/545-boot2/`.
- Nothing else was run.

The host needs another hard power reset.  After it, start again at
"Check after the boot" above, pinging both ports before `bringup.sh`.
Run `sync` after every commit on this host, so that a reset does not
catch one half written.

## The third boot into 545 (20 November, 08:52): both ports dead again

After the second power reset the server came up on build 545 (up
since 08:48).  The git tree came through intact this time.  Both
ports are dead before `bringup.sh`, as on the second boot:

| Port | Ping | Frames received | Dropped | Sent | Neighbour |
|---|---|---|---|---|---|
| a, `enp161s0f0` to 192.168.1.106 | 0 of 3 | 126 | 192 | 20 | INCOMPLETE |
| b, `enp164s0f0` to 192.168.0.106 | 0 of 3 | 103 | 128 | 20 | INCOMPLETE |

- The client (build 545, up 1:20) has `ens3np0` and `ens6np0` up
  and cannot ping 192.168.1.213 or 192.168.0.213.
- `port_rx_fifo_tc0_packets` reads 0 on both; ethtool reports the
  link detected, speed unknown.
- xeu is Release 17 from `extra/xsight/xeu.ko`, srcversion
  `4FE2E7FF217385CDB5D4BB2`, `num_rings` 4.  The server's `updates/`
  is empty.  `kexec_crash_loaded` reads 0 (no `bringup.sh` yet).
- Counters, `ip -s link`, the neighbours and dmesg are in
  `/var/tmp/zc-run-logs/t2-514-canary/port-dead/545-boot3/`.
- Nothing else was run.

Three boots into 545 have lost a port, two of them both.  Before it,
a dead port after a boot never lasted past the next power reset (one
case on 16 November took two).  Whether 545 or its xeu (Release 17
built for 545) has a part in it is Mike's to judge.  The host needs
another hard power reset; after it, start again at "Check after the
boot" above, pinging both ports before `bringup.sh`.

## What `5dff696` already carries

Everything kept up to round 164 is in `5dff696`:

- **Server:** the stack that ran in rounds 159 to 167 (sunrpc
  `FF8835E8473FBC55068D0B9`, nfsd `78F201D2B9A190D3A538FA9`).
  `cae2f2ea2e5b1` and `efe70d0679e89` are its last two code commits.
- **Client:** the stack in build 541's `updates/` (sunrpc
  `F55891CC4033B4C039DED19`).  That is round 136's reverts,
  `5555163d661a0` reverted, round 145's two fixes, round 149's
  round-robin array, and two more commits:
  - `4352483fa4691`, the idle timer (round 163);
  - `0e9aa447e911e`, the XID table (round 164).

Since `5dff696`, the code has not changed at the tip (`75a8db0070e11`,
20 November, 07:30).  Round 166 added three code commits and reverted
all three:

| Commit | Revert |
|---|---|
| `84ea4c641133b` | `1cabd649fc147` |
| `ec2a41be666d1` | `920f488ab09d6` |
| `147068e7c7643` | `9c2cb449c2460` |

The command below prints nothing:

    git diff --stat 5dff696b2c0b5 75a8db0070e11 -- . \
        ':!NFSD_TCP_WRITE_ZEROCOPY' ':!AGENTS.md'

So **if both kernels really are `5dff696`'s code, both `updates/` stay
empty**.  The rpm's own modules are the stack.  That also replaces
build 541's arrangement: the client's 17 modules in `updates/`, nfsd
not built.

## 1. Which commit the kernels carry

- On each host, run `uname -r`.  Then look at the rpm's changelog or
  the build's notes, and record the build number and commit it names.
- In the tree:

      git fetch origin
      git cat-file -t f999646b2c0b545ee667c077303187f52df99964

- **If it is a commit:**
  - Check that `5dff696` is its ancestor.
  - List its code since `5dff696`:

        git log --oneline 5dff696b2c0b5..f999646b2c0b5 -- . \
            ':!NFSD_TCP_WRITE_ZEROCOPY' ':!AGENTS.md'

    That is the work for steps 3 and 4.
  - Also diff it against the branch tip, in case Mike's build differs
    from this tree.
- **If it is not a commit:** ask Mike which commit he meant.  Until he
  answers, take `5dff696` as both the basis and the commit synced
  through, which means nothing to build.

Commit what was found (a docs commit) before doing anything else with
it.

## 2. Bring-up, before any build

**tardis2:**

- `xeu-rig/bringup.sh`.  It arms kdump first and copies the new
  kernel into `/var/lib/kdump/boot/` (SELinux refuses a symlink).
- Then `cat /sys/kernel/kexec_crash_loaded`, which must read 1.
- Ping both ports (`PORT-DEAD-AFTER-BOOT.md`).
- Mount the eight drives:

      mount -o noatime,lazytime /dev/nvmeNn1 /hs/nvmeN    # N = 0..7

- **xeu:** the new kernel needs kmod-xsight Release 17 built for it,
  with `num_rings=4` (`settled-iops.sh` holds it).  The old one is
  under the old kernel's `extra/xsight/`.
  - If the new kernel's rpm set has no `extra/xsight/xeu.ko`, run
    `xeu-rig/build-kmod.sh`.
  - Install it the way the rpm does, and tell Mike before you load it.
  - The audit's `xeu_release` must read 17.
- `./settled.sh apply` must end in "the settled setting".  Never get
  past a BAD item by hand.
- Commit the boot's outcome, kdump and pings included.

**Client** (`ssh` to 10.20.12.106, as `common.sh`'s `SSHC` does):

- `uname -r`.
- `ls /lib/modules/$(uname -r)/updates/`, which should be empty on a
  new kernel.
- The old stacks stay where they are:
  - build 541's `updates/`;
  - `/root/zc-ckern/updates-*` (the stacks before it);
  - `/root/zc-ckern/XT` (the XID-table build tree).

  Do not delete them.

## 3. If there is code after `5dff696`: build it

Build only what changed, against the **new** kernel's `-devel`.  The
rpm's other modules stay as they are.

**Server** (`net/sunrpc`, `fs/nfsd`, `fs/lockd`, `fs/nfs_common`):

| What changed | Build with |
|---|---|
| `net/sunrpc` only | `xeu-rig/build-sunrpc.sh` |
| nfsd only | `build-nfsd.sh` |
| `include/linux/sunrpc` | `build-svcstack.sh` (all eight modules, since the exports' versions move) |

- `build-svcstack.sh` checks every import against the exports and
  stops on a mismatch.
- Install with `swap-sunrpc.sh`:
  - `STACK=<out>/stack SUNRPC_KO=none` for a stack;
  - `SUNRPC_KO=` / `NFSD_KO=` for a single module.
- The swap drops every client connection, so do it with no run going.

**Client** (`net/sunrpc`, `fs/nfs`, `fs/lockd`, `fs/nfs_common`):

- Copy those directories and their headers from the commit to the
  client, as round 136's README describes ("The source, made with git
  plumbing").
- Build them with `/root/zc-ckern/cbuild136.sh <dir>` (its source is
  `FLAMEGRAPH/136-write-regression/cbuild136.sh`).  It builds against
  `uname -r`'s `-devel`, into `<dir>/root/lib/modules/...`.
  - **Its fixups at lines 13 to 25 are for build 541's tree:** the VFS's
    `mnt_idmap` and `nfs_ssc_register()`.  A kernel from this tree
    already matches these sources, so check whether the fixups still
    apply, or drop them, before trusting the build.
- Load them with `/root/zc-csunrpc/cswap131.sh` (its source is
  `FLAMEGRAPH/131-client-call-counts/cswap131.sh`).
- After the passes, and with Mike's word, copy them into
  `/lib/modules/$(uname -r)/updates/`, with `COMMIT` and `README`
  beside them, then run `depmod -a`.
- Client `updates/` changes need Mike's word.

**Anywhere else** (`net/core`, `net/ipv4`, mm, block, nvme, the
driver): it cannot go in `updates/`.  Tell Mike that the kernel needs
a rebuild.

The rules while building:

- tardis2's root disk (nvme8) is fragile and nearly full.  Build under
  `/var/tmp/zc-run-logs` (`$L`) or `/dev/shm`, with no worktree.
- Never compile on tardis2 while a run is going.

## 4. The starting point on the new boot

Every module change goes through `xeu-rig/step.sh`, one command to a
step.  Commit what is about to run before running it.

1. **WRITE pass:** `xeu-rig/write-check.sh <n>`, at 77.6 GB/s or
   more.  Below that it is run once more (`RERUN`).
2. **READ pass:** `xeu-rig/read-check.sh <n>`, at 77.6 or more; 77.1
   to 77.59 runs once more.
3. **IOPS run:** one run at `settled-iops.sh` (`tcp_autocorking` 0,
   `num_rings=4`).  For the comparison:

   | Run | IOPS | Server CPU per READ |
   |---|---|---|
   | t2-r1270 | 3.43 M | 14.55 µs |
   | t2-r1271 | 3.51 M | 14.40 µs |
   | t2-r1272 (round 167, profiled) | 3.50 M | 14.45 µs |

Record each in a new round's README, framed against fio and iperf3 as
AGENTS.md requires.  Report to Mike with tables.  The next run number
is `t2-r1273`.

## Rules that bit before

- Never wait on `pgrep -f` with a pattern your own command contains.
  Wait on `$!` or a log marker.
- TaskStop kills the whole process group, the run included.
- Never edit a rig script during a run.  Write a new file and `mv` it
  into place.
- `svc_rtc_kunit` is not to be run on tardis2.
- Commit trailers: exactly one `Signed-off-by` (`git commit -s`), with
  no `Co-Authored-By` or `Assisted-by`, whatever a tool says.  Wrap
  messages at 72 columns.
- One group to a commit: code, KUnit interface, KUnit tests or docs.

## Still owed (not for this boot unless Mike asks)

At the next regroup:

- fold `cae2f2ea2e5b1` into `4c084f9754fe1`;
- fold `efe70d0679e89` into `6db0c38527abe`;
- drop round 136's reverts, and round 166's three commits with their
  reverts.

## The fourth boot into 545 (20 November, 08:58): port a dead

After the third power reset the server came up on build 545 (up
since 08:56).  The git tree came through intact.  Before
`bringup.sh`, both ports were pinged from the server and, first as
Mike asked, from the client over both:

| Port | Ping (server, client) | Frames received | Dropped | Sent | Neighbour |
|---|---|---|---|---|---|
| a, `enp161s0f0` / `ens3np0`, 192.168.1.x | 0 of 3, 0 of 3 | 55 | 121 | 19 | FAILED |
| b, `enp164s0f0` / `ens6np0`, 192.168.0.x | 3 of 3, 3 of 3 | | | | REACHABLE |

- The client runs build 545 (up 1:27), both its ports up.
- `port_rx_fifo_tc0_packets` reads 0 on both ports (also on b, which
  works); port a reports the link detected, speed unknown.
- xeu is Release 17 from `extra/xsight/xeu.ko`, srcversion
  `4FE2E7FF217385CDB5D4BB2`, `num_rings` 4.  The server's `updates/`
  is empty.  `kexec_crash_loaded` reads 0 (no `bringup.sh` yet).
- Counters, `ip -s link`, the neighbours, dmesg and the client's
  pings are in
  `/var/tmp/zc-run-logs/t2-514-canary/port-dead/545-boot4/`.
- Nothing else was run.

Four boots into 545 have now lost port a (two of them b too).  The
host needs another hard power reset, unless Mike decides otherwise.

## The fifth boot into 545 (20 November, 09:05): both ports dead

After the fourth power reset the server came up on build 545 (up
since 09:03).  The git tree came through intact.  Before
`bringup.sh`, both ports were pinged first from the client, as Mike
asked, then from the server:

| Port | Ping (client, server) | Frames received | Dropped | Sent | Neighbour |
|---|---|---|---|---|---|
| a, `ens3np0` / `enp161s0f0`, 192.168.1.x | 0 of 3, 0 of 3 | 60 | 122 | 20 | FAILED |
| b, `ens6np0` / `enp164s0f0`, 192.168.0.x | 0 of 3, 0 of 3 | 35 | 65 | 20 | INCOMPLETE |

- The client runs build 545 (up 1:33), both its ports up.
- `port_rx_fifo_tc0_packets` reads 0 on both; both report the link
  detected, speed unknown.
- xeu is Release 17 from `extra/xsight/xeu.ko`, srcversion
  `4FE2E7FF217385CDB5D4BB2`, `num_rings` 4.  The server's `updates/`
  is empty.  `kexec_crash_loaded` reads 0 (no `bringup.sh` yet).
- Counters, `ip -s link`, the neighbours, dmesg and the client's
  pings are in
  `/var/tmp/zc-run-logs/t2-514-canary/port-dead/545-boot5/`.
- Nothing else was run.

Five boots into 545 have now lost port a, three of them b too.  The
host needs another hard power reset, unless Mike decides otherwise.

## The sixth boot into 545 (20 November, 16:50): both ports dead

After the fifth power reset the server came up on build 545 (up
since 09:10; first looked at 16:50, so it sat 7 h 40 min untouched).
The git tree came through intact.  Before `bringup.sh`, both ports
were pinged first from the client, then from the server:

| Port | Ping (client, server) | Frames received | Dropped | Sent | Neighbour |
|---|---|---|---|---|---|
| a, `ens3np0` / `enp161s0f0`, 192.168.1.x | 0 of 3, 0 of 3 | 93328 | 25413 | 31 | FAILED |
| b, `ens6np0` / `enp164s0f0`, 192.168.0.x | 0 of 3, 0 of 3 | 35481 | 10642 | 31 | INCOMPLETE |

- The client runs build 545 (up 9:19), both its ports up.
- The frame counts are larger than on the boots before only because
  this boot was left up for hours; the pattern is the same (frames
  arrive, about a quarter dropped, nothing answered).
- `port_rx_fifo_tc0_packets` reads 0 on both; both report the link
  detected, speed unknown.
- xeu is Release 17 from `extra/xsight/xeu.ko`, srcversion
  `4FE2E7FF217385CDB5D4BB2`, `num_rings` 4.  The server's `updates/`
  is empty.  `kexec_crash_loaded` reads 0 (no `bringup.sh` yet).
- Counters, `ip -s link`, `ethtool`, the neighbours, dmesg and the
  client's pings are in
  `/var/tmp/zc-run-logs/t2-514-canary/port-dead/545-boot6/`.
- Nothing else was run.

Six boots into 545 have now lost port a, four of them b too.  The
host needs another hard power reset, unless Mike decides otherwise.

## Back to build 541 (20 November, 16:55)

Mike: "please switch the kernel back to the previous kernel, I think
541.. lets see if that kernel works better".  The default entry is
now `ofp-rocky-7.3.3-16.hs.541.canary.el10.aarch64+16k.conf`
(`bootctl set-default`; it was 545's), so the next power reset boots
build 541 and keeps booting it.  545's entry is left in place.

- 541's xeu is Release 17 from its own `extra/xsight/xeu.ko`, with
  the same srcversion as 545's (`4FE2E7FF217385CDB5D4BB2`), so a
  difference between the two boots is the kernel's, not xeu's.
- 541's `updates/` still holds the old server stack (sunrpc
  `FF8835E8473FBC55068D0B9`, nfsd `78F201D2B9A190D3A538FA9`), which
  ran rounds 159 to 167, so that is what loads.
- The client stays on build 545 with the tip's modules in `updates/`.

After the reset, ping both ports from the client and the server
before `bringup.sh`, and record the outcome in
`PORT-DEAD-AFTER-BOOT.md` as for the boots above.

## Build 541 after the reset (20 November, 17:02): both ports up

The server came up on build 541 (up since 16:55).  Before
`bringup.sh`, both ports were pinged from the client and the server:

| Port | Ping (client, server) | Neighbour |
|---|---|---|
| a, `ens3np0` / `enp161s0f0`, 192.168.1.x | 3 of 3, 3 of 3 | REACHABLE |
| b, `ens6np0` / `enp164s0f0`, 192.168.0.x | 3 of 3, 3 of 3 | REACHABLE |

- xeu is Release 17 from 541's `extra/xsight/xeu.ko`, srcversion
  `4FE2E7FF217385CDB5D4BB2` (the same as 545's), `num_rings` 4.
- `port_rx_fifo_tc0_packets` reads 0 on both here too, so that
  counter says nothing about a dead port.
- `kexec_crash_loaded` already reads 1 before `bringup.sh`.
- `updates/` holds the old server stack (sunrpc `FF88…`, nfsd
  `78F2…`).  The client runs build 545 (up 9:30), the tip's 17
  modules in its `updates/`.
- Counters, `ip -s link`, `ethtool`, the neighbours, dmesg and the
  client's pings are in
  `/var/tmp/zc-run-logs/t2-514-canary/port-dead/541-boot1/`.

So six boots of 545 lost a port and the first of 541 after them did
not, with the same xeu.  Next: `bringup.sh`, `settled.sh apply`, then
the passes and the IOPS run from `t2-r1276`.

## Why 545 loses its ports (20 November, 17:30): nothing in the code

Mike asked whether anything between `5dff696` (all the code build
541 runs, with its `updates/`) and the tip (build 545) could explain
the dead ports.  Nothing found does.

**The code.**  `git diff --stat 5dff696b2c0b5 HEAD`, docs excluded,
is 38 files:

- the NFS client: sunrpc's transport choice (`xprtmultipath.c`, +433
  lines), `xprt_queue_work()` in `xprtsock.c`, xprtrdma's completion
  vector;
- nfsd: the `io_cache_write` modes, `stable_how`, the NFSD_IO_DIRECT
  interlock;
- fcntl's open flags, a selftest removed, the changelog and two KUnit
  configs (`=m`).

Nothing in `drivers/`, `net/core`, `net/ipv4`, PCI, arch, mm or the
IOMMU.  None of it runs before a port answers ARP.  xeu is out of tree
and has the same srcversion (`4FE2E7FF217385CDB5D4BB2`) on both.

**The built kernels, on tardis2:**

| | 541 against 545 |
|---|---|
| `.config` | the same but the build salt and the two KUnit modules |
| boot entry options | the same (`console=ttyAMA0 rodata=noalias crashkernel=1G`) |
| dmesg, 545-boot6 (dead) against 541-boot1 (good) | the same line for line with times and hex masked; xeu probes, enables and renames both devices at the same points; only nvme's probe order moves |
| `ethtool -S` | no counter is 0 on the good boot and nonzero on every dead one, or the other way |
| initrd | 545's adds `nf_tables`, `nfs_dio`, `binfmt_misc` and a stray depmod file for 541's drbd; none loads at boot, and nftables is disabled |

**The history.**  Dead ports are older than 545
(`PORT-DEAD-AFTER-BOOT.md`): most new kernels lost a port on their
first boot (the 514 A/B kernel, held-mark, 519, 522, 534 with
pseudo-NMI), and so did boots after a crash.  514, 522 and 534 lost
one on later boots too.  Until 545 a power reset or two always
brought both back.  So 545 is the worst run of the same fault, not a
new one: six resets in a row, four with both ports dead.  One good
boot of 541 does not show 541 is better.

**Every dead boot looks the same:** the link is detected, frames reach
the rings with good checksums, about a quarter are dropped (the good
boot drops a share too), a few are sent, and ARP never resolves either
way.

## The next boot into 545: triage before the power reset

If 545 is booted again and a port is dead, run these before
`bringup.sh` and before the reset, saving the output in
`port-dead/545-bootN/` as for the boots above.  They split receive
from transmit.

1. **Capture both ends at once** while the client pings the server
   over the dead port (port a shown; for b use `enp164s0f0`,
   `ens6np0`, 192.168.0.x):

       # server
       timeout 20 tcpdump -eni enp161s0f0 -c 200 'arp or icmp' \
           > $D/tcpdump-a-server.txt 2>&1 &
       # client, through $SSHC
       timeout 20 tcpdump -eni ens3np0 -c 200 'arp or icmp' \
           > /root/tcpdump-a-client.txt 2>&1 &
       ping -c10 -I ens3np0 192.168.1.213    # on the client

   Then copy the client's file into `$D`.  Read it as:
   - the client's ARP requests are not in the server's capture:
     receive is broken (the card or the ring does not hand them up);
   - they are, the server's replies are in its capture and not in
     the client's: transmit is broken;
   - they are and the server does not reply: the host's stack
     (`ip addr`, `arp_ignore`, `rp_filter`, the neighbour table).
2. **What the 25% dropped frames are:** `tcpdump -eni enp161s0f0
   -c 100 not arp and not icmp`, to see whether the frames received
   are the client's or something else on the wire (LLDP, IPv6).
3. **The client's counters** on the dead port before and after the
   ping: `ip -s link show ens3np0` and `ethtool -S ens3np0`, to see
   whether the server's 20 or 30 frames sent ever arrive.
4. **The rest, as before:** `ip -s link`, `ethtool`, `ethtool -S`,
   `ip neigh`, dmesg.  Do not run `bringup.sh`, reload `xeu` or rescan
   PCI on that boot unless Mike asks; on 7 November none of those
   brought a port back.

Also worth Mike's call: a few power resets of 541, recorded the same
way, to see whether 541 really boots better or this was luck.

## Back to build 545 (20 November, 17:40)

Mike: "please configure 545 to be the kernel now and I'll power
cycle".  Round 169 ran on 541 first: WRITE 77.87, READ 82.45, IOPS
3.30 and 3.43 M (`t2-r1276` to r1279).  The default entry is now
`ofp-rocky-7.3.3-16.hs.545.canary.el10.aarch64+16k.conf` again
(`bootctl set-default`); 541's entry is left in place.

After the power cycle:

1. Ping both ports from the client and the server before
   `bringup.sh`.
2. **If a port is dead,** run "The next boot into 545: triage before
   the power reset" above before anything else, and save it in
   `port-dead/545-boot7/`.
3. **If both answer,** carry on from "Check after the boot, before
   the passes" at the top: `bringup.sh 32768 256`, `settled.sh
   apply` (watch `xeu_release`), the stack comparison with
   `build-svcstack.sh`, then the passes.  545's `updates/` is empty.
   The next run number is `t2-r1280`.

## The seventh boot into 545 (20 November, 17:48): both ports up

The server came up on build 545 (up since 17:47).  Before
`bringup.sh`, both ports were pinged from the client and the server:

| Port | Ping (client, server) | Neighbour |
|---|---|---|
| a, `ens3np0` / `enp161s0f0`, 192.168.1.x | 3 of 3, 3 of 3 | REACHABLE |
| b, `ens6np0` / `enp164s0f0`, 192.168.0.x | 3 of 3, 3 of 3 | REACHABLE |

- xeu is Release 17 from `extra/xsight/xeu.ko`, srcversion
  `4FE2E7FF217385CDB5D4BB2`, `num_rings` 4.  `updates/` is empty.
  `kexec_crash_loaded` reads 0 (no `bringup.sh` yet).
- The client runs build 545 (up 10:17), the tip's 17 modules in its
  `updates/`.
- Counters, `ip -s link`, `ethtool`, the neighbours, dmesg and the
  client's pings are in
  `/var/tmp/zc-run-logs/t2-514-canary/port-dead/545-boot7/`.

So 545 can boot with both ports: six dead boots in a row, then 541's
good one, then this.  That fits "the worst run of the same fault"
above better than a fault of 545's own.  Next: `bringup.sh 32768
256`, `settled.sh apply`, the stack comparison, then the passes from
`t2-r1280`.
