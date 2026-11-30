# Handoff: every KUnit suite on tardis2 (22 November)

Written before the run (Mike: "please run all Kunit test suites..
which may cause a crash.. so please check this report against Kunit
tests from David Flynn"), so that a new session can pick up a failed
suite, a run that stopped, or a host that went down.  The account is
"Every KUnit suite: David Flynn's report checked" at the end of
`FLAMEGRAPH/175-xfs-ilock/README.md`.

## What runs

`FLAMEGRAPH/175-xfs-ilock/kunit-all.sh`, each step through
`xeu-rig/step.sh` into `/var/tmp/zc-run-logs/kunit-all-175/` (`steps.log`,
`<step>.out`, `results/<tag>.<suite>`, `dmesg.<tag>`):

1. nfs units stopped, nfsd and kunit unloaded, kunit loaded `enable=1`
   with a filter matching no suite, nfsd (`updates/`'s `FDC929E3275B75DD934AAAC`)
   loaded under it, so its linked suites do not run yet.
2. One module at a time, `filter_glob='*'`, results copied, unloaded:
   `xdr_kunit`, `cache_kunit`, `svcauth_unix_kunit` (built from the tree,
   `/var/tmp/zc-run-logs/sunrpc-kunit-fix/sunrpc/`, against the running
   sunrpc `AAC8D247BDF5AB573764F3A`); the rpm's `overlong_symbol_kunit`,
   `rx_loan_kunit`, `dio_nowait_kunit`, `localio_cpu_kunit` (their code
   is unchanged since build 546's source); `nfsd_bvec_kunit`,
   `nfsd4_bvec_kunit` (from the tree, `/var/tmp/zc-run-logs/nfsd-175-fhreal/nfsd/`,
   real sockets on `lo`); `svc_pool_kunit`, `svcsock_kunit`.
3. nfsd reloaded twice, the filter naming `sunrpc-nfsd-export-borrow`,
   then `sunrpc-nfsd-rtc` (never run on tardis2 before).
4. `svc_rtc_kunit` (`sunrpc_svc_rtc`) last: the suite that took the
   host down on 17 November.
5. kunit unloaded, the stack put back from `updates/`, `settled.sh
   apply`.

Not run: `nvmet-bdev-data-bvec` and `nvmet-tcp-rx-loan` (not built in
build 546's config).

## What David Flynn's report predicts, as checked against the code

- **`sunrpc_svc_rtc` teardown, a call to address 0: fixed before the
  run** (`c029c67a3f285`).  `rtc_real_program` had no `pg_rpcbind_set`;
  its TCP listener carries `XPT_RPCB_UNREG`; `svc_delete_xprt()` ->
  `svc_register()` calls the hook unconditionally.  With
  `panic_on_oops=1` that panics the host at the first `rtc_real_*`
  case's teardown: very likely 17 November's crash.  If the host still
  goes down in this suite, the fix is not the whole story.
- **`rtc_place_task_no_mark`: test updated** (`97aadad89814a`) for
  `ad58b4c0a50b7`, which places a connection on a task-context receive.
  Expected `ok`.
- **`rtc_e2e_pool_serv_ceiling` and `rtc_e2e_pool_grow_decay`: expected
  to fail** (code, not test; not fixed).  The pool's parked count is a
  per-CPU counter with batch 64 (`SVC_RTC_PARKED_BATCH`,
  `net/sunrpc/svc_xprt.c:3213`), read with `percpu_counter_read()` for
  the ceiling (`:3561`) and for the high water in `svc_rtc_park()`
  (`:3228`), which can lag by up to 63 x 64 = 4032 on this host: more
  than the ceiling (32 a thread), and `hw` stays 0 until a CPU folds,
  so decay (`:3841`) shrinks the pool.  David proposes an exact compare
  near the ceiling and `hw` fed from the exact sum the grow path takes
  (`:3811`); he will carry it in LK-117 unless Mike prefers otherwise.
- **`sunrpc-svc-pool` `svc_pool_three_node_test`: expected to fail**
  (36 expectations at `svc_pool_kunit.c:588` and `:590`, every `s` of
  both passes).  His stated cause does not hold as written: the wake
  walk tests the far node's idle map for the woken pool's bit, the
  steal walk tests the source node's map for the source's bit, two
  different maps, and the source (node 1) has no idle thread.  The
  cause is still to be found: the far chain from the woken pool's node
  (`svc_pool_next_far()`), or `svc_pool_far_ranges()` not being
  symmetric for nodes of 2, 9 and 3 pools.
- **`lo` down in a built-in run:** not this run's case; `lo` is up on
  the booted host and the suites are modules.

## If a suite fails, the host up

The script goes on to the next suite and restores at the end.  Read
`results/<tag>.<suite>` (TAP, the failing line names file and line)
and `<step>.out`.  Record each suite's totals and every `not ok` in
round 175's README and commit before changing anything; a failure that
is not one predicted above is new, and is Mike's to decide.  Do not
put a changed module in `updates/`.

## If the host goes down

- **After the reset** tardis2 boots its default entry,
  `ofp-rocky-546-xfs175.conf`, with `updates/`'s sunrpc (`AAC8…`) and
  nfsd (`FDC9…`): the boot is as before the run.  Reboot until both
  ports answer (`PORT-DEAD-AFTER-BOOT.md`), then `bringup.sh 32768 256`
  (kdump), `settled.sh apply` ending in "the settled setting".
- **Which step:** the last "start" with no "done" in
  `/var/tmp/zc-run-logs/kunit-all-175/steps.log`; the `zc-step` lines
  in `journalctl -b -1 -k` and the client's
  `/var/tmp/tardis2-netconsole.log`.  The last `# Subtest` / `ok` line
  before the oops names the case.
- **The dump:** `/var/crash/<dir>/vmcore-dmesg.txt` (the directory is
  named for the boot clock, which can read 10 June: read it, then rename
  it).
- Commit what was found first.  Do not run that suite again until the
  cause is understood; the suites after it in the order above did not
  run, and can be run on their own with the same steps.
