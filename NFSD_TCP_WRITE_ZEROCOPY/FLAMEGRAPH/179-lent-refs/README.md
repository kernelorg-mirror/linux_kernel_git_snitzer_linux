# FLAMEGRAPH round 179: the READ's shared references

Mike, 23 November: "yes, do the dentry and nfsd_file reference work",
after round 178's t2-r1496 ("t2-r1496: a profile at the settled
recycle, to pick round 179" in its README).  Every NFSv3 READ took and
dropped a reference on the file's dentry (`lockref_get` from
`nfsd_set_fh_dentry()`, `dput()` from `fh_put()`: 0.18 us a READ,
round 176's first to come back to, 4.4 LLC misses a READ) and on its
`nfsd_file` (`nfsd_file_get()` from the cached lookup,
`nfsd_file_put()` from `nfsd_rtc_read_finish()`: 0.15), each the same
few objects written from all 48 nfsd CPUs.

## The changes

- `9e7c5819e90de` "NFSD: Lend a kept file handle's dentry without a
  reference" (code).  The fh borrow keeps the dentry in the thread's
  slot; a hit now lends it as the export is lent, with no reference of
  the svc_fh's own (`fh_dentry_lent`), and `fh_put()` drops none
  before it returns the slot.  The slot's rules are what make it safe:
  while an svc_fh holds the slot, only its owner touches the entries (a
  drain marks it dead and the owner drops them at return; the sweep
  skips a slot in use).  `fh_compose()` and `fh_dup2()` take their own
  references and clear the mark; `fh_copy()` takes no dentry.
- `10810a4e82c2b` "NFSD: Set an nfsd_file's LRU flags in
  nfsd_file_put() only when clear" (code).  `nfsd_file_put()` did two
  atomic `set_bit()`s on the shared `nf_flags` at every put, both bits
  already set on a file read from many CPUs.
- `c8e3694f4ce2e` (KUnit tests): the export borrow suite's case 33
  expects a hit lent with no reference; case 45 drains while a dentry
  is lent.

**The `nfsd_file`'s own reference is not lent here.**  Keeping an open
`nfsd_file` in the slot, as the dentry is, would keep files open past
`nfsd_file_close_inode()` (an unlink, a rename over, a lease to break)
and past the cache's own GC until the slot's sweep let them go: a
change to the file cache's behaviour, Mike's to decide once this
round's runs show what the two changes above save.

## The A/B

nfsd D9A1 (`D9A1137683A95197C33369A`, `$L/nfsd-179-lend`, built from
`c8e3694f4ce2e` with `build-nfsd.sh`; FDC9's source with the two code
commits, and the suites' changes, which run only under kunit) against
FDC9, beside sunrpc AC4A with the recycle at 1024.
[ab-lend.sh](ab-lend.sh): t2-r1497 D9A1, r1498 FDC9, r1499 D9A1, r1500
FDC9, each through round 175's `profile-place.sh` at settled-iops, the
export borrow's counters (`/sys/kernel/debug/nfsd/export_borrow`)
beside each; then the WRITE pass (t2-r1501) and the READ pass (r1502)
on D9A1.  Then [kunit-lend.sh](kunit-lend.sh) runs the export borrow
suite on D9A1.

## The results (23 November)

`/var/tmp/zc-run-logs/ab-lend-179.log`, `kunit-lend-179.log`:

| run | nfsd | M IOPS | ports a / b | server us a READ | all CPUs, from samples | fh_verify, export, DRC | nfsd READ and XDR |
|---|---|---|---|---|---|---|---|
| t2-r1497 | D9A1 | 3.73 | 1.84 / 1.89 | 13.04 | 13.86 | 0.44 | 1.44 |
| t2-r1498 | FDC9 | 3.73 | 1.87 / 1.85 | 13.04 | 14.04 | 0.54 | 1.55 |
| t2-r1499 | D9A1 | **3.78** | 1.92 / 1.85 | 13.04 | 13.98 | 0.44 | 1.44 |
| t2-r1500 | FDC9 | 3.66 | 1.84 / 1.82 | 13.46 | 14.42 | 0.60 | 1.60 |
| t2-r1501 | D9A1 | WRITE pass **PASS, 77.76 GB/s**, no drive stepped down, no new warnings | | | | | |
| t2-r1502 | D9A1 | READ pass **PASS, 82.43 GB/s** (the wire 41.44 / 41.56), no new warnings | | | | | |
| | D9A1 | export borrow suite **46 of 46 pass** (case 33 `ebt_fh_lent`, case 45 `ebt_fh_lent_drain`); no kernel warning from its first step to its last | | | | | |

- **The dentry's references are gone:** `lockref_get` (0.103 us) and
  `lockref_put_return` (0.077) are not in D9A1's leaves; the two stages
  they were in are 0.10 to 0.16 us lower in both pairs, and
  `nfsd_file_put` 0.061 -> 0.050 (the flags).  The dentry was lent on
  99.93% of the IOPS runs' READs (`fh_hit` 95.9 and 96.9 M, `fh_miss`
  66 k), `bad_return` 0 throughout.
