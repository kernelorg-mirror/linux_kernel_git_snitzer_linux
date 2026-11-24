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
