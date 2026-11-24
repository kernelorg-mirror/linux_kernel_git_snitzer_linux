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
