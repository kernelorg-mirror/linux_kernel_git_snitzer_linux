# FLAMEGRAPH round 228: the client's interrupt coalescing, then registerfiles

Mike, 30 November: "yes, start round 228 with the client coalescing
A/B and then try registerfiles=1".  Round 227: nothing named in the
client's kernel path is left untried; untried are the two below, each
well under the 0.3 us a READ that 4.5 M every run needs (round 226).

**Tried before** (searched): interrupt coalescing never on the client
(rounds 186, 198 and 199 looked at the client's rings, kept at 256 in
round 199; `settled.sh` neither sets nor audits coalescing).  fio's
`registerfiles` never on an NFS run (round 108's local fio uses it;
the NFS runs use io_uring with `fixedbufs` since 17 November).

## The run

[coal228.sh](coal228.sh), at the settled setting, the server on sunrpc
7C99, the client on build 554's own modules; every run settled-iops.sh
of nfs4k.sh at iodepth 96, with 8 s of the client's mlx5 completion
interrupts and READs from the load's eighth second.

- **Part 1, coalescing:** A, mlx5's adaptive as at rest (`adaptive-rx
  on adaptive-tx on`, rx-usecs 8, rx-frames 128), against B, adaptive
  off at rx-usecs 32 and tx-usecs 32 (frames 128): fewer interrupts
  for a little latency.  A B A B, set on both client ports before each
  run; put back as at rest when the script ends, however it ends.
- **Part 2, registerfiles:** coalescing at rest, F0 (fio as now)
  against F1 (`REGISTERFILES=1`, new in `twoport.sh`), F0 F1 F0 F1.
  `fget` is 0.09 us of the client's CPU a READ (round 226), the most F1
  can save.  It changes the benchmark (David Flynn's setting), not the
  code: Mike's to keep or not.

- **Part 3, 64 us** (Mike: "ok try 64 in this round too though
  adaptive seems like a solid default so we'll need to see a solid win
  to justify hardcoding some magic number"): B at 32 us took more
  interrupts a READ than adaptive, so adaptive coalesces more than 32
  us at this load.  [coal228b.sh](coal228b.sh), once coal228.sh is
  done: C, adaptive off at rx-usecs 64 and tx-usecs 64 (frames 256),
  against A, A C A C.

The WRITE and READ passes then run on each part's winner, if a part
has one beyond the runs' spread (Mike: "run the WRITE and READ passes
on the winner").

## Results (30 November, from 05:07)

(The script's own line labels each port's "mean / p99" as "p99 p99";
the figures below are labelled as they are.)

### Part 1: adaptive against 32 us

| run | arm | IOPS | server us a READ | client us a READ | client interrupts a READ (M/s) | completion ms mean / p99, a; b |
|---|---|---|---|---|---|---|
| `t2-r1985` | A, adaptive | 4.55 M | 11.11 | 9.60 | 0.300 (1.37) | 1.16 / 2.74; 1.18 / 2.83 |
| `t2-r1986` | B, 32 us | 4.56 M | 10.95 | 9.58 | 0.371 (1.70) | 1.17 / 2.77; 1.17 / 2.80 |
| `t2-r1987` | A, adaptive | 4.55 M | 10.97 | 9.49 | 0.255 (1.16) | 1.18 / 2.74; 1.16 / 2.74 |
| `t2-r1988` | B, 32 us | 4.60 M | 10.85 | 9.50 | 0.360 (1.66) | 1.17 / 2.80; 1.15 / 2.77 |

No new kernel warning in any.  **No win**: B 4.58 M on average
against A's 4.55 (+0.7%), inside the runs' spread, the client's CPU a
READ the same (9.50 to 9.58 against 9.49 to 9.60).  B takes more
interrupts, not fewer (0.36 to 0.37 a READ against 0.26 to 0.30):
adaptive coalesces more than 32 us at this load, so 32 us was the
wrong side of it; part 3 tries 64.

### Part 2: registerfiles

| run | arm | IOPS | server us a READ | client us a READ | client interrupts a READ (M/s) | completion ms mean / p99, a; b |
|---|---|---|---|---|---|---|
| `t2-r1989` | F0 | 4.59 M | 11.02 | 9.41 | 0.261 (1.20) | 1.16 / 2.70; 1.16 / 2.74 |
| `t2-r1990` | F1, `registerfiles=1` | 4.57 M | 10.92 | 9.45 | 0.258 (1.18) | 1.16 / 2.74; 1.17 / 2.74 |
| `t2-r1991` | F0 | 4.59 M | 11.02 | 9.52 | 0.285 (1.31) | 1.15 / 2.67; 1.17 / 2.83 |
| `t2-r1992` | F1, `registerfiles=1` | 4.64 M | 10.90 | 9.41 | 0.283 (1.32) | 1.16 / 2.77; 1.14 / 2.67 |

Each run's `geometry.txt` names its setting; no new kernel warning in
any.  **No win**: F1 4.61 M on average against F0's 4.59 (+0.3%), the
client's CPU a READ 9.43 against 9.47 (0.04 us less, of the 0.09 `fget`
took; inside the runs' spread).  Not worth changing the benchmark for.

All eight runs at the settled setting, A and F0 alike, read 4.55 to
4.64 M: with the server's pool floor fixed (round 225) every IOPS run
since is above 4.5 M but one (t2-r1975, 4.48).

### Part 3: adaptive against 64 us

| run | arm | IOPS | server us a READ | client us a READ | client interrupts a READ (M/s) | completion ms mean / p99, a; b |
|---|---|---|---|---|---|---|
| `t2-r1993` | A, adaptive | 4.59 M | 10.88 | 9.31 | 0.268 (1.23) | 1.15 / 2.67; 1.18 / 2.74 |
| `t2-r1994` | C, 64 us | 4.41 M | 11.17 | 9.36 | 0.181 (0.80) | 1.21 / 2.80; 1.21 / 2.67 |
| `t2-r1995` | A, adaptive | 4.53 M | 11.02 | 9.43 | 0.258 (1.17) | 1.18 / 2.80; 1.17 / 2.70 |
| `t2-r1996` | C, 64 us | 4.39 M | 11.08 | 9.51 | 0.178 (0.78) | 1.22 / 2.77; 1.21 / 2.70 |

No new kernel warning in any.  **64 us loses 3.6%**: 4.40 M against
4.56.  It takes a third fewer interrupts a READ (0.18 against 0.26 to
0.27), and the client's CPU a READ does not fall for it (9.36 and 9.51
against 9.31 and 9.43); the completions wait longer (mean 1.21 to 1.22
ms against 1.15 to 1.18), and at iodepth 96 a longer completion is
fewer IOPS.

## So

**Adaptive stays**, as Mike expected ("adaptive seems like a solid
default so we'll need to see a solid win to justify hardcoding some
magic number"): 32 us takes more interrupts and gains nothing, 64 us
takes fewer and loses 3.6%, and the client's CPU a READ does not move
with its interrupts either way.  `registerfiles=1` gains 0.3%, inside
the spread.  No part has a winner, so no WRITE or READ pass was run for
one (Mike: "run the WRITE and READ passes on the winner").  The
client's coalescing is back as at rest (the scripts' exit traps), the
audit clean.

With round 227, every named cost on the client has now been tried.
At the settled setting the IOPS runs since round 225's fix are
fourteen (t2-r1973, r1975, r1977, r1980 to r1985, r1987, r1989, r1991,
r1993, r1995), 4.43 to 4.63 M: twelve at 4.5 M or more, below it only
t2-r1975 (4.48) and t2-r1983 (4.43, under round 227's `perf record
-g`).
