# Round 259: WRITE batching over RPC, option 2

## Why

Mike, 3 December: "make the next round working on future subproject
item \"write batching over RPC\" with option 2: \"UNSTABLE, with a
reschedule that knows batched headers.\""  The scope and the options are
`../../FUTURE-SUBPROJECTS.md`, "WRITE batching over RPC".  An O_DIRECT
WRITE by RPC is still one `nfs_page` a page, coalesced into WRITEs of
wsize, as a READ was before round 250 (which took the client's CPU a
256 KiB READ from 107.7 to 89.5 us).  LOCALIO's batched WRITEs cost
20% fewer cycles than unbatched (round 251).

Earlier rounds on the client's WRITE path: 136 (the per-CPU transport
choice reverted, WRITEs back to 78), 208 and 211 (attribute generation
from the monotonic clock), and LOCALIO's 251 and 258 (batched WRITEs,
FILE_SYNC).  No round batched a WRITE by RPC.

## The change

`313782f85c03b` ("NFS: Batch an O_DIRECT WRITE's pages into one header
over RPC"), code, behind `nfs.direct_write_batching` (default off; the
name FUTURE-SUBPROJECTS.md gave it, a switch of its own beside
`direct_read_batching`):

- **Issue** (`nfs_direct_write_batch()`): up to wsize bytes of the
  buffer's pages extracted as round 258's READs are, into one header
  with one request, UNSTABLE as an `nfs_page`'s WRITE is under
  `FLUSH_COND_STABLE`: FILE_SYNC only when it is the whole I/O with
  nothing awaiting a COMMIT, or when the I/O is stable (swap).
