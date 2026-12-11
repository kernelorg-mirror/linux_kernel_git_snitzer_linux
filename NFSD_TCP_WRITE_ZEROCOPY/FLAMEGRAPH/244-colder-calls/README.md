# Round 244: why the rest of a READ costs more at 256 KiB

## Why

Mike, 2 December: "explore why block/NVMe/iomap increased", then "yes,
run round 244 after the WRITE pass".  Round 243 kept TSO skbs of 256
KiB: TCP/IP send fell about 7.3 us a READ on nfsd's CPUs, and every
other stage there rose 8 to 12% (block, NVMe, iomap +0.93 us, sunrpc
+0.68, nfsd READ and XDR +0.56, XFS +0.37, auth +0.25, fh_verify
+0.22), the scheduler 22% (+0.45) and the workqueue 16% (+0.19).
Within block, NVMe, iomap no function stands out: PRP setup, the DMA
map iterator, bio allocation and `__iomap_dio_rw` each 5 to 15%.

The reading to test: with less to do a READ, nfsd's threads sleep and
wake more, and each call starts on colder lines, as round 220 found a
slow run to be (more L2 refills spread over every function nfsd runs).

Looked up first: round 49 (fewer nfsd CPUs, WRITEs) saw thread work
fall 3.7 to 6.3% on fewer, busier CPUs, read as work staying warmer,
with no cache event counted; round 220 counted L2 refills by function
(`perf record -e l2d_cache_refill`) at IOPS; round 184 cut a pass's
`queue_work_on()` by taking up to four calls a pass.  No round has
counted wakeups or switches a READ.

## What it runs

[ab244.sh](ab244.sh), on xeu 472A (kmod-xsight Release 18) and sunrpc
FEAD: READ passes at GSO 64 and 256 KiB in turns, two each
(`EXP_GSO_MAX`), each with, from the load's 25th second for 8 s on
nfsd's CPUs (8-55):

- `perf record -g -e l2d_cache_refill -c 50000`: L2 refills a READ by
  stage and by leaf, through round 160's `stages.awk` (at `hz` 20, so
  its "us" are refills);
- `perf stat`: context switches, migrations, `sched_wakeup`, cycles and
  instructions, a READ.

Then back at the settled setting (256 KiB).

