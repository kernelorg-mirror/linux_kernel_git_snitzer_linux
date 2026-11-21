# Round 175: XFS's inode locks on a direct READ

Mike, 21 November: "yes, start round 175 with the look at the locks".
Chosen in round 174 ("Choosing round 175"): on build 546 the server
spends 0.70 µs a READ of nfsd's 13.06 in XFS's inode locks, never
given a round of its own (named in rounds 133, 150 and 171).

## What a 4 KiB direct READ takes in XFS

`xfs_file_dio_read()` → `iomap_dio_read_simple()` →
`xfs_read_iomap_begin()`, all with `IOCB_NOWAIT` (nfsd's direct
read):

1. `xfs_ilock_iocb(XFS_IOLOCK_SHARED)` in `xfs_file_dio_read()`:
   `down_read_trylock(&VFS_I(ip)->i_rwsem)`, held across the whole
   read and released by `xfs_iunlock()` at the end.  It keeps out
   truncate, fallocate and exclusive direct writes.
2. `xfs_ilock_for_iomap(XFS_ILOCK_SHARED)` in
   `xfs_read_iomap_begin()`: `down_read_trylock(&ip->i_lock)` around
   `xfs_bmapi_read()` (the extent lookup) and the sequence cookie.
3. `spin_lock(&iip->ili_lock)` in `xfs_bmbt_to_iomap()`, only to read
   `ili_datasync_seq` and set `IOMAP_F_DIRTY`, which matters only for
   O_DSYNC writes: since `c91d38b57f2c4` ("xfs: rework datasync
   tracking and execution") every iomap, reads included, takes it.

Four atomic read-modify-writes on two rwsem lines, and a lock and
unlock on a third, for every READ, from every nfsd CPU reading the
same file.

## Where the samples are (`t2-r1332`, round 174's server profile)

By leaf and the return addresses above it, µs a READ (raw samples,
nfsd's CPUs; 30.2 M READs in the 8 s):

| site | lock | µs |
|---|---|---|
| `down_read_trylock` ← `xfs_ilock_nowait` ← `xfs_file_dio_read` | IOLOCK, take | 0.118 |
| `__up_read` ← `xfs_iunlock` ← `xfs_file_dio_read` | IOLOCK, release | 0.178 |
| `down_read_trylock` ← `xfs_ilock_nowait` ← `xfs_read_iomap_begin` | ILOCK, take | 0.117 |
| `__up_read` ← `xfs_iunlock` ← `xfs_read_iomap_begin` | ILOCK, release | 0.042 |
| `_raw_spin_lock`, `_raw_spin_unlock` ← `xfs_bmbt_to_iomap` | `ili_lock` | 0.102 |

So the IOLOCK is 0.30, the ILOCK 0.16, `ili_lock` 0.10.  (The
profile shows the spin lock under `xfs_read_iomap_begin`: the return
address is the one after its call to `xfs_bmbt_to_iomap`, whose frame
the arm64 walk drops for a frameless leaf.)

`perf annotate`: in `down_read_trylock` 59% of the samples are on the
instruction after the `cas` and 29% after the first load of
`sem->count`; in `__up_read` 62% after the `ldadd`.  That is the
atomics waiting for a line last written by another CPU, not the
instructions' own cost.

## Next: the misses

Round 150's `breakdown.sh` as `t2-r1334`: one IOPS run at
`settled-iops.sh` (iodepth 96) with cycles, `l2d_cache_refill_rd` and
`ll_cache_miss_rd` sampled together (tardis2 has no SPE, so no perf
c2c), to confirm from the misses that the three sites' lines move
between CPUs.  Then what each lock could give up:

- `ili_lock` on a read: `IOMAP_F_DIRTY` is read by a direct write's
  FUA choice (`fs/iomap/direct-io.c`), a DAX write fault
  (`fs/dax.c`, `IOMAP_WRITE`) and swapfile activation, which maps
  through `xfs_read_iomap_ops` (`fs/xfs/xfs_aops.c:677`) and refuses a
  dirty extent (`fs/iomap/swapfile.c:110`).  So a plain read, neither
  `IOMAP_WRITE` nor `IOMAP_REPORT`, needs neither the lock nor the
  flag; a lockless read of the sequence is the other way.  The
  smallest change and the likeliest upstream.
- the ILOCK: needed for the extent list unless the lookup can be done
  under the fork's sequence counter.
- the IOLOCK: what keeps out truncate and exclusive writes; the
  largest, and the hardest.
