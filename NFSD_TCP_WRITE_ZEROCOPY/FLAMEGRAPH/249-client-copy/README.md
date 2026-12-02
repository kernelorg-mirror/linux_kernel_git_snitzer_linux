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

## The non-temporal copy revived at 256 KiB

Mike, 2 December: "yes, revive 212's NT copy at 256 KiB with a size
threshold".  Four code commits at the tip:

- `3f4fad39851d7` "SUNRPC: Receive a TCP stream's replies with
  ->read_sock" (round 212's `b171560bd0e01`).  A `[snitzer: …]` note:
  `xs_read_stream_rpchdr()`, added since by `d694e422972b4`, passes the
  transport to `xs_read_kvec()` too.
- `2fedbd1dfca44` "SUNRPC: Copy a TCP reply's pages with non-temporal
  stores on x86-64" (`8fd042f80ad60`).
- `50eace2fb506e` "SUNRPC: Clip a non-temporal reply copy to the bytes
  requested" (`ef517c6196926`, the fix for the crash of 29 November).
- `5c8076a33bd91` "SUNRPC: Copy only a large reply's pages with
  non-temporal stores", new: `sunrpc.xs_tcp_nt_copy_min` (bytes,
  writable, 64 KiB by default; 0 copies every reply through the cache).
  The size is the iterator's over the reply's page data whole, taken
  before the seek, so every part of a reply is copied the same way.

The tip before them is `kernel-7.3/canary.pre-249`.  The client's
stack, `/root/zc-ckern/H249` (sunrpc `B86B9534041D99204CDE6AA`), is
559's own source (`origin/kernel-7.3/hs-7.3.7-18.canary`, which the
client runs) with only `xprtsock.c` and `xprtsock.h` from the tip.  It
was built with `cbuild136.sh` with no warning, and each of the four
commits' sunrpc builds on its own.

[`ab249.sh`](ab249.sh) `2111`:

1. **Integrity first**: round 212's `verify-rs.sh` (fio crc32c, 4 KiB
   and 256 KiB random writes and reads verified) on H at the default
   threshold, then at 1, where every reply's pages, 4 KiB too, go
   through the non-temporal copy and its clip.  Nothing else runs
   unless both pass.
2. **READ passes** through `prof-read.sh`, S N R R N S (t2-r2111 to
   r2116): S is the client's own sunrpc (559, 85BF), N is H at 64 KiB,
   R is H at 0 (`->read_sock` with the cached copy).
3. **IOPS**, S N N S (t2-r2117 to r2120): 4 KiB replies are below the
   threshold, so this is `->read_sock`'s cost at 4 KiB.
4. **The WRITE pass** on N (t2-r2121).

What would decide it: the client's counted cycles a READ, and its
`memcpy` against N's `__memcpy_flushcache`, N against R and S.  Both
pairs must agree, with READ, IOPS and WRITE passes held.

## Results of the A/B (2 December, 14:13 to 14:27), stopped after two passes

**Integrity:** `verify-rs.sh` passed at `xs_tcp_nt_copy_min` 65536
and at 1, every reply's pages through the non-temporal copy: 4 GiB
of 4 KiB and 8 GiB of 256 KiB random writes verified and read back
verified (crc32c), no error, no new kernel warning on the client.

| run | arm | READ pass | drives each, GB/s | client us a READ | the copy, us a READ | `_raw_spin_lock` |
|---|---|---|---|---|---|---|
| t2-r2111 | S, 559's own | PASS, 83.84 | 10.4 to 10.5 | 106.53 | `memcpy` 37.51 | 2.61 |
| t2-r2112 | N, at 64 KiB | FAIL, 77.65 | a 9.4, b 10.0 | **127.90 (+20%)** | `__memcpy_flushcache` **53.17**, `memcpy` 10.45 | 4.47 |

perf stat agrees: the client 583.5 k cycles a READ on N against about
542 k (round 248).  The FAIL is partly port a's drives at 9.4 GB/s
each.  18.3 us of N's profile is `[unknown]`, since the swapped-in
modules are not resolved, so N's stage table is not to be read; the
kernel's own leaves above are.

**The non-temporal copy loses at 256 KiB too:** `__memcpy_flushcache`
copies 256 KiB at about 4.9 GB/s against the cached copy's 7.  It is
the 8-byte `movnti` loop that round 212's `ntstore.c` found costlier
to issue than `rep movsb`.  The 4,096 destination lines it does not
fetch do not pay for that, and the lock after it waits longer on the
stores than on the cached copy's (4.47 against 2.61 us).  Mike, 2
December: "stop the A/B, NT loses; drop it like 212".  t2-r2113 (R)
was stopped in its rest, before its load, and is kept as
`t2-r2113.aborted`.  The client is back on 559's own sunrpc (85BF),
and the audit reads the settled setting.

