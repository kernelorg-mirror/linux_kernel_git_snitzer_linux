# FLAMEGRAPH round 203: what sets an IOPS run's level

Mike, 26 November: "find what causes the run-to-run IOPS spread", then
"run an IOPS run that records r_await and nfsd time per port".  From
"The spread from run to run" in `../../IOPS.md`: on the settled EF5C
stack IOPS is 3.89 to 4.04 M (mean 3.95, sd 0.04, 12 runs); a run is
low from its first second; the client waits longer for its replies in
a slow run (r -0.79 with iowait); the server's placement does not
follow the rate; and the two ports trade off (r -0.50), as when both
draw on one thing the server shares: nfsd's CPUs or the drives.

## Step 1: the drives' time and nfsd's, by port

[iops-time.sh](iops-time.sh) `1754`: one IOPS run as every one since
round 184 (`settled-iops.sh run nfs4k.sh <n>:96`), with each drive's
iostat (r_await, aqu-sz) every second of the load, and
[port-time.bt](port-time.bt) for 5 s at its end: each READ's decode
(`svc_process()` to `nfsd_rtc_read()`), I/O (to `svc_rtc_complete()`)
and reply (to `svc_rtc_process_resume()`'s return), by the server
address its connection is on (one an export, so one a drive).  The
trace is kept out of nfs4k.sh's mpstat window and costs the rate in
its own 5 s; iostat's seconds before it are untraced.

## Step 1's result: a READ spends about a tenth of its time in these stages

t2-r1754, 26 November 21:15, the settled setting before and after.
fio read 3.73 M IOPS (1.876 + 1.850), low for the trace in its last
5 s: the wire per second is 0.77 GB/s of calls for seconds 2 to 19,
0.66 to 0.70 with the trace on.  Untraced, the drives together served
3.92 M reads a second (iostat, seconds 3 to 18), an ordinary run's
rate.

| | untraced (seconds 3 to 18) | traced (19 to 24) |
|---|---|---|
| reads a drive | 472 to 506 k/s | 418 to 427 k/s |
| aqu-sz a drive | 36.7 to 39.8 | 33.8 to 35.2 |
| a read's time at the drive (aqu-sz / r/s) | 77 to 81 us | 81 to 84 us |

iostat's r_await prints two decimals (0.08 ms on every drive), so the
time at the drive is taken by Little's law from aqu-sz and r/s.

By server address (each one export, so one drive), traced:

| address (port, drive) | READs | decode | I/O (submit to completion) | reply (completion to queued) |
|---|---|---|---|---|
| 192.168.1.231 to .234 (a, nvme0 to 3) | 402 to 408 k/s | 2.0 us | 86.3 to 89.1 us | 33.1 to 35.9 us |
| 192.168.0.231 to .234 (b, nvme4 to 7) | 402 to 407 k/s | 2.0 us | 86.9 to 88.8 us | 33.3 to 34.5 us |

- **Every drive and every address is the same**, within 3%: no drive
  and no port is slower in this run.  The I/O stage is the drive's 80
  us and about 8 us of submit and completion.
- **The reply stage is 34 us** against decode's 2: from the I/O's
  completion to the reply queued is mostly a wait for the rtc work to
  run on its CPU, not the encode.
- **About 125 us of a READ is spent in these stages; the client sees
  1.42 to 1.44 ms.**  A port holds about 2,300 READs (24 jobs x 96);
  its four drives and nfsd hold about 4 x 490 k/s x 125 us = 245 of
  them.  The other nine tenths wait outside what was traced: in the
  client (fio, io_uring, the RPC client's queue), on the wire, or on
  the server before `svc_process()` (in the socket, or for the rtc
  work's pass).

One run says where a READ's time goes, not what changes from run to
run: for that, the same stages in several runs, with the stage before
`svc_process()` (the call's arrival to its processing) and the client's
queue added, set against each run's rate.

## Step 2: the call's arrival and the client's queue, in four runs

[iops-stages.sh](iops-stages.sh) `1755 1756 1757 1758` (Mike, 27
November: "yes, run several with the arrival and client queue
stages"): step 1's run four times, with two more stages taken untraced
in the load's seconds 5 to 16.  On the server, each socket's Recv-Q
(calls received, not yet read by a receive pass) and Send-Q (replies
queued or unacknowledged), `ss` each second.  On the client, each
mount's READ queue (task start to transmit), rtt (transmit to reply)
and execute (the task's whole life) from `/proc/self/mountstats` at the
window's ends, and its sockets' Recv-Q and Send-Q each second.  A
socket's bytes become READs waiting by the mount's bytes a call and a
reply, and a wait by the mount's READ rate (Little's law).  The
client's queue is taken from mountstats instead of a bpftrace on the
client: it costs the client nothing.

## Step 2's result: the level follows the wait in the server's sockets

27 November 01:10 to 01:24, the settled setting before and after each
run, no new kernel warning.  fio's figure is low for the trace's 5 s;
READs a second is mountstats' over the untraced window.  Each stage is
the mean of the eight server addresses, in us.

| run | fio M IOPS | READs a second (untraced) | client queue | rtt | execute | server socket in | server stages (traced) | server socket out | client socket in |
|---|---|---|---|---|---|---|---|---|---|
| t2-r1755 | 3.70 | 3.92 M | 175 | 776 | 1086 | 416 | 123 | 143 | 119 |
| t2-r1756 | 3.75 | 3.97 M | 171 | 806 | 1091 | 453 | 123 | 136 | 80 |
| t2-r1757 | 3.86 | 4.12 M | 198 | 682 | 1000 | 356 | 120 | 141 | 104 |
| t2-r1758 | 3.87 | 4.12 M | 191 | 720 | 1017 | 389 | 119 | 132 | 92 |

Server CPUs busy 76 to 77% in every run (the busiest one CPU at 99 to
100%), the client's 84 to 86%.

- **The four waits add up to the round trip**: socket in, the server's
  stages, socket out and the client's socket in come to within 40 us
  of the rtt the client measures, so nothing large is left untraced
  between the client's transmit and its reply.
- **The largest wait is the call in the server's socket, 360 to 450
  us**, about half the round trip: 170 to 250 READs wait in each
  server socket before a receive pass reads them.
- **The fast runs are fast by that wait.**  The two fast runs' rtt is
  90 us shorter than the two slow runs'; 62 us of it is the server
  socket's wait.  The server's own stages (decode, I/O, reply), its
  Send-Q and the client's Recv-Q do not move with the rate (within 2
  to 3 us, and the client's Recv-Q in no order).
- **The client's queue moves the other way**, 20 us longer in the fast
  runs: with a fixed 2,300 READs in flight a port, when the server's
  receive passes take calls sooner, more of them wait on the client
  instead.  The client's queue does not set the level.
- Above the RPC client (fio's completion less execute) a READ spends
  about 0.35 ms in every run.

So what changes from run to run is how soon the server's receive pass
reaches a call already in its socket, with the server's CPUs no busier
in total.  The next question is which CPU that pass runs on and what
else shares it: the busiest CPU is at 99 to 100% in every run.
