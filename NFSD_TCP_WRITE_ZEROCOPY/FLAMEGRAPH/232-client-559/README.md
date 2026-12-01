# Round 232: the client on build 559 (7.3.7)

## Why

Mike, 1 December: "I've updated the 106 client to latest gitlab build
which rebases ontop of upstream 7.3-stable kernel v7.3.7, run a WRITE
pass, READ pass and IOPS pass to verify the client hasn't regressed.
But wait until the kernel upgrade transaction (via dnf) on tardis2 has
completed."

The client runs `7.3.7-18.hs.559.canary.el9.x86_64` with its own NFS
client stack (sunrpc `85BF14644265F1BAD994179`) and nothing in
`updates/`.  Build 554 was the client before it, also with nothing in
its `updates/`.  `settled.sh`'s `CLI_KERNEL` names 559 since
`47148a7226954` (Mike: "yes, update CLI_KERNEL to 559").  The rest
audit passed on every client item: sysctls, command line (`idle=poll`
and the C-state limits), workqueues, module parameters, the ports'
qdisc, pause, RX ring and MTU, workqueue scope and irqbalance.

Seen at the client's boot, and not used by the rig: 18 I/O errors on
`nvme5n1`, an unmounted 7 TB ScaleFlux CSDU7UVG76.  kdump is not
armed on the client (`kexec_crash_loaded` 0).

tardis2 is unchanged: build 553 with sunrpc 7C99 in `updates/`.  The
dnf transaction installs build 558 (7.3.7) for a later boot and
removes 550; it does not touch the running kernel.

## What it runs

`passes232.sh <dnf pid>` waits for dnf to exit and checks root has
2 GB free.  Then, each after an audit at rest:

1. the WRITE pass (`write-check.sh`, mark 77.6);
2. the READ pass (`read-check.sh`, TRIM=0, mark 81.0, RERUN 80.0 to
   80.99);
3. one IOPS run at `settled-iops.sh` (iodepth 96).

## What would decide it

Build 554's figures are the reference:

- WRITE: t2-r2015, 78.83 GB/s;
- READ: t2-r2010 and r2011, 81.88 and 81.46, and r2012 at 79.98;
- IOPS: t2-r2016 and r2019, 4.57 M, and r2018 at 4.41.

A pass under its mark, or IOPS under 4.5 M twice, would be a client
regression to look into.

## Results

**WRITE pass t2-r2020: PASS, 78.79 GB/s**, no drive stepped down, no
new kernel warning.  Build 554's t2-r2015 read 78.83.

**READ pass t2-r2021: FAIL, 79.01 GB/s**, no new kernel warning.  Every
drive read 9.9 to 10.1 GB/s (port a 9.9 to 10.0, port b 10.0 to 10.1),
each port's busiest drive 100% busy.  That is the slow drive state of
round 229 on both ports at once, as build 554's t2-r2004 (79.67, a and
b 9.9 to 10.0); its passes at 81.5 and above had a port's drives at
10.3 to 10.5.  With the drives the limit, the figure does not point to
the client.  Not yet a regression under the rule: a pass below 80.0
fails, but the decision waits for another READ pass.

**IOPS t2-r2022: 4.52 M IOPS** (ports 2.26 / 2.26 M), completion ms
mean / p99 1.18 / 2.77 on both, server 79% busy (busiest 95%), client
90% (busiest 95%), no new kernel warning.  Build 554 read 4.57, 4.41
and 4.57 M today and yesterday (t2-r2016, r2018, r2019): IOPS holds on
559.

**A second READ pass (Mike: "run a second READ pass"), t2-r2023:
RERUN, 80.10 GB/s** (ports 40.52 / 39.58), no new kernel warning, the
host at the settled setting after.  The drives again read below their
fast state, port a's at 10.1 to 10.2 and port b's at 9.9 to 10.0, each
port's busiest 100% busy.  So the two passes on 559 are both below
81.0, which the rule counts as a regression unless Mike decides;
neither had a port's drives at 10.3 or more, and the drives were the
limit in both.