- **The whole is smaller than the parts:** all CPUs from samples 13.86
  and 13.98 against 14.04 and 14.42, 3.73 and 3.78 M IOPS against 3.73
  and 3.66 (1.6% on the means), the run summaries' server CPU a READ
  13.04 in three of the four.  In the direction of the change in both
  pairs, but not clear of this boot's spread between runs (FDC9's own
  two differ by 0.07 M).
- **The passes ran the borrow's other paths hard:** the WRITE pass's
  files churn the slots (2.65 M lent, 2.65 M missed and filled, 2.64 M
  evicted, 1,264 unlinked dentries handed to the threads), the READ
  pass's too (20.1 M lent, 4.4 M evicted), with lent dentries beside
  them; no bad return and no warning.
- **The READ pass in round 104's frame:** the drives read 104.58 GB/s
  with local fio and the ports send 98.31 with iperf3 `-Z`; NFS reads
  82.43 at 41.44 / 41.56 GB/s on the wire, each drive 10.2 to 10.4 GB/s
  and 100% busy (the drives the limit), the rings 22% busy, nfsd's
  CPUs 26%, the region at most 1,274 pages in use.

D9A1 stays in `updates/` beside sunrpc AC4A; the audit reads the
settled setting.

## D9A1 kept; the nfsd_file lent too

Mike, 23 November: "keep D9A1, and do \"2. Lend the nfsd_file too\"".

- `0a056a890ecfe` "NFSD: Lend the open file kept with a lent dentry to
  a READ" (code).  The fh borrow's entry keeps the `nfsd_file` the
  cached lookup found, with a reference of its own.  On a READ whose
  dentry is lent, `nfsd_file_lookup_cached()` lends that file without a
  reference while it is still the one the lookup would find (hashed,
  not pending, the same access, net, cred and inode), its leases and
  write errors checked as before, and marks the svc_fh
  `fh_file_lent`; the rtc READ's six puts go through
  `nfsd_rtc_file_put()`, which leaves a lent file.  Otherwise the
  lookup runs as before and its file replaces the kept one.  WRITEs
  are not lent.  The entry's file goes with the entry (evicted, stale,
  aged or handed over by the sweep, drained, the slot's exit), all
  before the file cache shuts down: `nfsd_shutdown_net()` drains the
  slots (`nfsd_export_flush()`) before `nfsd_file_cache_shutdown_net()`,
  and the threads and the rtc pool's rqsts are gone before that.
- **What it changes:** a file closed meanwhile (an unlink, a rename over
  it, a lease to break) is unhashed and no longer lent, but the entry's
  reference keeps it open until the next READ of it replaces it or the
  sweep ages the entry, at most `fh_borrow_ttl` (2) seconds idle, as an
  in-flight READ would for its length.  The LRU rotates a file the
  entry holds, as one in use, and reaps it once it is let go.
- `7ceb4978df57f` (KUnit tests): three rtc READ cases with a lent file
  (a synchronous hit, an async read through its completion, an
  unaligned fallback), each leaving the file's count as it was.

nfsd 3B32 (`3B322B07C681FF4DDC51542`, `$L/nfsd-179-file`, built from
`7ceb4978df57f`) against D9A1: [ab-file.sh](ab-file.sh), t2-r1503 3B32,
r1504 D9A1, r1505 3B32, r1506 D9A1, then the WRITE and READ passes
(t2-r1507, r1508) on 3B32; then [kunit-file.sh](kunit-file.sh) runs
the export borrow and rtc READ suites on it.
