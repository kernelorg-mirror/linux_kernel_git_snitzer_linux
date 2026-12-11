# Handoff (24 November): tardis2's reboot into the gitlab kernel with the rx_loan copy counters

Mike built a kernel on gitlab with the receive region's copy counters
(FLAMEGRAPH round 180's `605737aaa7b73` "net: rx_loan: count a unit's
copies to one counter" and `8df8d481cef33`, its KUnit test) and is
installing it on tardis2 (server, aarch64 16 KiB) after round 182
(Mike: "I will install the gitlab kernel once you've finished off
182").  The client (106) is not rebooted and keeps its `updates/` as
`AGENTS.md` says.

## What the kernel carries, and what it does not

`CONFIG_RX_LOAN` is `bool`: the copy counters are in vmlinux, so only
this kernel tests them.  **Built from `9677f79cfb4c2`** (Mike, 24
November; "round 181, 256 dropped, WRITEs at 128", round 182 not yet
begun): it carries the copy counters, round 180's `rq_stime` and both
reverts, and none of round 182's commits.  Its own sunrpc is 5C3E's
source and its nfsd 3B32's, neither changed between them and that
commit; between it and round 182's `69663cadec80c`, `include/` differs
only in `include/linux/sunrpc/svc_xprt.h`, so build-svcstack.sh builds
round 182's stack against it as it stands.  On this kernel the
rpm's sunrpc and nfsd are therefore the baseline that step 3's stack
replaces.  The order on `kernel-7.3/canary`:

| commit | what | in the kernel if built from |
|---|---|---|
| `eeec02ae6659b` | round 180's `rq_stime` (kept) | `8df8d481cef33` or later |
| `605737aaa7b73`, `8df8d481cef33` | the rx_loan copy counters | `8df8d481cef33` or later |
| `7c7443b137f27`, `e57fe55efa679` | round 180's reverts of the two parked-count commits | `e57fe55efa679` or later |
| `52c001572229d`, `b405fb48c42fa`, `69663cadec80c` | round 182's shard and count commits | `69663cadec80c` or later |

Built from `8df8d481cef33`, the kernel's own sunrpc carries the two
parked-count commits Mike dropped and none of round 182's.  Either way
the sunrpc that runs is the one put in `updates/` (step 3): **Mike, 24
November: "and yes, I need you to apply 182's changes to this new
gitlab kernel in updates/".**  `updates/` is per kernel, so build 546's
BEBF stack does not load on it; it is rebuilt against this kernel.

## The boot, in order

Each step's outcome committed before the next (AGENTS.md: a crash takes
the session with it).

1. **The boot's checks** (AGENTS.md): kdump armed (`bringup.sh` does it
   first and makes the copy in `/var/lib/kdump/boot/`), both ports
   pinged (`PORT-DEAD-AFTER-BOOT.md` if one is dead), `bringup.sh`, the
   drives mounted `noatime,lazytime`, `settled.sh apply` ending in "the
   settled setting".  `df -h /` (4 GB free before the install).
2. **The kernel's checks:** `uname -r` is the new build; `/proc/kallsyms`
   has `rx_loan_copies_lock` and `rx_loan_copies_owners` (data symbols,
   `CONFIG_KALLSYMS_ALL=y`; build 546 has `rx_loan_copies` and neither of
   them): if they are missing, the kernel lacks `605737aaa7b73`: say so
   and stop.  The new kernel's `updates/` is empty;
   `/lib/modules/$(uname -r)/build/Module.symvers` is there (the -devel
   package, which step 3 needs).
