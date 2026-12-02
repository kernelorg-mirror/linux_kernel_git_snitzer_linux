# Round 249: the client's receive copy made while the data is in the L3

## Why

Mike, 2 December: "have 249 measure the potential prize ... just keep
249 going if the prize is there".  Round 248 (t2-r2109): the client
spends 106.4 us of CPU a 256 KiB READ against the server's 42.9, and
`memcpy` is 37.2 us of it (35%): the copy of a reply's payload from
the received skbs into fio's registered pages, in the receive kworker,
at about 7 GB/s a core.

## What was tried before

- **Round 212** (29 November) worked the copy with **non-temporal
  stores** (`8fd042f80ad60`, `ef517c6196926`, now in
  `patches/client/dropped/`).  It went after the store side, where the
  destination lines are fetched only to be written and the next locked
  instruction waits for the stores to drain.  The first build crashed
  the client: `skb_seq_read()` returns whole blocks, and the copy ran
  past the reply's bvec.  With the fix it cost about 0.3 us a READ
  more at 4 KiB IOPS (9.46 against 9.77), because the lock waits for
  non-temporal stores too.  Dropped.  It was measured at 4 KiB only.
  Its `->read_sock` receive was dropped too (about 0.1 to 0.2 us).
- **Round 199**: the client's RX rings at 256 entries (from 1024) took
  `memcpy` from 51.9 to about 36 us a READ, with less to hold in
  flight.  Settled.
- **`NVIDIA_DDP_RPC_NFS.md`**, "Within reach without any of this": copy
  in the receive softirq while DDIO has the data in the L3, step 3
  "measure the prize first".  Never run.

This round goes after the load side, the source lines, which 212 did
not touch.

## What it runs

[`prize249.sh`](prize249.sh) `2110`, at the settled setting, nothing
changed:

1. **cal**: [`copy249.c`](copy249.c) on the idle client (CPU 4, node 0),
   256 KiB copies with `rep movsb` (the kernel's `memcpy` on this FSRM
   CPU), source and destination each from DRAM (2 GiB pools) or the L3
   (16 MiB, within the 60 MiB L3 and beyond the 2 MiB L2).
2. **pass**, t2-r2110: a READ pass with, on the client, three 8 s
   windows of two offcore-response events each (the core has two such
   counters), sampled every 50,000 lines and charged by symbol
   ([`lines249.awk`](lines249.awk)): `ocr.reads_to_core` from the L3,
   beyond it, local DRAM and the other socket (prefetches included, so
   `rep movsb`'s streamer is counted), and `ocr.demand_rfo` from the L3
   and beyond.  A 256 KiB payload is 4096 lines.

**What decides it:** if `memcpy`'s source lines come mostly from beyond
the L3 (about 4096 a READ), the copy waits on DRAM and the prize is
37.2 us less the calibrated L3-source copy.  Then the round goes on to
the change: the copy into the request's pages in the receive softirq,
in the client's sunrpc, built into its `updates/`, integrity checked
(`verify-rs.sh`, as round 212) before any A/B, then the READ, WRITE
and IOPS passes.  If they come from the L3 already, there is no such
prize, and the round says what makes the copy slow instead (the
destination's RFOs, the other socket).

## Results (2 December, 13:56 to 14:02)

### The calibration at rest (`t2-r2110/cal.txt`)

| source | destination | us a 256 KiB copy | GB/s |
|---|---|---|---|
| DRAM | DRAM | 27.90 | 9.40 |
| L3 | DRAM | 21.12 | 12.41 |
| DRAM | L3 | 20.07 | 13.06 |
| L3 | L3 | 15.14 | 17.31 |

The pass's 37.2 us is slower than the idle client's DRAM-to-DRAM copy,
with 82 GB/s through its memory.  Each end out of DRAM is worth about a
quarter of the copy at rest.  Even with both in the L3 a 256 KiB copy
is 15 us, so no change to where the copy runs saves more than about 22
us of the 37.

### Where the copy's lines come from (t2-r2110)

**t2-r2110: PASS, 82.08 GB/s**, no new kernel warning.  Lines a READ
(2.31 to 2.33 M READs a window, sampled every 50,000):

| event | in `memcpy` | rest of the copy | elsewhere |
|---|---|---|---|
| `ocr.reads_to_core.l3_hit` | 3,888 | 124 | 2,802 |
| `ocr.reads_to_core.l3_miss` | 4,224 | 328 | 1,270 |
| of the misses, local DRAM (`l3_miss_local`) | 4,254 | 324 | 1,220 |
| of the misses, the other socket (`remote`) | 2 | 0 | 58 |
| `ocr.demand_rfo.l3_hit` | 13 | 1 | 456 |
| `ocr.demand_rfo.l3_miss` | 1,808 | 137 | 317 |

`memcpy` brings about 8,100 lines a READ to the core, two for each of
the payload's 4,096: the source's and the destination's.  (Counted by
`reads_to_core`, the RFOs included, prefetches with them.)  The
destination's demand RFOs miss the L3 99% of the time (1,808 against
13), and fio's 256 MiB of registered buffers are cold.  So the
destination's ~4,100 lines come from DRAM (4,224 misses, all local),
and the source's ~3,900 from the L3 (3,888 hits).

**So the source is already in the L3 when the kworker copies it:
DDIO's lines have not been evicted, and the other socket plays no
part.**  A copy in the receive softirq would read the same lines from
the same place.  The prize this round set out to measure is not there.

**The copy's cost is its destination:** each of fio's lines read from
DRAM only to be overwritten, 256 KiB of DRAM reads a READ, about 82
GB/s of the client's memory traffic at this rate.  This is the side
round 212's non-temporal copy went after (`patches/client/dropped/`
0002 and 0003, which passed `verify-rs.sh` with the clip fix).  It was
measured only at 4 KiB IOPS, where a 4 KiB copy's stores were waited
on by the lock right after (+0.3 us a READ).  At 256 KiB the same
wait comes once after 64 times the copy, and the calibration puts a
DRAM destination at about a quarter of a copy.
