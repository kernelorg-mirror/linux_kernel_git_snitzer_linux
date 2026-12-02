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
