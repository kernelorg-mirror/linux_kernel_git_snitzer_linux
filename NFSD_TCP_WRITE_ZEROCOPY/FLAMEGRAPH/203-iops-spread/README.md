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
