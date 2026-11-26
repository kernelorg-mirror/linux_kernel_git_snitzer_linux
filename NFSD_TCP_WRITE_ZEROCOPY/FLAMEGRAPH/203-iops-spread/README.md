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
