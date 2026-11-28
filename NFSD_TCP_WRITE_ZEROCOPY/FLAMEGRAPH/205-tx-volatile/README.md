# Round 205: the TX idea, a reply's pages freed when the NIC has sent them

Mike and David Flynn, 27 November: "be as aggressive as possible about
invalidating TX buffers (the moment they are sent and don't wait to see
if retransmits are needed ...), if there is loss then you re-read.
Reuse that buffer in LIFO at that point."  Then: "I want to fully
explore 'the TX idea'" (stages 0 to 2 of the plan below).

Today a reply's pages are spliced into TCP (`MSG_SPLICE_PAGES`), which
holds them until the client acknowledges them; `svc_reply_recycle`
(128, round 181) then keeps them on a per-CPU FIFO until their count
is back to the FIFO's one reference.  xeu frees a sent skb only from
its TX completion ring (`xeu_tx_poll()`, `napi_consume_skb()`,
`xeu_drv.c:971`), so `tcp_wfree()` on TCP's sent clone runs once the
NIC has read the bytes (round 104 found the same for spliced and
zero-copy skbs).

What the earlier rounds say:
- **Round 181**: READ passes at `svc_reply_recycle` 0 (the page
  allocator's per-CPU lists, last in first out) read 82.09 and 82.11,
  at the FIFO of 128 82.21 and 82.45: the order of reuse at the ACK does
  not move the rate.
- **Round 193/194**: a reply's page is 357 us old at its transmit
  completion, against the system cache's ~360 us turnover, and "a
  quicker recycle cannot beat that by much".
- **Round 104**: in its zero-copy recycle the NIC drained reused pages
  five times slower (127 against 25 us); why was not found (not the
  SMMU: none is registered).
- **Retransmits** are 0 to 3 in an IOPS run and 0 to 150 in a READ
  pass at the 1.25 MiB bound (rounds 199, 201).

The plan: stage 0 measures what freeing at transmit completion would
take out, with no change; stage 1 frees a reply's pages onto a LIFO
when the NIC has read past them, with TCP's retransmit of such data
resetting the connection (the client resends; READs are idempotent);
stage 2 re-reads the data for a retransmit instead of resetting.

## Stage 0

[stage0.sh](stage0.sh) `1761 1762`: round 186's framed READ pass
(`frame.sh`) and [txack.bt](txack.bt) from the load's 28th second for
5 s, after the frame's window, on the server's NFS sockets:
`tcp_wfree()` gives the highest sequence the NIC has finished with; at
each `tcp_ack()` return, that less `snd_una` is what TCP holds only for
a retransmit (the freeable bytes); for one segment a socket at a time,
the time from its transmit completion to the ACK that covers it; and
every retransmit.  [stage0-read.sh](stage0-read.sh) reads it.

t2-r1761's trace is withdrawn: by `tcp_wfree()` the IP layer has
written over the clone's control block, and its sequences were garbage.
The trace takes them from the clone's TCP header since
(`4dc9ccb725075`).

## Stage 0's result: about 3 to 5 MB, freed some 80 us sooner

Both passes PASS with no new kernel warning, the settled setting before
and after.

| run | GB/s | DMA | server memory | a byte sent | cache fills | below TCP a socket | Send-Q a socket (not sent) | drives' reads in flight |
|---|---|---|---|---|---|---|---|---|
| local fio alone (contrast-c1) | 104.58 | 104.6 | 103.9 | | 106.3 | | | up to 64 |
| iperf3 `-Z` alone (contrast-c2) | (wire 98.31) | 98.3 | 97.6 | 0.99 | 7.0 | | | |
| t2-r1742 (settled, round 201) | 82.19 | 164.4 | 96.7 | 1.18 | 94.6 | 0.09 MB | 0.35 MB (0.17) | 13.2 |
| t2-r1761 | 81.51 | 163.0 | 92.9 | 1.14 | 94.0 | 0.08 MB | 0.35 MB (0.21) | 13.9 |
| t2-r1762 | 81.34 | 162.7 | 98.7 | 1.21 | 94.0 | 0.08 MB | 0.38 MB (0.21) | 14.0 |

t2-r1762's trace, 32 sockets, no retransmit:

| a socket, at each ACK | MB |
|---|---|
| sent, not yet acknowledged (`snd_nxt - snd_una`) | 0.25 |
| of it, the NIC has finished with (freeable) | **0.16** |
| of it, still below TCP (qdisc and NIC) | 0.09 |
| not yet sent (`write_seq - snd_nxt`) | 0.10 |

- **Freeable: 0.16 MB a socket, 5.2 MB over the 32**, at the ACKs; the
  frame's samples, which are by time and not at ACKs, give 0.38 - 0.21
  - 0.08 = 0.09 MB a socket, 2.9 MB.  So stage 1 would take **about 3
  to 5 MB** out of the ~37 MB in flight (26 on the drives, 11 in the
  sockets).
- **The NIC's completion to the ACK: median 64 to 128 us**: 1.54 M
  segments followed, 45% within 64 us, 81% within 128, 99.6% within
  256.  Freed at its completion, a page would come back some 80 us
  sooner than at the ACK, against its 357 us age at completion.
- **No retransmit** in either pass's 5 s.

Two figures of the trace are not used: its mean completion to ACK
(1,147 samples read a start time not yet written, about the host's
uptime; fixed in txack.bt since), and its bytes the NIC finished with
(97.6 GB/s for an 81.3 GB/s pass, 1.72 M completions a second of 55
KiB; not yet understood, and neither ratio above depends on it).

What stage 0 says for stage 1: freeing at completion would bring the
bytes in flight from about 37 MB to 32 to 34, about the system cache's
32 MiB, and a page back about 80 us sooner.  By round 194's count that
alone does not make a reused page's lines still cached when the next
READ's drive writes them (its age then is its 357 us at completion and
the next READ's ~300 us at the drive).  Whether the smaller footprint
moves the write-backs is for stage 1's passes and the memory columns
to show.

## Stage 1: the commits (Mike, 27 November: "write stage 1's commits and verify they build.  Then I will build a new kernel using tip of the tree on gitlab")

Four commits at the tip of `kernel-7.3/canary`, code then KUnit
interface then KUnit tests:

| commit | group | what |
|---|---|---|
| `754c5078c5026` tcp: let a socket's owner reuse the pages of data the device has sent | code | `tcp_sock_set_tx_volatile()`; `tcp_wfree()` moves `tx_done_seq` past each sent clone (its sequence from its TCP header); `tcp_tx_done_seq()`; `__tcp_retransmit_skb()` resets the connection instead of retransmitting data before it (`TCPTxVolatileLost` in `/proc/net/netstat`) |
| `5b1132cd369d7` SUNRPC: Reuse a sent reply's pages once the device has sent them | code | `sunrpc.svc_reply_tx_volatile` (default N, read as a connection is accepted); each rtc connection's ring of sent pages tagged with `write_seq`; at each release the ring's pages `tcp_tx_done_seq()` has passed go to the CPU's LIFO; a reply's pages are filled from it newest first, before the FIFO; `svc_reply_tx_volatile_stats` |
| `034e475884de4` SUNRPC: expose the reply LIFO's take for the KUnit suites | KUnit interface | `svc_reply_recycle_take_lifo()` |
| `2cdc27dfa5e02` SUNRPC: test the reply recycle's LIFO | KUnit tests | five cases in `sunrpc_reply_recycle` |

How it fits together:
- **Only new connections**: the parameter is read when a connection is
  accepted, so set it before the client mounts.  It needs
  `svc_reply_recycle` above 0 (settled 128): the LIFO is held to the
  same limit.  At N nothing changes; the TCP side costs one
  `READ_ONCE()` in `tcp_wfree()` and in a retransmit.
- **The tag**: a reply is released after its send, so the socket's
  `write_seq` at its release is past all of it.  A page is reused once
  `tcp_tx_done_seq()` (the device's completions, or `snd_una`) passes
  its tag.
- **Where TCP reads sent data again**: every retransmit goes through
  `__tcp_retransmit_skb()` (the RTO, fast retransmit, RACK, the tail
  loss probe, `tcp_collapse_retrans()` inside it), and the check there
  comes before any of it; SACK's shifts and `tcp_fragment()` move frag
  references without reading them; the MTU probe and the zero-window
  probe use unsent data.  A packet tap (tcpdump) on the port may show a
  reused page's new bytes for a segment it captured.
- **A drop before the device** (qdisc or driver) also runs
  `tcp_wfree()`: its pages may be reused and its retransmit resets.
- **Not in it**: stage 2's re-read; a reset is the loss path.

Verified (27 November): objects built from each commit in turn at 16
KiB with tardis2's config and `CONFIG_WERROR=y`, `net/ipv4/`,
`net/sunrpc/` (its KUnit suites as modules), `fs/nfsd/`, `fs/lockd/`,
`fs/nfs/`, `fs/nfs_common/`, `net/core/`, `net/ipv6/`: no error and no
warning; the tip also with `CONFIG_KUNIT=n`.  checkpatch: clean.
Objects only, no debug info, no link.  Nothing has run.

## Stage 1: after the boot into Mike's kernel from the tip

**The kernel is build 552** (`7.3.3-16.hs.552.canary.el10.aarch64+16k`,
entry `ofp-rocky-7.3.3-16.hs.552.canary.el10.aarch64+16k.conf`),
installed 27 November about 20:45 and booted by Mike right after.  At
the reboot: the settled setting has RFS off (round 206); build 552's
`updates/` is empty, so its own sunrpc, with the change, loads; build
550 stays installed with the EF5C stack in its `updates/`.  Before it,
root was cleared to 14 GB free (build objects in `/var/tmp/zc-run-logs`
and the old repos' dnf caches); `/root/nvme0-backup-2026-10-17` (13 GB)
is left for Mike.  The next free run is t2-r1777.  After stage 1:
round 208 on the client (round 207's README, "What comes next").

Mike pushed the tip to gitlab as `kernel-7.3/canary-WIP7` (27
November, `776d31d1dc937`, the four commits above and this README) to
build the kernel from it.

1. The boot's checks (kdump armed, both ports pinged, `settled.sh
   apply`), and which sunrpc loads: the kernel's own carries the
   change; a stack in `updates/` built before it does not.
2. The suite: `sunrpc_reply_recycle`, 14 cases.
3. **Integrity first**, at Y: a READ of files written with fio's
   verify headers (`verify=crc32c`), once clean and once with loss
   forced on the server's ports (netem, a fraction of a percent, a few
   seconds): `TCPTxVolatileLost` above 0, the client reconnecting, and
   no verify error.
4. **The A/B**, N and Y in turns, framed READ passes (`frame.sh`) with
   `TCPTxVolatileLost` and `svc_reply_tx_volatile_stats` beside the
   memory and cache columns; the WRITE pass and an IOPS run at Y.

### First boot (27 November, 21:04): port b dead

Before `bringup.sh`, port a answers 3 of 3 both ways and **port b
receives nothing** (43 frames, 82 dropped, 21 sent, neighbour
INCOMPLETE; tcpdump on it saw nothing while the client pinged it), as
in `PORT-DEAD-AFTER-BOOT.md`.  kdump was not yet armed (the service
had failed at boot; `bringup.sh` arms it).  `updates/` is empty and
sunrpc is `85CEBC69F9D9B2FC91634A0`, with `svc_reply_tx_volatile`.
Nothing was run; Mike power-reset the host at 21:10.  Build 552 is the
default entry, so no one-shot was needed.

### Second boot (27 November, 21:14): port a dead

After the power reset, before `bringup.sh`, **port b answers 3 of 3**
and **port a receives nothing**: the server's ping of 192.168.1.106
and the client's of 192.168.1.213 both 0 of 3, port a's counters 51
received, 111 dropped, 22 sent, carrier 1, neighbour FAILED, as in
`PORT-DEAD-AFTER-BOOT.md`.  The client (build 545) had nothing
mounted.  Nothing was run; Mike power-reset the host at 21:25.

### Third boot (27 November, 21:31): both ports up

After the power reset of 21:25, before `bringup.sh`, **both ports
answer 3 of 3** from the server and from the client (build 545,
nothing mounted), both neighbours REACHABLE.  `bringup.sh 32768 256`
armed kdump (`kexec_crash_loaded` 1) and mapped both NICs; `settled.sh
apply` ends in "the settled setting", and both ports answer 3 of 3
again after it.  `updates/` is empty: sunrpc is the kernel's own,
`85CEBC69F9D9B2FC91634A0`, with `svc_reply_tx_volatile` N and
`svc_reply_recycle` 128; nfsd `547ADA7380725CDB5229F06`.  Root has 12 GB
free.

Step 2, the suite: `kunit-205.sh` (round 178's `kunit-recycle.sh`
without its stack, since the suite is build 552's own in `internal/`),
every step through `step.sh`, its record in
`/var/tmp/zc-run-logs/kunit-recycle-205/`.


**The suite: `sunrpc_reply_recycle` 14 of 14 pass** (21:34), the
five LIFO cases among them, no kernel warning from the first step to
the last; sunrpc 85CE and nfsd 547A loaded again after it and the
settled setting audits clean (`/var/tmp/zc-run-logs/kunit-recycle-205.log`).

Step 3, integrity: `stage1-verify.sh 1777` (t2-r1777).  Y set before
the client mounts; both ports, all eight drives, NFSv3 at nconnect 16
and rsize 256 KiB; fio writes 2 GiB a job, four jobs a mount, with
crc32c verify headers, then reads them back with `verify_only` (ten
loops) once clean and once with netem dropping 0.05% of the server's
transmits on both ports for 5 s (from 3 s in).  It passes with no
verify error, `TCPTxVolatileLost` above 0 in the lossy read, the
client's connect counts up, and no new kernel warning; then N again
and the settled qdisc back.

### Step 3: integrity holds (t2-r1777)

`/var/tmp/zc-run-logs/t2-r1777/verify.txt`, at Y on both ports, 14
connections at the mount:

| phase | fio | verify errors | `TCPTxVolatileLost` | LIFO (`svc_reply_tx_volatile_stats`) |
|---|---|---|---|---|
| write, 64 GiB | rc 0 | 0 | 0 | sent 65,710, reused 63,891 |
| clean read, 640 GiB (10 loops) | rc 0 | 0 | **5** | sent 44.6 M, reused 44.5 M, evicted 121 k |
| read with 0.05% netem loss on both ports for 5 s | rc 0 | 0 | **+3,309** | sent 89.4 M, reused 89.0 M, evicted 337 k, `sent_evicted` 0 |

- **No verify error** in 1.28 TB read back, 89 M sent pages reused
  under it, 3,314 connections reset; every READ came back right.
- **The client reconnected each time**: 3,427 connections accepted
  since boot against 3,314 resets (`TcpEstabResets` 3,318), and fio
  ended rc 0 with no I/O error.  The script's own count of the
  client's connects read 0: its pattern missed the tab after `xprt:`
  in `mountstats`.  Fixed after the run (field 5 of `xprt:` `tcp`
  lines), with the server's accepted connections beside it.
- **The clean read reset 5 connections** with no forced loss.  Since
  boot: `TCPLossProbes` 44, `TCPTimeouts` 4, `TcpRetransSegs` 1,907
  (most of them netem's).  A tail loss probe retransmits data that was
  not lost, so at Y each probe on a connection whose data the device
  has sent is a reset.  The A/B counts them beside the rate.
- **One kernel warning**, not the NFS path: `xemi_tx_poll ... exceeded
  budget in poll` (`netpoll.c:151`, `xsl_emi`, the management port) as
  netconsole carried the 346 lines of "rpc-srv/tcp: nfsd: got error
  -104 when sending 262276 bytes - shutting down socket" the resets
  printed, as in round 106.  Each reset prints one: at Y on a lossy
  network that line is the flood.
- The rates (43.3 GB/s writing, 68.2 and 65.2 reading) are fio with
  crc32c on the client at four jobs a mount, not passes.
- After it: N again, the settled qdisc back, `settled.sh apply` ends in
  "the settled setting".

### Step 4: the A/B (`ab-volatile.sh`)

Round 186's framed READ pass in turns, A at N (t2-r1778, r1780) and B
at Y (t2-r1779, r1781); then at Y the WRITE pass (t2-r1782) and an IOPS
run (`settled-iops.sh run nfs4k.sh <n>:96`, t2-r1783), and an IOPS run
at N beside it (t2-r1784), since build 552 has no IOPS figure of its
own.  The parameter is set through `step.sh` before each run's mount
and N again after each Y run and on exit.  Beside each run:
`TCPTxVolatileLost`, `svc_reply_tx_volatile_stats`, the server's
retransmits and accepted connections, and on the READ passes the
client's memory.  Log: `/var/tmp/zc-run-logs/ab-volatile-205.log`.

### Step 4's result: Y reads, writes and serves IOPS as N does

`/var/tmp/zc-run-logs/ab-volatile-205.log`; every run exit 0, no new
kernel warning from the first to the last, N and the settled setting
after it.

| run | mode | what | result | DMA | server memory, a byte | cache fills | Send-Q / not sent a socket | drives' reads in flight | rings a / b, nfsd | resets | LIFO sent, reused |
|---|---|---|---|---|---|---|---|---|---|---|---|
| t2-r1778 | N | READ | 80.63 PASS | 161.3 | 93.9, 1.16 | 92.8 | 0.36 / 0.16 MB | 14.7 | 31 / 28, 19% | 0 | |
| t2-r1779 | Y | READ | 80.71 PASS | 161.4 | 97.0, 1.20 | 93.6 | 0.39 / 0.21 MB | 13.9 | 30 / 28, 20% | 0 | 267.6 M, 267.5 M |
| t2-r1780 | N | READ | 82.74 PASS | 165.5 | 104.1, 1.26 | 96.3 | 0.45 / 0.25 MB | 13.1 | 30 / 30, 20% | 0 | |
| t2-r1781 | Y | READ | **83.50** PASS | 167.0 | 105.4, 1.26 | 96.8 | 0.50 / 0.24 MB | 12.3 | 34 / 33, 20% | 7 | 276.7 M, 276.5 M |
| t2-r1782 | Y | WRITE | 78.87 PASS, no drive stepped down | | | | | | | 0 | 10.5 M, 10.4 M |
| t2-r1783 | Y | IOPS | 4.40 M (2.17 / 2.23), 1.22 / 2.83 ms | | | | | | server 79%, client 91% | 0 | 223.5 M, 223.4 M |
| t2-r1784 | N | IOPS | 4.39 M (2.20 / 2.19), 1.21 / 2.80 ms | | | | | | server 79%, client 90% | 0 | |

- **READ**: the pairs average 81.69 at N and 82.11 at Y; each Y pass is
  above the N pass before it (+0.08, +0.76), within the passes' 2 GB/s
  spread.  t2-r1781 is the fastest READ pass yet (83.21, t2-r1714,
  before it).  In the frame (round 104: the drives read 104.58 with
  local fio, the ports send 98.31 with iperf3 `-Z`) nothing moves:
  memory a byte sent is the same pass for pass (1.26 and 1.26 in the
  second pair), the cache fills too.  So t2-r1778's 80.63 was the
  spread, not build 552: its next N pass read 82.74.
- **WRITE and IOPS at Y hold**: 78.87 GB/s (mark 77.6); 4.40 M IOPS
  against 4.39 at N on the same kernel, and round 206's 4.34 to 4.42
  on build 550.
- **Resets**: 7 in t2-r1781 (135 connections accepted against 128), 0
  elsewhere; the run's rate shows no cost.  Nearly every page sent is
  reused: the LIFO carried every Y run.
- **Why the memory does not move** (Mike: "Is the cache line still
  dirty and doesn't avoid write back?"): the drive's write leaves a
  reply page's lines dirty in the system cache, and the NIC's read does
  not clean them; a write-back is saved only if the next drive write
  to that page finds the line still there.  The line's age then is its
  357 us at the NIC's completion (round 194), plus the time to its
  reuse (~80 us at N, near 0 at best at Y), plus the next READ's ~300
  us on the drive: 650 to 730 us, against the cache's ~360 us
  turnover.  Taking the 80 us out leaves it near twice the turnover.
  Whether stage 1 does take them out is the trace's.

### The trace: where a sent page's time goes (`trace-lifo.sh 1785`)

Mike, 27 November: "yes, run the trace after the A/B".  One framed
READ pass at Y (t2-r1785) with [lifo-age.bt](lifo-age.bt) from the
load's 28th second for 5 s.  A sent page moves to the LIFO only at a
later release on its connection, once `tcp_tx_done_seq()` has passed
its tag (the socket's `write_seq` at its own release), so the trace
follows one tag a socket at a time: the release to the device's
completion past it (`tcp_wfree()`), that completion to the release
that moves it (the delay the design adds), and one push in 16 from the
LIFO to its take.  Its push probe first failed to load (-13): the
verifier refuses a shift of a BTF pointer, so it samples by `rand`,
not by address.

### The trace's result: the page waits as long as it did for the ACK

t2-r1785, READ at Y: **PASS, 83.14 GB/s**, DMA 166.3, memory 104.4
GB/s, 1.26 a byte, cache fills 96.5, no new kernel warning; N and the
settled setting after it.  `lifo-age.bt` followed 930,824 tags in its
5 s (`/var/tmp/zc-run-logs/t2-r1785/lifo-age.txt`):

| interval | mean | most often |
|---|---|---|
| a release to the device's completion past its tag | | 64 to 128 us (37%), 32 to 64 (30%) |
| **that completion to the release that moves the page to the LIFO** | **84.2 us** | 64 to 128 us (30%), 128 to 256 (23%), 32 to 64 (22%) |
| a release to the move, all of it | | 128 to 256 us (45%) |

- **Stage 1 does not give back the 80 us.** A page is free once the
  device has sent past it, but it moves to the LIFO only at its
  connection's next release, and that comes 84 us later on average:
  stage 0's completion to the ACK (median 64 to 128 us) at N.  So at Y
  a page is reused about when it is at N, and the A/B above did not
  test the TX idea.
- **7% of the tags (69,238) the ACK passed before any completion**: for
  those, Y takes nothing out at all.
- **The LIFO's age was not measured**: the take probe matched no page,
  most likely because `svc_reply_recycle_push()` is inlined into
  `svc_reply_tx_keep()` and the probe sees only the copy the KUnit
  suites call.
- What would deliver it: the pages moved at the device's completion,
  not at the next release: the rings of the CPU's connections drained
  when a reply's pages are filled (`svc_fill_pages()`), or a callback
  from `tcp_wfree()` on a volatile socket.  Even then the line's age at
  the next drive write (about 650 us against the system cache's ~360
  us turnover) says the write-backs would likely stay; that is for its
  own pass to show.  For Mike.

## The move at the fill (`c0fe0d77d18f6`, `cddcb1d3f0335`)

Mike, 27 November: "yes, write (1) as a commit and build it", after
t2-r1785.  Two code commits at the tip, to be folded once they are shown
to work (Mike: "we can wait to do that until after the changes are
proven effective"):

| commit | what |
|---|---|
| `c0fe0d77d18f6` SUNRPC: Move a connection's sent pages to the LIFO when it fills a reply | the rtc work item, which knows its connection at the fill (`__svc_alloc_arg(rqstp, conn)`; threads fill as before), moves the ring's pages `tcp_tx_done_seq()` has passed to this CPU's LIFO just before it takes from it, the ring's lock then the LIFO's as at release |
| `cddcb1d3f0335` SUNRPC: Share the sent ring's move to the LIFO between release and fill | the two loops one helper, `svc_reply_tx_drain()` |

No TCP change beyond stage 1's: a callback from `tcp_wfree()` would run
on the ring CPUs, where no fill takes from a LIFO.  Built with
`build-sunrpc.sh` against build 552 into
`/var/tmp/zc-run-logs/sunrpc-205-drain`: sunrpc
`AEE21D4BDA36367A876E903`, no warning, all 470 exports at their
versions (nfsd loads against it as it is), checkpatch clean.  In it
`svc_reply_recycle_push()` is inlined into its callers, as in build
552's own, which is why `lifo-age.bt`'s push probe saw nothing;
[take-age.bt](take-age.bt) follows a page from its release through the
device's completion past its tag to a fill's take, without it.

**What it is for**: a READ reply page reused while its lines are still
in the system cache, so that the next drive write lands on them there
and the dirty data is never written back; memory a byte sent (1.16 to
1.26 in the A/B, iperf3's 0.99) is the measure, GB/s the payoff.  What
to read, in order: the age at the take (t2-r1786 against t2-r1788),
memory a byte sent and cache fills at Y against N, then the rate.

[fill-205.sh](fill-205.sh): t2-r1786, the age at the take on 85CE; the
swap to AEE2 (`swap-sunrpc.sh`); t2-r1787, integrity again; t2-r1788,
the age at the take on AEE2; then `ab-volatile.sh R0=1789` (t2-r1789 to
r1795).  AEE2 stays in build 552's `updates/` at the end.

t2-r1786 (85CE, READ at Y): **PASS, 83.15 GB/s**, memory 103.0 GB/s,
1.24 a byte, cache fills 96.5; its trace did not run: bpftrace refuses
`args` in a `for` loop, and the dry run before was read wrongly (its
errors begin with the file's name, not `ERROR`).  `take-age.bt` takes
the pages with `while` since, built before t2-r1788 read it
(`--emit-elf`, no error); the age at the take on 85CE is to be run again
after the A/B.  t2-r1787, integrity on AEE2: no verify error clean or
with 0.05% loss (3,410 resets, 3,456 connections accepted), no kernel
warning.

[d2c-205.sh](d2c-205.sh), queued behind `fill-205.sh` (Mike: "yes,
run d2c.bt at N and Y after the IOPS runs"): round 201's `d2c.bt`, each
READ command's time on the drive, on AEE2 at N (t2-r1796) and at Y
(t2-r1797), since at Y the drives hold more reads in flight for less
rate; then build 552's own sunrpc back and `take-age.bt` at Y on it
(t2-r1798), the trace t2-r1786 lost.  `trace-lifo.sh` takes `VOL=` and
a trace's path for it.

### The move at the fill: memory a byte sent falls to 1.01, the rate 2.6 GB/s

`/var/tmp/zc-run-logs/fill-205.log`, sunrpc AEE2 in build 552's
`updates/`; every run exit 0, no new kernel warning.

| run | mode | what | result | DMA | server memory, a byte | cache fills | Send-Q / not sent | drives' reads in flight | resets |
|---|---|---|---|---|---|---|---|---|---|
| t2-r1788 | Y | READ, take-age.bt from 28 s | 79.76 PASS | 159.5 | 79.6, **1.00** | 91.9 | 0.34 / 0.16 | 14.4 | |
| t2-r1789 | N | READ | 82.32 PASS | 164.6 | 100.1, 1.22 | 94.9 | 0.39 / 0.18 | 13.5 | 0 |
| t2-r1790 | Y | READ | 78.98 PASS | 158.0 | 79.8, **1.01** | 92.0 | 0.31 / 0.14 | 14.9 | 12 |
| t2-r1791 | N | READ | 80.86 PASS | 161.7 | 96.0, 1.19 | 93.5 | 0.37 / 0.17 | 14.2 | 0 |
| t2-r1792 | Y | READ | 79.05 PASS | 158.1 | 79.9, **1.01** | 91.6 | 0.36 / 0.16 | 14.6 | 7 |
| t2-r1793 | Y | WRITE | 78.83 PASS, no drive stepped down | | | | | | 0 |
| t2-r1794 | Y | IOPS | 4.43 M (2.23 / 2.20), 1.19 / 2.80 ms | | | | | | 1 |
| t2-r1795 | N | IOPS | 4.41 M (2.20 / 2.21), 1.21 / 2.87 ms | | | | | | 0 |

- **The age at the take (t2-r1788): median 32 to 64 us** from the
  device's completion (54% within 64 us, 35% within 32), mean 318 us
  over 330,810 pages for a tail that stays in the LIFO (15% over 256
  us, a few for milliseconds).  Stage 1 alone took 84 us on average
  from the completion only to the move (t2-r1785).
- **Memory a byte sent falls from about 1.2 to 1.01** at Y, iperf3's
  0.99 (round 104's frame: the drives read 104.58 with local fio, the
  ports send 98.31 with iperf3 `-Z`): about 20 GB/s less memory, in
  every Y pass, traced or not.  No pass on 85CE read below 1.16 at N or
  Y.  The reused page's lines are still cached when the next drive
  write lands on them, against the age arithmetic above: a part of it
  (the next READ's ~300 us on the drive) is not what it was taken to be.
- **But READs are 2.6 GB/s slower at Y** (79.02 against 81.59 on
  average), with more of the drives' reads in flight (14.6 to 14.9
  against 13.5 and 14.2): by Little's law each 256 KiB command takes
  about 385 us at Y against 345 to 355 at N.  The server's CPUs are no
  busier (rings 28 to 33%, nfsd 19 to 20%).  So memory was not the READ
  limit, and something in the drives' path costs more when their DMA
  lands on cached lines: d2c-205.sh is to show the drives' own time.
- **WRITE and IOPS hold**: 78.83 GB/s; 4.43 M at Y against 4.41 at N.
- Integrity holds (t2-r1787, above).

### The drives' own time, and the age at the take before the move at the fill

`/var/tmp/zc-run-logs/d2c-205.log`; every pass a PASS with no new
kernel warning.  d2c is round 201's `d2c.bt` for 5 s from the load's
28th second, which runs on every block issue and completion and so adds
to what it measures (round 201's t2-r1743 read 424 us under it).

| run | sunrpc | mode | GB/s | memory, a byte | drives' reads in flight | d2c mean (by drive) | commands in 5 s |
|---|---|---|---|---|---|---|---|
| t2-r1796 | AEE2 | N | 82.15 | 91.8, 1.12 | 13.7 | 453 us (390 to 501) | 1.552 M |
| t2-r1797 | AEE2 | Y | 81.13 | 83.1, **1.02** | 13.6 | **469 us** (376 to 519) | 1.534 M |

| the age from the device's completion to the take | 85CE, release only (t2-r1798, 81.58 GB/s, 1.21 a byte) | AEE2, the move at the fill (t2-r1788) |
|---|---|---|
| median | **128 to 256 us** | **32 to 64 us** |
| within 64 us | 11% | 54% |
| within 32 us | 3% | 35% |
| over 512 us | 14% | 7% |
| mean | 522 us | 318 us |

- **At Y each drive command takes 3.5% longer** (+16 us), its commands
  1.2% fewer, the pass 1.0 GB/s slower; six of the eight drives slower,
  two the same.  The cost of Y on AEE2 is the drives' own time, not the
  server's software.
- **Stage 1 alone reused a page at a median 128 to 256 us after the
  device let go of it**, later than the ACK; the move at the fill brings
  it to 32 to 64 us, a quarter, and at that age the page's lines are
  still cached at the next drive write: memory a byte sent 1.01.  The
  age arithmetic of "Why the memory does not move" above was wrong in
  the time to the next drive write.
- After t2-r1797 build 552's own sunrpc was put back (`updates/`
  empty, the settled setting, both ports answer); t2-r1798 ran on it.

**Where the TX idea stands**: stage 1 with the move at the fill works
as designed, reusing a sent page within tens of microseconds and taking
about 20 GB/s of memory out of a READ pass (1.2 to 1.01 a byte), with
integrity under loss, WRITE (78.83) and IOPS (4.43 M) unchanged; but
memory is not what limits READs on tardis2.  The drives are, and they
take a few percent longer at Y: READs 1.0 to 2.6 GB/s slower.  For Mike:
keep (folding `c0fe0d77d18f6` and `cddcb1d3f0335`) and leave it at
N, or drop stage 1 with its TCP change.

## Kept, folded, at N (Mike, 27 November)

Mike: "I opt for 1. But leave the parameter at N.  The memory savings
are too compelling and we just need to understand why drive's DMA is
apparently slower."  The two code commits are folded into
**`cb7329636bedb`** "SUNRPC: Move a connection's sent pages to the LIFO
when it fills a reply", whose source is `cddcb1d3f0335`'s, the one AEE2
was built from and measured; one Signed-off-by, checkpatch clean.  The
tips before are kept as `kernel-7.3/canary.pre-fold-fill`.  The
SHAs `c0fe0d77d18f6` and `cddcb1d3f0335` above name the commits before
the fold.  `svc_reply_tx_volatile` stays N, its default; `settled.sh`
does not set it.  tardis2 is on build 552's own sunrpc (85CE, which has
stage 1 but not the move at the fill), `updates/` empty.

### Next: why the drives' commands are slower at Y

At Y on AEE2 a drive READ command takes 3.5% longer (d2c, t2-r1797
against t2-r1796), while the system cache holds the reused pages' lines.
The mesh's own counters can say where a drive's DMA write waits, as one
A/B on AEE2 (N, Y, N, Y; a framed READ pass each), `perf stat` on
`arm_cmn` for 8 s from the load's 30th second, beside the frame:

| what | counters |
|---|---|
| memory and the cache, as round 201 | `hnf_mc_reqs`, `hnf_cache_miss`, `hnf_cache_fill`, `hnf_slc_eviction` |
| a write held behind another request to its line | `hnf_pocq_addrhaz`, `hnf_pocq_class_retry_class*` |
| snoops and dirty data handed between holders | `hnf_snp_sent`, `hnf_intv_dirty`, `hnf_snp_fwded` |
| the cache's queues and data path | `hnf_qos_pocq_occupancy_write`, `hnf_qos_pocq_occupancy_read`, `hnf_txdat_stall` |
| the PCIe nodes (drives and NICs) | `rnid_s0..2_rdata_beats`, `rnid_s0..2_wdata_beats` |

With d2c's distribution (`@d2c_us`), not only its mean, to see whether
every command is slower or a tail.  Hypotheses it separates: a drive's
write waits on the same line's earlier request (address hazards up at
Y); a write to a dirty cached line costs a snoop or an intervention a
write to an evicted one does not (snoops and interventions up); the
cache's write queue fills (occupancy up).  Not run yet: for Mike.

### The profile at N and Y (`prof-205.sh`, t2-r1799 to r1802)

Mike, 27 November: "Running with Y and doing profile to see what may
have slowed, or exposed new bottleneck due to memory no longer
commanding time?"  On AEE2 (the folded commit's source), READ passes N,
Y, N, Y at RUNTIME=55 as round 201's t2-r1741: from the load's 25th
second for 8 s the server's cycles (`perf record -a -g`, charged to
stages a READ by round 160's `stages.awk`, flame graphs) and, beside
it, each CPU group's IPC, backend and memory stalls and cache refills;
from its 36th second for 8 s the mesh: the four counters above, the
system cache's address hazards, retries, snoops, dirty interventions,
queue occupancy and data stalls, and the PCIe nodes' beats.  Then 85CE
back.  If memory had been commanding the CPUs' time, their memory
stalls fall at Y; if a new limit shows, its stage's share grows.

### The profile's result: the CPUs are not freed, the system cache's data path stalls more

`/var/tmp/zc-run-logs/prof-205.log`, sunrpc AEE2; every pass a PASS
with no new kernel warning; 85CE back after (`updates/` empty, the
settled setting, both ports answer).

| | N: t2-r1799, r1801 | Y: t2-r1800, r1802 | Y against N |
|---|---|---|---|
| GB/s | 81.15, 83.18 | 80.02, 80.08 | -2.1 |
| nfsd CPUs: IPC, stall on memory (of cycles) | 0.84, 0.81; 33.9, 35.9% | 0.84, 0.83; 34.0, 34.6% | the same |
| ring CPUs: IPC, stall on memory | 1.00, 1.01; 31.7, 33.5% | 0.98, 0.98; 32.5, 32.7% | the same |
| mesh, M/s: memory requests | 1,466, 1,628 | 1,270, 1,270 | **-18%** |
| system cache misses / evictions | 1,737, 1,887 / 986, 1,081 | 1,541, 1,545 / 868, 862 | -15% / -16% |
| **system cache data stalls** (`hnf_txdat_stall`) | 10,347, 10,036 | **11,617, 11,689** | **+14%** |
| address hazards (`hnf_pocq_addrhaz`) | 14.1, 14.3 | 14.8, 15.1 | +5% |
| snoops sent, dirty interventions, retries | 325, 331; 0; 0 | 321, 324; 0; 0 | the same |
| write queue occupancy | 148, 176 | 147, 151 | the same |
| PCIe s0 read / write beats | 1,318, 1,344 / 1,277, 1,303 | 1,299, 1,302 / 1,258, 1,261 | the rate |
| CPU a READ, all (`stages.awk`) | 110.1, 108.2 us | 111.6, 112.5 us | +2.9 us |
| of it TCP/IP send | 31.0, 30.6 | 33.3, 33.3 | **+2.5** |
| of it sunrpc (rtc, dispatch) | 11.2, 11.6 | 9.2, 9.4 | **-2.1** |

- **Memory was not commanding the CPUs' time**: with 18% fewer memory
  requests their stalls on memory are what they were (34% of nfsd's
  cycles), their IPC too.  Those stalls are the CPUs' own data, not the
  reply pages', which only the devices touch; and the CPUs are 19 to 33%
  busy, not the READ limit.
- **The one count that follows the setting is the system cache's data
  stalls, 14% more at Y in both pairs**, the address hazards 5% more;
  nothing else on the mesh moves but with the rate.  A line served from
  the system cache leaves its home node on that node's data channel,
  where a line from memory can go from the memory controller straight
  to the device; at Y more of the NIC's reads are served from the cache,
  so more data crosses the home nodes' channels, which stall more, and
  the drives' writes into the same nodes wait (d2c: each command 3.5%
  longer).  A reading, not yet shown; it fits every count here.
- **The CPU per READ**: `svc_reply_recycle_take` (3.17 us a READ at N)
  is gone at Y for `svc_reply_recycle_take_lifo`, `svc_reply_tx_drain`
  and `svc_reply_tx_keep` (0.73 us together), but
  `skb_splice_from_iter` takes 3.70 us against 2.22 (+1.48, leaf
  samples), `tcp_wfree` +0.24, `_raw_spin_lock` +0.29.  A page from the
  LIFO may still be in TCP's write queue, its count dropped by the ACK
  on a ring CPU while the splice raises it on nfsd's: the page's line
  goes between them.  Also not yet shown (`perf c2c` would).

### The age sweep and the splice's cost (`sweep-205.sh`, t2-r1803 to r1810)

Mike, 28 November: "run both, the age sweep and perf c2c".  How
`hnf_txdat_stall` is counted: event 0x14 of the CMN mesh's home nodes
(HN-F, the system cache's slices, each the home of a share of the
addresses), the cycles in which a home node has a data flit for its
outgoing data channel and cannot send it; with no node named perf sums
it over tardis2's 32 HN-Fs (`/sys/kernel/debug/arm-cmn/map`), whose
clock (`dtc_cycles`) is 1.80 GHz: 10.0 to 10.3 G a second at N is
about 18% of their 57.6 G cycles, 11.6 to 11.7 at Y about 20%.  The
profile's reads were multiplexed over 18 events (about 66% each,
scaled).

**The switch**: `cb596d909ac7d` "DROP: SUNRPC: an age switch for
FLAMEGRAPH round 205's sweep", at the tip, kept for now (Mike, 28 November: "keep the age switch for now"):
`sunrpc.svc_reply_tx_min_age_us` holds a sent page on its ring that
long after its release before the drain may move it; its times in an
array after the ring's entries, since a field in `struct
svc_reply_sent` re-versioned 48 of sunrpc's exports (first build).
sunrpc `7FD563CA72514969E583F6C`, `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-205-age`, all 470 exports at their
versions, checkpatch clean.

**perf c2c cannot run on tardis2**: it needs the CPUs' statistical
profiling extension, and `arm_spe_pmu` loads and registers no device
(the firmware does not describe it); it was unloaded again.  In its
place, the cycles of `skb_splice_from_iter()` by instruction at N and Y
beside its code from `/proc/kcore`: its per-page work is
`sendpage_ok()`'s reads of the page's flags and `_refcount`
(`skb_append_pagefrags()`, which takes the references, is a call of its
own), so samples on those loads at Y are the page's line coming from
the ring CPU whose ACK dropped its count.

The sweep: framed READ passes, `take-age.bt` from 28 s and the mesh
(with `dtc_cycles` and `hnf_txrsp_stall`) from 36 s: N (t2-r1803), Y at
a least age of 0, 150, 300 and 600 us (t2-r1804 to r1807), N again
(t2-r1808); then the splice at N and Y (t2-r1809, r1810); then 85CE
back.

[perhnf-205.sh](perhnf-205.sh), queued behind `sweep-205.sh` (Mike:
"add the per-HN-F stall counts after the splice passes"): with
`bynodeid=1` the `arm_cmn` driver opens an `hnf_` event only on a home
node's ID (without it, `nodeid=` is not a filter: every ID tried
counted), so the 32 IDs are probed on the idle host; then on 7FD5 a
framed READ pass at N (t2-r1811) and at Y with a least age of 0
(t2-r1812), each with `hnf_txdat_stall` on every home node and the
mesh's cycles for 8 s from the load's 36th second; then 85CE back.
Every home node a little more at Y is the data path as a whole; a few
much more is hot addresses.

### The age sweep's result: two limits, traded by the page's age

`/var/tmp/zc-run-logs/sweep-205.log`, sunrpc 7FD5; every pass exit 0,
no new kernel warning; 85CE back after.  **A correction**: tardis2's
mesh has **64** home nodes, not 32 (each HN-F position on the map has
two devices; `perhnf-205.sh`'s probe found 64 IDs), so every "% of HN-F
cycles" above and in `sweep-205.log` is twice the true share: halved
here.  The ratios between passes stand.

| pass | the age at the take, median (mean) | GB/s | memory, a byte | cache fills | data stalls, % of 64 HN-Fs' cycles | drives' reads in flight | Send-Q / not sent |
|---|---|---|---|---|---|---|---|
| t2-r1803, N | | 82.42 | 97.2, 1.18 | 95.3 | 8.9% | 13.6 | 0.36 / 0.20 |
| t2-r1804, Y 0 us | 32 to 64 us (349) | 78.66 | 80.0, **1.02** | 91.7 | **9.9%** | **15.3** | 0.36 / 0.18 |
| t2-r1805, Y 150 us | 128 to 256 (469) | 82.29 | 98.3, 1.19 | 95.9 | 9.2% | 13.3 | 0.43 / 0.22 |
| t2-r1806, Y 300 us | 256 to 512 (656) | 81.26 | 114.5, 1.41 | 94.0 | 7.4% | 12.5 | 0.45 / 0.21 |
| t2-r1807, Y 600 us | 256 to 512 (1,077) | 77.43 (RERUN band; a test setting) | 125.4, **1.62** | 87.8 | **4.8%** | **9.8** | 0.69 / 0.35 |
| t2-r1808, N | | 81.34 | 97.9, 1.20 | 94.2 | 8.7% | 14.3 | 0.37 / 0.19 |

- **The memory saving and the rate cost are one effect**: at 150 us
  memory, rate, stalls and the drives are N's again.  The edge is
  between 64 and 128 us at the take.
- **The data stalls follow the age down**, 9.9, 9.2, 7.4, 4.8%, and the
  drives' reads in flight with them (about 265 us a command at 600 us
  against about 390 at 0, by Little's law); **memory follows it up**,
  1.02 to 1.62 a byte, to 125.4 GB/s at 600 us, round 104's ceiling for
  mixed DMA (120 to 125), where replies wait in the sockets for the
  NIC's reads (Send-Q 0.69 MB).  The rate is best between the two, at N
  and 150 us.  The response channel never stalls (0 in every pass).
- In Xsight's terms (Mike: keeping pages in the cache is critical): it
  is, until the home nodes' data channels saturate, and on tardis2 that
  is near where N already is.  The move at the fill saves about 17 GB/s
  of memory that the rate cannot use, the data path being the other
  limit.  For X10: what the E1's home-node data path carries, and
  whether reads can go from memory straight to the device.

### The splice's cost at Y: one miss, on the page's `_refcount` line

`perf c2c` needs SPE, which tardis2 does not have (above).  t2-r1810
(Y, least age 0, 80.72 GB/s PASS) recorded cycles from 25 s for 8 s;
`sweep-205.sh`'s read of it printed nothing (`perf script` prints `sym`
only with `ip`), and t2-r1809's (N, 80.01 PASS) was deleted before that
was seen; t2-r1810's was kept by a hard link.  In it
`skb_splice_from_iter()` has 27,128 of 1,111,920 samples (2.44%), and
**86% of them (23,383) on one instruction, +0x150**: `cmp w0, #0xf5`
after `ldrb w0, [x20, #51]`, the load of `page_type`'s top byte for
`PageSlab()` in `sendpage_ok()`.  Byte 51 shares its line with
`_refcount` (offset 52): at Y the splice waits on a page's line once a
page, where a LIFO page still in TCP's write queue has its count dropped
by the ACK on a ring CPU.  Not c2c's proof of who held the line; N's
profile is taken again with the stalls by home node.

### The stalls by home node: the row next to the PCIe nodes

`/var/tmp/zc-run-logs/perhnf-205.log`, sunrpc 7FD5; both passes PASS,
no new kernel warning; 85CE back after.  The probe found 64 HN-Fs, two
at each of 32 mesh positions, IDs 0x88 to 0x421.  The script's own
summary printed nothing (the event's name has commas; fixed since);
read again from `perhnf.txt`:

| | N (t2-r1811, 81.19 GB/s, 1.17 a byte) | Y 0 (t2-r1812, 80.50 GB/s, 1.02 a byte) |
|---|---|---|
| mean of the 64 HN-Fs, % of cycles their data channel is stalled | 8.90% | 10.09% |
| **row y=4**, next to y=5, the row of PCIe nodes (RN-I/RN-D) | **30.9%** | **34.3%** |
| row y=3 | 4.4% | 5.8% |
| rows y=2 / y=1 | 0.26 / 0.03% | 0.27 / 0.02% |
| row 4 by column x=1 to 8 | 21 20 34 43 43 37 23 26 | 26 25 39 46 48 39 25 27 |
| `skb_splice_from_iter()`, all samples / on the `page_type` load (+0x150) | 1.47% / 76.6% | 2.40% / 85.8% |

- **The stall is the mesh next to the I/O row, not the home nodes'
  work**: a home node's data stalls by how near its row is to the PCIe
  nodes, 31% of its cycles next to them and none three rows away; the
  middle of row 4 most (43%).  Data for the drives and the NICs from
  the rows behind crosses row 4's crosspoints, and the home nodes there
  cannot put theirs on the mesh.  At Y it is more in the same rows (row
  4 to 34.3%, its middle to 48%): more of the NICs' reads come from the
  system cache, and so from the home nodes over those crosspoints.  The
  drives' DMA crosses them too, which would be why their commands are
  slower; not measured (a crosspoint's counters on row 4's links would).
- **The aggregate counts what the nodes do**: in t2-r1812 from its 45th
  second, for 3 s with no time-sharing, the aggregate 34.69 G, node
  0x88 0.51 M (0.01% of its cycles), node 0x220 2,481 M (45.9%).
- **The splice's miss at N too**, 1.84 times as many samples on the
  load at Y: the page's `_refcount` line comes from elsewhere more often
  at Y, a CPU cost (the CPUs are not the READ limit).
- For X10: where the E1's home nodes and PCIe nodes sit on the mesh,
  what its crosspoints carry next to the I/O row, and whether system
  cache data for the devices can be homed away from it or sent from
  memory straight to them.

### Where the devices are, and which links are full (t2-r1813)

Mike, 28 November: review the rounds behind X10 and infer ways to
steer the devices' DMA that avoid the home nodes' contention, and
what the xeu driver's source says.

**The devices on the mesh**, found at rest by counting each I/O
node's beats (`rnid_s0_*data_beats`, `bynodeid=1`; a node's ID is
x << 7 | y << 3 | port << 1 | device) while one device works: a direct
read of each drive, a flood ping on each port.

| device | I/O node | crosspoint |
|---|---|---|
| `/hs/nvme0`, `/hs/nvme3` | 0x28 | (0, 5) |
| `/hs/nvme1`, `/hs/nvme2` | 0x12c | (2, 5) |
| `/hs/nvme5`, `/hs/nvme6` | 0x3ac | (7, 5) |
| `/hs/nvme4`, `/hs/nvme7` | 0x4ac | (9, 5) |
| `enp161s0f0` (port a) | 0x382 | (7, 0) |
| `enp164s0f0` (port b) | 0x102 | (2, 0) |

So the drives are on row 5 and the ports on **row 0**: the paragraph
above that put the devices' traffic "mostly at row 5" is right for the
drives and wrong for the ports.

**The links** ([perlink-205.sh](perlink-205.sh), t2-r1813: READ PASS
81.77 GB/s on 85CE at N, no new kernel warning; the frame's own memory
line reads 0 in this pass, its mesh counters displaced by these):
every crosspoint's data flits sent and stalled by direction for 20 s
(`mxp_*_dat_txflit_valid`, `_stall`, share of the mesh's cycles), and
every home node's work for 10 s.

- **The home nodes do the same work**: memory requests, misses and
  evictions are within 1% by row (evictions 252.5 to 254.7 M/s a row)
  and within 3% by column.  Row 4's stall is its place, not its load.
- **Each port's reads go down one column.**  The mesh routes along the
  row first, then the column: data for port b turns south at x = 2,
  for port a at x = 7.  The south links of those columns carry 36, 51,
  64 and 78% (x = 2; 34, 48, 64, 71% at x = 7) from row 4 down to row
  1, and the last crosspoints hand the ports 75% each: a data flit is
  32 bytes, so a link is 57.6 GB/s and 75% of it is the port's 41 GB/s
  and no more.  Every other column's south links carry 6 to 18% (the
  drives' data going down), and stall 0.
- **The stall backs up those two columns**: their south links stall
  36% of cycles at row 4, 27% at row 3, 13% at row 2 and 0 at row 1,
  and with them the row links that feed them: row 4's east and west
  links stall 27 to 40% at 10 to 25% carried, row 3's 6 to 27%, row
  2's under 10%, row 1's under 3%.  That is the home nodes' stall by
  row (31, 4.4, 0.3, 0%).
- **And into row 5, where the drives write.**  A drive's data goes
  along row 5 and turns south at its home node's column; at (2, 5) and
  (7, 5) the south links stall 32 and 35% behind the ports' columns,
  and the row behind them stalls with it: row 5's links carry 14 to
  56% and stall 17 to 44%, most (39 to 44%) next to the drives at
  x = 0 and 9.  A drive's write for any column waits behind one for
  column 2 or 7.  This is the wait question 6 asks for: the drives'
  DMA slowed by the NIC's reads, on the mesh, not in the memory.
- The memory's links are not full: the SN-Fs' ports carry 13.4 to 14%
  each, stalled at most 1.4%.

**The xeu driver's source** (kmod-xsight 2.0.1: `xeu`, `xsl_core`,
`xsl_emi`; not read for this before):

- **A read that invalidates exists, per buffer**: `xsl_dma_hsi.h`'s
  TX buffer descriptor has `TX_BD_CTRL_RI` ("the XDMA buffer read
  request includes a memory hint which directs to invalidate the
  buffer cache-lines ... sets the ROMI bit of the AXI ARUSER") and
  `TX_BD_CTRL_RCI` (written back first, then invalidated: coherent).
  Both say "The Home Nodes must be configured to enable this feature".
  xeu sets neither (it clears the descriptor).  `xsl_core` uses the
  same for the submit ring's own descriptors when asked
  (`submit_romi_en`, `arsnoop` 5); xeu passes false.  X10's question 1
  is answered in the header: what is left is whether tardis2's home
  nodes are configured for it.  RI loses a line a retransmit needs,
  so it wants `svc_reply_tx_volatile`'s reset in place of a
  retransmit; RCI does not.
- **The DMA engine's AXI attributes are set per ring and per profile**
  (`dma_drv.c`): AxCACHE, AxQOS (xeu's rings get 0xe, "improves cache
  performance by enabling more transaction trackers"), the read's
  snoop and domain, routing (a profile "can be used to redirect
  DMA/HIU operations to a non-default location"; the buffer
  descriptor names its profile), and a stash of RX headers and
  completions at a node.  xeu uses none but the QoS.
- **The PCIe controllers' inbound reads and writes have a steering
  table** (`pcie_core_app_steering`, set by `xsl_core` at load with
  every override off): stash, AxCACHE, snoop and domain overrides for
  what a PCIe device reads and writes.  Whether it applies to the root
  ports the drives are on is for Xsight.
- `xeu_cache_mgmt.c`'s cache operations (flush, clean, evict) are for
  the packet processor's own table caches, not the system cache.

**What could be steered**, from that:

1. **Route the ports' data along the column first** (or by both
   orders): then each column carries an eighth of it down to row 0,
   whose east and west links are idle (under 0.5%), and a port gets it
   over three links, not one.  The mesh's routing is the firmware's.
2. **Give a port's DMA more than one entry to the mesh**: the profile's
   routing and the spare I/O nodes on row 0 (x = 0, 1, 8, 9), if the
   Ethernet unit's DMA can use them.
3. **RI or RCI on the NIC's reads**: no gain on the columns (the data
   still comes down them), but RI ends the 65 GB/s of write-backs,
   which travel row 4 to 1's links to the SN-Fs, and RCI evicts a
   sent line at once.  A two-line change in xeu to try, if the home
   nodes allow it.
4. **Not the bypass**: drive writes and NIC reads that go round the
   system cache would put 164 GB/s on a memory that carries 125 mixed.

### xeu's RCI on the NIC's reads: the home nodes honour it (t2-r1814 to r1818)

Mike, 28 November: "yes, build xeu with RCI and run the READ pass".
[rci-205.sh](rci-205.sh) with
[the patch](xeu-set-RCI-on-transmitted-page-fragments-with-tx_rci.patch):
`xeu.tx_rci` (0644, default N) sets `TX_BD_CTRL_RCI` on transmitted
page fragments, not on linear data; xeu 4ADD, built with
`build-kmod.sh` from the rpmtree's spec with the patch as Patch16
(the same build without it gives the loaded 4FE2).  RCI, not RI: RI
drops the line unwritten, so a retransmit, the line a segment's end
shares with the next buffer, or a page-cache page sent by another
socket would be read back stale from DRAM; RCI writes it back first
and is safe everywhere.  `/var/tmp/zc-run-logs/rci-205.log`: xeu
reloaded twice (4ADD in, 4FE2 back), both ports answering after each,
no new kernel warning, the settled setting and `updates/` empty at the
end.

**Integrity at `tx_rci` Y** (t2-r1814, `stage1-verify.sh`, so with
`svc_reply_tx_volatile` Y too): write, clean read and read with 0.05%
loss all fio rc=0 with 0 verify errors; TCPTxVolatileLost +2,971.

| | N (t2-r1815) | Y (t2-r1816) | N (t2-r1817) | Y (t2-r1818) |
|---|---|---|---|---|
| NFS READ, GB/s (all PASS) | 81.52 | 81.20 | 81.43 | 79.07 |
| memory GB/s, a byte sent | 99.1, 1.22 | 96.5, 1.19 | 98.9, 1.21 | 93.5, 1.18 |
| cache fills GB/s | 95.1 | 93.0 | 93.9 | 91.1 |
| **the system cache's evictions, M/s** | 1,047 | **172** | 1,056 | **153** |
| memory requests, M/s | 1,550 | 1,502 | 1,562 | 1,453 |
| cache misses, M/s | 1,819 | 1,716 | 1,830 | 1,664 |
| HN-F data channel stalled, of 64 | 8.9% | **14.6%** | 8.6% | **14.3%** |
| drives' reads in flight | 13.6 | 12.8 | 13.7 | 15.3 |
| Send-Q / not sent, MB a socket | 0.37 / 0.20 | 0.42 / 0.23 | 0.35 / 0.18 | 0.33 / 0.15 |

(For the frame: the drives read 104.58 GB/s with local fio and the
ports send 98.31 with iperf3.)

- **tardis2's home nodes are configured for it**: at Y the evictions
  fall 84 to 85%, both times, and return at N.  X10's question 1 is
  answered for RCI by the run; RI is the same bit's neighbour.
- **The memory is about the same**, as RCI means: the line is still
  written back, at the read and not later (requests 3 to 7% fewer).
- **The home nodes' data channel stalls more**, 8.7 to 14.5%: the
  write-back now goes out with each read.
- **No gain in rate**: 81.20 and 79.07 against 81.52 and 81.43, the
  second Y with the drives' reads at 15.3 in flight, as reused young
  (t2-r1804: 78.66, 15.3).  Two passes do not say which is its level.
- **What RI would need** to drop the write-back (about 1,500 M/s of
  memory requests) safely: a mark from sunrpc to xeu for pages that
  are never read again (replies on `svc_reply_tx_volatile`
  connections; never page-cache pages), RI only on whole lines inside
  one buffer (a segment's last line is read again by the next), and
  the reset in place of a retransmit that stage 1 has.  And it would
  not lift the port's column (above), so the memory it saves may not
  become rate.

### More RCI pairs, then RI: integrity fails with loss (t2-r1819 to r1825)

Mike, 28 November: "yes, run a couple more N/Y RCI pairs", then
"prototype RI now", then "queue the RI test behind the RCI pairs, but
don't run the last RCI N/Y pair".

**RCI again** ([rci2-205.sh](rci2-205.sh), ended after its second pair
by `ri-205.sh`; t2-r1822's mesh counters taken by hand from its 36th
second, its own collector having been stopped with the script):

| | N (t2-r1819) | Y (t2-r1820) | N (t2-r1821) | Y (t2-r1822) |
|---|---|---|---|---|
| NFS READ, GB/s (all PASS) | 83.03 | 81.08 | 80.53 | 79.95 |
| memory GB/s, a byte sent | 110.0, 1.32 | 96.7, 1.19 | 97.9, 1.22 | 94.9, 1.19 |
| evictions, M/s | 1,114 | 173 | 1,028 | 169 |
| HN-F data channel stalled | 7.9% | 14.6% | 8.6% | 14.3% |
| drives' reads in flight | 12.4 | 13.3 | 13.5 | 13.9 |

Of all seven: N reads 81.52, 81.43, 83.03, 80.53 (mean 81.6) and Y
81.20, 79.07, 81.08, 79.95 (mean 80.3).  RCI costs about 1.3 GB/s,
within N's own spread of 2.5; its evictions (153 to 173 M/s) and
stalls (14.3 to 14.6%) are the same every time; the drives' 15.3 in
flight of t2-r1818 did not come again.

**The RI prototype**: sunrpc 9812 (`13d0af9c2d64f`, a DROP commit on
the tip: `svc_reply_tx_discard` marks, with PG_checked, a reply's data
pages that `svc_reply_page_keepable()` calls ours as they are sent on
a `svc_reply_tx_volatile` connection, and clears it on any other;
exports as 85CE's) and xeu 1ABD
([the patch](xeu-set-RI-on-the-whole-lines-of-marked-pages-with-tx_ri.patch)
on the RCI one: `tx_ri` sets `TX_BD_CTRL_RI` on the whole cache lines
of a marked page's TSO piece, in a buffer descriptor of their own; a
line shared with the piece before or after goes in another, without).

**Integrity** ([ri-205.sh](ri-205.sh), t2-r1825, `stage1-verify.sh`
with discard and `tx_ri` Y):

| | fio | verify errors |
|---|---|---|
| write, 64 GiB | rc=0 | 0 |
| read, clean, 640 GiB (68.2 GB/s) | rc=0 | **0** |
| read with 0.05% loss for 5 s, 621 GiB | rc=2 | **5** |

So it stopped there, as written: no READ pass with RI was run, and
whether RI took effect in the clean read was not measured (no mesh
counters in the integrity run).  Build 552's own sunrpc and xeu are
back, `updates/` empty, the settled setting, both ports answering, no
new kernel warning.

**Why, read from the code** (`net/ipv4/tcp_output.c`,
`__tcp_retransmit_skb()`): a volatile socket resets in place of a
retransmit only when the skb lies before `tcp_tx_done_seq()`, what the
device has let go of.  A retransmit of data past that mark goes out
(the lossy read counted TCPTxVolatileLost +2,534 beside loss probes
and retransmits): stage 1 allows it because sunrpc does not reuse a
page until the mark has passed it, so the page still holds the data.
With RI the device's first read has already dropped the lines, the
retransmit reads them stale from memory, and where the first copy was
the one lost the client takes the stale one.  Not shown by a trace;
the clean read's 0 errors in 640 GiB say the split at a segment's ends
holds.

**What RI needs beyond the prototype**: on a socket whose pages are
read and invalidated, no retransmit at all of data once handed to the
device (reset for any `__tcp_retransmit_skb()`, loss probes included),
which is a change to TCP and so a kernel build, not a module; or a
card that says which buffers it has read.

### RI's effect, and where its cost lies (t2-r1832 to r1842)

Mike, 28 November: "do 2 then 1" (measure RI before changing TCP for
it), then "yes, queue all three" (the links, the cut alone, each drive
command's time).  No loss forced; READ passes only read the rig's
files.  sunrpc 9812 with xeu 1ABD ([ri2-205.sh](ri2-205.sh)), then
with xeu 406B ([ri3-205.sh](ri3-205.sh): 1ABD with
[`tx_ri_dry`](xeu-cut-for-RI-without-setting-it-with-tx_ri_dry.patch),
the buffer descriptors cut as for RI, the bit not set).  Build 552's
own sunrpc and xeu back after each, `updates/` empty, the settled
setting, both ports answering, no new kernel warning.

| arm | pass | NFS READ GB/s | memory GB/s, a byte sent | memory requests M/s | evictions M/s | HN-F data stalled | drives' reads in flight |
|---|---|---|---|---|---|---|---|
| A, `tx_volatile` N | t2-r1832 | 80.89 | 93.1, 1.15 | 1,491 | 1,011 | 8.8% | 14.2 |
| B, `tx_volatile` Y | t2-r1833 | 80.07 | 81.2, 1.01 | 1,271 | 864 | 9.9% | 14.8 |
| B | t2-r1840 | 79.33 | 80.5, 1.01 | 1,259 | 851 | 10.0% | 14.6 |
| S, B with the cut, RI not set | t2-r1839 | 79.48 | 83.7, 1.05 | 1,285 | 871 | 10.2% | 14.3 |
| **C, B with RI** | t2-r1834 | **75.44** (FAIL) | **19.9, 0.26** | **304** | 132 | 10.8% | 15.6 |
| C | t2-r1836 | 74.95 (FAIL) | 18.8, 0.25 | 294 | 131 | 10.9% | 16.0 |
| D, C at a least age of 150 us | t2-r1835 | 74.88 (FAIL) | 19.0, 0.25 | 303 | 131 | 10.9% | 15.6 |
| D | t2-r1837 | 75.17 (FAIL) | 19.5, 0.26 | 302 | 135 | 10.9% | 15.8 |

(The frame: the drives read 104.58 GB/s with local fio, the ports send
98.31 with iperf3; NFS at the settled setting read 73 at 1.60 a byte
in round 104.)

- **RI works**: the memory carries a quarter of a byte for each byte
  sent, 19 GB/s against 93: READ data goes from the drives into the
  system cache and out to the NIC without reaching DRAM.
- **And the READ is 5 to 6 GB/s slower**, under the 77.6 mark, every
  time.  The memory was not what held the READ.
- **The page's age no longer matters** (C and D alike): the line has
  left the cache at the NIC's read, whenever the page is reused.
- **Not the driver's cut**: S reads as B (79.48 against 79.33 and
  80.07).  The cost is the bit.
- **A retransmit is not rare**: arm A's pass retransmitted 541
  segments with no loss forced (the others 0 or 1, with one volatile
  reset), so RI needs TCP's change (below) before any use.

**The links with RI** (t2-r1838, C, 75.30 GB/s, beside t2-r1813
without, 81.77; share of the mesh's cycles, carried / stalled):

| links | without RI | with RI |
|---|---|---|
| port b's column, x = 2, south, rows 4 to 1 | 36 51 64 78 / 36 27 13 0 | 32 44 57 67 / 36 25 13 0 |
| port a's column, x = 7 | 34 47 64 71 / 36 27 14 0 | 31 45 58 70 / 37 28 14 0 |
| row 4, east and west (mean) | 13, 15 / 27, 29 | 9, 10 / 27, 27 |
| row 5, the drives' | 29, 30 / 21, 21 | 26, 26 / 22, 22 |
| the SN-Fs' ports | 13.8 / 1.4 at most | **1.8** / 0 |
| the last hop to each port | 75, 75 | 68, 70 |

RI takes the memory's traffic off the mesh and a third of what the
rows carry, and the stalls stay as they were: they belong to the way
to the ports, not to how much the mesh carries.

**Each drive command** (round 201's `d2c.bt`, 5 s from the 28th
second, 256 KiB reads from issue to completion):

| | NFS READ GB/s | commands | mean | by drive |
|---|---|---|---|---|
| A (t2-r1841) | 81.36 | 1,526,162 | **468 us** | 430 to 509 |
| C, with RI (t2-r1842) | 74.34 | 1,411,362 | **560 us** | in `ri3-205-1842.out` |

**With RI each drive command takes 20% longer**: the READ's loss is
the drives' DMA into the system cache, and the NIC has less to send.
Why is not shown: the cache misses are the same with and without
(1,529 to 1,574 M/s in B, S, C and D).  For Xsight (X10): what a
device's write waits on at a home node while the NIC's reads use
ReadOnceMakeInvalid; the home nodes' request queue counters
(`hnf_pocq_*`, `hnf_qos_pocq_occupancy_*`) in an RI pass would say
whether it is the queue.

**TCP's change for RI, written and compiled, not run** (it needs a
kernel build): `938e97d2f1c1d` "tcp: Let a volatile socket's data be
read from its pages only once" adds `tcp_sock_set_tx_read_once()`,
with which any retransmit of data resets the connection; and
`1ef0862fefaa7` (DROP) sets it on a connection accepted with
`svc_reply_tx_discard` and marks only such a connection's pages.
`net/ipv4/tcp.o`, `tcp_output.o`, `net/sunrpc/svcsock.o` and
`svc_xprt.o` compile with build 552's config (16 KiB; it has no
`CONFIG_WERROR`), and the compiler printed no warning.

### Next boot: RI's integrity with TCP's change

Mike, 28 November: "I would like to follow through with an integrity
run that is safe with RI before we then set it aside (until Xsight can
get back to us with answers to questions) so I want the TCP fix in and
I'll build a new kernel with gitlab".

**The kernel** is built from the tip, which has `938e97d2f1c1d` (tcp:
`tcp_sock_set_tx_read_once()`) and three DROP commits in sunrpc:
`cb596d909ac7d` (the age switch, kept for now), `13d0af9c2d64f`
(`svc_reply_tx_discard`, the mark) and `1ef0862fefaa7` (the socket set
never to retransmit as its connection is accepted).  Every new
parameter is N or 0 by default, so the kernel runs as build 552 with
them off.  Only the four objects were compiled here; the whole build
is gitlab's.

**On the boot**, the usual first (kdump armed, both ports pinged and
the boot's row in `PORT-DEAD-AFTER-BOOT.md`, `bringup.sh`,
`settled.sh apply` ending in "the settled setting", nothing in
`updates/`), then [ri-boot-205.sh](ri-boot-205.sh):

1. builds an xeu for that kernel with this round's three patches after
   the rpmtree's (`build-kmod.sh`), puts it in `updates/` and reloads
   xeu, both ports pinged;
2. t2-r1843: `stage1-verify.sh` with `svc_reply_tx_discard` and
   `tx_ri` Y (fio verify of a write, a clean read and a read with
   0.05% loss for 5 s);
3. t2-r1844: the same with 0.1% loss for 20 s;
4. the kernel's own xeu back, `updates/` empty.

It passes with 0 verify errors in every phase of both, and
TCPTxVolatileLost up in the lossy reads (t2-r1825 without the change:
5 errors in the lossy read).  If it stops at "this kernel has no
tcp_sock_set_tx_read_once", the boot is not the kernel from the tip:
say so and stop.  No READ pass with RI is to be run after it: RI is
set aside until Xsight answers X10's question 8.

### RI's integrity with TCP's change: it holds (t2-r1843, r1844)

The boot (28 November, 15:28) is build 553, gitlab's kernel from the
tip with `938e97d2f1c1d`: both ports answer before and after
`bringup.sh 32768 256`, kdump armed by it, `settled.sh apply` ends in
"the settled setting", `updates/` empty (sunrpc
`4DC92C60011BA8F7805BA28`, nfsd `547ADA7380725CDB5229F06`, xeu
`4FE2E7FF217385CDB5D4BB2`).  `ri-boot-205.sh` built xeu
`406BDFC8AD5F540EBDBA1D1` with the three patches, and both ports
answered after its reload.  At `svc_reply_tx_discard` and `tx_ri` Y:

| run | loss | write | clean read | lossy read | TCPTxVolatileLost | client connects |
|---|---|---|---|---|---|---|
| t2-r1843 | 0.05%, 5 s | 0 errors, 43.8 GB/s | 0, 67.4 | 0, 62.2 | +3155 | +25,272 |
| t2-r1844 | 0.1%, 20 s | 0 errors, 42.9 | 0, 68.0 | 0, 53.9 | +9590 | +76,764 |

No verify error in any phase, against t2-r1825's 5 in its lossy read
without the change: a lost segment of a marked reply resets the
connection, and the client reconnects and asks again.  The rates are
this job's and not a pass's: t2-r1777 without RI read the same (43.3,
68.2 and 65.2), and they are not to be set beside a READ pass.  No
kernel warning in either run; the one since the swap is
`xemi_tx_poll ... exceeded budget in poll` (`xsl_emi`, netconsole) at
the reload, as in round 106.  The kernel's own xeu is back, `updates/`
empty, the settled setting audits clean.  RI is set aside until
Xsight answers X10's question 8.

### The passes with RI on build 553 (t2-r1850 to r1852)

Mike, 28 November: "use this kernel with RI fully enabled to collect a
WRITE, READ and IOPS pass and record in 205 README".
[ri-pass-205.sh](ri-pass-205.sh): build 553 with xeu 406B in
`updates/`, at arm C (`svc_reply_tx_volatile`, `svc_reply_tx_discard`
and `tx_ri` Y, no least age), each pass at the settled setting; then
the kernel's own xeu back, `updates/` empty, the settled setting, both
ports answering, no kernel warning from the swap to the end.

| pass | run | result | mark | retransmits, volatile resets |
|---|---|---|---|---|
| WRITE | t2-r1850 | **78.98 GB/s PASS**, no drive stepped down | 77.6 | 0, 0 |
| READ | t2-r1851 | **75.30 GB/s FAIL** | 77.6 (77.1 for a rerun) | 0, 5 |
| IOPS | t2-r1852 | **4.33 M** (2.20 / 2.13), 1.21 / 2.77 ms mean / p99, server 80%, client 89% | | 0, 0 |

The READ in the frame (round 104: drives 104.58 GB/s with local fio,
ports 98.31 with iperf3; NFS at the settled setting 73 at 1.60 bytes
of memory a byte sent):

| run | NFS READ GB/s | DMA | memory GB/s, a byte sent | cache fills | below TCP, Send-Q, not sent a socket | drives' reads in flight |
|---|---|---|---|---|---|---|
| t2-r1851, C on 553 | 75.30 | 150.6 | 20.8, 0.28 | 87.3 | 0.05, 0.25, 0.11 MB | 15.9 |
| t2-r1834, C on 552 | 75.44 | | 19.9, 0.26 | | | 15.6 |
| t2-r1832, A on 552 (RI off) | 80.89 | | 93.1, 1.15 | | | 14.2 |

- **TCP's change costs a READ nothing**: 75.30 against 74.95 and 75.44
  without it (t2-r1836, r1834).  Five volatile resets in the READ pass
  with no loss forced, none in WRITE or IOPS.
- **RI still fails the READ mark** by 5.6 GB/s against arm A, at a
  quarter of the memory (0.28 a byte), with the drives' reads in
  flight up as before (15.9 against 14.2): the drives' commands are
  slower, as round 205's `d2c.bt` showed.
- **WRITE and IOPS hold with RI**: 78.98 GB/s, above build 552's 78.87
  at Y alone (t2-r1782), and 4.33 M IOPS against 4.39 to 4.43 M
  (t2-r1783, r1784, r1794), within their spread.

RI stays set aside until Xsight answers X10's question 8.

### The home nodes' queues with RI: emptier, not fuller (t2-r1845 to r1847)

Mike, 28 November: "sure, do: run a pass with the home nodes' queue
counters".  [ri4-205.sh](ri4-205.sh), sunrpc 9812 and xeu 406B, no
loss forced; counted for 14 s from the load's 30th second, summed over
the 64 home nodes, M/s.  Build 552's own modules back after,
`updates/` empty, the settled setting, both ports answering, no new
kernel warning.

| | A, t2-r1845 | B, reused young, t2-r1847 | C, with RI, t2-r1846 |
|---|---|---|---|
| NFS READ GB/s | 81.48 | 80.02 | 74.72 (FAIL) |
| memory, a byte sent | 1.11 | 1.01 | 0.26 |
| drives' reads in flight | 14.3 | 14.5 | 15.9 |
| requests received | 3,524 | 3,472 | 3,322 |
| the queue's occupancy, all | 221.6 | 213.7 | **172.5** |
| of reads | 67.6 | 62.2 | 39.5 |
| of writes | 151.3 | 148.3 | 130.4 |
| retries (all, by class, highest QoS) | 0 | 0 | 0 |
| address hazards | 14.6 | 14.6 | 13.5 |
| memory requests / retries | 1,435 / 0.8 | 1,267 / 0.0 | 300 / 0.0 |
| evictions | 985 | (in `hnf-queue.txt`) | 133 |
| the other tables full (`cmp_adq`, `ld_st_swp_adq`, `seq`) | 0 | 0 | 0 |
| data channel stall cycles | 10,998 | (in `hnf-queue.txt`) | 12,093 |

All of it is in one class (class 1): nothing ranks the NIC's requests
above the drives' at the home nodes.  No request is ever refused, and
with RI the queues hold less, reads most: **the drives' writes do not
wait in the home nodes' request queues**.  The 20% a drive command
gains with RI is before them (the I/O bridges the drives write
through, not counted here) or in how a write is answered; the one
count that rises is the home nodes' data channel stall, 10% more for
6% fewer requests.  X10's question 8 stands as asked.

### The I/O bridges with RI: a drive's write is held longer (t2-r1848, r1849)

Mike, 28 November: "can you do that on this boot?".
[ri5-205.sh](ri5-205.sh), sunrpc 9812 and xeu 406B, no loss forced;
every `rnid_` counter for 30 s from the load's 14th second on the
drives' four bridges and the ports' two, M/s.  Build 552's own modules
back after, `updates/` empty, the settled setting, both ports
answering, no new kernel warning.

| | A, t2-r1848 | C, with RI, t2-r1849 |
|---|---|---|
| NFS READ GB/s | 81.47 | 75.43 (FAIL) |
| memory, a byte sent | 1.14 | 0.25 |
| drives' reads in flight | 13.9 | 16.0 |
| **the drives' four bridges** | | |
| write requests (`wrt_alloc`) | 1,268 | 1,182 |
| write tracker's occupancy overflow (`wrt_occ_ovfl`) | 104.4 | **118.7** |
| the same for each write | 0.082 | **0.100** (+22%) |
| write tracker throttled (`wrt_throttled`) | 3,835 | 3,511 |
| the same for each write | 3.02 | 2.97 |
| requests retried, replayed | 0 | 0 |
| **the ports' two bridges** | | |
| read requests (`rrt_alloc`) | 1,311 | 1,221 |
| read tracker's occupancy overflow (`rrt_occ_ovfl`) | 25.7 | 17.0 |
| the same for each read | 0.0196 | 0.0139 (-29%) |

By bridge, the overflow for each write, A then C: 0x28 0.071 and
0.093, 0x12c 0.087 and 0.104, 0x3ac 0.093 and 0.110, 0x4ac 0.077 and
0.095: all four, 18 to 31% more.  The throttle count is higher at the
mesh's two ends (0x28 and 0x4ac, 1,090 and 1,100 at A) than at 0x12c
and 0x3ac (825 and 819), with or without RI.

- **With RI a drive's write stays about 22% longer in its bridge's
  write tracker**, beside the 20% a drive command gains (t2-r1842):
  fewer writes, more occupancy.  (That the overflow counts occupancy
  held is read from the counter's name and its size, not from Arm's
  manual; Xsight can say.)
- **A NIC's read stays 29% less in its tracker**: the read that
  invalidates is the quicker one, as the home nodes' read occupancy
  said.
- **The throttle is the same for each write** in both: it is there
  without RI (about three counts a write) and is not RI's cost, but it
  is a question of its own for Xsight, what throttles a drive bridge's
  write tracker in an ordinary READ pass.

So RI's cost is between a drive's bridge and the home node: the write
holds its tracker entry longer, and does not wait longer in the home
node's queue (t2-r1846).  RI is set aside here until Xsight answers.

### Not the invalidate alone: the write-back that is skipped

David Flynn, 28 November: the invalidate itself might occupy the mesh,
a touch of each line guaranteed.  The counts do not show a touch added
(the home nodes take 2.77 requests a 64-byte line sent as shipped and
2.85 with RI, t2-r1845 and r1846; the read that invalidates is the
NIC's one read of the line).  And Mike, the same day: reusing pages
young slowed READs "without any invalidate".  Set together (the table
is in X10): as shipped 80.9 to 82.4 GB/s at 1.11 to 1.20 bytes of
memory a byte sent; reused young 78.7 to 80.1 at 1.01 to 1.02; RI 74.3
to 75.4 at 0.24 to 0.26; and reused at 150 us, which saves no memory,
82.29.  The drives slow as the write-backs go, by either way, and not
by whether the line is in the cache when the drive writes it (present
when reused young, absent with RI and as shipped).  Why is not known;
X10's question 8 now asks it with both cases.  Snoops were not counted
in an RI pass.
