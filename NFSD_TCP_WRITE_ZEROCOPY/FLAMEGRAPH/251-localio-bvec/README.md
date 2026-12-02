# Round 251: LOCALIO's batched O_DIRECT I/O across bvec segments

## Why

Mike, 2 December: "lets work through each of the 3 Next steps listed
in the README, those all look promising".  Round 250's first build
found that `iov_iter_get_pages_alloc2()` takes only the first segment of
a bvec iterator, and io_uring's registered buffers are a bvec of
single pages.  LOCALIO's `nfs_local_direct_pgio()`, David Flynn's
`2810127f96c94` (`nfs.localio_direct_request_batching`, off by
default), takes its pages the same way, so a LOCALIO O_DIRECT READ or
WRITE from io_uring's registered buffers is batched one page at a
time: a header, a request and an I/O every 4 KiB.

## What was tried before

The batching itself is David Flynn's; his profiles found the per-page
path at 80.5 us/MB for reads and 123.2 for writes, and the batching
"roughly halves CPU per 1 MiB I/O".  No round has run LOCALIO, or
looked at its batching from io_uring's buffers.

## The change

`e7ddea05a6d5e` "NFS/localio: Gather a batched direct I/O's pages
across bvec segments" (code, `Fixes: 2810127f96c94`): round 250's
helper, renamed `nfs_direct_batch_pages()` and shared through
`internal.h`, in place of `iov_iter_get_pages_alloc2()` in
`nfs_local_direct_pgio()`.  It calls `iov_iter_get_pages2()` until the
size is reached, taking after the first page only segments that
continue the header's page array.

## What it runs

On tardis2 (Mike, 2 December: "use this tardis2 as the client rather
than 106"): it mounts its own export (`/hs/nvme0/zc251`, one of its
data drives) at 127.0.0.1, so its I/O goes by LOCALIO to its own nfsd.
No NFS client modules are loaded on tardis2 at rest.
[`build251.sh`](build251.sh) builds `fs/nfs` for 558 as external
modules against its -devel package, from `git archive` of a commit,
its NFS headers laid over the kernel's.  They load against the running
sunrpc (FEAD), lockd, `nfs_localio` and `nfs_dio`; nothing of the
server's stack is replaced.  Both built with no warning:

| build | from | nfs srcversion |
|---|---|---|
| H, `/var/tmp/zc-run-logs/nfs-251-H` | `e7ddea05a6d5e` (558's `fs/nfs` with round 250's commit and the fix) | A09C |
| A, `/var/tmp/zc-run-logs/nfs-251-A` | `e7ddea05a6d5e~1` (without the fix) | 44B7, the client's H250b |

The parameter is read-only, so each arm loads `nfs.ko` with it:

| arm | build | `localio_direct_request_batching` |
|---|---|---|
| P | H | off: one request a page |
| A | A | on: one page a batch from a bvec |
| B | H | on: the fix |

[`local251.sh`](local251.sh):

1. **Integrity on B first**, nothing else unless it passes: fio crc32c,
   random writes verified and read back verified, on io_uring with
   `fixedbufs` and on `libaio`, at 4 KiB, 256 KiB and 1 MiB, then
   `odirect250.py`, and no new kernel warning.
2. **P A B B A P**: 1 MiB O_DIRECT reads, then writes, on io_uring with
   `fixedbufs`, 8 jobs 16 deep, 20 s each on 8 files of 4 GiB.  For
   each: `perf stat`'s cycles over tardis2's CPUs for 10 s (k cycles a
   MiB moved), and bpftrace's count of LOCALIO's batched headers and
   their bytes (`nfs_local_direct_pgio()`'s return), which shows the
   size of a batch.

What would decide it: B's batches at rsize or wsize where A's are 4
KiB, and B's cycles a MiB below both A's and P's, both pairs agreeing.
After: unmounted, the NFS client modules unloaded, the export and files
removed, the audit.  The client (106) takes no part.  If it is kept,
the fix stays on the branch; tardis2 runs no NFS client at rest, and
the client's `updates/` would take an H251 build in place of H250b's.

## Results

(2 December, 19:05 to 19:12, on tardis2; logs in
`/var/tmp/zc-run-logs/local-251/`.)

**Integrity on B passed:** fio crc32c, 4 GiB of random writes verified
and read back verified at each of 4 KiB, 256 KiB and 1 MiB, on io_uring
with `fixedbufs` (writes 0.13, 9.65 and 8.80 GB/s; reads verified at
2.39, 12.60 and 12.78) and on `libaio` (0.10, 5.38, 6.35; 2.25, 13.09,
12.86), no error; `odirect250.py` 409 of 409 matched; no new kernel
warning, before the A/B or after it.

**Writes** (1 MiB O_DIRECT from io_uring's registered buffers):

| arm | first pair | second pair | batches in 5 s, size |
|---|---|---|---|
| P, batching off | 10.21 GB/s, 296 k cycles a MiB | 10.21, 291 k | none |
| A, batching, without the fix | 10.00, **1,950 k** | 10.00, **1,948 k** | 3.05 M and 3.03 M, **16 KiB** each |
| B, batching, the fix | 10.21, **236 k** | 10.21, **235 k** | 48,597 and 48,573, **1,024 KiB** each |

**Without the fix, LOCALIO's batching makes an io_uring write 6.6
times dearer than not batching**: every header is one 16 KiB page
(tardis2's page size), as round 250 found for RPC reads.  **With it,
each header is the whole 1 MiB, and a write costs 20% less than
without batching** (235 k cycles a MiB against 291 to 296 k), at the
same 10.0 to 10.2 GB/s, the drive's.

**Reads** (1 MiB O_DIRECT from io_uring's registered buffers): 12.73
to 13.17 GB/s in every arm, 197 to 207 k cycles a MiB (P's first,
straight after the fill, 287 k), and **no batched header in any arm**:
`nfs_local_direct_pgio()` was not entered.  LOCALIO's batching is
skipped for a NOWAIT I/O (`local = !nowait && ...` in
`nfs_direct_read_schedule_iovec()`).  io_uring tries a read with
`IOCB_NOWAIT` first, and over LOCALIO that attempt completes inline,
where over RPC it punts to io-wq (round 250).  So LOCALIO reads from
io_uring never batch, with or without the fix.

## Conclusion

**The fix (`e7ddea05a6d5e`) stays on the branch.**  Without it LOCALIO's
batching from io_uring's registered buffers is a large loss on writes
(8.3 times B's cycles); with it, a 20% saving against the per-page path.

**Next, for LOCALIO:** its reads from io_uring take the NOWAIT path and
never batch.  Batching a NOWAIT LOCALIO read would take the page grab and
the header's allocations without blocking (round 250 left NOWAIT on the
ordinary scheduler for that reason), and a NOWAIT read's discard rules
kept.  And the client's `updates/` holds H250b, without the fix; the
client does not use LOCALIO on the rig, so it reads the same, but an H251
build would carry it.
