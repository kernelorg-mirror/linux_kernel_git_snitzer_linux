# Round 255: batching a NOWAIT O_DIRECT READ

## Why

Mike, 2 December: "feel free to work on batching for NOWAIT reads as a
continuation of this batching".  Round 251 found that io_uring's reads
by LOCALIO never batch.  io_uring tries each read with `IOCB_NOWAIT`
first; over LOCALIO that attempt completes inline; and both batch paths
skip NOWAIT (`local = !nowait && ...`, `batch = !nowait && ...`).  Over
RPC the same holds whenever a NOWAIT read is admitted (count up to
rsize, `nfs_direct_nowait_multi_request()`): the client's 4 KiB IOPS
reads are, its 1 MiB READ pass reads at rsize 256 KiB are not.

## What was tried before

Rounds 250 and 251 (the two batch paths, the bvec fix).  The NOWAIT
paths themselves are this tree's: an NFSv3 NOWAIT READ is admitted only
if it is one request's worth, its pages extracted with
`ITER_EXTRACT_FAST_ONLY` onto a stack array, its allocations
`GFP_NOWAIT`, and over LOCALIO it uses the file published for NOWAIT I/O
(`ctx->nfl.nowait_file`) and is refused with `-EAGAIN` if it would
block.  No round has batched one.

## The change

Two code commits:

- `3fa01a6626c11` "NFS: Batch a NOWAIT O_DIRECT READ from a bvec".
  Both batch paths take a NOWAIT READ when its iterator is a bvec
  (io_uring's registered buffers), whose pages
  `iov_iter_get_pages2()` takes without faulting.  The page array and
  the request are allocated with `GFP_NOWAIT` (the header already is
  under `pg_nowait`), and a failure is `-EAGAIN`.  It is all or nothing:
  a batch that cannot take every byte gives them back to the ordinary
  scheduler.  By LOCALIO it does not open the local file; it uses the
  file published for NOWAIT, as the ordinary NOWAIT header does.  A
  NOWAIT header refused at issue is completed with the refusal, so its
  bytes count as requested and the READ ends with `-EAGAIN`, as when the
  ordinary scheduler's is refused in `nfs_pageio_complete()`.
  `nfs_direct_batch_pages()` takes a gfp.
- `3eefb4d63e104` "NFS: Leave a direct I/O of one page to the ordinary
  scheduler".  With the first, the client's 4 KiB IOPS reads from
  registered buffers would batch, one page each, paying the array and a
  page reference for nothing.  Both batch paths now leave an I/O of no
  more than a page to the ordinary scheduler.

Built for 558 with `build251.sh` as `/var/tmp/zc-run-logs/nfs-255-N`
(nfs 9092), no warning.

## What it runs

**Part 1, on tardis2 (LOCALIO)**: [`nowait255.sh`](nowait255.sh), as
round 251, LOCALIO batching on in both arms: H (round 251's build,
`nfs-251-H`: a NOWAIT read never batches) and N (`nfs-255-N`).

1. **Integrity on N first**: fio crc32c on io_uring with `fixedbufs`
   (the NOWAIT reads) and on `libaio`, at 4 KiB, 256 KiB and 1 MiB.
   The page cache is dropped before each read, so XFS's extent maps
   are cold and some NOWAIT reads are refused at issue and retried
   through io-wq.  bpftrace counts batched headers and LOCALIO's
   `-EAGAIN` refusals meanwhile, so the refusal path is seen to run.
   Then `odirect250.py`.  Nothing else unless it all passes.
2. **H N N H**: 1 MiB O_DIRECT reads, then writes, from io_uring's
   registered buffers; cycles a MiB and batch sizes.  Writes are not
   NOWAIT and are the control.

**Part 2, on the client (RPC)**, after: 559's stack with the three
commits (rounds 250, 251 and these two).  `verify-rs.sh` on io_uring
with `fixedbufs`, then IOPS with the installed stack against it in
turns (the 4 KiB NOWAIT reads must not pay for batching), and the WRITE
pass.

What would decide it: N's NOWAIT reads batched at 1 MiB with cycles a
MiB below H's, the pairs agreeing, integrity clean including refusals;
and on the client IOPS and WRITE held.

## Results
