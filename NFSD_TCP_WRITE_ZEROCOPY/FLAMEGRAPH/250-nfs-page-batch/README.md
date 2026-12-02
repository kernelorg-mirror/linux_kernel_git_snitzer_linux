# Round 250: an O_DIRECT READ's pages in one header over RPC

## Why

Mike, 2 December: "start round 250 for the nfs_page requests".  Round
248 (t2-r2109) and 249's S passes: the client spends about 13.7 us of
CPU a 256 KiB READ creating, coalescing and releasing an `nfs_page` for
each 4 KiB page of fio's buffer, 64 a READ.  It is the client's largest
cost after the copy, which round 249 found cannot be cut.

## What was tried before

Rounds 136, 186, 227, 233 and 234 named `nfs_page_create` and
`nfs_clear_request`; no round changed code there.  Round 208 kept a
change to the header's flags, and 211 part 2 found zeroing fewer header
lines worth about 0.04 us.  **David Flynn's `2810127f96c94`** ("NFS/localio:
default-off O_DIRECT request batching", `nfs.localio_direct_request_batching`)
does this for LOCALIO.  It pins up to rsize bytes of the buffer's pages
into one header with a single context request.  His profiles: 80.5
us/MB for reads in the per-page path, and "roughly halves CPU per 1 MiB
I/O".  No round has applied it to RPC.

## Where the 13.7 us is (t2-r2114, S), by caller

| | us a READ |
|---|---|
| `nfs_page_create` (allocation, the lock context's two atomics) and `nfs_page_create_from_page` | 4.07 |
| the page group's lock at submit (`__nfs_pageio_add_request`) | 1.29 |
| completion: `__list_del_entry_valid_or_report` 1.67, `nfs_release_request` 1.52, `nfs_clear_request` 1.96, the open and lock contexts' puts 0.93 | 6.08 |
| completion: the page group's teardown (lock, sync, unlock, destroy) | 2.74 |
| the requests' slab allocation and free | 0.57 |

Most of the completion's share is first touches of each request's
lines, made on the submitting CPU, by the completing kworker.

## The change

`e0f10f9ef0261` "NFS: Batch an O_DIRECT READ's pages into one header
over RPC" (code; first built as `bec6d1cfb40ed`, below):

- `nfs.direct_read_batching`, off by default, writable.  When set, an
  O_DIRECT READ by RPC takes up to rsize bytes of the buffer's pages
  (`iov_iter_get_pages_alloc2()`) into one header with one context
  request, as `nfs_local_direct_pgio()` does.  `nfs_initiate_pgio()`
  sends it by RPC since no local file is given.
- `nfs_pgio_header_from_pages()` is built without `CONFIG_NFS_LOCALIO`.
- A pNFS layout's I/O and a NOWAIT READ keep the ordinary scheduler.
  fio's READs come from io-wq workers (`io_wq_submit_work`), blocking,
  so they are batched.  The completion's page-array path
  (`NFS_IOHDR_LOCAL_PAGES`: pages dirtied up to `good_bytes`, then
  `put_page()`) is LOCALIO's, unchanged.

The client's stack is `/root/zc-ckern/H250b` (sunrpc 4CA9, nfs 44B7):
559's own source with only the commit's three files.  It was built with
`cbuild136.sh` with no warning.  Its sunrpc's srcversion differs from
the kernel's 85BF because it is built from the devel headers; its
source is 559's.

## What it runs

[`ab250.sh`](ab250.sh) `2121` (first run `2118`, below).  The two arms are one build, the
parameter switched at run time: O off, B on.

1. **Integrity first**, nothing else unless all pass, with three
   checks of round 212's `verify-rs.sh` (fio crc32c, 4 KiB and 256 KiB
   random writes and reads, mount at the default rsize):
   - B on `libaio`, then [`odirect250.py`](odirect250.py) on the mount:
     409 O_DIRECT READs at odd offsets and lengths (1 byte to 3 MiB),
     into buffers 0 to 4095 bytes off a page, and across EOF, each
     compared byte for byte with the file's content.
   - B on `io_uring` with `fixedbufs` (the READ pass's engine, a bvec
     iterator).
   - O on `libaio` with `odirect250.py`.
2. **READ passes** through `prof-read.sh`, O B B O (t2-r2121 to r2124),
   stopped if a B pass reads under 60 GB/s.
3. **IOPS**, O B B O (t2-r2125 to r2128): a 4 KiB READ is one page
   either way.
4. **The WRITE pass** on B (t2-r2129).  WRITEs do not take the new
   path.

What would decide it: the client's CPU a READ, B against O, both pairs
agreeing, with the `nfs_page` leaves gone and nothing new in their
place, and the READ, IOPS and WRITE passes held.

## Results

### The first build: one page a READ from io_uring's buffers (15:00 to 15:15)

`bec6d1cfb40ed`, built as `/root/zc-ckern/H250` (nfs 99EC), took its
pages with `iov_iter_get_pages_alloc2()`, as `nfs_local_direct_pgio()`
does.  The integrity checks all passed: `verify-rs.sh` on `libaio` and
on `io_uring` with `fixedbufs`, with batching on, and `odirect250.py`
409 of 409 matched with batching on and off; no new kernel warning.

| run | arm | READ pass | client us a READ | `memcpy` | `nfs_page_create` |
|---|---|---|---|---|---|
| t2-r2118 | O | PASS, 83.45 | 107.18 | 37.54 | 3.35 |
| t2-r2119 | B | **FAIL, 10.47**, every drive at 1.3 GB/s | 17.50 | 0.50 | 0.07 |

**B read 10.47 GB/s with `memcpy` 0.5 us a READ: each READ RPC carried
4 KiB.**  For a bvec iterator, `__iov_iter_get_pages_alloc()` returns
only its first segment (`first_bvec_segment()`).  io_uring's registered
buffers are a bvec of single pages, so every batch was one page: 256
RPCs for each 1 MiB fio READ.  The data was right, which is why the
integrity checks passed.  `libaio`'s user iovecs are taken whole.
LOCALIO's `nfs_local_direct_pgio()` has the same limit.  The A/B was
stopped during t2-r2120 (kept as `t2-r2120.aborted`), and the client
put back on 559's own sunrpc.

**The fix, folded into the commit** (now `e0f10f9ef0261`; the tip
before is `kernel-7.3/canary.pre-fix-250`):
`nfs_direct_read_batch_pages()` calls `iov_iter_get_pages2()` until
rsize is reached, taking after the first page only segments that start
a page where the last one ended a page.  The RPC's pages are one array
with one offset into the first.  A segment that would not continue it
is given back (`iov_iter_revert()`, `put_page()`), and the READ is sent
with what it has.  Built as `/root/zc-ckern/H250b` (nfs 44B7) with no
warning, and run again from integrity.
