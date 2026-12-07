# Handoff: the borrow suite with the raised-cred cases (21 November)

Written before the run (Mike: "write a handoff in case the KUnit test
were to fail"), so that a new session can pick up whatever the run
leaves: a failed case, a suite that did not run, or a host that went
down.  The account of the change is "`put_cred_rcu`: where the creds
come from" and "The fix and its test" in
`FLAMEGRAPH/175-xfs-ilock/README.md`.

## What is being tested

- `17e15cef202b3` "NFSD: Raise a kworker's real cred for a decode
  once, not per kworker" (code): `nfsd_raise_fh_creds()` in
  `fs/nfsd/nfsfh.c` installs a raised copy made from a task's real cred
  (`ntli->ntli_fh_real`) for any task's real cred; a base that is not
  a real cred is matched by pointer as before.
- `3a57c3ea595b7` "NFSD: test the raised decode cred across real creds
  in the borrow suite" (KUnit tests), two cases at the end of
  `fs/nfsd/nfsd_export_borrow_kunit.c`:
  - **`ebt_fh_cred_other_real` (TAP `ok 44`; "43" in the suite's
    comments):** an rtc pool rqst
    (`nfsd3_rtc_ops.rqst_init()`) verifies a root handle at the task's
    real cred; `rqst_done()` reverts; the KUnit thread then
    `commit_creds()` a copy of its cred (a new real cred, another
    pointer, as on another kworker); a second verify must leave
    `ntli_fh_cred` and `ntli_fh_base` as they were, `ntli_fh_real` set.
  - **`ebt_fh_cred_override` (TAP `ok 45`; "44" in the comments):** a
    verify at the real cred, then one at an override of the test's own
    (`prepare_creds()`), which must build a new copy (`ntli_fh_cred`
    changes, `ntli_fh_base` is the override, `ntli_fh_real` clear), then
    the same override again, which must install that copy.

## How it is run

`FLAMEGRAPH/175-xfs-ilock/kunit-fhcred.sh`, round 175's
`kunit-export.sh` (which passed 43 of 43 at 20:00) with its own log
directory, `/var/tmp/zc-run-logs/kunit-fhcred-175/`, and a check for
both new cases.  It builds a test nfsd from the tree (rtc and bvec
suites left out), refuses to go on if a client is connected or kdump
is not armed, then step by step through `xeu-rig/step.sh`: nfs units
stopped, nfsd unloaded, `kunit` loaded `enable=1
filter_glob=sunrpc-nfsd-export-borrow`, the test nfsd loaded (the suite
runs in its init) and unloaded, `kunit` unloaded, the stack put back
from `updates/` (`swap-sunrpc.sh STACK=`), `settled.sh apply`.

**Expected:** `sunrpc-nfsd-export-borrow` **45 of 45**, `ok 44
ebt_fh_cred_other_real`, `ok 45 ebt_fh_cred_override`, no `WARNING:`,
`BUG:` or `Oops` in its run, then "kunit-fhcred done: sunrpc
AAC8D247BDF5AB573764F3A, nfsd 9D4F20021EC42BD62FA30DF" (`updates/`'s
stack, which does **not** carry the fix: the run changes nothing the
host serves with).

