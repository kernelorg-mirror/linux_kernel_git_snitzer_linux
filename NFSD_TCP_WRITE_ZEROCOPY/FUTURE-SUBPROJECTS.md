# Future subprojects

Work that has been scoped but not started, each with what it would
take.  When one is taken up it becomes a FLAMEGRAPH round (or a document
of its own, like `NVME_SGL_SUPPORT_PROJECT.md` and
`NVIDIA_DDP_RPC_NFS.md`), and its entry here points there.  Started on
2 December (Mike: "add both \"WRITE batching over RPC\" and \"pNFS
flexfiles batching\" to an appropriate project document that details
\"next steps\"").

## Background: batched direct I/O

An O_DIRECT READ or WRITE is normally built as one `nfs_page` for each
page of the user's buffer (`nfs_direct_extract_pages()`), and the
`nfs_page`s are coalesced into READs and WRITEs of up to rsize or wsize
(`nfs_pageio_add_request()`).  For a 256 KiB READ on 4 KiB pages that
is 64 requests, each allocated, referenced, locked into its page group,
coalesced, and unlinked, synced and freed again at completion: about
13.7 us of the client's CPU a READ (FLAMEGRAPH round 248).

A batch sends the buffer's pages instead as one header holding them
directly, with a single request standing for the I/O:

| path | switch | what is batched | rounds |
|---|---|---|---|
| LOCALIO | `nfs.localio_direct_request_batching` (David Flynn, `2810127f96c94`) | READs and WRITEs; WRITEs FILE_SYNC | 251: the bvec fix, `e53960baa3e8c`; a 1 MiB WRITE from io_uring's buffers 235 k cycles a MiB against 291 k unbatched |
| RPC | `nfs.direct_read_batching` (`9acb465704eae`) | READs only | 250: the client's CPU a 256 KiB READ 89.5 us against 107.7; settled on the client |
| both | (the same switches) | NOWAIT READs from a bvec (`e2b9c4b54b8be`); not an I/O of one page (`76583e7beed01`) | 255: LOCALIO reads 139 k cycles a MiB against 192 k |
| both | (the same switches) | the pages extracted without a reference (`2caed5af57fce`) | 258: the client 85.7 us a READ by RPC against 89.4; LOCALIO reads 22% fewer cycles a MiB, writes 5% |

Two places still build every page as an `nfs_page`: WRITEs by RPC, and
anything through a pNFS layout.

**A batch's pages carry no reference (round 258).**
`nfs_direct_batch_pages()` takes them with `iov_iter_extract_pages()`:
a bvec's (io_uring's registered buffers) with nothing, their issuer
holding them until the iocb completes, and user memory pinned.  The
header says which (`NFS_IOHDR_PINNED_PAGES`), and
`nfs_direct_release_batch()` gives them back: unpins pinned pages, does
nothing otherwise.  Any new batch path that builds its header with
`nfs_pgio_header_from_pages()` and releases through that helper gets
this for free.  What is not free is wherever a design kept pages past
their header's completion, or let several headers share one array,
leaning on each holding a reference of its own: with a bvec there is
no reference to hold, and a pin is given back once.  Each section below
says where that applies.

## WRITE batching over RPC

**Done in FLAMEGRAPH round 259** (Mike, 3 December), option 2, the
resend FILE_SYNC as the per-page resend is (Mike: "keep FILE_SYNC"):
`313782f85c03b`, `nfs.direct_write_batching`, settled on the client.
The client's CPU a 256 KiB WRITE 49.0 us against 90.1;
`FLAMEGRAPH/259-write-batch/README.md`.  What follows is the scope as
it was written before.

**Why.**  The client's direct WRITEs by RPC pay the same per-page
request cost round 250 removed from READs.  LOCALIO's batched WRITEs
cost 20% less CPU than unbatched (round 251).

**What stands in the way: unstable WRITEs and their COMMIT.**  A direct
WRITE is normally sent UNSTABLE and followed by a COMMIT.  Each
`nfs_page` goes onto the dreq's commit list (`dreq->mds_cinfo`) with the
write verifier from its reply.  If the COMMIT's verifier differs (the
server restarted between WRITE and COMMIT), `nfs_direct_write_reschedule()`
scans that list and re-adds each request through `nfs_pageio_add_request()`,
resending each page's data.  A batched header has one request, covering
only its first page.  Rescheduled as it is, it would resend one page
and lose the rest.  LOCALIO's batching avoids this by sending its
batched WRITEs FILE_SYNC: no COMMIT, nothing ever resent.

**Options:**