What would decide it: if at 256 KiB switches and wakeups a READ are up
and the refills a READ are up in the same stages that rose, the cost
is colder calls, and the next round is fewer, busier nfsd CPUs (round
49 for READs) or more calls a pass (round 184's four).  If wakeups are
flat but refills rise, it is what the larger skbs displace.

## Results

Per READ, on nfsd's CPUs (8-55), in the 8 s window:

| GSO | run | READ GB/s | drives a / b, GB/s each | L2 refills | switches | wakeups | migrations | cycles | IPC |
|---|---|---|---|---|---|---|---|---|---|
| 64 KiB | `t2-r2097` | 79.49, FAIL | 9.5 to 9.7 / 10.3 to 10.5 | 589.98 | 2.92 | 1.46 | 0.000 | 84,667 | 0.867 |
| 256 KiB | `t2-r2098` | 81.11, PASS | 10.2 to 10.3 / 10.0 to 10.1 | 461.80 | 3.16 | 1.58 | 0.000 | 72,221 | 0.873 |
| 64 KiB | `t2-r2099` | 81.54, PASS | 10.0 to 10.1 / 10.4 to 10.5 | 582.74 | 2.85 | 1.43 | 0.000 | 83,661 | 0.862 |
| 256 KiB | `t2-r2100` | 82.12, PASS | 10.3 to 10.5 / 10.2 to 10.3 | 459.48 | 3.13 | 1.57 | 0.000 | 72,193 | 0.862 |

Back at the settled 256 KiB at 03:35, "the settled setting".

L2 refills a READ by stage on nfsd's CPUs, in the stages that rose in
round 243 (64 KiB: t2-r2097, r2099; 256 KiB: t2-r2098, r2100):

| stage | 64 KiB | 256 KiB |
|---|---|---|
| TCP/IP send | 207.4, 205.9 | 121.4, 120.6 |
| block, NVMe, iomap | 64.0, 64.8 | 57.1, 57.0 |
| sunrpc (rtc, dispatch) | 62.2, 61.8 | 56.7, 56.0 |
| nfsd READ and XDR | 45.2, 45.1 | 38.8, 38.3 |
| XFS | 30.3, 31.2 | 27.9, 27.6 |

## What it shows

**The colder-calls reading is wrong.**  At 256 KiB the threads switch
and wake about 8% more a READ (3.13 to 3.16 switches against 2.85 to
2.92), but the stages that rose in round 243 take fewer L2 refills a
READ, not more (block, NVMe, iomap 57 against 64; nfsd READ and XDR 38
against 45), and IPC is the same (0.862 to 0.873).

**The rise itself is the profile's, not the CPU's.**  The E1's cores
run at a fixed 2.0 GHz (round 231), so cycles counted on nfsd's CPUs
are their busy time: 84,667 and 83,661 cycles a READ at 64 KiB
(42.3 and 41.8 us at 2.0 GHz), 72,221 and 72,193 at 256 KiB (36.1
and 36.1 us), 14% less.  Round 243's profiles (`perf record -e cycles
-F 999`) put nfsd's CPUs at 69.93 and 71.56 us a READ against 65.84
and 67.10, only 6% less.  Each stage's share of a profile is sound,
and each share times the counted cycles of its arm gives cycles a
READ by stage (round 243's shares, mean of two, with this round's
cycles):

| stage, nfsd's CPUs | 64 KiB | 256 KiB | |
|---|---|---|---|
| TCP/IP send | 25,626 | 15,512 | -39.5% |
| block, NVMe, iomap | 10,630 | 10,712 | +0.8% |
| sunrpc (rtc, dispatch) | 9,708 | 9,598 | -1.1% |
| nfsd READ and XDR | 7,584 | 7,538 | -0.6% |
| XFS | 4,158 | 4,192 | +0.8% |
| auth and creds | 2,806 | 2,836 | +1.0% |
| fh_verify, export, DRC | 2,237 | 2,281 | +2.0% |
| scheduler, wakeups | 2,428 | 2,700 | +11.2% |
| workqueue | 1,374 | 1,461 | +6.3% |
| skb and page free | 1,368 | 923 | -32.5% |
| TCP/IP receive | 1,154 | 755 | -34.6% |
| TCP ACK processing | 1,184 | 826 | -30.2% |

Block, sunrpc, nfsd, XFS, auth and fh_verify are flat within 2%.
What remains is the scheduler, about 270 cycles (0.14 us) a READ more,
with the 8% more switches.  A frequency-mode profile weighs a sample
by how busy its CPU is, so when an arm leaves the CPUs less busy, its
"us a READ" by stage come out inflated against the other arm's, and
by about the same proportion in every stage: the uniform 8 to 12%
round 243 saw.  Its absolute scale is off too: 70 us a READ on nfsd's
CPUs by the profile against 42 by the counted cycles.

## Conclusion

Nothing to fix in block, NVMe or iomap: the 256 KiB TSO skbs cost no
more there, and the saving on nfsd's CPUs is larger than round 243
gave, about 12,000 cycles (6.0 us at 2.0 GHz) a READ, 14%, nearly all
of it TCP/IP send.  The extra switches cost 0.14 us a READ; fewer,
busier nfsd CPUs (round 49) or more calls a pass (round 184) would
have that, and no more, to win here.

For later rounds: "us a READ" from the stages profile compares arms
only when their CPUs are about as busy.  An A/B that changes how busy
the CPUs are is to be read in cycles counted (`perf stat` on the CPU
group, a READ), with the profile's shares to divide them, or profiled
at a fixed period (`-c`) instead of `-F`.

**Qualified by round 245:** the perf stat cycles above count nfsd's
CPUs' idle loop too, a third of their cycles under load (t2-r2102:
21.12 of 63.11 k cycles a READ), and the table of cycles by stage
spreads it over the stages.  The direction stands; the sizes are to be
measured again with `xeu-rig/prof-read.sh`'s method.

**Measured again in round 247** (`../247-gso-counted/README.md`), with
counted-cycle stages and the idle loop apart: 256 KiB saves 17.0 k
cycles a READ on nfsd's CPUs (20%) and 12.5 k on the rings' (20%), and
no stage on nfsd's CPUs rose (block, NVMe and iomap -0.43 us).  Those
sizes replace this round's.
