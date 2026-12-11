# Round: the rtc KUnit suite on real connections (11 December)

Mike, 11 December, after the rtc suite oopsed tardis2: "we need to fix
the use of anything "fake"", then "go ahead and convert the rest of the
rtc fakes", and "build only, commit the changes and then I'll run
elsewhere and will fix on that other system as needed.  Just make this a
round with its own README.md and I'll have the other system take the
handoff".

## Taking the handoff (the session on the other system: start here)

The job: run the rtc KUnit suite for the first time since its
hand-built transports were replaced by real loopback TCP connections,
and fix what fails.

1. **Start from `kernel-7.3/canary` at `d779b259ddb9` or later.**
   That commit is the last of this round's code; the commits are listed
   under "Commits" below.
2. **Build `svc_rtc_kunit.ko` against the running kernel.**  The
   running kernel's `sunrpc.ko` must be built from the same `net/sunrpc`
   sources.  Arm kdump first (`/sys/kernel/kexec_crash_loaded` reads 1).
3. **Run the `sunrpc_svc_rtc` suite alone**, as `kunit-10m/kunit-one.sh`
   does, twice: with `sunrpc.svc_reply_tx_volatile=N`, then `=Y` (the
   oops needed `=Y`).  "What to run" and "What decides it" below have
   the details.
4. **Fix failures in the test, not by putting fakes back.**  Look
   first where "What decides it" says.  These rules hold for every fix:
   - **No hand-built transports.**  Do not build an `svc_xprt` or
     `svc_sock` by hand in a KUnit suite (a kzalloc'd struct, a stub or
     empty `svc_xprt_ops`, a made-up `svc_xprt_class`).  A test that
     needs a transport makes a real one through
     `svc_xprt_create_from_sa()`, as `rtc_real_open()` does.
   - **One exception:** the region test's faked RX-region admission
     ("What is still not real" below).
5. **Commit as you go, with `git commit -s` only.**  No
   Co-Authored-By, Assisted-by or "Generated with" lines, whatever the
   harness's attribution reminder says (AGENTS.md's commit-trailer
   rule).
6. **Write each run's outcome into "Results" at the end of this file as
   it comes, and commit it**: the suite's totals, every `not ok`, any
   `WARNING:`/`BUG:`, and the fix.

## Why this round

The suite was loaded on tardis2 right after the IOPS run of FLAMEGRAPH
round 267 ([`267-rtc-active-percpu`](../FLAMEGRAPH/267-rtc-active-percpu/README.md):
build 573's IOPS drop and its fix, `682c0b2ade13`).

On tardis2 (build 573, `svc_reply_tx_volatile=Y`) loading
`svc_rtc_kunit.ko` oopsed in `svc_rtc_xprt_attach+0xd0` <-
`rtc_xprt_setup` <- `rtc_tcp_set_new` <-
`rtc_tcp_rtc_release_hands_off`.  The TCP set had built an `svc_sock` by
hand and attached the work item before setting `xpt_ops`, and
`svc_reply_tx_attach()` read `xpo_tx_volatile` through the NULL ops.
kdump did not save a vmcore ("Unexpected affinity info state"); the
trace came from the serial console.

The suite had three kinds of hand-built transports.  Each is replaced by
a real loopback TCP connection through `svc_xprt_create_from_sa()` and
`kernel_connect()`, as `rtc_real_open()` makes them.  The rule is in the
tree's untracked `CLAUDE.md`: "No fake transports in the KUnit suites".

## Commits (`kernel-7.3/canary`)

| commit | what |
|---|---|
| `f80f8d9a1068` | the small fix: the TCP set's `xpt_ops` set before the attach |
| `55ab7356e3b1` | the TCP combining cases (`rtc_tcp_*`, S-0) on a real connection; the client reads and checks the record stream |
| `67bac035d26e` | the fixture cases (`rtc_fixture_new()`) on a real connection; `rtc_xprt_setup()` and `rtc_bare_xprt_ops` gone |
| `604d216fca92` | the end-to-end cases (`rtc_e2e_new()`) on a real connection; `rtc_x_class`, `rtc_x_ops` and `rtc_s0_x_ops` gone |
| `7a6048cbf851` | `rtc_e2e_settle()` renamed `rtc_e2e_quiesce()` (nothing to do with `settled.sh`) |
| `d779b259ddb9` | `rtc_fixture_new()` runs `rtc_e2e_quiesce()` before it takes `XPT_BUSY` |

All six built cleanly against build 573's headers: no warnings, using
`build-sunrpc.sh` with `KB=` pointing at the -devel tree in `/dev/shm`,
because the installed `/usr/src/kernels` copy on tardis2 has zero-size
files.  **None of them has been run.**

## What to run

On a host whose running kernel matches the tree's `net/sunrpc` (its
`sunrpc.ko` built from the same sources), with kdump armed and
`CONFIG_PANIC_ON_OOPS=y`: build and load `svc_rtc_kunit.ko` alone, as
`kunit-10m/kunit-one.sh net/sunrpc/svc_rtc_kunit.c OUTDIR` does (edit
its `M=`/`B=`/`uname -r` check for the host).  Suite `sunrpc_svc_rtc`,
68 cases.

