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

`9acb465704eae` "NFS: Batch an O_DIRECT READ's pages into one header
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

**The fix, folded into the commit** (now `9acb465704eae`; the tip
before is `kernel-7.3/canary.pre-fix-250`):
`nfs_direct_read_batch_pages()` calls `iov_iter_get_pages2()` until
rsize is reached, taking after the first page only segments that start
a page where the last one ended a page.  The RPC's pages are one array
with one offset into the first.  A segment that would not continue it
is given back (`iov_iter_revert()`, `put_page()`), and the READ is sent
with what it has.  Built as `/root/zc-ckern/H250b` (nfs 44B7) with no
warning, and run again from integrity.

### On the fixed build (H250b, 15:16 to 15:41)

**Integrity:** all three checks passed, no new kernel warning on the
client.  Batching on: `libaio` with `odirect250.py` (409 of 409
matched), and `io_uring` with `fixedbufs` (4 GiB of 4 KiB and 8 GiB of
256 KiB written and read back verified, then read again).  Batching
off: `libaio` with `odirect250.py`, 409 of 409.

**READ passes**, no new kernel warning in any, no drive stepped down:

| run | arm | READ pass | drives each, GB/s | client us a READ | `memcpy` | `nfs_page_create` | `__list_del_entry_valid_or_report` | `__iov_iter_get_pages_alloc` |
|---|---|---|---|---|---|---|---|---|
| t2-r2121 | O | PASS, 83.63 | 10.3 to 10.5 | 108.42 | 37.86 | 3.55 | 2.67 | - |
| t2-r2122 | B | PASS, 82.26 | a 9.9 to 10.0, b 10.6 to 10.7 | **89.52** | 36.57 | gone | 0.29 | 1.85 |
| t2-r2123 | B | RERUN, 80.27 | 10.0 to 10.1 | **89.49** | 36.48 | gone | 0.27 | 1.82 |
| t2-r2124 | O | PASS, 82.34 | a 10.1 to 10.2, b 10.4 to 10.5 | 107.07 | | | | |

**Batching takes the client's CPU from 107.7 to 89.5 us a 256 KiB READ
(-18.2 us, -17%)**, both pairs agreeing (O 108.42 and 107.07, B 89.52
and 89.49).  The `nfs_page` leaves are gone: `nfs_page_create`,
`nfs_clear_request`, `nfs_release_request`, the page group's lock and
nearly all the list checks.  In their place are a page reference a
page taken at submit (`__iov_iter_get_pages_alloc` 1.8 us) and put at
completion (`nfs_direct_read_completion` 1.2).  The saving is more than
the 13.7 us the lifecycle's leaves showed, which fits the coalescing,
the header's page array built from the request list and the
completion's walks going with them.  The profile agrees with perf stat
(B 548.72 against 548.48 k cycles a READ); the client's total cycles
hold, since `idle=poll`'s loop takes what the work no longer does (226
k a READ on B against about 150 on O).

**The READ rate is the server's mesh, not the client or the drives.**
(Corrected: an earlier line here said the B passes' rates were "the
drives' state".  Mike: "the drives aren't the limit on the server.
The cpu mesh is, when both network and all 4 IO bridges are being
pushed to their utmost".  The drives read 104.7 GB/s locally, round
218.  In a pass each is 100% busy because each command takes longer.)
The client's CPUs, user, system, irq and soft over all 48
(`cli-mpstat.txt`, iowait not counted):

| run | arm | READ GB/s | client busy | CPUs over 90% |
|---|---|---|---|---|
| t2-r2121 | O | 83.63 | 68.3% | 4 |
| t2-r2122 | B | 82.26 | 55.9% | 7 |
| t2-r2123 | B | 80.27 | 54.7% | 0 |
| t2-r2124 | O | 82.34 | 66.8% | 5 |

Batching frees about 12 points of the client and the rate does not
move: the client was not the limit, even after GSO 256 KiB cut the
server's CPU (round 247).  The mesh is.

**IOPS** (`settled-iops.sh`, 4 KiB at iodepth 96), no new kernel
warning in any:

| run | arm | IOPS | p99 ms, port a / b | server busy | client busy |
|---|---|---|---|---|---|
| t2-r2125 | O | 4.46 M | 2.80 / 2.90 | 77% | 90% |
| t2-r2126 | B | 4.47 M | 2.74 / 2.83 | 76% | 91% |
| t2-r2127 | B | 4.61 M | 2.80 / 2.67 | 78% | 91% |
| t2-r2128 | O | 4.47 M | 2.90 / 2.87 | 76% | 91% |

B 4.54 M against O 4.47 M on average, within the spread: a 4 KiB READ
is one page either way.

**WRITE pass** on B, t2-r2129: **PASS, 78.81 GB/s**, no drive stepped
down, no new kernel warning.

## Kept

Mike, 2 December: "I think we need to keep this code (provided IOPS
and WRITE pass) and add using it to the settled.sh".  Both held:

- **The client's build 559** has the H250b stack in its `updates/`
  (`/lib/modules/7.3.7-18.hs.559.canary.el9.x86_64/updates/`, 17
  modules, `COMMIT` and `README` beside them), and
  `/etc/modprobe.d/zc-nfs.conf` sets `nfs.direct_read_batching=1` at
  every load.  A reload through `cswap131.sh stock` (what `modprobe`
  resolves, as a boot does) loaded nfs 44B7 and sunrpc 4CA9 with
  batching Y.
- **`settled.sh`** audits `nfs.direct_read_batching` at Y in
  `CLI_MOD`.  A client module that is loaded but has no such parameter,
  as 559's own nfs, now audits BAD ("absent") instead of passing as
  "module not loaded".  Nothing in `settled.sh` writes to the client,
  so the setting is the client's `modprobe.d`, which the audit checks.
  The audit reads "the settled setting".
- **`9acb465704eae`** stays on the branch, a code commit.

## Next

- **pNFS flexfiles** (Mike: "pNFS with flexfiles really needs to
  leverage this too, it is using NFS v3 client to DS after all").  The
  batch path skips the layout's pageio ops (`desc->pg_ops !=
  &nfs_pgio_rw_ops`), so a flexfiles READ is not batched.  It would
  take the layout's segment (`pg_init`), clip the batch to it and to
  the DS's rsize, set the header's `lseg` and mirror index, and hand the
  header to the layout's read path, so it goes to the DS's client with
  the flexfiles callbacks.
- **LOCALIO's `nfs_local_direct_pgio()`** has the bvec limit that the
  first build hit (one segment from `iov_iter_get_pages_alloc2()`), so a
  LOCALIO O_DIRECT read from io_uring's registered buffers is batched
  one page at a time.  `nfs_direct_read_batch_pages()` could serve it.
- **WRITEs** keep one request a page.  LOCALIO batches them, with
  FILE_SYNC; over RPC the verifier and COMMIT handling would need the
  same thought.