- **Kept pages:** the dreq keeps each batch's page array (`struct
  nfs_direct_write_batch`, on `dreq->write_batches`, holding a
  reference on the request it is found by), and the header never frees
  it (`NFS_IOHDR_KEPT_PAGES`).  At completion the request goes on the
  commit list with the reply's verifier, as an `nfs_page`'s does.
- **The resend:** when the COMMIT's verifier differs,
  `nfs_direct_write_reschedule()` finds a batch's request among those to
  send again and sends the batch whole, FILE_SYNC, from the kept pages,
  from a descriptor of its own; `nfs_page`s are added as before.
- **Release:** as the write finishes (`nfs_direct_write_finish()`), when
  nothing can be sent again: user memory unpinned, a bvec's pages left
  to their issuer (round 258).
- Not batched: NOWAIT writes, a pNFS layout's WRITE, a WRITE of no more
  than a page.

Builds: tardis2 `/var/tmp/zc-run-logs/nfs-259-W` (nfs 1CE3) and the
test build `nfs-259-F` (nfs 278D: [`force-resend.patch`](force-resend.patch),
`nfs.direct_commit_force_resend`, every COMMIT's verifier taken as
changed; built from a commit object off the branch, never on it); the
client `/root/zc-ckern/H259` (H258's tree with the commit, nfs 1CE3,
sunrpc 4CA9).  All without warnings.

## What it runs

1. [`local259.sh`](local259.sh) on tardis2, by RPC to its own export
   (LOCALIO off), wsize 256 KiB:
   - integrity with batching on: fio crc32c on io_uring with fixedbufs
     and on libaio, 4 KiB to 8 MiB, read back verified, batches and
     WRITE bytes by stability counted;
     [`odirect259.py`](odirect259.py) (O_DIRECT WRITEs at odd offsets,
     lengths and buffer offsets, of one page, past wsize and EOF,
     overlapping, read back O_DIRECT and cached against a copy) and
     `odirect250.py`;
   - **the resend forced** on F: 1 MiB and 8 MiB writes, every UNSTABLE
     WRITE sent again FILE_SYNC, read back verified; the bytes resent
     FILE_SYNC must equal the bytes first sent UNSTABLE (fio's checksums
     cannot see a resend that is missing, since the first WRITE did land,
     but they do see one that sent the wrong pages);
   - P B B P, 8 MiB writes on libaio, cycles a MiB of the host.
2. [`client259.sh`](client259.sh) `2185`, the client by RPC, one build
   with the switch set at run time: integrity (`verify-rs.sh` at wsize
   64 KiB, so that its 256 KiB writes are four UNSTABLE WRITEs and a
   COMMIT, on libaio and io_uring fixedbufs, with `odirect259.py` and
   `odirect250.py`), then [`profwrite259.sh`](profwrite259.sh) O B B O:
   WRITE passes with the client's CPU a WRITE by counted cycles.
   No READ pass or IOPS: the change cannot reach a READ.

**What decides it:** integrity clean, the resend whole; the client's
CPU a WRITE lower; the WRITE passes at 77.6.

## Results

### tardis2 by RPC (3 December, 01:53 to 01:58)

[`local259.sh`](local259.sh), log `/var/tmp/zc-run-logs/local259.log`.

**Integrity with batching on (B) passed**, every fio write read back
verified, no error:

| engine, bs | batched headers | UNSTABLE WRITEs | FILE_SYNC WRITEs |
|---|---|---|---|
| io_uring fixedbufs 4 KiB | 0 (one page) | 0 | 262144 |
| io_uring fixedbufs 256 KiB | 16384 | 0 | 16384 (each the whole I/O) |
| io_uring fixedbufs 1 MiB | 16384 | 16384 | 0 |
| io_uring fixedbufs 8 MiB | 32768 | 32768 | 0 |
| libaio 4 KiB | 0 | 0 | 262144 |
| libaio 256 KiB | 16384 | 0 | 16384 |
| libaio 1 MiB | 16384 | 16384 | 0 |
| libaio 8 MiB | 32768 | 32768 | 0 |

`odirect259.py` 209 WRITEs, the file matched read O_DIRECT and cached;
`odirect250.py` 409 READs, 0 mismatched; no new kernel warning.

**The resend, forced on F, passed:** every UNSTABLE batch was sent
again whole, FILE_SYNC, from the kept pages, the right ones (fio's
checksums held):

| engine, bs | UNSTABLE | FILE_SYNC, sent again | reschedules |
|---|---|---|---|
| io_uring fixedbufs 1 MiB | 16384, 4.000 GiB | 16384, 4.000 GiB | 4096 (one an I/O) |
| io_uring fixedbufs 8 MiB | 16384, 4.000 GiB | 16384, 4.000 GiB | 512 |
| libaio 1 MiB | 16384, 4.000 GiB | 16384, 4.000 GiB | 4096 |
| libaio 8 MiB | 16384, 4.000 GiB | 16384, 4.000 GiB | 512 |

`odirect259.py` and `odirect250.py` matched on F too; no new kernel
warning.

**P B B P**, 8 MiB writes on libaio, the whole host's cycles (client
and nfsd both, by loopback):

| | P | B | B | P |
|---|---|---|---|---|
| GB/s | 4.14 | 3.41 | 4.16 | 4.17 |
| k cycles a MiB | 1629 | 1710 | 1504 | 1632 |

Mixed: the second B 8% under both P at their rate, the first B slower
and dearer.  The host's count is mostly nfsd's and TCP's over loopback;
the client's own CPU a WRITE is the client's passes below.  (The
batched headers' count runs about 15% over the WRITEs' in these 5 s
windows, against exactly equal in the integrity runs: bpftrace was
started inside the load, and its kprobe counts before its tracepoint is
attached.)

### Plan added: the resend forced on the client

Mike, 3 December: "yes, build the forced-resend variant for 106 and run
it".  local259.sh forced the resend on tardis2 only (arm64, 16 KiB
pages, loopback).  [`force259.sh`](force259.sh) runs once
client259.sh's chain has ended (a build on the client would disturb its
profiled passes): `/root/zc-ckern/H259F` (H259 with
`force-resend.patch`), batching on and every COMMIT's verifier taken as
changed, by port a at the rig's wsize of 256 KiB: fio crc32c writes on
libaio and io_uring with fixedbufs at 1 MiB and 8 MiB, read back
verified, the bytes sent again FILE_SYNC equal to those sent UNSTABLE
(bpftrace on the client); `odirect259.py` and `odirect250.py`; the
client back on H258.
