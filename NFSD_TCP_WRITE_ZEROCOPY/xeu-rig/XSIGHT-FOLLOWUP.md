# Xsight's replies: what to work through on tardis1 (from 20 October)

The handoff for a tardis1 session that follows up Xsight's answers to
Mike's note. It adds to "20 October: tardis1's boot into the v7.3-7
kernel" in `README.md`, which comes first: do its steps 1 to 6 on the
new kernel (build 491), then these. Nothing here changes the kernel series.

Where things are:

- **What we asked and what they said, item by item**:
  `../xsight-email-checklist.md`. It quotes both replies under the
  items they touch, gives each a status and our reading, and ends with
  the points for our reply. This file is the work behind those points.
- **The note as sent**: `../xsight-uncounted-loss-email.txt` (as of
  `ecca41eba8bb`).
- **Our xeu patches** (Patch0 to Patch7 of the kmod-xsight 2.0.1 spec,
  Release 5 to 7; the FIFO counters are Release 7, kernel-rpmtree
  `7a06a06`): in `kernel-rpmtree`, the `xsight-WIP3` branch and after
  (not `main`); `build-kmod.sh` builds them. The rx_ip_align one is also in
  `../xeu-SGL-compat-receive-placement/`.
- **Rules that hold**: `settled.sh` before every run and its audit
  after; reloading `xeu` and anything that takes a port down while
  the client has it mounted is Mike's; the client is shared (check
  `uptime`, no `logperf` or `fio`, before a battery). **Nothing is sent
  to Xsight but by Mike**: the session drafts, he sends.

## What they answered, in short

The two replies (Ian Wigmore's, from the dev team, and Don Wallwork's
through him), weighed on 20 October; the checklist has the detail.

- **Taken**: the RX FIFO counters (xeu will add them), the refill
  retry (a real bug; they will fix it by returning the NAPI budget),
  receive buffers smaller than a page (as page frags), the RSS table
  (not said for the key and hash function).
- **Answered in part**:
  - **The FIFO**: a non-zero drop count is a rate mismatch; the FIFO
    is the port's whole 2 MiB, nothing more to give. New: **xeu drives
    only two XDMA engines per port** (an IOB interrupt restriction),
    less DMA capacity than their DPDK driver; and Don suggests the XDMA
    engines may stall on memory bandwidth. No figure for what two
    engines sustain.
  - **The hash**: over a 13-byte input, IPv4 source, destination,
    source port, destination port, then the 8-bit protocol. Standard
    RSS takes 12 bytes, no protocol byte, which likely explains why
    none of our field orders matched. Not said: which key bytes, the
    byte order.
  - **IRQ placement**: declined as "the way most drivers implement
    it". Fair for spreading across ports (mlx5, bnxt and i40e do not
    either), not for the hint: those set only the hint
    (`irq_update_affinity_hint()`), so a placement made by hand
    survives the port being opened again; xeu's
    `irq_set_affinity_hint()` resets it on every open.
- **Not yet**: pause frames and interrupt deferral, "we will
  investigate" (they also say xeu supports deferral, which the hang
  contradicts).
- **Asked of us**: should `rx_refill_thresh` vary by use case?
- **Rejected on a misreading: rx_ip_align.** They answered it as the
  CPU's alignment of the IP header (`NET_IP_ALIGN` is 0 on arm64 on
  purpose). It is the storage DMA's alignment of the payload: at
  2 mod 4 no loaned page can go to NVMe as direct I/O. Our patch's
  subject led with the header, which invited the answer.
- Ian's covering note puts the two-port limit in "E1's DRAM
  bandwidth"; it is the server's DRAM.
- Don also advised 8 rings and rings of 512 or 1024 for bursts. We
  measured both already (eight rings three times, no gain, the rings'
  CPUs 58 to 70% idle; two ports best at rings of 128); his rule of
  thumb is for packets under 512 bytes, ours are 7792.

## The work, in order

Each item says why, what to run, and what the result decides. Write
each up in this file under its item (date, build, logs under
`$L/xsight-<item>/`), as docs commits at the tip of
`…-v7.3-7`, with the grouping check.

### X1. The hash: compute it (an hour, no reload)

**Why.** Closes item 3c of the checklist, or makes the follow-up
question exact; and a computed hash lets `rss-place.py` place a flow
before it connects instead of after its first packets.

**Run.** With Toeplitz selected (`ethtool -X enp161s0f0 hfunc
toeplitz`), record the key (`ethtool -x enp161s0f0 > $L/xsight-x1/key.txt`).
Then one connection at a time, each from a known client port, so that
each hash belongs to a known tuple: `iperf3 -s -B 192.168.1.211 -D`
here, and from the client `iperf3 -c 192.168.1.211 -P 1 -t 5 --cport
<port>` for eight or so ports, with `timeout -s INT 5 bpftrace
xeu-rx.bt` beside each (load it at idle first); the client's address
from `ss -tn` here. Write one line per connection, "CLIENT_IP
192.168.1.211 CLIENT_PORT 5201 HASH" (the hash as `@flow` prints it),
and run

    ./toeplitz-check.py $L/xsight-x1/key.txt $L/xsight-x1/flows.txt

