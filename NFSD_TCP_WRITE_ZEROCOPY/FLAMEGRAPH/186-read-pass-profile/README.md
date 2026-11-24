# Round 186: the READ pass profiled on both hosts

Mike, 24 November: "please profile the READ pass on both the server
and client to see if there is any apparent thing to improve on for the
next round.  But I'd like to ensure that IOPS stays at or above 4.0 M,
and would really like to get WRITE up to reliably over 78GB/s.  So we
still have more work in general, reliable performance of: READ 83 GB/s
or more, WRITE 78 GB/s or more, READ IOPS 4.0 M IOPS or more".

Where each stands on EF5C (round 184): READ pass 82.55 GB/s
(t2-r1601), WRITE pass 77.81 (t2-r1600), IOPS 3.93 to 4.04 M
(t2-r1602 to r1606).

[readprof-both.sh](readprof-both.sh): two READ passes at `RUNTIME=55`,
each host profiled in its own (not passes of record): t2-r1616 with
twoport's `PROFILE=1` on the server, t2-r1617 with 8 s of `perf
record` on the client from the load's 25th second, charged to stages
by round 161's `cstages.awk`.  sunrpc EF5C, nfsd 3B32.
