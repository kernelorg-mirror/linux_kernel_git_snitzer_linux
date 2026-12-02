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
