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

### The client by RPC (3 December, 01:57 to 02:10)

[`client259.sh`](client259.sh) `2185`, log
`/var/tmp/zc-run-logs/client259.log`.

**Integrity with batching on passed** on both engines: `verify-rs.sh`
at wsize 64 KiB (its 256 KiB writes four UNSTABLE WRITEs and a COMMIT;
8 GiB of them and 4 GiB of 4 KiB written and read back verified, then
read again at iodepth 64 and verified), on libaio and on io_uring with
fixedbufs; `odirect259.py` 209 WRITEs matched O_DIRECT and cached;
`odirect250.py` 409 READs, 0 mismatched; no new kernel warning.

**O B B O, each a WRITE pass profiled** (`profwrite259.sh`, 8 MiB writes
on libaio, wsize 256 KiB, counted cycles):

| run | arm | WRITE pass | client us a WRITE (fio, kworker, idle CPUs' interrupts) | server us a WRITE (nfsd + rings) |
|---|---|---|---|---|
| t2-r2185 | O | PASS 78.78 | 90.80 (29.20, 51.19, 8.91) | 99.35 (71.96 + 27.40) |
| t2-r2186 | B | PASS 78.98 | **49.02** (18.28, 16.94, 12.74) | 98.78 (71.58 + 27.21) |
| t2-r2187 | B | PASS 78.75 | **49.01** (18.24, 17.19, 12.86) | 98.43 (71.40 + 27.03) |
| t2-r2188 | O | PASS 78.78 | 89.44 (28.94, 50.54, 9.12) | 98.71 (71.61 + 27.10) |

**The client: 49.0 us a 256 KiB WRITE against 90.1, 45% less**, at the
same rate, the server the same.  (The client's whole count, perf stat,
is 574 k cycles a WRITE in every arm: it boots with `idle=poll`, so
what the WRITE no longer takes is spent polling idle.)  The leaves:

| leaf, us a WRITE | O r2185 | B r2186 | B r2187 |
|---|---|---|---|
| `get_io_u` (fio) | 12.33 | 12.01 | 12.00 |
| `__list_del_entry_valid_or_report` | 7.22 | - | - |
| `mutex_spin_on_owner` + `osq_lock` | 7.25 | - | - |
| `nfs_page_create` | 2.96 | - | - |
| `nfs_scan_commit_list` | 2.44 | - | - |
| spin lock (slow path + `_raw_spin_lock`) | 5.25 | 3.75 | 3.71 |
| `try_grab_folio_fast` + `unpin_user_pages` | - | 2.99 | 3.05 |

("-": not among the eight largest.)  Each 256 KiB WRITE was 64
`nfs_page`s at 4 KiB pages, each created, listed, put on the commit list
and scanned for the COMMIT under the inode's commit mutex, whose
spinning goes with them; a batch is one.  What is left is libaio's pins
(a page each, the same as before but now in the leaves' top) and the
send.

### The resend forced on the client (3 December, 02:10 to 02:12)

[`force259.sh`](force259.sh), log `/var/tmp/zc-run-logs/force259.log`:
**PASS.**  H259F (nfs 278D, the same source as tardis2's F), by port a
at wsize 256 KiB, 4 KiB pages (a batch 64 pages):

| engine, bs | UNSTABLE | FILE_SYNC, sent again | reschedules | read back |
|---|---|---|---|---|
| libaio 1 MiB | 16384, 4.000 GiB | 16384, 4.000 GiB | 4096 | verified |
| libaio 8 MiB | 16384, 4.000 GiB | 16384, 4.000 GiB | 512 | verified |
| io_uring fixedbufs 1 MiB | 16384, 4.000 GiB | 16384, 4.000 GiB | 4096 | verified |
| io_uring fixedbufs 8 MiB | 16384, 4.000 GiB | 16384, 4.000 GiB | 512 | verified |

`odirect259.py` 209 WRITEs (every one sent again) matched O_DIRECT and
cached; `odirect250.py` 0 mismatched; no new kernel warning on the
client.  The client back on H258 (nfs A21E); the audit reads the
settled setting.

## Conclusion

Integrity clean with batching on, on tardis2 by loopback and on the
client by the ports, on user memory (pinned) and io_uring's registered
buffers, and the resend forced on both hosts: every UNSTABLE batch sent
again whole, FILE_SYNC, from the right pages.  On the client, a 256 KiB
WRITE takes 49.0 us of its CPU against 90.1 (45% less); WRITE passes
78.98 and 78.75 with batching on, 78.78 twice without.  Whether to keep
it (H259 into the client's `updates/` and `direct_write_batching=1` in
`zc-nfs.conf` and `settled.sh`) is Mike's.

## Kept

Mike, 3 December, asked why a batch is sent again FILE_SYNC: as every
`nfs_page` is (`nfs_direct_write_reschedule()` has set up its WRITEs
`FLUSH_STABLE` since at least `a20c93e3160e3`, 2014), so that a
resend after the server's restart needs no second COMMIT.  Then: "keep
FILE_SYNC; keep it and install H259 in the client's updates/".  The
client's `updates/` holds H259's 17 modules (nfs 1CE3, sunrpc 4CA9),
`COMMIT` and `README` beside them; H258's are kept in the client's
`/root/zc-ckern/updates-H258/`.  `/etc/modprobe.d/zc-nfs.conf` reads
`options nfs direct_read_batching=1 direct_write_batching=1`, and
`settled.sh` audits `nfs/direct_write_batching` at Y.  A reload through
`cswap131.sh stock` came up with nfs 1CE3 and both switches Y.  The
test builds (tardis2's `nfs-259-F`, the client's `H259F`) are not used.
