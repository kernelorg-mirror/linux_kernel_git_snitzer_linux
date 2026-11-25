# Dropped server patches

Server code commits taken out of the branch, kept as `git format-patch`
output so that they can be read or applied again.  Each entry says what
the patch did, why it was dropped, and what has to change with it.
(`../../dropped/` holds the series' earlier dropped patches.)

## 0001-SUNRPC-Hold-a-record-its-target-s-window-refuses-not.patch

From `a9b19fecebeec` on `kernel-7.3/canary` (FLAMEGRAPH round 195, step
9; `origin/kernel-7.3/canary-WIP7` still points at it, and the tip
before the drop is `kernel-7.3/canary.pre-drop-hold`).  When a
target's window of loaned WRITEs is full, a connection's first refused
record is read on and held, its thread waiting by ticket for a place,
instead of the whole connection pausing; one held record a connection
(`svsk->sk_rx_target_held`, a field added to `struct svc_sock`, so 289
of sunrpc's exports re-version and the stack is built whole with
`build-svcstack.sh`).  Built into
`/var/tmp/zc-run-logs/svcstack-195-hold/stack`, sunrpc
`65261B76A4CB25B674026CA`; the svc_rtc suite passed 47 of 47 on it.

**What it gained.**  Six WRITE passes at 78.00 to 78.19 GB/s (t2-r1681,
r1683, r1686 to r1689, r1691) against EF5C's 77.70 to 77.94, with the
connections' window pauses down by three quarters and the drives kept
deeper; READ 82.13 (t2-r1685).

**Dropped (Mike, 25 November: "right, we have to drop the hold
change").**  It costs memory: 136.7 GB/s against 124.6, 1.75 bytes a
byte written against 1.60, at 98% of what the memory carries mixed,
and the region's median 9% and peak 15 to 18% higher.  Round 196's mesh
counters (t2-r1690, r1691) put the extra 10.4 GB/s in the drives'
reads from DRAM (+7.7) and their write-backs (+2.7): with the queues
deeper a WRITE's data waits longer before the drive reads it, and 84%
of it is read from DRAM against 75%.  A discard of dead lines, the
condition Mike set for keeping it, would not recover that.  The
accounts are `../../../FLAMEGRAPH/195-write-depth/README.md`, steps 9
to 12, and `../../../FLAMEGRAPH/196-write-writebacks/README.md`.

**With it.**  Nothing else depends on it.  The host runs EF5C's stack
(`/var/tmp/zc-run-logs/sunrpc-184-bvec/stackF`), which never had it.