## The drives read locally

Mike: "yes, run the local fio read on the eight drives".  Round 218 ran
the same on 30 November, when the READ pass read about 79.6 with each
drive at 9.7 to 10.2.  The drives alone read 104.71 GB/s, 13.07 to
13.11 each, as on 17 November (contrast-c1, 104.58): in a READ pass
they read about 10 GB/s each because the NFS path holds them there,
not because they are slower.  So this run checks that the drives are
still as they were; it cannot by itself clear or convict the client.
[local232.sh](local232.sh) runs round 104's `contrast.sh fio` twice, as
round 218 did.

| run | drives GB/s | each drive GB/s | memory GB/s (a byte) | cache fills GB/s |
|---|---|---|---|---|
| `contrast-c1`, 17 November | 104.58 | 13.04 to 13.09 | 103.9 (0.99) | 106.3 |
| `contrast-218b`, 30 November | 104.71 | 13.07 to 13.11 | 103.1 (0.98) | 106.1 |
| `contrast-232a` | 104.71 | 13.07 to 13.11 | 103.4 (0.99) | 106.1 |
| `contrast-232b` | 104.73 | 13.07 to 13.11 | 103.2 (0.99) | 106.2 |

**The drives are as they were**, to the hundredth.

From the passes' own records, the client's CPU (mpstat over the
pass, all 48 CPUs, iowait not counted):

| run | client | READ GB/s | client busy | sys / soft | server busy |
|---|---|---|---|---|---|
| `t2-r2006` to `r2009` | 554 | 81.51 to 82.89 | 66.2 to 66.5% | 53.2 to 53.5 / 11.5 | 22.4 to 23.5% |
| `t2-r2010` to `r2012` | 554 | 81.88, 81.46, 79.98 | 64.3 to 66.4% | 51.8 to 53.3 / 11.1 to 11.6 | 22.1 to 22.5% |
| `t2-r2021` | 559 | 79.01 | 63.9% | 51.1 / 11.2 | 21.5% |
| `t2-r2023` | 559 | 80.10 | 64.1% | 51.2 / 11.2 | 21.5% |

The client on 559 is no busier than on 554 (t2-r2012, at 79.98 on
554, had 65.1%), and a third of it is idle, so its CPU is not what
holds the passes.  Nothing here shows a client regression; nor does it
rule out a change in how 559 keeps the drives fed.  The two passes sit
inside 554's spread (79.67 to 83.38), at its low end.

## Four READ passes on 559

