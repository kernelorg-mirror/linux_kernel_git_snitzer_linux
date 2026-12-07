# FLAMEGRAPH round 229: why the READ pass fell from about 82 to about 80

Mike, 30 November: "please revisit recent round that worked to
identify why READ pass has slowed below the 82.5 GB/s.  This is why we
have the 77.6, so we really should raise it to 81 and make it pass
reliably.  I know there is complexity it ensuring that high rate given
the mesh and it being prone to stall at the IO nodes (bridge to NVMe)
but we were at least getting 81 quite reliably."  The mark stays at
77.6 until Mike moves it; 81 is the target.

No new run: the READ passes' own records in `/var/tmp/zc-run-logs`
(every `read check:` line since t2-r1100, [passes.txt](passes.txt):
run, verdict, GB/s), each pass's `run/` directory, and the client as it
is now.

## The passes

| when | runs | READ passes | GB/s |
|---|---|---|---|
| 19 November 00:19 to 27 November 19:35 | t2-r1135 to r1770 | about 120 | **81.5 to 83.2** nearly all (a few to 79.7 to 81, and the failures of 23 November, r1533 to r1535) |
| 27 November 21:44 to 28 November 04:50 | r1778 to r1822 | 38 | 78.7 to 83.5: round 205's TX-volatile A/B and sweep, not the settled setting |
| 28 November 05:21 to 15:52 | r1834 to r1851 | 15 | ten FAILs at 74.3 to 75.4: round 205's RI runs, then the first pass after the server's boot into build 553 |
| 28 November 19:50 to 22:50 | r1858 to r1883 | 4 | 80.65 to 82.41 |
| **since 29 November 17:13** | r1910 to r1979 | 13 | **78.83 to 80.59** |

Round 218 called t2-r1867's 82.41 "the high end of the READ pass's
spread".  **That was wrong**: for more than a week the pass held about
82, and every pass since 29 November 17:13 is below 81.

## What lies between t2-r1883 and t2-r1910

- **The server**: nothing.  The same boot of build 553 (from 28
  November 15:27), the same modules (sunrpc 4DC9, nfsd 547A, xeu 4FE2)
  until round 225's 7C99 on 30 November, no commit to `settled.sh` or
  `common.sh` but `b3e5878620912` (below), every step a rig run (round
  217).
- **The client**: build 554's packages installed from 15:44 to 16:32 on
  29 November (the kernel, its modules, `kmod-drbd`, `kmod-rozo`,
  `kernel-tools`, `-devel`, `-internal`; nothing else), and the reboot
  into it; `b3e5878620912` holds the client to 554 in `settled.sh`.
  **Every ~82 pass ran on one client boot, from 20 to 29 November**
  (round 168); the client has booted three times since (554 on 29
  November, 545 for round 217, 554 again on 30 November), and every
  pass since is below 81.

## Ruled out

| candidate | how | result |
|---|---|---|
| the client's build | round 217: build 545 with 3CA0, t2-r1867's client exactly | 79.57 to 80.05 |
| the client's NFS stack | round 216: 3CA0 on 554 | 79.69, 79.58 |
| the drives | round 218: local fio | 104.71, as on 17 November |
| memory a byte, cache fills, the sockets' queues, drives' reads in flight | round 218's framed passes | within t2-r1866 and r1867's |
| RFS off (round 206, 27 November) | round 206's own READ passes with RFS off, not run again here | 81.54 and 82.90 (t2-r1768, r1770, 27 November), and the fast passes ran on two more days with RFS off |
| the rsize | every pass's `geometry.txt` | 256 KiB in all |
| the client's CPU clock | each pass's `cli-turbostat.txt` | 3600 MHz in all |
| the client's XPS | `cli-xps-*.txt` | the same |
| how the reply streams fall on the client's RX queues | each pass's `cli-ethtool-*` deltas: queues used, both ports ([rx-queues.txt](rx-queues.txt)) | fast passes 19 to 30, slow 21 to 31: no relation |
| the client's module parameters, `modprobe.d`, packages | as it is now against the installs | only the kernel's packages since 20 November; `rozo` and `drbd` were installed for 545 on 20 November too |
| the client's NIC firmware | `ethtool -i` | 28.47.1026 (not recorded before) |

## What the slow passes look like on the client

Each pass's `cli-mpstat.txt`:

