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

Three code commits (as rewritten on 2 December, below):

- `2025e4fd3e502` "NFS/localio: Describe batched direct I/O without
  \"scheduler\"", comments only, `Fixes: 2810127f96c94`.  David
  Flynn's LOCALIO comments called building a direct READ or WRITE the
  usual way (an nfs_page for each page, coalesced into READs and WRITEs
  of up to rsize or wsize) "the ordinary RPC scheduler" and "the
  ordinary scheduler".  They now say what happens.
- `e2b9c4b54b8be` "NFS: Batch a NOWAIT O_DIRECT READ from a bvec".
  Both batch paths take a NOWAIT READ when its iterator is a bvec
  (io_uring's registered buffers), whose pages
  `iov_iter_get_pages2()` takes without faulting.  The page array and
  the request are allocated with `GFP_NOWAIT`, as the header already is,
  and a failure is `-EAGAIN`.  It is all or nothing: if one batch cannot
  take every byte, the pages are given back and the READ is built an
  nfs_page a page.  By LOCALIO the local file is not opened (that may
  sleep); `nfs_local_doio()` uses the one published for NOWAIT I/O.  A
  NOWAIT header refused when it is issued is completed with `-EAGAIN`,
  and io_uring retries the READ without `IOCB_NOWAIT`.
  `nfs_direct_batch_pages()` takes a gfp mask.
- `76583e7beed01` "NFS: Do not batch a direct I/O of one page".  With
  the commit before, the client's 4 KiB IOPS reads from registered
  buffers would batch one page each, paying the page array and a page
  reference for nothing; an I/O of no more than a page is built the
  usual way in both batch paths.

Mike, 2 December: "\"scheduler\" and \"ordinary scheduler\" mean
nothing to me", then "a preliminary pagelist.c patch ... to rectify
David's ambiguous \"scheduler\" jargon ... marked with Fixes: ... And
then rebase the 2 latest commits on it", then "I haven't pushed
e0f10f9ef0261 yet, why not just go back and fix it now?".  So the
jargon of round 250's commit, its comments and its message, was fixed
in that commit itself (now `9acb465704eae`), with round 251's message
(now `e53960baa3e8c`).  The preliminary commit keeps only David's
`localio.c` comments, `Fixes: 2810127f96c94`, his commit being the one
already out.  Every commit after was put back on them unchanged, and the
tree at the tip is byte for byte what it was.  The two NOWAIT commits
were first `3fa01a6626c11` and `3eefb4d63e104`, then reworded as
`68e227717494e` and `8f7e130954bb5`, then put on the preliminary
commit.  The tips before are kept as
`kernel-7.3/canary.pre-reword-255`, `.pre-jargon-255` and
`.pre-fold-e0f10f9`.  The old SHAs in this tree's documents were
replaced: `e0f10f9ef0261` by `9acb465704eae`, `e7ddea05a6d5e` by
`e53960baa3e8c`, `d64b0ec946676` by `2025e4fd3e502`, `f18f492cb3b23`
by `e2b9c4b54b8be`, `c55c71782a3e0` by `76583e7beed01`.  The code is
the same throughout, comments aside, and each commit builds for 558
with no warning.  The modules' srcversions are the same as the
first builds' (A09C, C67D, 9092), since they do not hash comments, so
part 1 ran exactly what the commits build: `/var/tmp/zc-run-logs/nfs-255-N`
(nfs 9092).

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

### Part 1, tardis2 by LOCALIO (2 December, 19:24 to 19:29)

**Integrity on N passed:** fio crc32c, 4 GiB of random writes verified
and read back verified, then read again and checked, at each size, no
error.  During the checked reads bpftrace counted:

| engine | 4 KiB | 256 KiB | 1 MiB |
|---|---|---|---|
| io_uring, `fixedbufs` (NOWAIT) | not batched (one page) | 16,384 headers of 256 KiB: 4 GiB | 4,096 of 1 MiB: 4 GiB |
| `libaio` | not batched | 16,384 of 256 KiB | 4,096 of 1 MiB |

Every multi-page read was batched whole on both engines, and the 4 KiB
reads stayed an nfs_page a page.  `odirect250.py` matched 409 of 409.
No new kernel warning.  **No read was refused at issue**, though: the
caches dropped before each read did not make XFS refuse a NOWAIT
direct read, so the refusal path has not run.
[`refuse255.sh`](refuse255.sh) forces it: each file rewritten with its
own bytes through tardis2's page cache before the checked read, so
that XFS refuses NOWAIT reads over the dirty ranges.

**H N N H** (1 MiB O_DIRECT from io_uring's registered buffers; LOCALIO
batching on in both):

| arm | read | read batches | write (control) |
|---|---|---|---|
| H | 13.00 GB/s, 195 k cycles a MiB | none | 10.20 GB/s, 240 k |
| N | 12.96, **130 k** | 61,828 of 1 MiB in 5 s | 10.21, 256 k |
| N | 12.94, **148 k** | 61,673 of 1 MiB | 10.21, 242 k |
| H | 12.96, 189 k | none | 10.20, 236 k |

**io_uring's reads by LOCALIO batch now, whole, at 139 k cycles a MiB
against 192 k: 28% less**, both pairs agreeing, the rate the same.
Writes, which are not NOWAIT, batch at 1 MiB in every arm: 236 to 256
k cycles a MiB, unchanged.  The NFS client modules unloaded after, the
audit at the settled setting.

**The refusal path, forced** ([`refuse255.sh`](refuse255.sh), 19:32):
each file written and verified by LOCALIO, then rewritten with its own
bytes through tardis2's page cache (about 4.2 GB dirty), then read back
and checked by io_uring with `fixedbufs`:

| size | read verify | batched headers during the read |
|---|---|---|
| 256 KiB | 4 GiB, no error | **32,768: twice 16,384** |
| 1 MiB | 4 GiB, no error | **8,192: twice 4,096** |

**Every read was batched twice, and every byte read back right.**  The
NOWAIT attempt was batched and issued, XFS refused it over the dirty
range (`-EAGAIN`, completed through the header), and io_uring retried
the READ from io-wq without `IOCB_NOWAIT`.  The retry was batched
again, waited for the write-back, and returned the file's bytes.  The
refusal comes back through the header's completion, not
`nfs_local_doio()`'s return, so the probe on that return counted none;
the doubled batches are the measure.  No new kernel warning; modules
unloaded and the audit clean after.

### Part 2, the client by RPC (2 December, 19:40 to 20:03)

[`client255.sh`](client255.sh) `2152`: N is `/root/zc-ckern/H255`
(559's own with rounds 250, 251 and 255's commits, to `76583e7beed01`;
nfs 9092), I the stack in the client's `updates/` (H250b, round 250's;
nfs 44B7), both with `nfs.direct_read_batching=1`.