1. **FILE_SYNC, as LOCALIO does.**  Simplest: a batched WRITE is
   stable, needs no COMMIT and is never rescheduled.  What it costs is
   the server's: every batched WRITE is synced as it is written.  The
   export is `sync` and the drives report write-through (AGENTS.md:
   "enterprise storage" mode), so this may cost little on this rig, but
   it must be measured: the WRITE pass's rate and the server's CPU a
   WRITE, against unbatched UNSTABLE.
2. **UNSTABLE, with a reschedule that knows batched headers.**  The
   dreq keeps each batched header's page array until its COMMIT is
   verified.  On a verifier mismatch it resends the whole batch, as a
   FILE_SYNC header built from the kept array, instead of re-adding
   requests.  The server does what it does today; the client holds
   pages longer and carries more code.

**Page references (round 258).**  Option 1 is free: a FILE_SYNC
header releases its pages at its completion, as LOCALIO's batched WRITE
already does through `nfs_direct_release_batch()`.  Option 2 is not:
the kept array must outlive the WRITE's completion until the COMMIT is
verified, and there is no reference to keep it by.  A bvec's pages are
safe anyway, since the iocb completes only after the COMMIT (and any
resend), and io_uring holds its buffers until then.  User memory's pins
must be kept that long too: the WRITE completion's release moves to
where the dreq lets go of the array (after the COMMIT is verified or
the resend completes), with the header's `NFS_IOHDR_PINNED_PAGES`
kept beside the array so that the release knows to unpin.  A resent
header built from the kept array carries the same flag and must not
release the pages itself, or they would be unpinned twice.

**Also:** a NOWAIT direct WRITE in this tree goes its own way
(`nfs_direct_write_nowait_queue()`, `nfsiod_nowait_workqueue`) and
would stay unbatched at first, as NOWAIT READs were until round 255.
The switch would be `nfs.direct_write_batching`, so that each direction
can be turned on, and A/B'd, alone (or both folded into one
`nfs.direct_batching`; Mike's choice).

**Testing:**

- Integrity: `verify-rs.sh` (fio crc32c writes verified and read back)
  on `libaio` and on io_uring with `fixedbufs`, and `odirect250.py`'s
  odd offsets, lengths and alignments for writes.
- **The reschedule, forced**, for option 2: restart nfsd between the
  WRITEs and their COMMIT so its verifier changes, and check every byte
  is rewritten.
- The client's CPU a 1 MiB WRITE profiled, WRITE pass, IOPS, READ pass.

**Expected:** about round 250's saving on a 256 KiB WRITE's request
lifecycle, on the client's WRITE path.

## pNFS flexfiles batching

**Why.**  Mike, 2 December: "pNFS with flexfiles really needs to
leverage this too, it is using NFS v3 client to DS after all".  A
flexfiles layout's data servers take plain NFSv3 READs and WRITEs, with
the same per-page request cost.  Both batch paths skip a layout's I/O
today (`desc->pg_ops != &nfs_pgio_rw_ops`), because they send the
header themselves and would bypass the layout's choice of data server.

**Sending a batched header through the layout.**  Under flexfiles
`desc->pg_ops` is the layout's (`ff_layout_pg_read_ops`):

- `pg_init` takes the layout segment and chooses the mirror and data
  server.
- `pg_test` bounds a READ by the segment and the DS's rsize.
- `pg_doio` (`pnfs_generic_pg_readpages()`) builds the header from the
  coalesced requests, sets its `lseg`, and calls `pnfs_do_read()`
  (static in `pnfs.c`), which hands it to `ff_layout_read_pagelist()`
  for the data server's own client.

A batched READ would take the same path through a new entry point in
`pnfs.c`: run `pg_init` for the segment and the data server; clip the
batch to the segment's range and the DS's rsize (giving back what does
not fit); build the header from the pages with its `lseg`, mirror index
and pNFS release (`pnfs_readhdr_free()`); and issue it through
`pnfs_do_read()`.  `nfs_pgio_header_from_pages()` refuses a descriptor
holding a segment today and would have to take one.

**What stands in the way: the resends.**  When a data server fails, or
the layout says to go elsewhere, the header is resent:

- `pnfs_read_through_mds()` marks it REDO and splices its requests back
  onto the descriptor to be coalesced again for the MDS.
- `pnfs_read_resend_pnfs()` resends through `nfs_pageio_resend()`,
  which re-adds the header's requests.