| pass | GB/s | client busy (sys, soft) | CPUs over 90% | busiest |
|---|---|---|---|---|
| t2-r1735 | 82.24 | 84.7% (52.4, 11.4) | 5 | 99% |
| t2-r1770 | 82.90 | 84.9% (53.2, 11.4) | 4 | 98% |
| t2-r1801 | 83.18 | 84.3% (52.5, 10.8) | 5 | 99% |
| t2-r1867 | 82.41 | 84.9% (52.9, 11.5) | 4 | 98% |
| t2-r1883 | 81.17 | 84.7% (52.7, 11.6) | 5 | 94% |
| t2-r1910 | 78.83 | 82.7% (50.4, 11.0) | 0 | 90% |
| t2-r1942 | 79.69 | 83.2% (50.9, 11.2) | 1 | 94% |
| t2-r1950 | 80.09 | 82.7% (50.1, 11.1) | 1 | 92% |
| t2-r1979 | 80.59 | 84.1% (52.1, 11.4) | 2 | 98% |

The client is less busy in the slow passes, and fewer of its CPUs are
full: it waits, it does not set the rate.  The drives read 10.4 to 10.5
GB/s each in the fast passes and 9.7 to 10.2 in the slow (round 216).

## Where it stands

Not found.  What is established: the same software on both hosts read
about 82 on 28 November and about 80 since (round 217), and the change
falls on the client's boot of 29 November, after which the client
waits more; what the client's boot changes has not been found among
what is recorded.  The server is on one boot through both, but its
uptime grew from about 6 hours (t2-r1867) to about 26 (t2-r1910), so a
state the server builds over its boot is not ruled out either.

## Step 1: the server's caches dropped and its memory compacted

Mike, 30 November: "go ahead".  [drop229.sh](drop229.sh): one control
pass as the server is (uptime about 48 hours), then `drop_caches` 3
and `compact_memory`, then two passes.  Before each pass it records
the server's meminfo, buddyinfo, largest slabs and compaction counters
in `/var/tmp/zc-run-logs/drop-229/`.  If the passes after the drop
read near 82 and the control near 80, it is a state the server builds
over its boot.  If all three read about 80, it is not that state, and
the client's boot is left.  The server's page cache holds about 18 GiB
before the drop.  That is the files' data, which the drop discards
too, so a pass that reads part from it would read slower after the
drop, not faster.

| pass | when | GB/s |
|---|---|---|
| t2-r1997 | control, before the drop (uptime 47 h 47 m) | 82.37 |
| t2-r1998 | after the drop, first | 80.99 |
| t2-r1999 | after the drop, second | 80.93 |

The drop does not raise the pass: the control read the most, and the
two after it read 81, so a state the server builds over its boot is
ruled out.  After the drop the server held 120 GiB free, 1.2 GiB cached
and 3407 blocks of order 9 or more, against 103, 17.5 and 2918 before.
The three passes are the highest since 29 November (78.8 to 80.6 then),
but they also differ by 1.4 GB/s within one session on one setting.
The client was at adaptive coalescing (rx-usecs 8, rx-frames 128) on
both ports when they ran, so round 228 left nothing set.

**A lead that did not hold.**  In ten passes picked from the fast and
slow groups, the fast ones carried the client's receive softirq on
fewer CPUs (14 to 21 over 10% irq and soft in `cli-mpstat.txt`) and the
slow ones on more (23 to 25).  Across all 198 passes with that file,
the correlation of GB/s with that count is -0.07: no relation.  The
total of the client's irq and soft correlates at 0.47, but a faster
pass receives more bytes, so it follows the rate rather than setting
it.

**Why the pass before the drop read the most.**  Not the server's page
cache.  The drives delivered every byte: in t2-r1997 each read 10.2 to
10.4 GB/s, which adds up to the 82.37 that NFS carried.  The 17.5 GiB
cache did not grow during the pass either, so nfsd's reads went around
it.  Where the passes differ is port b's drives:

| pass | GB/s | port a's drives | port b's drives |
|---|---|---|---|
| t2-r1735 | 82.99 | 10.3 to 10.4 | 10.4 to 10.5 |
| t2-r1801 | 83.18 | 10.4 to 10.5 | 10.3 to 10.4 |
| t2-r1867 | 82.41 | 10.2 to 10.3 | 10.4 to 10.5 |
| t2-r1883 | 81.17 | 10.2 to 10.3 | 10.1 to 10.2 |
| t2-r1910 | 78.83 | 9.8 to 9.9 | 9.9 to 10.0 |
| t2-r1942 | 79.69 | 10.1 to 10.2 | 9.8 to 9.9 |
| t2-r1950 | 80.09 | 10.1 to 10.3 | 9.8 to 9.9 |
| t2-r1979 | 80.59 | 10.3 to 10.5 | 9.8 to 10.0 |
| t2-r1997 | 82.37 | 10.2 to 10.4 | 10.2 to 10.4 |
| t2-r1998 | 80.99 | 10.2 to 10.3 | 10.0 to 10.1 |
| t2-r1999 | 80.93 | 10.2 to 10.3 | 10.0 to 10.1 |

