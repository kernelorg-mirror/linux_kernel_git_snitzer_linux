# FLAMEGRAPH round 214: why the server's cost a READ differs between runs

Mike, 29 November: "yes, settle 554 and start round 214 with the server
comparison".  Round 213's five runs on the client's build 554 read
4.42 to 4.59 M IOPS, the client's CPU a READ 9.41 to 9.73 us in all of
them, the server's 10.88 and 11.02 in the two above 4.5 M and 11.68 to
11.73 in the other three.  The round finds what makes the difference.

`settled.sh` holds the client to build 554 since this round.
[spread214.sh](spread214.sh) runs the WRITE and READ passes on it
first (t2-r1909, r1910), then six runs profiled alike (t2-r1911 to
r1916): round 160's profile.sh on the server, and [conn.bt](conn.bt)
for 1 s later in the same load, each connection's receive and send
CPUs.  The guess to test, not yet shown: each mount places its 24
connections (12 a port) on the server's CPUs differently, and some
placements cost more.