Both assume a request a page.  A batched header has one, covering its
first page, so a resend would re-read one page and drop the rest.  And
the direct READ and WRITE completions return early on REDO without
releasing the page array.  Before round 258 every page's reference
leaked there; now a bvec's pages leak nothing (they carry no
reference), but pinned user memory's pins would leak.  Batching needs
a resend that re-issues the batched header itself: to another mirror,
or to the MDS with `nfs_initiate_pgio()`, as the RPC batch sends one.
The page array, and its `NFS_IOHDR_PINNED_PAGES`, pass to the resent
header, and only the final completion calls
`nfs_direct_release_batch()`.  REDO is pNFS's alone: a batch
sent by RPC never meets it (it is set by `pnfs.c` and the layout
drivers, by `nfs_direct_write_reschedule_io()`, which only flexfiles
calls, and by `nfs_pgio_error()` in `nfs_generic_pgio()`, which a batch
does not go through), and an RPC's own retries restart the same
header, which keeps its pages until its one completion.  WRITE batching
by RPC has its resend in the COMMIT's verifier (above).  The pNFS header release
(`pnfs_readhdr_free()`, `pnfs_writehdr_free()`) frees the header and
its layout segment only, never the pages.

**Page references, READs (round 258): free.**  A READ goes to one
mirror, so one header holds the array and its completion releases it,
as by RPC.

**Testing:**

- **A flexfiles server.**  Neither host's nfsd has
  `CONFIG_NFSD_FLEXFILELAYOUT` (558 and 559).  tardis2 would need an
  nfsd built with it (in its `updates/`, as its sunrpc is), and an
  export with `pnfs`; knfsd's flexfiles layout makes the server its own
  data server over NFSv3.  The client mounts NFSv4.1 or 4.2.
- Integrity as for any batch (`verify-rs.sh`, `odirect250.py`), with
  the layout in use checked (LAYOUTGET seen, READs at the DS).
- **The resends, forced:** the data server made to fail in the middle
  of a READ, so that it goes to another mirror or to the MDS, every byte
  checked and no page leaked.

**Then WRITEs through flexfiles**, once WRITE batching over RPC (above)
is settled, with the layout's commit (to the DS or the MDS) to handle as
well.

**Page references, WRITEs: not free.**  Everything WRITE batching over
RPC says about them applies (an UNSTABLE WRITE's pages kept until its
COMMIT, to the DS or the MDS, is verified).  And a mirrored layout
writes the same data to every mirror: one batch becomes a header for
each mirror, all on the same page array.  With a reference each, every
header could have let go of its own.  With none (a bvec) or one pin a
page, the array must be released exactly once, when the last mirror's
WRITE (and COMMIT, if UNSTABLE) completes: a count on the shared array,
taken for each mirror's header and dropped at each completion, the last
calling `nfs_direct_release_batch()`.  A mirror's WRITE resent
elsewhere keeps its count.  `nfs_pgio_header_from_pages()` refuses
`pg_mirror_count != 1` today, so this is new code wherever mirrors
are batched.

## A flexfiles data server READ's release, split

