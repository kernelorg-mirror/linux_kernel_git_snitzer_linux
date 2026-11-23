# FLAMEGRAPH round 181: the slow READ passes

Mike, 23 November: "keep 5C3E, then profile the [slow] READ passes",
then "yes, write the profiled READ pass and run it".

Some READ passes run 1 to 3 GB/s slow, on any sunrpc: t2-r1508
(80.15, round 179), t2-r1526 (79.66) and t2-r1529 (81.39, round 180),
against 82.2 to 82.5 for the rest.  In a slow pass all eight drives
slow by the same share (t2-r1526: 12.29 to 12.35 a drive in twoport's
units, against 12.78 to 12.92 in t2-r1527), on both ports at once, and
the rings run 3 to 8 points busier while sending less; nfsd's CPUs are
25 to 27% busy in every pass, and the client's retransmits do not
follow.  Drives that slowed on their own would not keep in step, so
what feeds them is looked at first.

[readprof.sh](readprof.sh) runs `read-check.sh` with twoport's
`PROFILE=1` (`RUNTIME=55`) and a per-second sampler of each drive's
reads, sectors and reads in flight and each ring CPU's softirq ticks,
from t2-r1531, until it has one pass under 81.8 GB/s and one at 82.2 or
more (at most five).  sunrpc 5C3E, nfsd 3B32, the settled setting.
These are not passes of record: the profile costs some of the rate,
and they are only compared with each other.
