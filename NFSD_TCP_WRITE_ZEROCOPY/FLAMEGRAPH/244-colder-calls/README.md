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