3. **Round 182's stack into `updates/`:** `xeu-rig/build-svcstack.sh
   /var/tmp/zc-run-logs/svcstack-<build>-182` from the tip (sunrpc is
   5C3E's source with round 182's commits, nfsd 3B32's, both unchanged
   since BEBF was built; check `git log 69663cadec80c..HEAD -- net/sunrpc
   include/linux/sunrpc fs/nfsd fs/lockd fs/nfs_common` names nothing,
   and that `git diff <the kernel's commit> HEAD -- include` names only
   `include/linux/sunrpc`).  Every module's imports at their version,
   no warning; then the objects removed (`df -h /`).  Install with
   `STACK=<dir>/stack SUNRPC_KO=none ./swap-sunrpc.sh` (no client
   connected), `settled.sh apply`, and check
   `/sys/module/sunrpc/srcversion` is the new build's and
   `svc_reply_recycle` reads 128.  Record the srcversions here and in
   AGENTS.md's `updates/` paragraph.
4. **The passes:** `write-check.sh` and `read-check.sh` (marks 77.6
   GB/s each; READ with each drive's rate and the rings, as round 181:
   a slow pass has the drives at 10.0 and the rings near 27 to 30%).
5. **IOPS and the copy counters' cost:** round 175's `profile-place.sh
   <n> 1` (with `RTC_SNAP=1`) at settled-iops, two runs.  Against them:
   - `rx_loan_copies_count` in `leaf-nfsd.txt` and `parked-cycles.txt`'s
     neighbours, against round 179's t2-r1513: **0.069 us a READ**, 4
     `this_cpu` adds on two lines (round 179's README, "t2-r1513").
   - Round 182's parked.awk on the cycles record
     (`FLAMEGRAPH/182-parked-count/parked.awk`): the shard and the count
     as on build 546 with BEBF, about 0.077 us a READ.
   - Build 546 with BEBF: 3.83 M IOPS at 12.71 us of the server's CPU a
     READ (t2-r1560 to r1566).
6. **The rx_loan KUnit suite** (`rx_loan_kunit`, from the kernel's own
   rpm) only if Mike asks; `8df8d481cef33`'s copies case is its new one.

## To go back

Build 546 stays installed with the BEBF stack in its `updates/`
(`/var/tmp/zc-run-logs/svcstack-182-parked/stack`; 5C3E and 3B32 in
`/var/tmp/zc-run-logs/kunit-svcrtc-182/stackA/`): boot it as before.

## The boots

(Each boot's outcome, good or not, recorded here.)

### First boot (24 November, 05:08): port a dead

`uname -r` is `7.3.3-16.hs.550.canary.el10.aarch64+16k` (build 550),
the default entry.  `bringup.sh 32768 256` armed kdump
(`kexec_crash_loaded` 1, `crashkernel=1G`), mounted the eight drives
`noatime,lazytime` and set the region and both ports; `settled.sh
apply` ends in "the settled setting" (`svc_reply_recycle` 128, no NFS
connection).  `df -h /`: 11 GB free.

**Port a (`enp161s0f0`) is dead after boot**, as in
`PORT-DEAD-AFTER-BOOT.md`: 0 frames received, 11 dropped, 12 sent, the
neighbour FAILED, `port_rx_fifo_tc0_packets` 0; the client's
`ens3np0` is up and pings nothing, its `ens6np0` pings port b, which
answers 3 of 3.  Counters, dmesg and the client's pings are in
`/var/tmp/zc-run-logs/t2-514-canary/port-dead/550-boot1/`.  Nothing
tried on the port; it needs a power reset before step 4.

The kernel's checks (step 2) pass: `/proc/kallsyms` has
`rx_loan_copies_lock` and `rx_loan_copies_owners`, `updates/` is
empty, and `build/Module.symvers` is there.  The source tree is
Mike's reset to `origin/kernel-7.3/hs-7.3.3-16.canary` with the docs
picked on top, so neither `9677f79cfb4c2` nor `69663cadec80c` is an
ancestor of it; `git diff 69663cadec80c HEAD -- net/sunrpc include
fs/nfsd fs/lockd fs/nfs_common` is empty, and `git diff 9677f79cfb4c2
HEAD -- include` names only `include/linux/sunrpc/svc_xprt.h`.  So
step 3 builds round 182's stack from the tree as it stands, before
the power reset: `updates/` is on disk and loads on the next boot.

**Step 3 done (05:30):** `build-svcstack.sh
/var/tmp/zc-run-logs/svcstack-550-182`: every module's imports at
their version, 289 of sunrpc's 469 exports at another version than
the rpm's (as with BEBF on build 546), no warning but the compiler's
("differs from the one used to build the kernel").  `build-sunrpc.sh`
says `cannot stat include/trace/events/sunrpc_base.h`: that header
was moved by `247c01ff5f8d6` ("trace: Relocate event helper files")
and nothing in sunrpc includes it, so it does no harm.  Installed
with `step.sh … swap-stack env STACK=…/stack SUNRPC_KO=none
./swap-sunrpc.sh`, no client connected; `settled.sh apply` ends in
"the settled setting".  Running, and in `updates/`, from the same
source as build 546's BEBF stack and so with the same srcversions:

| module | srcversion |
|---|---|
| sunrpc | `BEBFD8311197657450651EA` (the rpm's was `EC55BCF541F2FEC53CA296A`) |
| nfsd | `3B322B07C681FF4DDC51542` |
| lockd | `E80CADD7B3A4CF927760A78` |
| auth_rpcgss | `E0682A5616FE286FFD75DAF` |
| rpcsec_gss_krb5 | `3050D302B439EC03AA9C5C6` |
| rpcrdma | `F915AB7080D380B493178C2` |
| nfs_acl | `25945CDF59701618173D63E` |
| nfs_localio | `1F71C2477F2C9E0029BA773` |

`svc_reply_recycle` reads 128.  Objects removed (195 MB left in the
directory; `df -h /` 11 GB free).  Next: the power reset for port a,
then step 1's checks again and step 4's passes.

### Second boot (24 November, 05:24): both ports dead

After the power reset for the first boot.  `uname -r` is build 550
again, `kexec_crash_loaded` 1, and `updates/` holds step 3's stack of
eight.  `df -h /`: 11 GB free.

**Both ports are dead before `bringup.sh`**, as in
`PORT-DEAD-AFTER-BOOT.md`: port a 75 frames received, 135 dropped, 23
sent; port b 35 received, 64 dropped, 23 sent; both neighbours FAILED,
`port_rx_fifo_tc0_packets` 0 on both.  tcpdump on port b saw nothing
while the client pinged it.  The client (up 3 days, build 545) has
`ens3np0` and `ens6np0` up and pings neither of the server's ports.
Counters, dmesg and the client's pings are in
`/var/tmp/zc-run-logs/t2-514-canary/port-dead/550-boot2/`.  Nothing
was tried on the ports and `bringup.sh` was not run.  It needs another
power reset before step 4.

### Third boot (24 November, 05:59): both ports up

After the second power reset.  `uname -r` is build 550,
`kexec_crash_loaded` 1, `updates/` holds step 3's stack of eight.
`df -h /`: 11 GB free.  **Both ports answer before `bringup.sh`**:
the server pings 192.168.1.106 on port a and 192.168.0.106 on port b,
3 of 3 each, both neighbours REACHABLE, and the client pings
192.168.1.213 and 192.168.0.213, 3 of 3 each, with no NFS
connection.  `bringup.sh 32768 256` armed kdump, mounted the eight
drives `noatime,lazytime` and set the region and both ports;
`settled.sh apply` ends in "the settled setting".  Running sunrpc
BEBF and nfsd 3B32, `svc_reply_recycle` 128, `rx_loan_copies_lock`
in `/proc/kallsyms`; both ports ping again after `bringup.sh`.

Next (Mike, 24 November: "please run 1 IOPS run, then a WRITE and a
READ pass, then 2 more IOPS runs"):
`FLAMEGRAPH/183-rxloan-550/seq.sh`, t2-r1571 IOPS, r1572 the WRITE
pass, r1573 the READ pass, r1574 and r1575 IOPS.