**Dropped.**  The four code commits are off the branch.  The tip
before is `kernel-7.3/canary.pre-drop-249`, and the docs commits after
them are rebased onto `98e7393da3bb1`, so the kernel source is as
before the round.  They are saved as `patches/client/dropped/` 0005
(`->read_sock`, with its `[snitzer: …]` note for this base), 0006 and
0007 (the non-temporal copy and its clip), and 0008 (the threshold).
The SHAs named above are these dropped commits.  The client's build
stays in `/root/zc-ckern/H249`.

## `->read_sock` alone at 256 KiB

Mike, 2 December: "could it be that the read_sock change alone is
worthwhile though?", then "yes, run the read_sock-alone A/B".  Round
212 measured it only at 4 KiB: about 0.1 to 0.2 us a READ, inside the
spread, so it was dropped as a second receive path with no gain shown.
At 256 KiB it copies with the same `skb_copy_datagram_iter()`, so
`memcpy`'s 37.5 us stays.  What it saves is the socket's lock and
release pairs: four or five a reply through `recvmsg()` (marker and
XID, head, pages, tail and the last `-EAGAIN`), one hold each 64 KiB
through `->read_sock`.  Expected well under 1 us a READ.  The client's
CPU a READ is steady from pass to pass (106.38 and 106.53, t2-r2109
and r2111), so 0.5 us would show.

[`ab249b.sh`](ab249b.sh) `2114`: H249 at `xs_tcp_nt_copy_min` 0 is
`->read_sock` with the cached copy, the dropped non-temporal code never
reached.

1. `verify-rs.sh` at 0, the one path of H249 not yet checked at 256
   KiB.
2. READ passes through `prof-read.sh`, S R R S (t2-r2114 to r2117).
3. IOPS S R R S (t2-r2118 to r2121).
4. The WRITE pass on R (t2-r2122), then the client back on S.

`prof-read.sh` now passes `--kallsyms` to the client's `perf script`,
as the server's does: N's profile had 18.3 us a READ in `[unknown]`
from the swapped-in modules, and S's none.  If it wins, `->read_sock`
comes back as its own commit (patch 0005), without the non-temporal
patches.

### Results (2 December, 14:31 to 14:51), stopped after three passes

**Integrity:** `verify-rs.sh` passed at `xs_tcp_nt_copy_min` 0, no
error, no new kernel warning on the client.  With `--kallsyms` the
client's copy is named `__pi_memcpy` (an alias of `memcpy`), and no
module's samples are `[unknown]`.

| run | arm | READ pass | drives each, GB/s | client us a READ | `memcpy` | `_raw_spin_lock` | its slowpath | socket lock and `tcp_recvmsg` leaves |
|---|---|---|---|---|---|---|---|---|
| t2-r2114 | S, 559's own | PASS, 81.23 | a 10.5 to 10.6, b 9.7 | 107.23 | 37.67 | 2.59 | 1.36 | 1.03 |
| t2-r2115 | R, `->read_sock` | PASS, 83.38 | 10.3 to 10.5 | **108.48** | 36.34 | **6.30** | 1.88 | gone |
| t2-r2116 | R, `->read_sock` | PASS, 83.42 | 10.3 to 10.5 | **110.49** | 37.37 | **6.37** | 1.90 | gone |

No new kernel warning in any.  perf stat's client cycles a READ (555.5
k on S, 541.7 and 540.8 on R) include `idle=poll`'s loop, which follows
the rate, so the profile's staged cycles are the measure.

**`->read_sock` loses at 256 KiB too: the client 1.3 and 3.3 us a READ
more on its two passes.**  It removes the socket's lock and release
pairs and `tcp_recvmsg`'s own work, about 1.0 us.  But `_raw_spin_lock`
rises 3.7 to 3.8 us in both passes, as round 212 found at 4 KiB: the
copy's stores, waited on by the next locked instruction, are waited on
now at the completion's `queue_lock` right after the copy, not spread
over the socket lock's release.

Mike, 2 December: "stop the A/B, read_sock loses too; drop it.. but
save the refreshed 4 patches in patches/client/dropped/".  The four
are saved already as 0005 to 0008, and none is on the branch.
t2-r2117 (S) was stopped in its rest and is kept as
`t2-r2117.aborted`; the IOPS runs and the WRITE pass did not run.  The
client is on 559's own sunrpc (85BF), and the audit reads the settled
setting.

## Conclusion

The client's receive copy (37.5 us a 256 KiB READ, 35% of its CPU)
was attacked three ways, and none gains:

- **Copying while the source is in the L3** (the softirq copy): no
  prize.  The source is already in the L3 when the kworker copies it.
- **Non-temporal stores** (round 212's copy, with a 64 KiB threshold):
  the client 20% more CPU a READ, `__memcpy_flushcache` 53 us against
  `memcpy`'s 37.5.
- **`->read_sock`**: the client 1.3 to 3.3 us a READ more, the lock
  after the copy paying for its stores.

The copy's cost is its destination: fio's lines are read from DRAM to
be overwritten, about 82 GB/s of the client's memory traffic.  Only a
copy not made removes that: NIC placement (`NVIDIA_DDP_RPC_NFS.md`).
The other client costs from round 248 stand: the `nfs_page` requests,
about 13.7 us a READ, which no round has changed in code.
