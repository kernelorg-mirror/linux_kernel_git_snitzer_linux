# Round 268: the WRITE and READ passes on build 573 (11 December)

Mike, 11 December: "ok, now please perform a WRITE pass and a READ
pass", then "yes, run bringup then the WRITE and READ passes".

## Why

tardis2 came back on build 573 (`7.3.8-24.hs.573.canary.2`) after the
rtc KUnit suite oopsed it (see [`kunit-rtc-real`](../../kunit-rtc-real/README.md)).
Before this round, build 573 had only IOPS on record: 1.56 M with the
rtc KUnit counter's shared atomic, and 4.59 M with it made per CPU
([round 267](../267-rtc-active-percpu/README.md)).  These passes show
whether WRITE and READ hold on that kernel.  The loaded sunrpc is
`3D237F067BE4DDDC30C917B`.

The boot was not brought up before this round: `settled.sh audit rest`
had 50 items BAD (no receive region, xeu defaults, no drive mounted).
`bringup.sh 32768 256` ran first (log `bringup-1211.log`): kdump armed,
all eight drives mounted, both ports answering ping.

## What runs

[passes268.sh](passes268.sh) `2268`: `write-check.sh`, then
`read-check.sh`, each run once more on RERUN.  Each runs `settled.sh
apply` before and after itself (Mike agreed to that on this boot).  The
run numbers start at t2-r2268, leaving t2-r2264 to r2267 to the
lost runs of round 267.  Logs are in `/dev/shm/zc-run-logs` and are
copied to the client's `/var/tmp/tardis2-runlogs` after each pass.  The
results and each pass's summary go into this directory once the run
ends.  Nothing of the run is written to `/` (the root drive is
failing).  The journal was put back on `/run` (volatile) at 22:20,
after bringup's `crashlog.sh` had made it persistent; the passes
started a few minutes before that.

## What would decide it

The WRITE pass passes at 77.6 GB/s or more with no drive stepped down
and no new kernel warning; RERUN below that, and below twice is a
regression.  The READ pass passes at 81.0 GB/s or more with no new
kernel warning; 80.0 to 80.99 is RERUN, and below 80.0 (or 80.0 to
80.99 twice) a regression.  Build 565 read 77.15 to 79.89 at the
settled Y and wrote 78.78 to 78.92 (round 266), so READ below the mark
is expected; what matters is whether 573 reads as 565 did.  A
regression against 565 is this round's to chase with profiles (Mike:
"there may be perf work required to find source of regressions").

## Results

(running)