It tries the 13-byte and 12-byte inputs, the key from each starting
byte, each field's byte order and the hash's, and prints what matches
every flow (`./toeplitz-check.py --selftest` checks the hash itself
against Microsoft's published vector). Then check what `rss-place.py`
assumes: that bits 13 and up of the hash pick the table entry.

**Decides.** A match: item 3c answered, and the input recorded here.
No match: the question back to them names the 13-byte input we tried
and the key offsets and byte orders it failed in.

**Done, 20 October, build 491: no match; the table bits confirmed.**
Logs in `$L/xsight-x1/`.

- **Selecting Toeplitz.** `ethtool -X enp161s0f0 hfunc toeplitz`
  fails with `EINVAL`, as `../XEU_CONVERGENCE.md` recorded on 7.1:
  the port reports no function while Spooky is set, so the CLI's
  request changes nothing and the core refuses it before `xeu` is
  called. `ynl` sets it (the tree's, `--no-schema`: tardis1 has no
  `jsonschema`):

      python3 tools/net/ynl/pyynl/cli.py --no-schema \
          --spec Documentation/netlink/specs/ethtool.yaml \
          --do rss-set --json '{"header": {"dev-name": "enp161s0f0"}, "hfunc": 1}'

  `ethtool -x` then shows `toeplitz: on`. Port a stays on Toeplitz
  until `xeu` is reloaded; `settled.sh` does not audit the function.
- **The key**: the 40-byte Microsoft key, `6d:5a:56:da:…:01:fa`, then
  28 zero bytes. `toeplitz-check.py` reads every hex digit in its
  KEY file, so give it the key line alone (`key-line.txt`), not
  `ethtool -x`'s whole output: the table's numbers break it.
- **Ten flows**, one iperf3 connection at a time from 192.168.1.106
  to 192.168.1.211:5201, client ports 40001 to 40008, 40101 and 41000,
  each a single flow of 13 to 29 GB in `xeu-rx.bt`'s `@flow`
  (`flows.txt`). The first captures of 40004 and 41000 recorded no
  flow on port a although iperf3 ran; repeated with a 15 s trace
  (`rx2-*.txt`) they did. Not explained. The same eight ports under
  Spooky are in `spooky/`.
- **`toeplitz-check.py`: no combination matches every flow**
  (`check.txt`): neither the 13-byte input (addresses, ports, the
  protocol byte) nor the 12-byte one, with the key from any of its 68
  starting bytes, each field in either byte order, the hash as
  computed or byte-swapped. So the question back names exactly that.
- **`rss-place.py`'s assumption holds**: for all ten flows the table
  entry `(hash >> 13) & 127` names the ring the flow was on, and 13 is
  the only shift that does (the low seven bits do not). A flow can be
  placed from its first packet's hash, as now; not before it connects.

### X2. The FIFO without NFS: is it the card's DMA or the host (an hour)

**Why.** Don gave two causes for FIFO drops beside bursts: xeu's two
XDMA engines, and the engines stalling on memory. Plain TCP separates
them from NFS: it has no copy into the page cache and no drives.

**Run.** The xeu that comes with the new kernel has the FIFO counters
(Mike, 20 October): `echo Y > /sys/module/xeu/parameters/rx_port_stats`
(default N), then `ethtool -S enp161s0f0 | grep port_rx_fifo_tc0` lists
`drop_packets` and `lines`. One port at the one-port setting: plain TCP with the receivers
discarding (`iperf2port.sh`, as in 5b of `../XEU_CONVERGENCE.md`;
49.8 GB/s before), then copying into a small buffer, each three times,
the FIFO's drops and fill sampled as in "15 October, late: the note
to Xsight" (`$L/b474xs/runs.sh`). Then the same with
`copybench` (built from `copybench.c` here) loading memory beside it on
CPUs the rings and receivers do not use, at two or three levels of
memory traffic (`copybench stp <threads> <first cpu> <seconds>`;
`memcost-log.sh` measures the traffic, `../LOAN-PERFORMANCE.md` "The
measure" says how).

**Decides.**
- Drops with the receivers discarding, at about 6 Mpps: the card's
  side (the XDMA engines or bursts the FIFO cannot hold), with no host
  copy involved. That is the case for asking what two engines
  sustain, and whether the IOB restriction can be lifted.
- No drops discarding, drops once memory is loaded, rising with the
  load: Don's memory stall; ask what latency the engines tolerate.
- Neither: the drops come with NFS's own burstiness (as the paced
  runs suggest), and the reply says so.

**Done, 20 October, build 491: the second case, memory.** Driver
`$L/xsight-x2/x2.sh` (and `rerun.sh`), log `x2.log`, `rerun.log`.
Port a alone, `iperf2port.sh a 16 20` at the settled setting, the
FIFO sampled once a second, `memcost-log.sh` beside each run;
`copybench stp <n> 56 34` on port b's ring CPUs (56-63, idle with only
port a in use). Requests to memory as `memcost-read.py` gives them,
1e9/s.

| run | GB/s | FIFO drops | ring drops | FIFO fill, max lines | copybench | requests to memory |
|---|---|---|---|---|---|---|
| discard, three runs | 49.71 to 49.82 | **0** | 118,610 to 286,679 | 1 | none | 0.01 |
| copy, three runs | 49.24 to 49.85 | 4,471 to 16,000 | 101,069 to 405,061 | 4,084 to 14,078 | none | 0.27 to 0.32 |
| discard | 49.56 | **0** | 561,044 | 1 | 2 threads, 27.4 GB/s | 0.92 |
| copy | 46.18 | 100,156 | 185,582 | 11,921 | 2 threads, 26.4 GB/s | 1.03 |
| discard | 49.65 | **0** | 422,937 | 1 | 4 threads, 47.3 GB/s | 1.58 |
| copy | 46.49 (and 47.03) | 100,999 (and 218,713) | 140,121 | 16,229 | 4 threads, 45.1 GB/s | 1.60 |
| discard | **45.22, 45.15** | **520,618, 599,969** | 303,409, 272,890 | 9,924, 15,410 | 8 threads, 64.7 and 64.8 GB/s | 2.27, 2.28 |
| copy | 40.36 | 302,880 | 115,886 | 15,034 | 8 threads, 62.4 GB/s | 2.12 |

- **Discarding, at line rate and about 6 Mpps, the FIFO never drops
  and never fills** (one line at most), with or without memory loaded
  up to four copybench threads. So the two XDMA engines carry a port at
  line rate when memory is free: it is not the card's side.
- **With the memory loaded harder, the FIFO drops with no host copy at
  all**: eight copybench threads (65 GB/s of copying, 2.3e9 requests a
  second) and the receivers discarding gave 520,618 and 599,969 FIFO
  drops and 45 GB/s, twice. Copying, the drops start with the copy
  alone and rise with the load. That is Don's case: the engines stall
  on memory. The question back is what latency the engines tolerate,
  and how much a FIFO of 2 MiB covers at 50 GB/s (about 40 us).
- **The rings tail-drop in every run** (101 to 561 thousand in 20 s),
  the FIFO dropping or not: a separate loss, on the host's side of the
  DMA, not asked about here.