Mike: "yes, run the four READ passes, post each as it completes".  As
round 229's four on 554 (t2-r2006 to r2009, 81.51 to 82.89, no trim):
[read232.sh](read232.sh) four times back to back.  Near 81 to 82 over
four, the two passes above were the spread; all four near 80, 559
likely costs READs, and the A/B is the client booted back to 554
(Mike's call).

| run | READ GB/s | drives a / b, GB/s each | client busy |
|---|---|---|---|
| `t2-r2024` | **82.23**, PASS | 10.3 to 10.5 / 10.1 to 10.2 | 64.9% |
| `t2-r2025` | 80.05, RERUN | 9.8 to 9.9 / 10.2 to 10.3 | 63.9% |
| `t2-r2026` | 79.43, FAIL | 9.7 to 9.8 / 10.0 to 10.2 | 63.6% |
| `t2-r2027` | 79.43, FAIL | 9.9 to 10.0 / 9.9 to 10.1 | 64.3% |

**559 reads READs about 1.7 GB/s lower than 554.**  Its six passes
(t2-r2021, r2023 to r2027): 79.01, 80.10, 82.23, 80.05, 79.43, 79.43,
mean 80.04, one of six at 81.0 or more.  554's seven without the trim
(t2-r2006 to r2012): 81.51, 82.89, 82.64, 81.92, 81.88, 81.46, 79.98,
mean 81.75, six of seven at 81.0 or more.  Under the rule this is a
regression.  WRITE (78.79) and IOPS (4.52 M) held.

The drives are the limit in every pass on both builds (100% busy), and
read locally as they always have (104.7 GB/s), so 559 keeps them in
the slow state (9.7 to 10.2 GB/s each) more often: what the client
asks of them, or how fast, has changed.  The client's own CPU is not
it (63.6 to 64.9% busy on 559, 64.3 to 66.5 on 554, a third idle).

Not settled by this: the two sets ran a day apart, so a change on the
server's side between them is not ruled out, though nothing on tardis2
changed (build 553, sunrpc 7C99, the settled setting each time).  The
A/B that settles it is the client booted back into 554 and passes run
there the same afternoon (Mike's call), then the stable changes from
v7.3.3 to v7.3.7 in the client's paths (`fs/nfs`, `net/sunrpc`, TCP,
the ConnectX-7 driver) looked at; this tree has no v7.3.4 to v7.3.7
tags.

**A difference between the two sets besides the client.**  Neither
trimmed (`read-check.sh`'s TRIM=0 default since 30 November), but
554's seven ran right after round 229's six trimmed passes, while
559's six ran a day after the last trim, with two WRITE passes
(t2-r2015, r2020) writing into the untrimmed space between.  The
symptom is the drives' slow state, so their state may differ as much
as the client.

## A trimmed pass, then four more

Mike: "run a READ pass with TRIM=1 on 559, then do 4 additional READ
passes".  `TRIM=1 read232.sh` once (the environment carries TRIM to
`read-check.sh`), then `read232.sh` four times without it, as 554's
t2-r2005 (trimmed, 80.12) and its four untrimmed after (t2-r2006 to
r2009, 81.51 to 82.89).  If 559 then reads as 554 did, the drives'
state, not the client, made the difference.

| run | READ GB/s | drives a / b, GB/s each | client busy |
|---|---|---|---|
| `t2-r2028`, TRIM=1 | 79.16, FAIL | 9.9 to 10.0 / 10.0 to 10.1 | 63.7% |
| `t2-r2029` | 79.25, FAIL | 9.5 to 9.6 / 10.2 to 10.4 | 62.8% |

The other three untrimmed passes were not run (Mike: "is the next
untrimmed READ pass is below 80 stop the rest and just focus on
profile").  559's eight passes: mean 79.90, one at 81.0 or more.  The
profile is round 233.

## The three passes again on 559 (1 December, evening)

Mike: "run a WRITE, READ and IOPS pass on 559 again.. then I'm going to
reboot the server into 558 (which is same as 559, just that I didn't
build x86_64 in the 558 build so had to run the 559 build to build
x86_64)".  `passes232.sh` with no dnf to wait for, after rounds 234
and 235 (the client back on 559 since 19:21).

| run | pass | result |
|---|---|---|
| `t2-r2038` | WRITE | PASS, 78.84 GB/s, no drive stepped down |
| `t2-r2039` | READ | RERUN, 80.53 GB/s, drives a 10.1 to 10.2, b 9.9 to 10.0 |
| `t2-r2040` | IOPS | 4.57 M (ports 2.28 / 2.29 M), p99 2.70 / 2.74 ms |

The host at the settled setting after; tardis2 then left for Mike's
reboot into build 558.

## The three passes on the server's build 558 (1 December, evening)

Mike: "back after reboot into 558, check ports and do bringup then run
a WRITE, READ and IOPS pass to compare with the previous kernel's
results that were just recorded".  tardis2 runs build 558
(`7.3.7-18.hs.558.canary`, the gitlab build rebased onto 7.3-stable
v7.3.7, the same source as the client's 559), its `updates/` empty:
its own sunrpc (85BF) carries `SUNRPC: Keep spare run-to-completion
rqsts above the thread count` (the rpm's changelog), so build 553's
7C99 is not needed.  The boot's checks: both ports 3 of 3 each way
before and after `bringup.sh 32768 256`, kdump armed, `settled.sh
apply` ending in "the settled setting".  The client stays on 559.

`passes232.sh` as above; the comparison is the three on 553 just
before (t2-r2038 to r2040: WRITE 78.84, READ 80.53, IOPS 4.57 M).

| run | pass | on 558 | on 553 (t2-r2038 to r2040) |
|---|---|---|---|
| `t2-r2041` | WRITE | PASS, 78.82 GB/s, no drive stepped down, no new warning | 78.84 |
| `t2-r2042` | READ | RERUN, 80.94 GB/s, drives a 10.3 to 10.5, b 9.9 to 10.0, no new warning | 80.53 (RERUN) |
| `t2-r2043` | IOPS | 4.61 M (ports 2.32 / 2.28 M), p99 2.67 / 2.74 ms | 4.57 M, p99 2.70 / 2.74 |

**558 holds 553's three.**  WRITE the same (78.82 against 78.84), READ
in the same band (80.94 against 80.53, both RERUN, the drives in their
slow state on either), IOPS a little higher (4.61 M against 4.57 M).
The host at the settled setting after.

The READ pass's rerun (Mike: "yes, run the READ pass again"):
`read232.sh` once more on 558.  At 81.0 or more it passes; below 81.0
again, as on 553, it is a regression under the rule, but the same as
553's.

| run | READ GB/s | drives a / b, GB/s each | client busy |
|---|---|---|---|
| `t2-r2044` | 78.76, FAIL | 9.9 to 10.0 / 9.8 to 9.9 | 63.1% |

Below 81.0 twice (80.94, 78.76), so a regression under the rule, as
553 with the client on 559 read too: its nine passes since round 232
began (t2-r2021, r2023 to r2029, r2039) 79.01 to 82.23, mean 79.91,
one at 81.0 or more.  558's two are in that spread, with the drives in
the same slow state (9.8 to 10.5 GB/s each), so the server's rebase
onto v7.3.7 adds nothing that shows here: READs are where the client's
559 put them.

Two more (Mike: "run two more READ passes, post each as it
completes"): `read232.sh` twice on 558.

| run | READ GB/s | drives a / b, GB/s each | client busy |
|---|---|---|---|
| `t2-r2045` | 79.16, FAIL | 9.9 to 10.0 / 9.8 to 9.9 | 61.8% |
| `t2-r2046` | 80.17, RERUN | 9.6 to 9.7 / 10.2 to 10.4 | 63.5% |

558's four READ passes (t2-r2042, r2044 to r2046): 80.94, 78.76,
79.16, 80.17, mean 79.76, none at 81.0.  553's nine with the client on
559 read a mean of 79.91, one at 81.0 or more.  The same, within the
spread from run to run; the drives in their slow state in every pass.

A trimmed pass on 558 (Mike: "run a READ pass with TRIM=1 on 558"):
`TRIM=1 read232.sh` once, as t2-r2028 on 553 (79.16); then (Mike: "and
then another READ pass with TRIM=0") `read232.sh` once, as t2-r2029
on 553 (79.25).

| run | READ GB/s | drives a / b, GB/s each | client busy |
|---|---|---|---|
| `t2-r2047`, TRIM=1 | 79.72, FAIL | 9.8 to 9.9 / 10.1 to 10.2 | 62.7% |
| `t2-r2048` | 80.90, RERUN | 10.1 to 10.3 / 10.1 to 10.3 | 65.0% |

The pair against 553's (t2-r2028, r2029: 79.16, 79.25): 79.72 and
80.90 on 558.  558's six READ passes (t2-r2042, r2044 to r2048) read
78.76 to 80.94, mean 79.94, none at 81.0; 553's nine with the client
on 559, mean 79.91.
