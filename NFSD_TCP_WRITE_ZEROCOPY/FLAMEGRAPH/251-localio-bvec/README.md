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

[`local251.sh`](local251.sh), all on the client.  It runs nfsd (559's)
and mounts its own export (`/mnt/nvme0n1/zc251`, a ScaleFlux drive) at
127.0.0.1, so its I/O goes by LOCALIO.  Stacks: H251 (559's own source
with `e0f10f9ef0261` and `e7ddea05a6d5e`) and round 250's H250b (without
the fix).  The parameter is read-only, so each arm reloads the stack
with its option in `/etc/modprobe.d/zc-nfs-251.conf`:

| arm | stack | `localio_direct_request_batching` |
|---|---|---|
| P | H251 | off: one request a page |
| A | H250b | on: one page a batch from a bvec |
| B | H251 | on: the fix |

1. **Integrity on B first**, nothing else unless it passes: fio crc32c,
   random writes verified and read back verified, on io_uring with
   `fixedbufs` and on `libaio`, at 4 KiB, 256 KiB and 1 MiB, then
   `odirect250.py`.
2. **P A B B A P**: 1 MiB O_DIRECT reads, then writes, on io_uring with
   `fixedbufs`, 8 jobs 16 deep, 20 s each on 8 files of 4 GiB.  For
   each: `perf stat`'s cycles over the client's CPUs for 10 s (k cycles
   a MiB moved), and bpftrace's count of LOCALIO's batched headers and
   their bytes (`nfs_local_direct_pgio()`'s return), which shows the
   size of a batch.

What would decide it: B's batches at rsize or wsize where A's are 4
KiB, and B's cycles a MiB below both A's and P's, both pairs agreeing.
The client's NFS mounts to tardis2 take no part (LOCALIO is local), so
nothing of the READ, IOPS or WRITE passes is reached, and the client is
put back on its installed stack after.  If it is kept, the client's
`updates/` gets the H251 stack in place of H250b's.

## Results
