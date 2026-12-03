# Round 258: a batch's pages without a reference

## Why

Mike, 3 December: "yes, start round 258 for the page references", from
round 257's profile (t2-r2179).  The client's CPU a 256 KiB READ is
90.94 us, of which about 4 us is the batch path's page references:
`nfs_direct_batch_pages()` takes each page with `iov_iter_get_pages2()`
(`__iov_iter_get_pages_alloc` 2.45 us a READ), and
`nfs_direct_read_completion()` puts each again (1.64 us, its own time,
mostly the put).  The READ pass reads from io_uring's registered
buffers, a bvec of single pages that io_uring holds for the request, so
the references buy nothing.

An O_DIRECT I/O built an nfs_page a page already does without them:
`nfs_direct_extract_pages()` uses `iov_iter_extract_pages()`, which
takes a bvec's pages with no reference (the issuer keeps them until the
I/O completes) and pins user memory (`FOLL_PIN`).  Rounds 250 and 255
wrote the batch path with `iov_iter_get_pages2()` (round 251's
`e53960baa3e8c` calls it across segments).  No earlier round touched
this: the searches for pinning and page references (rounds 22, 52, 62,
91, 104, 105, 107, 136, 184, 195, 212, 231, 234) are the server's paths
or the client's WRITEs.

## The change

`2caed5af57fce` ("NFS: Extract a batched direct I/O's pages without a
reference"), code, on the branch:

- `nfs_direct_batch_pages()` extracts with `iov_iter_extract_pages()`,
  which also gathers a bvec's single pages in one call, and says
  whether the pages are pinned (`iov_iter_extract_will_pin()`).
- `nfs_pgio_header_from_pages()` records it in the header,
  `NFS_IOHDR_PINNED_PAGES`.
- Everything that gave a batch's pages back (the READ and WRITE
  completions, the error paths of the RPC and LOCALIO batches, the
  helper's own give-back) calls `nfs_direct_release_batch()`: unpin if
  pinned, else nothing.  A READ into user memory still dirties its pages
  up to `good_bytes` before they are unpinned.

Builds: tardis2 `/var/tmp/zc-run-logs/nfs-258-X` (nfs A21E) and, for
LOCALIO's A arm, `nfs-258-A` from `76583e7beed01` (nfs 9092, the same
source as the client's H255); the client `/root/zc-ckern/H258` (H255's
tree with the commit's patch, built with `cbuild136.sh`, nfs A21E,
sunrpc 4CA9), all without warnings.

## What it runs

1. [`local258.sh`](local258.sh) on tardis2, LOCALIO, as round 255:
   integrity on X (fio crc32c on io_uring with fixedbufs, a bvec, and on
   libaio, user memory pinned; 4 KiB, 256 KiB, 1 MiB; then
   `odirect250.py`), then A X X A, 1 MiB reads and writes from
   registered buffers, cycles a MiB.
2. [`client258.sh`](client258.sh) `2180`, the client by RPC: integrity
   on X (`verify-rs.sh` on libaio, then on io_uring with fixedbufs with
   `odirect250.py`), then `prof-read.sh` I X X I (READ passes, both
   hosts profiled, the client's CPU a READ), then the WRITE pass on X.
   No IOPS: a 4 KiB READ is one page and never batched.

**What decides it:** integrity clean on both paths; the client's CPU a
READ down by about the 4 us (`__iov_iter_get_pages_alloc` gone, the
completion's leaf smaller), READ passes at the mark (rate is the
mesh's, round 256), the WRITE pass at 77.6.

## Results

### LOCALIO on tardis2 (3 December, 00:46 to 00:52)

[`local258.sh`](local258.sh), log `/var/tmp/zc-run-logs/local258.log`.

**Integrity on X passed:** fio crc32c, 4 GiB each, written then read back
and verified with the page cache dropped, no error in any:

| engine | 4 KiB | 256 KiB | 1 MiB |
|---|---|---|---|
| io_uring, fixedbufs (bvec: no reference) | not batched (one page) | 16384 batched, 256 KiB each | 4096 batched, 1 MiB each |
| libaio (user memory: pinned) | not batched (one page) | 16384 batched, 256 KiB each | 4096 batched, 1 MiB each |

`odirect250.py` 409 READs, 0 mismatched; no new kernel warning.

**A X X A**, 1 MiB O_DIRECT from io_uring's registered buffers, every
I/O a batched header of 1 MiB:

| | A | X | X | A |
|---|---|---|---|---|
| read GB/s | 13.02 | 12.93 | 12.94 | 12.94 |
| read k cycles a MiB | 125 | **95** | **97** | 122 |
| write GB/s | 10.21 | 10.21 | 10.20 | 10.21 |
| write k cycles a MiB | 236 | **223** | **225** | 237 |

A READ costs 22% less (96 k cycles a MiB against 123.5), a WRITE 5%
(224 against 236.5), at the same rates.  A 1 MiB I/O is 64 pages of
16 KiB: about 27 k cycles less a READ is about 430 cycles a page, a
get and a put on a page io_uring has pinned since registration (the
WRITE's put was `release_pages()`, batched, so it saved less).
