# Round 192: where the NIC's DRAM reads come from

Mike, 24 November: "start round 192 finding where the NIC's DRAM reads
come from", after round 191 (`../191-tx-poll/README.md`): the NIC sends
NFS replies at about 10 GB/s a queue where it sends iperf3's pages at
up to 22, because its reads share the memory with the drives' writes
(164.7 GB/s of DMA at 82 GB/s).  It reads faster the more of a reply
it finds in the 32 MiB system cache.  Where do its reads still go to
DRAM, and which replies?

## The measurements

[nic-dram.sh](nic-dram.sh) `<n>`, one READ pass on EF5C at the
settled setting, round 186's `frame.sh` (its samples from the load's
20th second), then:

1. **The mesh, from the 27th second for 8 s** (`mesh.txt`): the
   memory controllers' requests (`hnf_mc_reqs`), the system cache's
   misses, fills, evictions and accesses (`hnf_cache_miss`,
   `hnf_cache_fill`, `hnf_slc_eviction`, `hnf_slc_sf_cache_access`),
   and the PCIe nodes' read and write data beats
   (`rnid_s{0,1,2}_{r,w}data_beats`): the NIC's reads and the drives'
   writes as they enter the mesh.  The counters are multiplexed
   (perf scales them).  From these, how much of the memory traffic is
   reads that missed and how much is write-backs.
2. **A reply's age, from the 36th second for 8 s**
   ([age.bt](age.bt), `age.txt`): each page of an rtc READ stamped at
   the drive's completion (`nfsd_rtc_read_complete()`, then
   `svc_rtc_complete()`), and an nfsd skb's first stamped frag looked
   up at `xeu_start_xmit()` and at `tcp_wfree()`.  The NIC reads the
   skb between the two.  The cache's 32 MiB at its fill rate (about
   94 GB/s, round 191) turns over in about 350 us, so a reply older
   than that at the NIC's read is likely read from DRAM.

On EF5C at the settled setting: t2-r1627.

## t2-r1627: about 35 GB/s of the NIC's reads come from DRAM, and a reply is ~250 us old when it reaches the NIC

24 November, 22:15 to 22:20, EF5C at the settled setting.  **81.33
GB/s, PASS**, no new kernel warning, "the settled setting" after.

| | t2-r1627 | beside: round 104's contrast |
|---|---|---|
| drives | 12.1 reads in flight | 104.58 GB/s with local fio |
| wire | 81.33 GB/s | 98.31 with iperf3 `-Z` (99.35 on 24 November) |
| DMA | 162.7 GB/s | |
| memory, a byte sent | 102.6 GB/s, 1.26 | ~140 both ways mixed |
| cache fills | 94.0 GB/s | |
| below TCP, Send-Q, not sent a socket | 0.14, 0.52, 0.23 MB | |

### The mesh (`t2-r1627/mesh-rates.txt`, 8 s, 64 bytes an event)

| counter | GB/s | what it is |
|---|---|---|
| PCIe read data (`rnid_s0_rdata_beats`) | 84.9 | the NIC's reads: the wire's 81.3 and its headers |
| PCIe write data (`rnid_s0_wdata_beats`) | 82.2 | the drives' writes |
| memory requests (`hnf_mc_reqs`) | 101.9 | DRAM reads and writes |
| system cache evictions (`hnf_slc_eviction`) | 66.6 | |
| system cache fills (`hnf_cache_fill`) | 93.6 | |
| system cache misses (`hnf_cache_miss`) | 115.5 | |
| system cache accesses (`hnf_slc_sf_cache_access`) | 224.2 | |

The beats are 64 bytes: the PCIe read and write data match the wire
and the drives (only `s0` counts on tardis2).  Taking the evictions as
the DRAM writes (dirty lines written back), the DRAM reads are about
101.9 - 66.6 = **35 GB/s**.  The CPUs read little of a READ's data, so
most of that is the NIC: **about 40% of its 85 GB/s comes from DRAM
and 60% from the system cache.**  Of the drives' 82 GB/s written into
the cache, 66.6 are evicted to DRAM; the rest are lines written again
while still in the cache (recycled reply pages) before eviction.  This
is an estimate: an eviction of a clean line writes nothing, so the
DRAM reads may be somewhat more.

### A reply's age (`t2-r1627/age.txt`, 8 s)

2.53 M READs completed, of 256 to 512 KiB (256 KiB and its alignment);
5.1 M nfsd skbs sampled at xmit, 99.9% with a stamped page.

| | mean | under 128 us | 128 to 256 | 256 to 512 | over 512 |
|---|---|---|---|---|---|
| age at `xeu_start_xmit()` | **248 us** | 37% | 34% | 15% | 13% |
| age at `tcp_wfree()` | **314 us** | 17% | 35% | 34% | 14% |

The NIC reads an skb between the two.  The 32 MiB cache at its fill
rate (93.6 GB/s) turns over in about 360 us, so a reply older than
that when the NIC reads it is likely gone from the cache.  Between a
quarter and two-fifths of replies are that old, as the mesh's 40%
says.

### Where the age comes from

Of the 248 us from the drive's completion to the NIC taking the skb,
round 190 accounts for about 60: a send's 57 us unsent in TCP, and a
few through IP and the qdisc.  The rest, **about 185 us, is before
the reply reaches TCP**: the completion queued on its connection
(`conn->done`) until the connection's work item runs, the reply
encoded, then queued in the connection's send FIFO until a batch
sends it.  This is the larger part of the age, and it was never
measured.  The NIC's 66 us queue (round 191) comes after it.