Since 29 November, port b's four drives read 9.8 to 10.1 in every pass
but t2-r1997, while port a's mostly hold 10.1 to 10.5 (t2-r1910 is
low on both).  The drives are 100% busy throughout, so it is not that
they wait for commands: each command takes longer.

## Step 2: six passes back to back

Mike, 30 November: nothing was set by hand on the client during its
boot of 20 to 29 November, so "running the 6 additional passes is
fine".  [six229.sh](six229.sh) runs six READ passes at the settled
setting with nothing changed between them, each audited first.  They
show where the pass sits now and how widely it spreads, with each
port's drives beside it.  If most read 81 or more, the mark of 81 is
within reach as things stand.  If they read about 80 to 81, the drop
is still there, and port b's drives are the next place to look.

| pass | GB/s | port a's drives | port b's drives |
|---|---|---|---|
| t2-r2000 | 83.38 | 10.4 to 10.5 | 10.3 to 10.5 |
| t2-r2001 | 81.95 | 10.1 to 10.3 | 10.3 to 10.4 |
| t2-r2002 | 81.07 | 10.2 to 10.3 | 9.9 to 10.0 |
| t2-r2003 | 80.54 | 10.1 to 10.3 | 10.0 to 10.1 |
| t2-r2004 | 79.67 | 9.9 to 10.0 | 9.9 to 10.0 |
| t2-r2005 | 80.12 | 10.0 to 10.1 | 10.0 to 10.1 |

