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
