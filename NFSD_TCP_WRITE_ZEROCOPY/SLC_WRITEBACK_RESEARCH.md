# Sent READ data written back to DRAM: a possible research project

Mike, 24 November, after FLAMEGRAPH round 194: "save this as yet
another research project and/or question for Xsight".  It gathers what
rounds 190 to 194 found about the E1's system cache on the READ path,
why a reply already sent still costs a write to DRAM, and what only the
platform could change.  **Nothing here is planned work**; the question
for Xsight is X10 in `xeu-rig/XSIGHT-FOLLOWUP.md`, which Mike sends.

## The cost

FLAMEGRAPH round 192, t2-r1627 (`FLAMEGRAPH/192-nic-dram/`), a READ
pass at 81.33 GB/s on EF5C at the settled setting; the mesh's
counters, 64 bytes an event:

| | GB/s |
|---|---|
| the drives' writes into the mesh (`rnid_s0_wdata_beats`) | 82.2 |
| the NIC's reads (`rnid_s0_rdata_beats`) | 84.9 |
| memory requests (`hnf_mc_reqs`) | 101.9 |
| system cache evictions (`hnf_slc_eviction`) | **66.6** |
| system cache fills (`hnf_cache_fill`) | 93.6 |

Taking the evictions as the write-backs, about two-thirds of the
memory traffic is the drives' data written back to DRAM, nearly all of
it a reply the NIC has read or is about to: data no one reads again,
on a page the next READ overwrites.  The rest, about 35 GB/s, is the
NIC's reads that miss the cache (about 40% of them).

## Why it matters for READ throughput

- **The NIC sends NFS replies at about 10 GB/s a TX queue**, where it
  sends iperf3's pages at up to 22 (round 191; 99.35 GB/s on four
  queues a port against NFS's 82).  Same rings, same skb shape.
- **The difference is the memory beside it**: an NFS READ is 164.7
  GB/s of DMA (the drives' writes and the NIC's reads of the same
  bytes) against iperf3's 99, and round 104's contrast found mixed DMA
  sharing about 120 to 125 GB/s of memory.
- **It feeds itself** (round 193): a reply waits about 250 to 300 us
  from the drive's write to the NIC's read, mostly unsent in TCP while
  the NIC's queue drains, against the 32 MiB cache's ~360 us turnover.
  The longer it waits, the more of it is read from DRAM, and the slower
  the NIC drains.
- **Fewer write-backs would free memory for the NIC's reads** without
  touching the send bound, which rounds 187 to 189 showed cannot be
  tightened without starving the drives.

## Why data already sent is still dirty

1. The drive's DMA writes the READ's data into the system cache, not
   to DRAM.  DRAM still holds the page's old contents, so the cache's
   copy is the only correct one: the lines are dirty.
2. The NIC's read copies the data out and leaves the lines as they
   were, dirty.
3. The cache cannot know the data is dead.  Only nfsd knows the reply
   has gone and the page will be overwritten; to the hardware it is
   memory anyone may read again.
4. So when the cache needs room, mostly for the drives' next writes,
   the coherence rule (never lose memory's newest contents) makes it
   write each dirty line to DRAM on eviction.

The write is saved only when a line is overwritten while still cached
(about 15.6 GB/s already are, a page coming back to a READ in time),
or when the hardware is told the data may be discarded.

## What the kernel cannot do (round 194)

`FLAMEGRAPH/194-writebacks/`: a test module dirtied lines and
invalidated them with `dc ivac` (`dcache_inval_poc()`,
`arch_invalidate_pmem()`).  A line cost 1.84 of memory traffic with
the invalidate against 1.83 without: **on this mesh `dc ivac` writes
the data back**, as the architecture allows (it may be performed as
clean and invalidate).  It costs 4.1 us per 256 KiB besides.  A
quicker page recycle cannot gain much either: a reply's page is freed
about 357 us after the drive wrote it, at the cache's turnover, and
the next READ's drive writes it some 300 us after it is submitted.

## What the platform might do

All of these are the E1's, Xsight's to answer (X10):

1. **A NIC read that invalidates.**  CHI has ReadOnceMakeInvalid: the
   home node returns the data and drops the line, dirty or not, with
   no write-back.  Can the E1's PCIe nodes (RN-I/RN-D) issue it for
   the NIC's TX DMA reads, for all of them or for a marked region or
   stream (a memory attribute, a PCIe TLP hint, an SMMU attribute)?
2. **A real discard for the CPU.**  Can the E1 be configured so that
   `dc ivac` at EL2 (the host kernel runs with VHE) invalidates
   without writing back, or is there another cache maintenance
   operation the CPU can use to discard lines it knows are dead?
3. **The cache's policy for device writes.**  What allocation and
   replacement policy does the system cache apply to PCIe writes (the
   drives) and reads (the NIC)?  Are there settings (allocate on
   write, no-allocate for reads, partitioning, MPAM for devices) that
   would keep a reply's lines resident until the NIC reads them, or
   make a read line the first to be evicted?
4. **Their measure of mixed DMA.**  What do Xsight see as the E1's
   memory ceiling with devices writing and reading at once, and is
   ~120 to 125 GB/s what they expect?

## First steps, if it is taken up

1. Send X10 (Mike).
2. If any of 1 to 3 exists: measure it as round 192 did (the mesh's
   memory requests and evictions beside a framed READ pass), then a
   READ pass against the 77.6 mark and the 83 GB/s target.
3. If 1 or 2 needs the kernel, the hook is a reply's pages once their
   last skb is freed (after the NIC's read): in sunrpc's reply page
   recycle, or in the TX completion's page release.
