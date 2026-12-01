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