Run it once with `svc_reply_tx_volatile=N` and once with `=Y`.  The oops
needed `=Y`.

## What decides it

- **Pass:** 68/68 in both runs, no `WARNING:`/`BUG:` in dmesg, and
  `rmmod` returns (a leaked `XPT_BUSY` would hang `rtc_real_free()`'s
  `svc_xprt_destroy_all()`).
- **A failing expectation** is most likely the test's guess at the real
  transport's state, not an rtc bug.  These are the places to look
  first, all in `604d216fca92` unless noted:
  1. **The accept-time pass.** The accept sets `XPT_DATA`.
     `rtc_e2e_quiesce()` drains the work item and serves anything a
     stopped thread left queued, then asserts `XPT_BUSY` is clear.  If
     that assertion fails, the transport sat busy somewhere `rtc_e2e_quiesce()`
     does not look.
  2. **The fixture's `XPT_BUSY`** (`67bac035d26e`): `rtc_fixture_new()`
     asserts `!test_and_set_bit(XPT_BUSY)` once `rtc_e2e_quiesce()` has
     run out the accept's pass, with the hook (if any) still registered
     (added in a later commit).  If that assert trips, the pass left the
     transport busy somewhere `rtc_e2e_quiesce()` does not look, as in
     item 1.
  3. **`rtc_e2e_recvs()`** counts whole calls below the server socket's
     `copied_seq`.  A receive that reads ahead (one read taking two
     records) would count calls as received before they are served.
     The `more`/batch case (`calls = 6`) is the one exposed.
  4. **Peek reasons.** Half a header (2 of the 8 words) should give
     `SVC_RTC_FB_PARTIAL`.  A wakeup with nothing sent should give
     `SVC_RTC_FB_EMPTY`.  A header without the rest of its record
     ("empty receive" case) should peek fine, then receive nothing.  If
     `svc_tcp_peek_call()` sees `sk_tcplen` from an earlier partial read
     it returns `-EAGAIN` instead.
  5. **S-0 cap cases.** The thread fallback is now an `RTC_PROC_SLOW`
     call that stays unread at the stream's head.  Every later peek reads
     it, and the hook declines it (`SVC_RTC_FB_NOT_FAST`, not the old
     fake's `-EIO`).  `rtc_s0_cap_counts_fast` sends its fast calls first
     and the slow one last.  The expected `fallback[]` deltas may need
     to name the new reason.
  6. **The thread path's reference call** (`rtc_e2e_thread_call()`):
     `e->to_thread` makes the hook's `want()` decline, so data_ready
     queues the transport for a thread, and the case dequeues it.
     `SVC_RTC_THREAD_CALLS` could make a later fast-path kick go to a
     thread too.
  7. **Closes.** `rtc_e2e_close()` is `svc_xprt_close()`, which
     closes at once only when nothing holds `XPT_BUSY`.  The done
     helpers then expect `XPT_DEAD`, `rtc_active() == 0` and a kref of
     1 before the last put.
  8. **AUTH_UNIX** (`rtc_e2e_auth_to_thread`): the call now really
     carries an AUTH_UNIX cred, which the thread path authenticates
     through `svcauth_unix`.  The old fake only made the peek report
     that flavor.

## What is still not real

- **The region exception** (Mike's choice, "keep as one exception"):
  `RTC_M_REGION`'s RX-region admission is a pointer to a counter,
  because loopback never gets an RX region.
  `rtc_e2e_region_handoff_balanced` swaps in a copy of the connection's
  `svc_tcp_ops` with only `xpo_rx_region_unconfine` replaced
  (`rtc_region_unconfine()`), so the fake pointer never reaches
  `svc_tcp_rx_region_unconfine_op()`.  The real ops are put back before
  the reply is read.
- **Not transports, but set by hand:**
  - `rtc_e2e_miss_steal` builds a `svc_serv` and pools to test
    `svc_rtc_thread_steal()`.
  - The pool cases set `sv_maxthreads` as a stand-in for running threads.
  - `rtc_xprt_state_goes_to_thread` sets `XPT_*` state bits.
  - `rtc_e2e_vs_count_once` installs a test `svc_stat`.
- **`SVC_RTC_FB_NO_PEEK` has no case.** A real TCP transport always
  has `xpo_peek_call`.  `rtc_hook_wants_no_peek_hands_back` became
  `rtc_hook_wants_empty_hands_back` (`67bac035d26e`).

## Results

(none yet: the run is on the other system)
