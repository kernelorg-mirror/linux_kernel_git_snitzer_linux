# Round 194: the drives' write-backs to DRAM

Mike, 24 November: "start round 194 on the drives' write-backs to
DRAM", after round 193 (`../193-before-tcp/README.md`).  In round 192's
mesh (t2-r1627) the drives wrote 82.2 GB/s into the system cache and
66.6 GB/s were evicted to DRAM, about two-thirds of the 101.9 GB/s of
memory traffic.  Most of those lines hold a reply already sent, or
about to be, on a page the next READ overwrites: written back for
nothing.  Fewer write-backs would leave the NIC's reads more of the
memory, and its queues would drain faster.

## First: can the CPU drop a dirty line without writing it back, and at what cost?

The arm64 kernel's `dcache_inval_poc()` (`arch_invalidate_pmem()`,
exported) runs `dc ivac` on whole lines.  The architecture lets an
implementation perform `dc ivac` as clean and invalidate, and a
system cache may treat it either way, so whether it saves a write-back
on this mesh, and what it costs a READ's 256 KiB, has to be measured
before anything is built on it.

[ivac-test/ivac_test.c](ivac-test/ivac_test.c), loaded by
[run-ivac.sh](run-ivac.sh) at rest on CPU 30, four times (mode 0, 1,
0, 1): for 3 s it writes 256 KiB chunks of a 256 MiB buffer in turn;
mode 1 also invalidates the chunk written 8 chunks (2 MiB) before, out
of the core's 512 KiB L2 and still in the 32 MiB system cache.  The
mesh's counters run around each load.  If mode 1's memory traffic is
mode 0's less the writes, the lines were dropped; if it is the same,
`dc ivac` wrote them back.  The module fails its own load, so nothing
stays loaded.  Built in `/var/tmp/zc-run-logs/ivac-test-194`, records
in `/var/tmp/zc-run-logs/ivac-194`.

## The loads: dc ivac writes dirty lines back on this mesh

24 November, 22:47 to 22:55, at rest on CPU 30
(`/var/tmp/zc-run-logs/ivac-194/summary.txt`).  The rates are 64-byte
lines touched (in strided mode one byte a line is written), the mesh's
over the whole insmod.

| runs | write | invalidate | lines GB/s | memory GB/s | a line | evictions | fills | misses |
|---|---|---|---|---|---|---|---|---|
| 1, 3 | memset | none | 56.3 | 50.2 | 0.89 | 0.1 | 1.0 | 50.2 |
| 2, 4 | memset | 2 MiB back | 29.5 | 27.0 | 0.91 | 0.0 | 0.5 | 53.2 |
| 5, 7 | memset | the chunk before | 56.2 | 50.5 | 0.90 | 0.1 | 1.0 | 50.3 |
| 6, 8 | memset | the chunk before | 29.4 | 26.9 | 0.91 | 0.0 | 0.6 | 53.4 |
| 9, 11 | a byte a line | none | 15.0 | 27.4 | **1.83** | 13.6 | 13.6 | 13.8 |
| 10, 12 | a byte a line | the chunk before | 9.3 | 17.1 | **1.84** | 0.0 | 7.9 | 9.2 |

- **Cost: 4.1 us per 256 KiB** in every mode, about 1 ns a line: about
  1.3 CPUs at 320 k READs a second.
- **The memset runs say nothing**: a 256 KiB memset is written by the
  core's write streaming straight to memory (fills 1 GB/s against 56
  written), leaving no dirty line to invalidate.
- **The strided runs say dc ivac writes the data back.**  Without it a
  line costs 1.83 of memory: read for ownership (the misses), then
  written back when L2 evicts it into the system cache and the system
  cache evicts it in turn (evictions 13.6).  With it the evictions are
  gone, but a line still costs 1.84: 9.2 GB/s of reads and about 7.9
  of writes for 9.3 GB/s of lines.  The invalidated lines' data went
  to DRAM anyway, by the invalidation instead of an eviction.  Here
  `dc ivac` acts as clean and invalidate, as the architecture allows.

**So the CPU cannot drop a sent reply's lines without writing them
back, and nothing built on `dcache_inval_poc()` would save a
write-back.**  The module is not loaded (each load failed by design),
and nothing else was changed.

## What is left for the write-backs

- **The drives' writes overwritten in the cache are already free**:
  82.2 GB/s written, 66.6 evicted (round 192), so about 15.6 GB/s of
  lines are written again by a later READ while still cached.  That
  needs a page to come back to a READ before its lines leave the
  cache.  A reply's page is freed about 357 us after the drive wrote
  it (round 193's age at transmit completion), against the cache's
  ~360 us turnover, and the next READ's drive writes it some 300 us
  after its submission.  A quicker recycle cannot beat that by much.
- **The mesh and the PCIe nodes may have settings that do**: a
  read by the NIC that invalidates what it reads (CHI's
  ReadOnceMakeInvalid), or the PCIe nodes' allocation policy for
  writes.  Those are the platform's (firmware, the mesh's
  configuration), not the kernel's, and are a question for the
  platform's vendor.
