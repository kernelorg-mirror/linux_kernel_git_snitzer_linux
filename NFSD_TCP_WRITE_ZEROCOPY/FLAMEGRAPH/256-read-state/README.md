# Round 256: what sets a READ pass's starting state

## Why

Mike, 2 December: "do WRITE, READ and IOPS passes. then investigate
what sets the READ pass's starting state".  Round 254 (with round 238)
found that a READ pass reads at one rate from its first loaded second
to its last, and that the rate moves by about 1.5 GB/s either way
from one pass to the next on one unchanged setting.  Sampling does not
lift a pass (rounds 253 and 254).  Each port's four drives move
together: port a's at 9.1 to 10.7 GB/s each, port b's apart from them.

The limit is the server's mesh, not the drives (they read 104.7 GB/s
locally, round 218).  In a pass each drive is 100% busy, each command
slower when both ports and all four I/O bridges are at full load.  So
the state is how slow the commands are, and something set as a pass
starts sets it, per port.

## What was tried before

- Round 229: trims before a pass (two, `read-check.sh`'s and
  `twoport.sh`'s; round 252 is unfinished on it); rest before a pass;
  the server's caches dropped and its memory compacted (no lift).
- Round 238: the pass's length; the time of day (not tested as such).
- Rounds 253 and 254: sampling on either host (no lift).
- Rounds 215 and 219 to 225: the IOPS run's fast and slow states, the
  rtc pool's floor (fixed, `c36fb6f294654`); not the READ pass's.

## What it runs

1. **The passes**, at the settled setting, the client on H255 (round
   255): the WRITE pass, a READ pass, an IOPS run.
2. **The record kept already**, no new runs: across this day's READ
   passes, each port's rate against what is fixed as its pass starts:
   - its connections' receive rings and the bytes each moved
     (`place-a.txt`, `place-b.txt`: `twoport.sh` mounts afresh each
     pass, so the client's source ports, and with them the rings and
     CPUs a port's connections land on, are new each time);
   - its rings' and nfsd's CPUs' busy (`summary.txt`, `srv-mpstat.txt`);
   - the client's CPUs (`cli-mpstat.txt`).
3. **If 2 does not find it, passes that record more at the start:**
   each drive's per-command latency and queue depth, and the CPUs that
   submit to and complete each drive's queues, against the E1's
   layout (which CPUs sit nearest which I/O bridge).

## Results

### Step 2: the record kept already (2 December, while the passes ran)

Every port of every READ pass of 2 December with a run record (86
port-passes, t2-r2100 to r2156), its rate against what `place-a.txt`
and `place-b.txt` hold.

**How a pass's connections are placed.**  Before its load
`twoport.sh` runs a short write load from each port's 16 connections.
It has bpftrace record each flow's hash and bytes from
`napi_gro_receive_entry` (`place-flows-*.txt`), then `rss-place.py`
points each flow's entry in the port's RSS indirection table at a ring,
four connections a ring.  bpftrace runs under `timeout -s INT 3`, its
own start-up included, one port after the other.

**A placement that misses flows leaves the port slow:**

| port-passes | n | mean GB/s | under 39.5 |
|---|---|---|---|
| all 16 flows placed | 72 | 40.86 | 5 |
| fewer placed (0 to 5) | 14 | **39.37** | **8** |

In t2-r2106 port a's bpftrace recorded nothing in its 3 s, not even its
"Attached 1 probe", and the table was not set ("flows as they fell"):
37.88 GB/s, its drives at 9.5 each.  In t2-r2112 and r2150 port a
placed 3 and 5 of 16 (37.60 and 37.63; drives 9.4 and 9.1 to 9.2),
port b all 16 both times.  When bpftrace's start-up takes most of its
3 s, it sees only the flows that send a frame in what is left, and the
rest stay on whatever ring their hash falls to, some rings taking more
connections than others for the whole pass.  **Port a is short twice as
often as port b** (10 of 54 placements against 5): its bpftrace is the
first started, the slowest to attach.

That is a state set before the load starts, per port, and flat through
the pass: what rounds 238 and 254 saw.  It is not all of it: 5 of the
72 placed port-passes read under 39.5 too.

### Step 1: the passes (2 December, 20:29 to 20:42)

At the settled setting, the client on H255; no new kernel warning in
any, the audit at the settled setting after.

| run | pass | result |
|---|---|---|
| t2-r2158 | WRITE | **PASS, 78.84 GB/s**, no drive stepped down |
| t2-r2159 | READ | **FAIL, 79.49 GB/s**: ports a 39.52 (drives 9.7 to 9.8 each), b 39.97 (10.0 to 10.1); **all 16 flows placed on both ports**, so another cause; it ran straight after the WRITE pass |
| t2-r2160 | IOPS | **4.44 M** (ports 2.22 / 2.22 M), p99 2.83 / 2.90 ms |

### Placing flows with an ftrace histogram, not bpftrace

Mike: "can't we use something faster to place flows? not bpftrace?",
then "yes, use the hist trigger once the passes finish".
`twoport.sh` now counts each port's flows in the kernel, with an ftrace
histogram trigger on `net:napi_gro_receive_entry`.  The trigger is
keyed by hash and NAPI id, sums the bytes, and is filtered to the
port's device.  Arming one is a write to tracefs: nothing compiles and
nothing attaches, and both ports' are armed before the placement load
starts.  From the load's third second the histograms are read every
0.5 s, until each port has a flow carrying data (5% or more of the
busiest's bytes, as `rss-place.py` counts them) for each of its
established connections (`ss`), or for 10 s.  Each port's histogram is
then written in bpftrace's format for `rss-place.py`, and the triggers
removed (`cleanup()` removes them too if a run stops while they are
armed).  A port still short is named in `geometry.txt` ("short: N flows
seen of M connections").  Tested at idle on the management port: armed,
counted, parsed into `@flow[hash, napi_id]: bytes`, removed, no trigger
left.

**Computing the hash instead** (Mike: "worthwhile to see if we can just
simply use the standard toeplitz ... please review all earlier
rounds"):

- The E1 hashes with Spooky by default (`PP_RSS_DEFAULT_HASH`, which
  ethtool cannot name: `XEU_CONVERGENCE.md`).
- Toeplitz can be selected only with `ynl ... rss-set ... "hfunc": 1`
  (`ethtool -X hfunc toeplitz` fails with `EINVAL`), and only reloading
  `xeu` goes back.
- X1 on build 491 (`xeu-rig/XSIGHT-FOLLOWUP.md`, `c29d1dc865d21`): under
  Toeplitz, ten single iperf3 flows from known ports matched no standard
  Toeplitz input, at any key offset or byte order, nor Xsight's
  described 13-byte input.  The checklist's item 3c is still partial.
- X1 confirmed the table entry is `(hash >> 13) & 127`.

Untried: Toeplitz is linear in its input bits, whatever the key and the
field order.  With only the client's source port changing between a
port's connections, the hashes of 17 single connections (a base port
and each of its 16 bits flipped) would predict any port's hash by XOR,
with Xsight's layout unknown.

### READ passes on the histogram placement (20:45 to 21:05)

| run | time | READ pass | port a | port b | drives each, a / b | placed |
|---|---|---|---|---|---|---|
| t2-r2161 | 20:50 | FAIL, 78.93 | 39.68 | 39.25 | 9.9-10.0 / 9.8-9.9 | 16 + 16 |
| t2-r2162 | 20:55 | RERUN, 80.10 | 40.40 | 39.70 | 10.1-10.2 / 9.7-9.8 | 16 + 16 |
| t2-r2163 | 21:00 | FAIL, 78.99 | 39.44 | 39.54 | 9.9-10.0 / 9.9-10.0 | 16 + 16 |
| t2-r2164 | 21:05 | PASS, 81.06 | 40.13 | 40.93 | 10.0-10.1 / 10.2-10.3 | 16 + 16 |

No new kernel warning; no trigger left armed after; the audit at the
settled setting.  **The histogram placed every flow in all eight
placements**, each port's 16 four to a ring (t2-r2161's rings 25% each;
its histograms held 35 and 29 entries, the small ones under 5% of the
busiest dropped by `rss-place.py`).

**So a second cause: the passes after a WRITE pass.**  Every READ pass
after the WRITE pass of 20:29 (t2-r2158) started slow, with all eight
drives slow together: t2-r2159 79.49, then 78.93, 80.10 and 78.99,
until t2-r2164 read 81.06 about 35 minutes later.  The afternoon looked
the same: after the WRITE pass of 15:59 (t2-r2129) the passes read 78.30
to 80.25 until about 16:40, then 80.84 to 82.84.  A WRITE pass trims
all eight drives and writes about 150 GB to each, so the drives' own
work after it (garbage collection after the trim and the writes) would
slow each read command for a while.  To test it: a WRITE pass, then
READ passes back to back for about an hour with each pass's and drive's
rate, against a series after an hour with no writes.

Computing the hash, the Toeplitz linearity test, is in
`FUTURE-SUBPROJECTS.md` (Mike: "add the Toeplitz linearity test to the
future subprojects, don't need to do that now").

### The WRITE pass's trims

Mike: "I thought you stopped issuing trim with TRIM=0 for WRITE _and_
READ no?"  Only for READ passes: round 229 kept the WRITE pass's trim,
and every WRITE pass trims all eight drives twice, `write-check.sh`'s
own and `twoport.sh`'s as it exports each.  Each discards the drive's
whole free space again (about 13.7 TiB).  So the trims are suspects for
the slow READ passes after a WRITE pass, beside its 150 GB a drive of
writes.  Mike: "yes, add the switch and run it".  `write-check.sh`
takes `TRIM` (1 by default, both trims as before); 0 skips both.

[`notrim256.sh`](notrim256.sh) `2165`: a READ pass for the state now
(the last trimming WRITE pass ended over 45 minutes before), the WRITE
pass with `TRIM=0`, then six READ passes back to back (t2-r2165 to
r2172).  If they start fast, the trims slow the READ passes after a
WRITE pass.  If they are slow, it is the writes.

**Results (21:15 to 21:52)**, no new kernel warning in any, no drive
stepped down:

| run | pass | GB/s | drives each, a / b | minutes after the WRITE pass |
|---|---|---|---|---|
| t2-r2165 | READ, baseline | PASS, 82.38 | 10.5-10.7 / 10.0-10.2 | (50 after the trimmed one) |
| t2-r2166 | **WRITE, `TRIM=0`** | PASS, 78.88 | writing 9.9 / 9.8 | |
| t2-r2167 | READ | PASS, **83.06** | 10.2-10.3 / 10.6-10.7 | 4 |
| t2-r2168 | READ | PASS, **81.17** | 9.9-10.0 / 10.4-10.5 | 9 |
| t2-r2169 | READ | PASS, **81.62** | 9.9-10.0 / 10.5-10.6 | 14 |
| t2-r2170 | READ | PASS, **81.85** | 10.3-10.5 / 10.2-10.3 | 19 |
| t2-r2171 | READ | RERUN, 80.06 | 10.0-10.1 / 9.9-10.0 | 24 |
| t2-r2172 | READ | RERUN, 80.05 | 10.0-10.1 / 10.0 | 29 |

**Without its trims the WRITE pass no longer slows the READ passes
after it:** the four after the untrimmed WRITE pass read 81.17 to
83.06, all PASS, against 78.93 to 80.10 (none passing) for the four
after the trimmed one (t2-r2159, r2161 to r2163).  The WRITE pass
itself reads the same without them (78.88 against 78.84, t2-r2158).

**The series falls again in its last two passes**, and these READ
passes each still ran `twoport.sh`'s trim (`TWO_TRIM=1`, restored that
evening): back to back, those trims stack, the fall round 229 saw.  And
the no-trim READ passes of the same evening (t2-r2130 to r2132, 78.30
to 80.25) began 13 minutes after a trimmed WRITE pass (t2-r2129), so
they measured that WRITE pass's trims, not their own lack of one.

**So trims, wherever they run, are what leaves the drives slow for the
passes after.**  The clean test: READ passes with no trim anywhere
(`TWO_TRIM=0`), back to back, after this untrimmed series.  At 81 to 83
with no fall, the default would be no trim in either pass.

### No trims anywhere

Mike: "you've got multiple layers of trims.. when was the last trim
issued? ... the scripts you constructed seem too quick to trim", then
"we need to disable all trims, so yes.. turn it around!".  Until then,
every run through `twoport.sh` (READ passes, IOPS runs, profiled
passes) trimmed every drive once, every WRITE pass three times
(`write-check.sh`'s own and `twoport.sh`'s), and systemd's weekly
`fstrim.timer` ran `fstrim -a`.  The last trim was t2-r2172's, about
21:47.  The data drives are not mounted with `discard`.

Now nothing trims unless asked: `twoport.sh`'s, `write-check.sh`'s and
`read-check.sh`'s (`TRIM`, `TWO_TRIM`) default to 0, and `flame.sh` and
`lat.sh` trim only with `TRIM=1`.  `fstrim.timer` is disabled and
stopped on tardis2; `settled.sh` audits it, and `apply` disables it.
AGENTS.md has the rule ("No trims").  The 188 scripts of old FLAMEGRAPH
rounds that trim are left as their records.

The check: six READ passes back to back with no trim anywhere, from
22:00, some 15 minutes after the last trim.

**Six READ passes with no trim anywhere** (22:39 to 23:08, an hour
after the last trim; no new kernel warning; every placement 16 + 16;
the audit at the settled setting after):

| run | READ pass | drives each, a / b |
|---|---|---|
| t2-r2173 | PASS, 81.76 | 9.8-9.9 / 10.5-10.6 |
| t2-r2174 | PASS, 82.29 | 10.0-10.1 / 10.4-10.6 |
| t2-r2175 | RERUN, 80.27 | 10.2-10.4 / **9.7-9.8** |
| t2-r2176 | FAIL, 78.42 | **9.8-9.9 / 9.7-9.8** |
| t2-r2177 | RERUN, 80.43 | **9.6-9.7** / 10.4-10.5 |
| t2-r2178 | PASS, 81.59 | 10.1-10.2 / 10.3-10.5 |

Mean 80.79, three of six at 81 or more.  **No sustained slow stretch
and no steady slide, but no steady state either:** a port is slow or
fast from pass to pass, its four drives together, the slow port
changing.  So the trims were one cause (the stretch after a trimming
WRITE pass, the slide of passes that each trimmed), and something per
port, set at each pass's start, is another.

**Not the drives' heat:** mid-series, 33 to 45 C, no warning or
critical temperature time, no thermal-management transition on any
drive.

**Not the client:** across 122 port-passes, a port's rate goes with
its client node's busiest CPU (correlation +0.85), but the wrong way
round for a cause.  Fast ports' busiest client CPU averages 93.8% and
slow ports' 72.8%; a client CPU that slowed its port would be pegged on
the slow ones.  The client's load follows the bytes it is sent.

**Next:** whether the slow state is in the drives or the server.  At
the start of fast and slow passes alike, each drive's per-command
latency and queue depth (from `/sys/block/*/stat`), the CPUs that
complete each drive's queues, and the server's memory traffic.  And a
local fio read of the drives straight after a slow pass: at 13 GB/s a
drive, the drives are fine and the state is the server's.

## Conclusion

Mike, 2 December: "I honestly think the variability comes down to luck
as all the traffic crosses the cpu mesh that is highly congested, and
the source of outstanding questions asked of Xsight engineering".  The
drive-against-server passes are not run.

**What this round found sets a READ pass's state, and what was done:**

1. **Trims.**  A trimming WRITE pass left the READ passes after it slow
   for about 35 minutes (78.9 to 80.1), and passes that each trimmed
   slid.  **No trims anywhere since 2 December** (AGENTS.md, "No
   trims"; `fstrim.timer` disabled and audited).
2. **Short flow placement.**  bpftrace's 3 s lost flows, and a port so
   placed read about 1.5 GB/s slower (14 of 86 port-passes).  **An
   ftrace histogram places them now**: 36 of 36 placements complete
   since.  A short one is named on the pass's result line.
3. **What is left is per port, per pass:** a port fast or slow for its
   whole pass, its four drives together, the slow port changing at
   random (six passes with no trim: 78.42 to 82.29, mean 80.79).  Not
   the drives' heat (33 to 45 C, never throttled), not the client (its
   load follows the bytes it is sent).  Mike's reading: the luck of how
   a pass's traffic falls across a congested CPU mesh, which carries
   both ports and all four I/O bridges at once.  That is the E1's
   domain, with the questions already put to Xsight
   (`xsight-email-checklist.md`, `xeu-rig/XSIGHT-FOLLOWUP.md`).

**For every A/B on the READ pass:** arms interleaved and enough of each
to see past about ±1.5 GB/s from pass to pass; four a side resolves
only a difference above about 2 GB/s.  Decide by CPU per READ where a
change is about CPU, which the pass's state does not move.