**Integrity on N passed:** `verify-rs.sh` with fio on io_uring with
`fixedbufs`, at the default rsize, so its 256 KiB NOWAIT reads took
the new batch path by RPC and its 4 KiB ones stayed one page each: 4 GiB
of 4 KiB and 8 GiB of 256 KiB random writes read back verified, then
read again and checked, no error.  `odirect250.py` 409 of 409, no new
kernel warning on the client.

| run | stack | result | p99 ms, port a / b | server / client busy |
|---|---|---|---|---|
| t2-r2152 | I | IOPS 4.35 M | 2.80 / 3.33 | 74% / 89% |
| t2-r2153 | N | IOPS 4.55 M | 2.80 / 2.83 | 77% / 91% |
| t2-r2154 | N | IOPS 4.50 M | 2.80 / 2.83 | 77% / 91% |
| t2-r2155 | I | IOPS 4.52 M | 2.83 / 2.80 | 76% / 91% |
| t2-r2156 | N | READ pass, PASS, 81.83 GB/s | | |
| t2-r2157 | N | WRITE pass, PASS, 78.72 GB/s, no drive stepped down | | |

No new kernel warning in any.  **IOPS hold:** N 4.53 M on average, I
4.44 (4.52 without its first run), within the spread; the 4 KiB NOWAIT
reads are one page and are not batched.  The READ pass's 1 MiB reads
at rsize 256 KiB are not admitted NOWAIT and take round 250's batch
path, as on I.  The client back on I after, the audit clean.

## Conclusion

**NOWAIT reads from io_uring's registered buffers now batch, by
LOCALIO and by RPC**:

- **LOCALIO** (tardis2): 28% less CPU a MiB read (139 k cycles against
  192 k), every read sent as one 1 MiB header.  The refusal path,
  forced, kept every byte right: each refused read was retried by
  io-wq and batched again.
- **RPC** (the client): integrity clean on the new path.  The client's
  IOPS, READ and WRITE passes hold, its 4 KiB reads unchanged since a
  one-page I/O is not batched.

Whether to keep it (the client's `updates/` to H255) is Mike's.

## Kept

Mike, 2 December: "yes, keep it and install H255 in the client's
updates/".  The client's `updates/` holds H255's 17 modules (nfs 9092,
sunrpc 4CA9), `COMMIT` and `README` beside them; H250b's are kept in
the client's `/root/zc-ckern/updates-H250b/`.  `modprobe` resolves them,
and a reload through `cswap131.sh stock` (as a boot loads) came up with
nfs 9092 and `direct_read_batching` Y.  The audit reads the settled
setting.  The client's `COMMIT` files name the SHAs after the rewrite.
tardis2 runs no NFS client at rest; its round 255 builds stay in
`/var/tmp/zc-run-logs/nfs-255-N`.
