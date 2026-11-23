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