**The pass falls with each pass run straight after another, and comes
back after a long rest.**  With the step 1 passes, and the rest before
each (on top of the pass's own trim and 120 s):

| pass | GB/s | rest before it |
|---|---|---|
| t2-r1997 | 82.37 | 9.5 hours |
| t2-r1998 | 80.99 | 2 minutes |
| t2-r1999 | 80.93 | 2 minutes |
| t2-r2000 | 83.38 | 54 minutes |
| t2-r2001 | 81.95 | 2 minutes |
| t2-r2002 | 81.07 | 2 minutes |
| t2-r2003 | 80.54 | 2 minutes |
| t2-r2004 | 79.67 | 2 minutes |
| t2-r2005 | 80.12 | 2 minutes |

All eight drives slow together, from 10.3 to 10.5 GB/s each in
t2-r2000 to 9.9 to 10.1 by t2-r2004, at 100% busy throughout.  Across
the whole history the rest is not recorded as such, and the time since
the previous run is not a clean measure of it: the passes of 29
November on were mostly run straight after other runs (IOPS, WRITE
passes), and that has not yet been checked against the fast passes of
19 to 27 November.

**Not the drives' temperature.**  After t2-r2005 their SMART logs
read 34 to 50 C, with every thermal-management count and time at 0,
and no warning or critical time.  The server shows no thermal zone,
cpufreq or IPMI to Linux.  The client ran at 3600 MHz in every pass.

**What recovers with rest is not found.**  One candidate is the
drives' own work after the trim each pass starts with: `fstrim` on
all eight, then 120 s, so that back-to-back passes stack trims.
`read-check.sh` has `TRIM=0` and `REST`, which can test it without
changing the pass.

**But back-to-back passes did not fall on 26 November.**  t2-r1710 to
r1717 ran 1.8 to 3.9 minutes apart and read 82.70, 81.60, 82.72,
81.93, 83.21, 81.56, 82.69 and 81.69, with no trend; t2-r1724 to r1730
read 80.46 to 82.34, also flat.  So passes straight after each other
held about 82 then.  If the fall with each pass is real, it is new
since 29 November, or it is how the drop shows.  The history from 27
November, late, to 28 November also holds passes of 74 to 80
(t2-r1788 to r1849), which belong to rounds' A/B arms on other
settings.  The "about 120 passes at 81.5 to 83.2" at the top of this
README needs checking against each pass's setting.

## Step 3: four passes back to back without the trim

Mike, 30 November: "yes, run the four TRIM=0 passes".
[notrim229.sh](notrim229.sh) runs four READ passes back to back with
`TRIM=0`, so there is no `fstrim` and only the pass's 120 s rest
before each.  Everything else is the settled setting.  This is a test,
not a change to the pass.  The first pass follows about 30 minutes
idle since t2-r2005, so it may read high in any case: what counts is
the three after it.  If they hold near the first, the stacked trims
are the fall.  If they fall as in step 2, something else recovers with
rest.

| pass | GB/s | port a's drives | port b's drives |
|---|---|---|---|
| t2-r2006 | 81.51 | 10.3 to 10.5 | 10.0 to 10.1 |
| t2-r2007 | 82.89 | 10.3 to 10.3 | 10.4 to 10.5 |
| t2-r2008 | 82.64 | 10.2 to 10.3 | 10.3 to 10.5 |
| t2-r2009 | 81.92 | 10.0 to 10.1 | 10.3 to 10.5 |

**Without the trim the pass does not fall.**  The four read 81.51,
82.89, 82.64 and 81.92 (mean 82.24), every one at 81 or more, while
step 2's six with the trim fell from 83.38 to 79.67 (mean 81.12), and
step 1's two after the first read 80.99 and 80.93.  The first pass
without the trim, after 30 minutes idle, was not the highest, so rest
alone is not what lifts a pass: it is the trim the pass before it ran.
Each drive is 15.36 TB (14 TiB) with about 300 GB used, so each `fstrim` discards
about 13.7 TiB of free space on every drive (XFS does not remember
what it has trimmed), and the next pass reads while the drives may
still be working through it.

Four passes against six is not yet a proof.  What would make it one,
and what is Mike's to decide: whether the READ pass keeps its trim
(the pass's shape is held by AGENTS.md), and whether the fast passes
of 19 to 27 November had the same trim (`read-check.sh` has trimmed
since 16 November, so a change in what the trim does, such as free
space on the drives, is the next thing to check).

**Decided (Mike, 30 November: "yes, make TRIM=0 the READ pass
default").**  `read-check.sh` no longer trims before a READ pass;
`TRIM=1` trims as before.  AGENTS.md's READ rule says so.  The WRITE
pass keeps its trim.  Still open: why the trimmed passes of 19 to 27
November did not fall.

**The READ mark is 81.0 (Mike, 30 November: "yes, raise the READ mark
to 81").**  `read-check.sh` passes at 81.0 GB/s or more, runs 80.5 to
80.99 once more, and fails below 80.5 or below 81.0 twice.  AGENTS.md's
READ rule says so.  The WRITE mark stays at 77.6.

**The first pass at the new defaults** (no trim, mark 81.0): t2-r2010,
81.88 GB/s, PASS, no new kernel warning; port a's drives 10.1 to 10.2
GB/s, port b's 10.3 to 10.4.

Confirming passes (Mike: "run two more READ passes to confirm 81
holds"): t2-r2011, 81.46 GB/s, PASS; port a's drives 10.3 to 10.5, port
b's 9.9 to 10.0.
t2-r2012, straight after it: 79.98 GB/s, **FAIL** (below 80.5), no new
kernel warning; port a's drives 10.1 to 10.2, port b's 9.9 to 10.0.
Nothing changed between the passes, so it is the spread, not a
regression.  Without the trim seven passes read 81.51, 82.89, 82.64,
81.92, 81.88, 81.46 and 79.98: six of seven at 81 or more, mean 81.75.
The mark of 81 holds most passes but not every one; whether to keep it
is Mike's.

**RERUN from 80.0 (Mike, 30 November: "keep 81 and widen the rerun
band to 80.0").**  A pass at 80.0 to 80.99 runs once more; below 80.0,
or below 81.0 twice, is a regression.  t2-r2012's 79.98 would still
have failed, by 0.02.

**The data drives** (asked by Mike): DapuStor R6101 (model
`DPRP51016TTL15T3000`, firmware FE003208), 15.36 TB, U.2 (the PCI
subsystem names it "Enterprise NVMe SSD U.2 15.36TB (R6101)"), each on
a PCIe link of its own at 32 GT/s (Gen5) x4, buses 01 to 71.  The root
volume, `nvme8`, is a Micron `MTFDHBK064TDP` at 8 GT/s x4.

## 2 December: the second trim, found in round 250

`TRIM=0` removed `read-check.sh`'s own `fstrim`, but `twoport.sh`, which
the pass runs, trimmed each drive again as it exported it (since 12
October, `e06785e72c8b72`).  So every READ pass, before and after 30
November, trimmed all eight drives at least once, right before its
load: `TRIM=0` halved the trims; it did not remove them.  Mike, 2
December: "make twoport.sh skip the trim for READ passes".
`twoport.sh` takes `TRIM` (default 1, so every other caller still
trims), and `read-check.sh` passes its own, default 0: a READ pass now
trims nothing, and `TRIM=1` trims both as before.

**Then put back the same day.**  With no trim at all, three READ
passes back to back read 80.25, 78.55 and 78.30 GB/s (t2-r2130 to
r2132; port a's drives 9.4 to 9.8 GB/s each), against 80.27 to 83.63
for today's passes with `twoport.sh`'s trim, ten of twelve at 81 or
more.  Mike: "put twoport.sh's trim back as the default for READ
passes, and run the trim A/B first".  `read-check.sh` passes
`TWO_TRIM` (1 by default) to `twoport.sh` as its `TRIM`; its own `TRIM`
(the pre-pass trim round 229 removed) stays 0.  Round 252 interleaves
the two.