- The first copy-cb4 (47.03 GB/s, 218,713 drops) ran beside a module
  build (X4's), so it was repeated: 46.49 and 100,999.
- `settled.sh apply` at the end of `x2.sh` found the client briefly
  unreachable; the audit after was the settled setting.

### X3. rx_ip_align: the evidence for the reply (tardis2, then tardis1)

**Why.** The rejection rests on a misreading; the reply needs the
payload case in numbers, not argument.

**Run.** The new kernel counts each loaned WRITE's outcome
(`nfsd_write_dio_direct`, `_mem_misaligned`, `_gap_misaligned`;
`bpftrace -e 'tracepoint:nfsd:nfsd_write_dio_* { @[probe] = count(); }'`).
Two loan runs at the same setting, `xeu` loaded with `rx_ip_align=0`
and with `2` (a reload: Mike's), counting the outcomes and the rate.
**tardis2 is the host for this**: its two DP800s take SGLs (dword
alignment, no virtual boundary), so there a loaned page at 4-byte
alignment can go straight to the drive and rx_ip_align is the whole
difference. Run it on tardis2's nvme4 and nvme5 alone. On tardis1 only
a `prp` cell shows anything (`256 1048576 8 prp step-on-n16` onto
nvme0's export, as step 5 of the boot section): there a loaned WRITE's
gaps refuse it anyway, so the A/B shows `mem_misaligned` moving to
`gap_misaligned`, not to `direct`. tardis1's `sgl` cells, onto the
NVMe/TCP target, take arbitrary pieces and go direct at either
setting, so they cannot show it.

**Decides.** The expected result, `mem_misaligned` all at 0 and mostly
`direct` at 2, is the reply's evidence. Draft the paragraph: the payload
lands at 2 mod 4 (`NET_SKB_PAD` 64 + 54 bytes of headers); NVMe's DMA
needs 4-byte alignment; so every loaned WRITE is copied; `NET_IP_ALIGN`
is about the CPU's header loads and rightly 0 on arm64, which is not
this. And ask the question behind the patch: **can the E1 shift only a
frame's first buffer (a receive pad, or header split)**, so that a
frame's continuation buffers are aligned too? A driver cannot do that
alone (see `../xeu-hds-experiment/` for what was tried in software).

**Done, 21 October, build 491 on tardis2: at 0 every loaned WRITE is
refused, at 2 every one goes direct.** Driver `$L/xsight-x3/x3.sh` on
tardis2, log `x3.log`, runs `$L/x3-align{2,0}-{1,2}` there. A detached
worktree of this branch at `/var/tmp/x3-tree` on tardis2 (its clone's
checkout untouched; gitlab refuses root's key there too, so the
commits went over as a bundle). Port a onto the two DP800s alone,
loan at 64 WRITEs (`FS_A="/hs/nvme4 /hs/nvme5" WRITES=64 WARM=10
RUNTIME=25`), two runs at `rx_ip_align` 2, xeu reloaded at 0 with the
region kept (same `phys_base`, none escaped), two runs, xeu reloaded
at 2; bpftrace counted every `nfsd_write_dio_*` outcome beside each,
and `settled.sh`'s `EXP_XEU_rx_ip_align=0` held the audit to 0 ("off
the settled setting in: rx_ip_align=0").

| `rx_ip_align` | written direct | `mem_misaligned` | written as | nfsd CPUs | ring drops | client retransmits | GB/s |
|---|---|---|---|---|---|---|---|
| 2 | 280,416, 280,000 | 0 | direct | 1-2% | 0, 0 | 72, 79 | 5.77, 5.77 |
| 0 | 0 | 281,600, 281,920 | dontcache (a copy into the page cache) | 12% | 1,069, 502 | 1,111, 539 | 5.78, 5.83 |

- **The A/B is the whole of it**: every loaned WRITE was refused direct
  I/O for memory alignment at 0, and none at 2; no `gap_misaligned`
  either way, as the DP800s have no virtual boundary. The payload at 2
  mod 4 is the only thing in the way.
- **The rate does not move** (5.77 to 5.83 GB/s): the two DP800s are
  the limit at either setting. What moves is the cost: nfsd's CPUs 12%
  against 1 to 2%, and the client retransmitting ten times as much.
- **Getting it run**: the first attempt stopped at the audit, nvme0
  being mounted also at `/mnt/nvme0` for someone else's work on
  tardis2; Mike rebooted tardis2 and it ran after. nfs-server does not
  start at boot there: `systemctl start nfs-server` before
  `settled.sh apply`.

### X4. The affinity hint: a patch and its test (Mike reloads)

**Why.** Their answer was the script; the script's placement does not
survive a down and up or `ethtool -G`, because xeu sets the affinity on
every open. The fix is one call, as mainline drivers do it.

**Run.** A seventh xeu patch: in `xeu_setup_rings_irq()`, set the
affinity once when the vectors are first set up and the hint with
`irq_update_affinity_hint()` on each open (or leave the affinity to the
admin entirely, as i40e does). Build with `build-kmod.sh`; Mike
reloads. Then: place port b's interrupts by hand, `ip link set
enp164s0f0 down; ... up`, `ethtool -G enp164s0f0 rx 128`, and read
`/proc/irq/<n>/smp_affinity_list` after each: the placement must
stay. `settled.sh audit` should no longer need to put it back.

**Decides.** Attach it to the reply, with the before and after.

**Done, 20 October, build 491: the placement holds.** Logs in
`$L/xsight-x4/`. The patch is Patch8 of `xsight.spec`, Release 8
(`kernel-rpmtree` `xsight-affinity` branch, not pushed).

- **Before**, Release 7 (`before.txt`): port b's IRQs, placed on
  56-63 by `settled.sh`, went back to the driver's 0-7 after a down and
  up and after `ethtool -G rx 128`, under the same IRQ numbers. **The
  async ring's IRQ went from 57 to 0-63 as well, though xeu gives it no
  hint**: closing frees the IRQs and disables MSI-X, and that resets the
  affinity whatever the hint. So `irq_update_affinity_hint()` alone, the
  one call this item proposed, would not have kept a placement.
- **The patch** records each IRQ's affinity (rx, tx and async) when
  `xeu_close()` frees it, sets it again when `xeu_open()` requests it,
  and sets the driver's spread only as the hint.
- **After**, Release 8 (`after.txt`): every IRQ of port b, the async
  one included, stayed on 56-63 through a down and up, `ethtool -G rx
  128` and `-G rx 256`; the hints still name 0-7. Then plain TCP into
  port b (`MODE=trunc iperf2port.sh b 16 20`): 49.53 GB/s, its ring
  CPUs 50% busy and port a's 1% (`after-load-b.txt`).
- **The reload** (`reload.txt`): `rpm -ivh --force` of Release 8 and
  `rpm -e --justdb` of Release 7, so the 462 and 463 kmods stay; `rmmod
  xeu; modprobe xeu`; `port-setup.sh` for each port (`bringup.sh`
  refuses while the region exists); `settled.sh apply`. On 7.3 the
  region outlives the pools, so it was left bound and the reloaded
  ports found it again (same `phys_base`, 32768 pages, none escaped);
  do not unbind it first, as the 7.1 note in `../XEU_CONVERGENCE.md`
  did. The reload left `min_free` 0 and `alloc_fail` 4 (0 before): the
  region ran dry once while the ports came up, likely the two ports'
  default eight rings before `port-setup.sh` cut them to four. Not
  checked.
- Not tested: `ethtool -L`, which goes through the same close and open.

### X5. rx_refill_thresh: our answer to their question (two runs)

**Why.** They asked whether the threshold should vary by use case. A
module parameter will not go upstream; what will is a value the
driver derives, if one exists.

**Run.** First gather what set it: `rx_refill_thresh` 8 has been part
of the setting since 10 October (`README.md` "15 October" sections;
`../XEU_CONVERGENCE.md`, the 8 x 64 rings at threshold 2 among them).
Then on the new kernel, one port and two ports at the settled setting,
the driver's default against 8, three runs each, the rings' tail drops
and refills beside the rate.

**Decides.** If 8 matters only with small rings, or with buffers
smaller than a page, the answer is a threshold derived from the ring
size (and buffer size), not a parameter; if it makes no difference on
this kernel, say so and drop the patch.

**Done, 20 and 21 October, build 491: it is the ring's size.** Driver
`$L/xsight-x5/x5.sh`, log `x5.log`, results `results-x5.tsv`; runs
`$L/x5-*`. Copy mode, xeu Release 8, `twoport.sh REFILL=` (new for
this: `REFILL=<n>` sets `rx_refill_thresh` for the run, which xeu reads
every poll, and the audit holds it there through `EXP_REFILL`), 32 and
8 by turns, the eight drives trimmed before each pair, `WARM=10
RUNTIME=30 REST=120`. Ring drops, FIFO drops and retransmits are the
10 s window's.

**What set 8.** It came with build 462 (`xeu.conf`, 9 October) in the
same runs as the page pool's LIFO stack and deferred frees, which cut
`rx_pp_alloc_empty` from 1,077 to 11 in 10 s; `../XEU_CONVERGENCE.md`
says that cannot be put down to any one of them. The only isolated
measure was eight rings of 64 at threshold 2 (13 October): ring drops
104 and 59 down to 12 and 37, the rate level. So this is the first
measure of 8 against 32 alone.

| two ports, rings of 128 | GB/s | drives | ring drops a / b | FIFO drops | client retransmits |
|---|---|---|---|---|---|
| 32 | 57.48 | clean | 3,997 / 4,147 | 0 | 9,593 |
| 32 | 53.02 | two stepped down | 2,845 / 3,479 | 0 | 8,304 |
| 32 | 56.83 | clean | 5,317 / 5,312 | 0 | 11,299 |
| 8 | 50.55 | two stepped down | 1 / 4 | 0 | 224 |
| 8 | 58.13 | clean | 6 / 15 | 0 | 37 |
| 8 | 52.40 | clean | 6 / 5 | 0 | 34 |

| one port a, eight drives, rings of 256 | GB/s | ring drops | FIFO drops | client retransmits |
|---|---|---|---|---|
| 32 | 45.53, 46.35, 45.42 | 7, 22, 12 | 1,929, 5,072, 4,581 | 1,978, 5,186, 4,773 |
| 8 | 45.79, 46.63, 46.11 | 0, 0, 0 | 3,043, 2,748, 1,157 | 3,251, 2,970, 1,747 |

- **On rings of 128, 32 drops at the rings and 8 does not**: 2,845 to
  5,317 frames a port in 10 s against 1 to 15, in all three pairs, and
  the client retransmits 8,304 to 11,299 against 34 to 224. 32 is a
  quarter of a 128-entry ring left empty before a refill.
- **On rings of 256 it makes no difference**: the rate level (45.4 to
  46.6), the rings dropping 0 to 22 either way; the loss there is the
  FIFO's, and the retransmits follow it.
- **The rate on two ports does not separate**: 57.48 and 56.83 clean
  at 32, 58.13 and 52.40 clean at 8. Fewer ring drops, not more rate.
- **The answer to Xsight**: not a parameter by use case, a threshold
  derived from the ring's size. A quarter of the ring drops; an eighth
  (32 of 256) and a sixteenth (8 of 128) do not. Something like
  `min(32, size / 8)` keeps the driver's 32 for rings of 256 and up.
- The tail-drop and page-pool counters were sampled once a second (a
  port open zeroes them, and `twoport.sh` opens the ports at the start
  and in its cleanup); summed over a whole run they include the
  warm-up and are in `x5.log`. A first attempt that read them before
  and after a run gave negative counts and was stopped
  (`aborted/`).
- **Three stops on the client, not the runs**: ssh to the client timed
  out at 10 s twice (the audit before ab32-2, a mount in a32-1), and in
  a32-2 an ssh's connection died after it was made and the run waited
  ten minutes. The client was idle each time a few minutes later. The
  rig's ssh now waits 30 s to connect and ends a dead connection after
  30 s (`ServerAliveInterval`), and `x5.sh` skips a run it already
  has.

### X6. Interrupt deferral and pause: a reproducer they can run

**Why.** Both are "we will investigate". Make that cheap for them.

**Run.** Write `defer-repro.sh` from `$L/b474xs/defer.sh`: the port
under plain TCP load (no NFS), the two settings written, then each
second for 10 s the rings' frame counts, `/proc/interrupts` for the
port, and the NAPI state (`ynl --family netdev --dump napi-get` if the
tool is here); then the writes of 0, and the down and up. Record one
run. For pause, the commands of the note's 2b in one script, with the
FIFO fill and the client's pause counters sampled.

**Decides.** Nothing on our side; attach them to the reply.

**Done, 21 October, build 491, tardis1 port a, xeu Release 8: both
reproduce.** The scripts are `defer-repro.sh` and `pause-repro.sh`
here; their records are in `$L/xsight-x6/defer/` and
`$L/xsight-x6/pause/`. Each ended at the settled setting.

- **Deferral** (`defer.txt`): the load at 6.3 million frames a second
  and about 250,000 Rx interrupts a second; with
  `napi_defer_hard_irqs` 2 and `gro_flush_timeout` 50000 (ynl shows
  both on every NAPI) **the Rx interrupts fell to 0 in the first
  second and stayed there**, while frames went on for about 5 s with
  no interrupt (4.3 million a second, then 2.2), then stopped (120,646,
  then single digits). Both written back to 0: still nothing, and the
  client did not answer a ping over the port. A down and up brought it
  back. Nothing logged. New against the note: the interrupts stop at
  once; what carries the frames for those seconds is presumably the
  GRO flush timer.
- **Pause** (`pause.txt`, `*.samples`): plain TCP copying with eight
  copybench threads, the client's port obeying pause. `tx on` with the
  port open: 42.60 GB/s, the FIFO to 15,638 lines (xoff is 12,288),
  419,218 FIFO drops and 619,080 ring drops, **0 pause frames at the
  client**. Opened with `rx on tx on`: 42.00 GB/s, **0 ring drops and
  1,458,125 FIFO drops**, the FIFO at most 12,113 lines, just under
  xoff, and **0 pause frames**. As on 11 October; new is the FIFO held
  at xoff with pause on, as if the port acted on xoff by dropping
  rather than by sending pause. `port_rx_fifo_fc_lines` follows the
  fill, and read 32767 once in the second case.

### X8. The receive loop: two costs only the driver can remove (from FLAMEGRAPH, 23 October)

Both were found by profiling the one-port loan run on tardis2 (build
494, kmod-16k-xsight `-8`; `../FLAMEGRAPH/`, rounds 01 and 02). The
rings spend 83 us a 1 MiB WRITE, and these two are 15% of it. We have
no source for the `-8` driver on tardis2 (the copy under
`~/rpmbuild/xsight/BUILD` is July's and has no `rx_buf_size`), so they
are for Xsight, with the numbers:

- **The first read of each frame is a cache miss, 6.2 to 6.8 us a WRITE
  (7.3% of the rings).**
  - 85% of `eth_type_trans` is one stall: the load of the Ethernet
    destination at `eth_type_trans+0x64` (`ldr x1, [x3, x1]`), the first
    touch of a line the card wrote. The cost is given a WRITE, not a
    frame: xeu's `rx_packets` counts 41.7 a 1 MiB WRITE, more bytes than
    a frame at MTU 7792 holds, so how many frames a WRITE takes is not
    known from it.
  - xeu builds the skb (`napi_build_skb`) and calls `eth_type_trans`
    with no prefetch.
  - mlx5, ice and others prefetch a frame's first lines
    (`net_prefetch()`) when its completion is seen, or a frame or two
    ahead. That puts the miss under the work on the frames before it.
  - With `rx_ip_align=2` the Ethernet, IP and TCP headers with
    timestamps run from byte 2 to byte 68, so they span two 64-byte
    lines. The second miss is likely in `tcp_gro_receive`'s own time,
    2.07 us a WRITE in round 05 (GRO's merging is 11.6 us a WRITE in
    all). A prefetch of both lines would hide that one too.
- **Re-arming the receive interrupt through the irq core costs about 2.4 us
  each time, 6.5 us a WRITE (7.85% of the rings).**
  - `xeu_rx_poll` calls `enable_irq()` after each poll (99.9% of
    `enable_irq`'s cost).
  - There are 2.72 receive interrupts a WRITE: 5,825,996 over the
    2,139,688 WRITEs of run r3-3, counted from `/proc/interrupts`, which
    starts again when the port opens.
  - The interrupts are `ITS-PCI-MSIX`. So each unmask writes the MSI-X
    vector control word in the BAR, and updates the LPI's configuration
    with an ITS `INV` command and a wait, all under the descriptor's lock
    with interrupts off. Perf without pseudo-NMI books 97% of it on
    `_raw_spin_unlock_irqrestore`.
  - mlx5, ice and bnxt leave the vector unmasked and re-arm through the
    device (an interrupt doorbell or mask register in the BAR), one
    posted write a poll.
  - The question for Xsight: does the E1 have such a register, and can
    xeu use it?

**Decides.** Nothing on our side until there is source or a build to
try. With the source each is a few lines, and a test is an xeu reload
(Mike's to authorize). For the reply (X7), the two numbers, with the
flamegraphs of `../FLAMEGRAPH/02-refs-valid/`.

### X9. Small messages: flow steering, rings and coalescing (from FLAMEGRAPH rounds 150 to 152, 19 November)

**What we measured (tardis2, xeu Release 17, 4 KiB random NFS READs at
3.6 M a second, two ports, 4 rings of 256 a port).**  The server spends
15.8 us of CPU a READ, some 9 of it in the network (round 150).  There
are no extra packets to save: 0.87 in and 0.79 out a READ, pure ACKs
0.09, no delayed ACKs or retransmits (round 151).  Where the softirqs go
(round 152, t2-r1201, per READ):

| | ring CPUs (0-7, 56-63) | nfsd's CPUs (8-55) |
|---|---|---|
| NET_RX softirqs | 0.348 | 0.447 |
| of them RPS IPIs | 0.077 | **0.447** |
| packets up the stack | 0.125 | **0.742** |

The rings' own polls batch well enough: about 0.27 a READ for 0.87
frames in and 0.79 completions out, some 6 a poll.  The cost is the
hop: 86% of received frames are handed by RFS from the ring's CPU to
the nfsd CPU that owns the connection, an IPI and a softirq of their
own (1.66 frames each), with the skb's lines moving between cores and
the reply's skb freed back on another (`tcp_wfree` is the top DRAM
miss, 3.5% of them).  Every softirq on nfsd's CPUs is one of these IPIs.

**What only the card and driver can remove.**

1. **Accelerated RFS.**  xeu has no `ndo_rx_flow_steer`, ntuple filters
   or `rx_cpu_rmap`.  With them the card steers each connection to a
   ring whose vector is on the CPU that consumes it, and the hop goes.
   Questions: can the E1 match a TCP 4-tuple to a ring, how many such
   rules, and at what cost to insert and remove one?
2. **Many small rings.**  The other way to land a frame on its CPU:
   a ring a CPU, with RSS spreading flows over them and no RPS.  Each
   ring posts its own receive buffers from the fixed region, which must
   stay inside the L3 (32 MiB), so rings must shrink as they multiply:
   48 rings of 32 post what 4 of 256 a port do now.  Questions: the
   E1's limits on rings a function and the smallest ring that keeps
   up (`XEU_MIN_RING_SIZE` is 16, "arbitrary"); at 8 rings a port, at
   load, Release 15 once ran the region dry (`alloc_fail`).
3. **Completion coalescing in the card.**  `ethtool -c` is not
   supported; `xsl_rm_ring_config()` is passed 0 for
   `cmpl_prod_refl_coalesce_val`, and `XSL_DMA_INT_COALESCE_MODE_HW`
   is never used.  We stand in for it with NAPI's deferral (2 polls,
   10 us timer).  Questions: what do the coalescing value and the HW
   mode do, and can xeu expose them (and adaptive moderation) through
   `ethtool -c`?
4. **One NAPI context a ring pair.**  Each pair has two contexts and
   two vectors, on two CPUs.  This one we could do ourselves:
   `kernel-rpmtree` `081f549`, Patch16
   `xeu-reap-a-TX-ring-s-completions-in-its-RX-ring-s-poll.patch`
   (Release 18, parameter `tx_in_rx_napi`, needs `irq_msix_mask`).
   **Tried and dropped (FLAMEGRAPH round 153):** it worked (no TX poll
   ran) and halved the ring CPUs' softirqs at 8 rings of 64, but saved
   no CPU (15.75 us of server CPU a READ against 15.80 on Release 17),
   and 8 rings alone saved none either (15.66).  The patch is
   `patches/dropped/0029`; kernel-rpmtree is back at Release 17.  Not a
   question for Xsight.

**Decides.**  Questions 1 to 3 go in the next reply (X7).  4 is done.

### X10. Sent READ data, and WRITE data on the drives, written back to DRAM (from FLAMEGRAPH rounds 190 to 201, 24 to 26 November)

**What we measured (tardis2, READ passes at 81 to 82 GB/s, EF5C at the
settled setting).**  The drives write 82.2 GB/s into the mesh and the
NIC reads 84.9; the memory takes 101.9 GB/s of requests, of which the
system cache's evictions, 66.6, are the drives' data written back to
DRAM, nearly all of it replies the NIC has read or is about to (round
192).  The NIC sends these replies at about 10 GB/s a TX queue, where
it sends iperf3's pages at up to 22 on the same four queues (round 191;
iperf3 99.35 GB/s on both ports against NFS's 82): the NIC's reads
share the memory with the drives' writes and their write-backs, 164.7
GB/s of DMA in all.  From the host we cannot drop a sent reply's dirty
lines: `dc ivac` (`dcache_inval_poc()`) at EL2 costs as much memory
traffic as leaving the line to be evicted, 1.84 against 1.83 a line
(round 194, a test module at rest), and 4.1 us per 256 KiB.  The
account is `../SLC_WRITEBACK_RESEARCH.md`.

**The drives slowed under NFS (FLAMEGRAPH round 201, 26 November;
added at Mike's request).**  On the setting since then (the NFS
socket's bytes in flight bounded lower: 1.25 MiB a connection, 128 KiB
below TCP), a READ pass reads 82.19 GB/s with each drive 12.3 to 15.3
commands deep, 10.2 GB/s a drive and 0.31 to 0.39 ms a 256 KiB read
(iostat), the drives writing 82.4 GB/s into the mesh and the NIC
reading 85.1, the memory taking 97.6 GB/s of requests of which 64.9
are the system cache's evictions (t2-r1742).  The same drives read
locally with fio, all eight at once and nothing else running, 256 KiB
reads (`../FLAMEGRAPH/201-tsq-128k/depth-fio.sh`):

| | GB/s, all eight | each drive | commands in flight | each read | memory |
|---|---|---|---|---|---|
| fio, 8 deep | 80.99 | 10.0 to 10.2 | 7.7 | 0.200 ms | 0.6 GB/s |
| fio, 14 deep | 100.39 | 12.5 to 12.6 | 13.5 | 0.280 ms | 11.7 GB/s |
| fio, 32 deep | 104.96 | 13.1 | 31.3 | 0.627 ms | 74.9 GB/s |
| fio, 64 deep | 105.11 | 13.1 | 63.0 | 1.260 ms | 105.0 GB/s |
| NFS READ, t2-r1742 | 82.19 | 10.2 | 12.3 to 15.3 | 0.31 to 0.39 ms | 96.7 GB/s |

At the depth NFS gives them, the drives read 12.5 GB/s alone and 10.2
under NFS: each 256 KiB read takes 0.28 ms alone and about 0.36 with
the NIC's reads and the write-backs beside it.  The memory follows
what is in flight against the 32 MiB system cache: fio 14 deep holds
8 x 14 x 256 KiB = 28 MiB and the memory carries 11.7 GB/s, 32 deep
holds 64 MiB and it carries 74.9; NFS holds about 26 MiB on the drives
and about 11 MB in its sockets waiting for the NIC, about 37 MB, and
the memory carries 96.7.  So it is not the drives (105 GB/s alone) nor
the ports (98.31 with iperf3) that hold the READ at 82, but each drive
command slowed by about a quarter once the drives' writes and the
NIC's reads exceed the system cache together, and question 6 asks
what the E1 does to a device's write then.

**Questions (only the E1 can answer them).**

1. **A NIC read that invalidates.**  Can the E1's PCIe nodes issue
   CHI's ReadOnceMakeInvalid (or the like) for the NIC's TX DMA reads,
   for all of them or for a marked region or stream (a memory
   attribute, a TLP processing hint, an SMMU attribute), so that a line
   the NIC has read is dropped without a write-back?
2. **A discard for the CPU.**  Can the E1 be set so that `dc ivac`
   invalidates without writing back, or does it offer another cache
   maintenance operation that discards lines the kernel knows are
   dead?
3. **The system cache's policy for device traffic.**  How does it
   allocate and replace for PCIe writes and reads, and are there
   settings (no-allocate reads, partitioning, MPAM for devices) that
   keep a reply resident until the NIC reads it, or evict a line the
   NIC has read first?  For WRITEs the same the other way: keep the
   NIC's writes into the receive region resident until a drive reads
   them, and evict first a line a drive has read.
4. **Mixed DMA.**  What memory ceiling do they see with devices
   writing and reading at once?  We measure about 120 to 125 GB/s of
   memory traffic for mixed DMA (round 104), against 148 one way.

**The WRITE side (FLAMEGRAPH rounds 195 and 196, 25 November; added at
Mike's request).**  WRITEs have the same waste the other way round: the
NIC's DMA writes a WRITE's payload into the system cache, the drive's
DMA reads it from there, and the lines stay dirty after the drive has
the data, so they are written back to DRAM though the data is already
on media and the page is about to be refilled by the NIC.  Two-port
WRITE passes at 77.7 GB/s carry 124.6 GB/s of memory, 1.60 bytes a
byte written; a change that keeps the drives' queues deeper writes
78.1 but at 136.7 GB/s, 1.75 a byte, near the ~140 the memory carries
with both directions mixed, with the CPUs two thirds idle.  The mesh's
counters (round 196, `../FLAMEGRAPH/196-write-writebacks/`, t2-r1690
and r1691) split it: of the drives' 79.3 GB/s of reads, about 59 come
from DRAM (75%; 84% with the deeper queues), so most of a WRITE's data
is evicted before the drive reads it and makes two trips, while the
write-backs of data the drive has already read are only about 5.6 GB/s
(0.6 with the deeper queues).  Question 5 would save those 5.6 GB/s,
4.5% of the memory's traffic on a memory near its ceiling, and likely
more: a line dropped as the drive reads it frees room in the cache at
once, so other WRITEs' data still waiting for a drive is evicted less
often before it is read.  Question 3 asks for the rest: a policy that
keeps the NIC's writes resident until a drive reads them.

5. **A drive read that invalidates.**  As question 1 asks for the
   NIC's TX reads: can the E1's PCIe nodes issue ReadOnceMakeInvalid
   (or the like) for the NVMe drives' DMA reads of a WRITE's data, for
   all of them or for a marked region or stream, so that a line the
   drive has read is dropped without a write-back?  Nearly all the
   data the drives read for a WRITE lies in the receive region, a
   fixed range of pages set aside at boot (the 6% of WRITEs copied
   are not in it), so a per-range attribute would do.
6. **A device write when the system cache is full of dirty lines.**
   What does a PCIe write (the NVMe drives' DMA of READ data) wait on
   when the system cache must first write a dirty line back to admit
   it, and can device writes be set to bypass the cache or to allocate
   only into a share of it (write no-allocate, a partition, MPAM), so
   that the drives' commands keep the 0.28 ms they take alone?  Are
   there mesh or PCIe counters that show that wait?

**Reused pages: the memory saved, the mesh's data path the next
limit (FLAMEGRAPH round 205, 27 and 28 November; added at Mike's
request).**  A reply's pages are now reused for the next reply once
TCP knows the NIC has read them (`sunrpc.svc_reply_tx_volatile`, a
connection's sent pages moved to the reuse list when it fills its next
reply).  Then the drives' DMA lands on lines still in the system cache
instead of evicting a line to admit itself: memory falls from 1.18 to
1.02 bytes a byte sent, iperf3's level, but the READ falls 2.6 GB/s
and each drive command takes about 3.5% longer (round 201's per-command
trace).  A switch that holds a sent page that long before it may be
reused sweeps the page's age at reuse (tardis2, framed READ passes,
the NFS frame of the hard rule; `../FLAMEGRAPH/205-tx-volatile/`,
t2-r1803 to r1808):

| page's age at reuse, median | NFS READ GB/s | memory GB/s | a byte sent | HN-F data channel stalled, mean of 64 | each drive's reads in flight |
|---|---|---|---|---|---|
| as before (oldest first) | 82.42, 81.34 | 97.2, 97.9 | 1.18, 1.20 | 8.9%, 8.7% | 13.6, 14.3 |
| 32 to 64 us | 78.66 | 80.0 | **1.02** | **9.9%** | **15.3** |
| 128 to 256 us | 82.29 | 98.3 | 1.19 | 9.2% | 13.3 |
| 256 to 512 us | 81.26 | 114.5 | 1.41 | 7.4% | 12.5 |
| 256 to 512 us (mean 1,077) | 77.43 | **125.4** | **1.62** | **4.8%** | **9.8** |

(HN-F stalls: `arm_cmn` `hnf_txdat_stall` over the mesh's cycles.)
For reference, iperf3 sends 98.31 GB/s on the two ports and the drives
read 104.58 with local fio.  Reused young, the pages stay in the
cache and the memory is spared, but the home nodes' outgoing data
channels stall most and the drives slow; reused old, the stalls clear
and the drives' commands are fastest, but the memory reaches its
ceiling for mixed DMA (about 125 GB/s, question 4) and replies wait in
the sockets for the NIC.  The rate is best between, where it was
before.  The memory saved (about 17 GB/s) does not become rate,
because the cache's data path is the other limit.

**Where the stall is: the home nodes farthest from the ports (t2-r1811 and
r1812, 28 November).**  tardis2's mesh is 10 x 6, with 64 HN-Fs (two
at each crosspoint, x = 1 to 8 on rows 1 to 4), the memory's SN-Fs at
x = 0 and 9, and the I/O nodes (RN-I, RN-D) on rows 5 (13 of them) and
0 (8).  Counted on each HN-F by `nodeid` (`bynodeid=1`), the share of
its cycles its data channel is stalled, by row:

| HN-F row | reuse as before (81.19 GB/s) | reused young (80.50 GB/s) |
|---|---|---|
| 4, next to the drives' row | **30.9%** (by x = 1 to 8: 21 20 34 43 43 37 23 26) | **34.3%** (26 25 39 46 48 39 25 27) |
| 3 | 4.4% | 5.8% |
| 2 | 0.26% | 0.27% |
| 1, next to the ports' row | 0.03% | 0.02% |

**Which links are full (t2-r1813, 28 November).**  Counting each I/O
node's beats with one device working at a time places the eight drives
on row 5 (RN-Is at x = 0, 2, 7 and 9, two drives each) and the ports
on row 0 (port a at (7, 0), port b at (2, 0)).  Every home node does
the same work (evictions within 1% by row), so row 4's stall is its
place.  Each crosspoint's data flits by direction
(`mxp_*_dat_txflit_valid` and `_stall`) show it: the mesh routes along
the row, then the column, so all of a port's read data turns south at
its column and goes down one set of links, which carry 36, 51, 64 and
78% from row 4 to row 1 (every other column 6 to 18%) and hand the
port 75% of a link: 43 of the 57.6 GB/s a link of 32-byte flits
carries.  Those two columns' south links stall 36% at row 4 down to 0
at row 1, the row links feeding them stall with them (row 4's 27 to
40%, row 1's under 3%), and so do the links of row 5: the drives'
writes turn south at their home node's column, the ones for columns 2
and 7 wait (32 and 35% stalled), and the rest of the row waits behind
them (17 to 44% stalled, most next to the drives).  The memory's own
links are not full (14% carried).  So the drives' commands are slowed
by the NIC's reads on the mesh, one column a port.

**From the driver's source** (`xsl_dma_hsi.h`, `dma_drv.c`,
`xsl_rm_punit.c` of kmod-xsight 2.0.1): the TX buffer descriptor has
`TX_BD_CTRL_RI` (read-invalidate, the ROMI bit of ARUSER) and
`TX_BD_CTRL_RCI` (clean, then invalidate), "The Home Nodes must be
configured to enable this feature", which xeu does not set; the DMA
engine's rings and profiles take AxCACHE, AxQOS, snoop, routing and
stash settings; and the PCIe controllers have a steering table for
inbound reads and writes with stash, cache and snoop overrides, all
off.  **RCI tried (t2-r1814 to r1818, 28 November).**  An xeu patched to
set `TX_BD_CTRL_RCI` on transmitted page fragments (`xeu.tx_rci`):
integrity holds (fio verify, clean and with loss, 0 errors), and in
READ passes N, Y, N, Y the system cache's evictions fall from 1,047
and 1,056 M/s to 172 and 153, so tardis2's home nodes honour the bit.
The memory is about the same (1.22 and 1.21 a byte sent against 1.19
and 1.18: the line is written back at the read), the home nodes' data
channel stalls 14.6 and 14.3% against 8.9 and 8.6%, and the rate does
not gain (81.52, 81.20, 81.43, 79.07 GB/s).  Question 1 becomes: is RI
(`TX_BD_CTRL_RI`) supported the same way on tardis2, what does it do
with a line only partly inside the buffer (a segment's last line), and
is there anything beside a retransmit that reads a sent line again?

**RI tried (t2-r1825, 28 November).**  A prototype (sunrpc marks the
reply pages that are never read again; xeu sets `TX_BD_CTRL_RI` on
their whole cache lines only, a segment's shared end lines in buffers
of their own): 640 GiB read back clean with 0 verify errors, but 5
errors in 621 GiB with 0.05% loss.  Our TCP still retransmits data the
card has read but not yet completed, which RI has already dropped from
the cache; that is ours to fix (no retransmit at all on such a socket)
before RI's saving can be measured.  Seven more passes of RCI: 80.3
GB/s on average against 81.6 without, evictions 153 to 173 M/s against
1,028 to 1,114.

**RI measured (t2-r1832 to r1842, 28 November; no loss forced).**  With
`TX_BD_CTRL_RI` on the reply pages' whole lines the memory carries
0.25 bytes for each byte sent (19 GB/s against 93; memory requests 300
M/s against 1,490): READ data goes from the drives through the system
cache to the NIC without reaching DRAM, and the SN-Fs' links on the
mesh carry 1.8% against 13.8%.  But the READ falls from 80 to 81 GB/s
to 74.9 to 75.4, in five passes of five.  It is not our driver (the
same buffer descriptors with the bit unset read 79.48 against 79.33
without them) and not the mesh's stalls, which are unchanged on the
ports' columns and the drives' row.  Each drive command takes 20%
longer, 560 us against 468 for a 256 KiB read, and not in the home
nodes' request queues: no request is refused with or without RI, and
their occupancy is lower with it (172 against 222, t2-r1845 and
r1846).  It shows at the drives' four I/O bridges (0x28, 0x12c, 0x3ac,
0x4ac): `rnid_wrt_occ_ovfl` for each write is 0.100 with RI against
0.082, 22% more, at every one of the four, while the ports' bridges'
`rnid_rrt_occ_ovfl` for each read falls 29% (t2-r1848 and r1849).
`rnid_wrt_throttled` on the drives' bridges is about three counts a
write with or without RI (3,835 M/s over the four at 81.5 GB/s): what
throttles a write tracker there, and what does it cost?

**The invalidate is not needed for it (Mike, 28 November).**  Reusing
reply pages young, with no RI, slows the drives in the same way and
less:

| | memory, bytes a byte sent | NFS READ GB/s | drives' reads in flight |
|---|---|---|---|
| as shipped (t2-r1803, r1808, r1832, r1841, r1845, r1848) | 1.11 to 1.20 | 80.9 to 82.4 | 13.6 to 14.3 |
| pages reused, at least 150 us old (t2-r1805) | 1.19 | 82.29 | 13.3 |
| pages reused young, no RI (t2-r1804, r1833, r1840, r1847) | 1.01 to 1.02 | 78.7 to 80.1 | 14.5 to 15.3 |
| RI (t2-r1834 to r1837, r1842, r1846, r1849) | 0.24 to 0.26 | 74.3 to 75.4 | 15.6 to 16.1 |

What the two slow cases share is that a drive writes a line whose last
contents were not written back to memory: reused young, the line is
still in the system cache, dirty, when the drive writes it again; with
RI it was dropped at the NIC's read.  As shipped the line has been
evicted to memory by then, and the drive's write is the fastest of the
three, though the system cache's miss count is the same in all.

**Question 8: why does a device's write into the system cache take
longer onto a line that has not been written back to memory since it
was last written (overwritten while still dirty in the cache, or
dropped by ReadOnceMakeInvalid) than onto one that has been evicted?
With RI the write holds its I/O bridge's write tracker entry 22%
longer while the home nodes' queues hold less.  Is there a home-node
or bridge setting, or a counter, for it?**

7. **The mesh's data path to the ports.**  Can the routing be changed
   so that a port's read data does not all go down one column: the
   column first for those targets (row 0's links are idle), or by both
   orders?  Can a port's DMA enter the mesh at more than one I/O node
   (a DMA profile's routing, the spare nodes on row 0)?  Is a link
   32 bytes a cycle at 1.8 GHz, 57.6 GB/s, so that 43 GB/s a port is
   already 75% of it?  Does the steering table of `xsl_core` apply to
   the root ports the drives are on, and what would its stash, cache
   and snoop overrides do for their writes?

**Decides.**  Not yet (Mike, 26 November: "I don't have context at
this moment to pass judgement on what goes into X7, etc.  Please just
record the raw info so we don't loose context, later we will need to
take a focused pass at drafting a succinct email to send to Xsight
early next week that really focuses primarily on X10").  This section
is the raw record, questions 1 to 8 with their measurements; what goes
into the email, and in what form, is for that pass.

### X7. The reply

Once X1 to X5 have results (and X9's questions 1 to 3 and X10's with them): draft `../xsight-reply-2.txt` from the
checklist's "For the reply to them", in the note's style (results
first, then each point with its evidence, short questions). Leading
it: rx_ip_align restated around the payload (X3), and the DRAM being
the server's. Mike reviews and sends.
