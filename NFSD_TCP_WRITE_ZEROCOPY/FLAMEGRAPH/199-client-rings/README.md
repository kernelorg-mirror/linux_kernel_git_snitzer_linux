# FLAMEGRAPH round 199: the client's receive rings, and IOPS

Mike, 26 November: "please do an IOPS run to verify we're still over
4 M IOPS.  Then try the client's mlx5 receive rings A/B".

## Step 1: IOPS

`settled-iops.sh run nfs4k.sh <n>:96`, the server on EF5C (sunrpc),
nfsd 3B32, the client on round 168's stack (sunrpc 3CEC):

| run | M IOPS (ports) | p99 ms a; b | server busy | client busy |
|---|---|---|---|---|
| t2-r1707 | 3.77 (1.89 / 1.88) | 4.42; 3.98 | 71% | 83% |
| t2-r1708 | 3.95 (1.95 / 2.00) | 3.10; 2.87 | 76% | 85% |
| t2-r1709 | 3.96 (1.97 / 2.00) | 2.93; 2.83 | 77% | 85% |

No new kernel warning, settled after each.  t2-r1707 was the first
run after its files were written (the READ passes since round 184 had
replaced them); the two on kept files read 3.95 and 3.96, inside round
184's 3.93 to 4.04 on the same stacks (t2-r1602 to r1604, 4.00 the
mean of the first two) but under 4.0 here.

**What brought IOPS to 4.0 M was round 184** (not 187, the READ
pass's drive depth, reverted): sunrpc 3767, then EF5C, whose rtc pass
takes the connection's next call itself, up to four, so a call is
requeued a quarter as often (0.27 passes a call against BEBF's 1.01)
for 0.61 us less of the server's CPU a READ.  Every 4 KiB run kept on
the host (t2-r1000 on, 436 runs) shows the stretch: 3.83 M at most
before 24 November, then on 3767 and EF5C 4.08, 3.94, 4.04, 3.96, 3.93
and 3.98 (t2-r1591, r1593, r1602 to r1604, r1606), and 3.89 to 3.97 in
round 185's runs with probes on (t2-r1611 to r1615).  Two runs of
those reached 4.0; their mean is 3.99.  t2-r1708 and r1709 are inside
it.

## Step 2: the client's RX rings

Round 186's second candidate (t2-r1617, as t2-r1705 in round 198): the
client spends 41% of its 125 us a 256 KiB READ in `memcpy`, copying
the received data from DRAM into fio's buffers.  Its two mlx5 ports
have 48 channels of 1024 RX entries each (striding RQ, MTU 9000): far
more buffer than its LLC (60 MiB a socket) keeps.  `ab-rings.sh`:
READ passes with the rings at 1024 (A) and 256 (B) in turns, the
client's memory traffic and drops beside the rate.  `settled.sh` does
not audit the client's ring size, so the script puts 1024 back on any
exit and prints it.