**Where to look:** `results` (the suite's TAP), `dmesg.after-suite`,
`steps.log` (each step's start and its exit) and `<step>.out` in the
log directory; `kernel.panic_on_oops` is 1 on tardis2, so an oops in
the suite panics and kdump saves it.

## If it fails

Whatever the outcome: write it into round 175's README and commit
before anything else; do not put an nfsd with the fix in `updates/`,
and do not drop, revert or rework the two commits without Mike's word.
Then tell Mike which case and which line.

### A new case fails (`not ok 44` or `not ok 45`), the host up

The script has already put `updates/`'s stack back and applied the
settled setting; check that its last lines say so, then `settled.sh
audit rest`.  Read the failing expectation's line in `results` or
`dmesg.after-suite` (KUnit names the file and line) against the case:

- **`ebt_fh_cred_other_real`, `ntli_fh_cred` NULL after the first verify
  (an ASSERT, the case stops there):** the decode did not raise.  The
  export must have `NFSEXP_NOSUBTREECHECK` (`EBT_EX_FLAGS`), and
  `fh_verify()` must reach `nfsd_set_fh_dentry()`; a lent handle
  (`0565c69f38733`) skips it, but only for regular files, and the case
  verifies the root.
- **`ebt_fh_cred_other_real`, `ntli_fh_cred` or `ntli_fh_base` changed
  after `commit_creds()`:** the fix is not working, or not in the test
  nfsd.  The test nfsd is built from the working tree
  (`/var/tmp/zc-run-logs/kunit-fhcred-175/nfsd-ebt/nfsd/` is its copy):
  check that copy's `nfsfh.c` has the `real && ntli->ntli_fh_real`
  test, and `git merge-base --is-ancestor 17e15cef202b3 HEAD`; then whether the base at the second decode really is the real
  cred (`rqst_done()` reverted, and nothing installed an override
  between it and `fh_verify()`).
- **`ebt_fh_cred_other_real`, `ntli_fh_real` false after the first
  verify:** the base at the first decode was not the real cred: the case
  asserts it is before the verify, so look at what `fh_verify()` does
  before `nfsd_raise_fh_creds()` on an rtc rqst.
- **`ebt_fh_cred_override`, `ntli_fh_cred` the same after the
  override:** the override was taken for a real cred;
  `current_real_cred()` and `current_cred()` compared wrongly, or the
  override did not take.
- **`ebt_fh_cred_override`, the copy changed on the same override
  again:** matching by pointer is broken, which the fix should not have
  touched: compare with `fabaf846c7f2f`'s code (it came with no test of
  its own).

A case may also fail for the test, not the code (ref counting around
`override_creds()`, which takes no reference in this tree, or the
`commit_creds()` on the KUnit thread).  Say which it is before
changing anything.

### An earlier case fails (`ok 1` to `ok 43`, all passed at 20:00)

The fix changed what another case sees.  The likeliest are those that
verify handles more than once on the same rqst: TAP 22
(`ebt_nested_fh_verify`), 23 (`ebt_rtc_rqst`) and 30 to 32 (the rtc
rqst's free, drain and registration).  Compare with 20:00's `results` in
`/var/tmp/zc-run-logs/kunit-export-175/`.

### The suite did not run ("the suite did not run")

`kunit` loaded without `enable=1` or another filter, or the test nfsd
failed to load: `kunit-on.out` and `insmod-suite.out`.  The stack
should be back from `updates/`; if `insmod` failed, check
`/sys/module/nfsd/srcversion` reads `9D4F20021EC42BD62FA30DF`.

### The script stops before the suite

"a client is connected", "kdump not armed", "the running sunrpc is not
updates/'s" or a build failure: nothing was changed; fix the cause and
run it again.  "nfsd will not unload": the script restores and stops.

### The host goes down (panic, hang, no answer)

- **After the reset** tardis2 boots its default entry,
  `ofp-rocky-546-xfs175.conf` (build 546 with round 175's `xfs.ko`),
  with `updates/`'s sunrpc (`AAC8…`) and nfsd (`9D4F…`), neither with
  the fix: the boot is as before the run.  Reboot until both ports
  answer (`PORT-DEAD-AFTER-BOOT.md`), then as every boot: kdump armed,
  `bringup.sh 32768 256`, `settled.sh apply` ending in "the settled
  setting", srcversions checked.
- **What was running:** the last line of
  `/var/tmp/zc-run-logs/kunit-fhcred-175/steps.log` ("start" with no
  "done" is the step that took it down), and the `zc-step` lines in the
  previous boot's journal (`journalctl -b -1 -k | grep zc-step`) and in
  the client's `/var/tmp/tardis2-netconsole.log`.
- **The dump:** `/var/crash/<dir>/vmcore-dmesg.txt`; the directory is
  named for the clock at boot, which on tardis2 can read 10 June, so
  read the file to know it is this one, then rename the directory.
  The KUnit case running is the last `# Subtest`/`ok` line before the
  oops.  On tardis2 kdump needs a real copy of the kernel in
  `/var/lib/kdump/boot/` (`bringup.sh` makes it).
- Commit what was found before anything else, and do not run the suite
  again until the cause is understood (as for `svc_rtc_kunit`).

## If it passes

Record it in round 175's README (cases, the host's state after), then
on Mike's word: an nfsd built from the tip without the suites
(`build-nfsd.sh`) in `updates/` and IOPS runs, with `prepare_creds()`
and `put_cred_rcu()` in a profile beside each rate (round 175's
`profile-y.sh` shape), against `t2-r1362` to r1367.