**Implemented and run on loopback: `016ddafa7e7eb` ("pNFS/flexfiles:
Complete an O_DIRECT READ from a DS without nfsiod"), FLAMEGRAPH round
265
([`FLAMEGRAPH/265-flexfiles-release/`](FLAMEGRAPH/265-flexfiles-release/README.md)).**
Mike, 3 December: "so wait, this change doesn't benefit flexfiles?",
"scope the flexfiles split release as a follow-up", then "implement
the \"flexfiles data-server READs\"".

**Why.**  FLAMEGRAPH round 264 releases an O_DIRECT READ's RPC task
where its reply is handled instead of on nfsiod (`588beb43ebe51`, "NFS:
Complete an O_DIRECT READ without a trip to nfsiod"): on loopback 8.0%
fewer cycles a 4 KiB READ over the whole host, the host 6 points less
busy (`ab264r.sh`).  It left out a layout driver's READs to a data
server, so under flexfiles, nearly all of the I/O, every READ still
took the trip to nfsiod, because `ff_layout_read_release()` may resend
the READ through another mirror or the MDS and wait for a LAYOUTGET
(`42f86b44a4d35`), and drops the data server's client, the device node
and the layout segment, whose last puts must not run on rpciod.

**What was done, as scoped:**

- **Decided after the reply.**  `ff_layout_read_call_done()` calls
  `ff_layout_read_choose_release()` once the generic `rpc_call_done`
  has run (and with it `ff_layout_read_done_cb()`, which sets the
  resend bits): an O_DIRECT READ that is done (`tk_action` NULL), has
  succeeded, has no resend or REDO bit, is not swap and is a real RPC
  task (`tk_client`, which a header LOCALIO took has not) gets
  `NFS_IOHDR_RELEASE_IN_PLACE` and no workqueue; everything else keeps
  `nfs_initiate_pgio()`'s nfsiod.
- **The puts made safe in place.**  `ff_layout_read_release_in_place()`
  drops the data server's client (`refcount_dec_not_one()`), the device
  node (`pnfs_put_ds_dev_not_last()`, new in `pnfs.h`, which leaves a
  node that may not be cached at 2, the put that would unhash it) and
  the layout segment (`pnfs_put_lseg_not_last()`) only when not the
  last; if one would be, it and the rest of the release go to nfsiod
  through the task's own work item, as `rpc_final_put_task()` does.
- **The open context** as the MDS path: held across the completion,
  dropped with `put_nfs_open_context_async()` (now exported).
- **Reviewed** by an independent Opus reader before the commit: no
  correctness bug; its four points taken (the NOCACHE device nodes, a
  stale comment, a branch that cannot run, `WRITE_ONCE`).

**Run (round 265, `ff265.sh`):** 558's own nfsd built with
`CONFIG_NFSD_FLEXFILELAYOUT` and swapped in for the run, knfsd its own
NFSv3 data server, the client on NFSv4.2: every read verified on four
engines at 4 KiB and 256 KiB, every DS READ released in place and
never asleep, no last put of a context, DS client, device or segment
on an RPC worker, readers killed mid-READ clean, nfsiod's release 0.91
a READ before and 0.00 after; 12.5% fewer cycles a READ, but on that
one-connection, latency-bound load IOPS 4% lower and the p99 11%
longer.

**Kept** (Mike, 3 December: "ok, keep this flexfiles change and
further testing will need to be done using a proper MDS").

**Still to do, on a proper MDS** (not knfsd on loopback):

- **The A/B on a product geometry**, the data servers reached with the
  connections a flexfiles mount has there, to say whether the 4% is the
  loopback load's or the change's.
- **The fallback and the resends exercised:** a release finding a last
  put (never happened on loopback: the layout and device stayed
  cached), and a data server failing mid-READ, with their release seen
  on nfsiod.
- **Whether a product MDS's device nodes are cached.**  A node the
  server would not have the client cache stops the in-place release at
  a reference count of 2 rather than 1; the trip counts on a real
  flexfiles mount show how often it falls back.
- **The files layout** (`filelayout_read_release`) is not changed.
- **WRITEs**, flexfiles and MDS alike, only after their own release is
  looked at: a WRITE's completion takes the inode's `commit_mutex`.

## Computing the E1's RSS hash: Toeplitz's linearity

**Why.**  `twoport.sh` places each connection on a ring through the
port's RSS table.  It has to learn each flow's hash from its traffic,
under a placement load, because the hash cannot be computed (FLAMEGRAPH
round 256).  A placement that missed flows left the port about 1.5 GB/s
slower.  A computable hash would place every connection from `ss`
alone, before any traffic, and would let a placement be checked against
what it should be.

**What is known:**

- The E1 hashes with Spooky by default (`PP_RSS_DEFAULT_HASH`), which
  ethtool cannot name (`XEU_CONVERGENCE.md`).
- Toeplitz can be selected only with `ynl ... rss-set ... "hfunc": 1`
  (`ethtool -X hfunc toeplitz` fails with `EINVAL`).  Only reloading
  `xeu` goes back to Spooky.
- Under Toeplitz, X1 on build 491 (`xeu-rig/XSIGHT-FOLLOWUP.md`,
  `c29d1dc865d21`) matched no standard Toeplitz input for ten single
  iperf3 flows from known ports: not Xsight's described 13-byte input
  nor the 12-byte one, at any of the 68-byte seed's offsets, in either
  byte order of any field.  The note to Xsight's item 3c (which seed
  bytes) is unanswered.
- X1 confirmed the table entry is `(hash >> 13) & 127`.  It also saw the
  hashes repeat every 16 bits with a key that does, as Toeplitz would.

**The idea.**  Toeplitz is linear in its input bits (XOR), whatever the
key and however the fields are laid out.  Between a port's connections
only the client's source port changes, and the addresses and the
server's port are fixed.  So under Toeplitz:

1. Measure the hash of single connections from a base client port and
   from each of its 16 bits flipped: 17 hashes, from the ftrace
   histogram `twoport.sh` now places with (or bpftrace).
2. Any port's hash is then the base's hash XOR the contributions of the
   bits in which it differs from the base.
3. Check the prediction on a batch of random ports.  A match says the
   E1's function is Toeplitz-like, and gives the table to compute with.
   A mismatch says it is not linear, which is worth telling Xsight.

**Then:** Toeplitz's own effect on the READ pass, IOPS and WRITE pass
against Spooky (interleaved, reloading `xeu` to go back) before it
could be the settled setting.  Then `rss-place.py` placing from `ss`.
The measurement is about 15 minutes; the A/B is a round of its own.
