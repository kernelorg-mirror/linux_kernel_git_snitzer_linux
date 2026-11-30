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

## Results

(as they come in)
