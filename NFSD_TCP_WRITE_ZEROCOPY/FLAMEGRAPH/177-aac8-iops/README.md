# Round 177: is sunrpc AAC8 good for 3.75 to 3.81 M IOPS?

Mike, 22 November: "make quick work on determining if sunrpc AAC8 with
nfsd FDC9 are good for 3.75-3.81 IOPS and then that calls into question
commit 8f01273f6cefd as regression point".

Round 175's six runs on sunrpc `AAC8…` with nfsd `FDC9…` (`t2-r1382`
to r1387, the boot before this one) read 3.72 to 3.81 M; the three on
`AE79…` (`t2-r1390` to r1392, this boot), which adds `680f709896fa2`
and `8f01273f6cefd`, 3.44 to 3.64.  Round 176 showed the ceiling's
exact sum (`680f709896fa2`) takes no samples, and its one A/B run on
`AAC8…` on this boot, `t2-r1396`, read 3.70.

`iops-aac8.sh`: three more IOPS runs on `AAC8…`, `t2-r1397` to r1399,
on the modules left loaded, no swap.  If they read 3.75 to 3.81, the
boot is not the cause and `8f01273f6cefd` (the high water from the
exact count) is the suspect; next a sunrpc from the tip without it.

## AAC8 does not hold on this boot

`t2-r1397` read **3.37 M** (14.24 µs of the server's CPU a READ,
replies a pass 1.80, budget exhausted 403k) and `t2-r1398` 3.70
(13.15, 3.16, 938k), with `t2-r1396` 3.70 before them: AAC8, without
either parked-count commit, runs slow and fast on this boot as AE79
did.  So the drop is not `8f01273f6cefd`'s, and the revert is not
built (Mike: "doesn't seem like the revert is needed";
`iops-no8f01.sh` and the worktree `wt-177-no-8f01` are left unused).

## Profiles on this boot against the last boot's fast ones

Mike: "don't you have profile runs from faster runs right? ... Can you
get new profile runs on the 'slow boot' and compare?"  Round 175's
`profile-place.sh` ran six on AAC8 and FDC9 on the boot before,
`t2-r1376` to r1381, 3.68 to 3.77 M, each with its stages, network
paths, leaves, placement and cache counters (the perf data itself was
in `/dev/shm` and went with the crash).  The same script, unchanged,
six runs on this boot after `t2-r1399`: `t2-r1400` to r1405, on the
same xfs (`9A7D…`), sunrpc `AAC8…` and nfsd `FDC9…`.

## The profiles on this boot: no slow run came (`t2-r1400` to r1402)

Cut to three runs (Mike: "do we really need 6 runs? why isn't 3
enough?"): `profile-place.sh` was stopped as `t2-r1402` began, which
then ran to its end with its cache counters.  `compare.sh`, nfsd's
CPUs, a READ:

| run | boot | M IOPS | a / b | server us | replies a pass | budget exhausted | CPUs with 1 / 2 / 3 conns | IPC | L2 refills | LLC read misses | memory-stalled |
|---|---|---|---|---|---|---|---|---|---|---|---|
| t2-r1376 | before | 3.77 | 1.88 / 1.89 | 12.73 | 2.91 | 1147k | 3 / 42 / 3 | 1.241 | 323 | 144 | 30.6% |
| t2-r1377 | before | 3.71 | 1.80 / 1.91 | 13.11 | 2.72 | 843k | 3 / 42 / 3 | 1.236 | 327 | 138 | 29.6% |
| t2-r1378 | before | 3.73 | 1.90 / 1.83 | 13.21 | 3.20 | 964k | 1 / 46 / 1 | 1.226 | 335 | 144 | 30.7% |
| t2-r1379 | before | 3.71 | 1.89 / 1.82 | 13.11 | 2.46 | 956k | 2 / 44 / 2 | 1.246 | 314 | 146 | 30.2% |
| t2-r1380 | before | 3.75 | 1.92 / 1.83 | 12.97 | 2.63 | 869k | 2 / 44 / 2 | 1.250 | 318 | 138 | 29.5% |
| t2-r1381 | before | 3.68 | 1.90 / 1.78 | 13.22 | 2.69 | 942k | 2 / 44 / 2 | 1.228 | 331 | 140 | 30.1% |
| t2-r1400 | this | 3.73 | 1.83 / 1.90 | 13.21 | 3.15 | 851k | 1 / 46 / 1 | 1.221 | 354 | 143 | 29.9% |
| t2-r1401 | this | 3.68 | 1.84 / 1.84 | 13.22 | 3.24 | 1032k | 3 / 42 / 3 | 1.227 | 352 | 141 | 29.3% |
| t2-r1402 | this | 3.64 | 1.79 / 1.85 | 13.54 | 2.63 | 816k | 1 / 46 / 1 | 1.222 | 350 | 140 | 29.2% |

- **All three are fast or near it** (3.64 to 3.73), where the plain
  IOPS runs on this boot, on the same modules, read 3.70, 3.37, 3.70
  and 3.44 (`t2-r1396` to r1399).  So this boot is not slow as such:
  with `profile-place.sh` it runs as the boot before did.
- **`profile-place.sh` has never given a slow run:** 9 of 9 at 3.64 or
  more over two boots.  If half the plain runs on this boot are slow,
  three fast in a row is a 1 in 8 chance, and with round 175's six it
  is less likely still; round 175 already asked whether the counters
  beside the load keep slow runs away, and this makes it likelier that
  they do (perf's sampling interrupts every CPU, which changes when
  the work items run and batch).
- **One difference by boot:** L2 refills 350 to 354 a READ on this
  boot against 314 to 335 before, in every run, at the same LLC misses
  (140 to 143) and stall share.  It costs nothing measurable here.

So a profile cannot catch a slow run, and the slow and fast plain
runs have to be compared from what a plain run records: each CPU's
busy share (`srv-mpstat-w.txt`), the connections' bytes
(`run/ss-server.txt`), the rtc counters and the per-second wire rate.
`t2-r1396` to r1399 are two slow and two fast on the same boot and
modules.
