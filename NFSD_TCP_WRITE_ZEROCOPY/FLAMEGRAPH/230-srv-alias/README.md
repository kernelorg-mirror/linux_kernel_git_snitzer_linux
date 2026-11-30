# Round 230: a server address a drive, READ and IOPS

Mike, 30 November: "try both a READ and IOPS pass with SRV_ALIAS=1".

## Why

At the settled READ pass the client mounts each port's four drives
from one server address, so the four mounts share that address's 16
connections (`nconnect=16`): 32 connections in all (t2-r2012's
`ss-client.txt`).  `SRV_ALIAS=1` gives each drive a server address of
its own, so each mount has its own 16: 128 in all.

**Tried before:**

- Round 104, t2-r745 (build 534, 16 November): a READ run with
  `SRV_ALIAS=1` read 55.42 GB/s against 59 to 68 for the settings
  beside it.
- Round 195, t2-r1633 (24 November): a WRITE pass with `SRV_ALIAS=1`
  read 69.12 GB/s against 77.70 settled.  The region held 60% more
  pages, and 99% of records were refused by a window.  Mike: "we
  cannot have a server address per drive in general".
- IOPS: `settled-iops.sh` has run with `SRV_ALIAS=1` (nconnect 12, 96
  connections) since round 108, so the IOPS run here is the settled
  IOPS setting.

## The runs

[alias230.sh](alias230.sh): the READ pass with `SRV_ALIAS=1`, otherwise
`read-check.sh` as settled (no trim, mark 81.0), then an IOPS run at
`settled-iops.sh` (nfs4k.sh at iodepth 96, as round 225).  Against
round 229's seven READ passes without the trim (79.98 to 82.89, mean
81.75) and round 225's IOPS (4.48 to 4.63 M).

Then the contrast (Mike: "yes, also run IOPS with SRV_ALIAS=0 for
contrast"): [noalias230.sh](noalias230.sh), after alias230.sh ends, one
IOPS run with `SRV_ALIAS=0 NCONN=48`, so a port's four mounts share 48
connections: 96 in all, as the settled 12 a mount on eight addresses,
and only the sharing changes (two rpc_clnts instead of eight).  Round
117 ran this once (t2-r1001, 18 November: 2.44 M IOPS, on an older
stack) before Mike stopped it ("using separate addresses and the
settled config is perfectly fine").

| run | what | result |
|---|---|---|
| t2-r2013 | READ pass, `SRV_ALIAS=1` (128 connections) | **64.72 GB/s, FAIL**; drives 7.5 to 8.5 GB/s each (a), 7.7 to 8.5 (b); no new kernel warning |
| t2-r2014 | IOPS at `settled-iops.sh` (`SRV_ALIAS=1`, nconnect 12) | stopped at 19:44 during its load; no figure |

## Stopped (30 November, 19:44)

Mike: "please stop these tests, they aren't insightful".  t2-r2014 was
stopped with TERM during its load (its line reads exit 143; the rate it
prints is from a cut-short run and is not a result), and noalias230.sh
was stopped before it began.  The TERM skipped twoport.sh's cleanup,
so it was done by hand: the client's eight mounts unmounted, the
exports dropped, the eight alias addresses removed, `rx_port_stats` N,
the client's workqueue scope back to cache_shard and its irqbalance
started, its puppet agent enabled, `settled.sh place` and `apply`.
`settled.sh audit rest` then read "the settled setting", and both ports
answer.

What the round showed: the READ pass with a server address a drive
read 64.72 GB/s, as rounds 104 and 195 found for READ and WRITE: more
connections make the drives slower.

WRITE pass after the round (Mike: "run a WRITE pass to confirm it
still holds"): t2-r2015, 78.83 GB/s, PASS, every drive writing 9.8 to
9.9 GB/s, none stepped down, no new kernel warning, the settled setting
after.

IOPS after the round (Mike: "run an IOPS pass to confirm it still
holds"): t2-r2016 at settled-iops.sh, nfs4k.sh at iodepth 96, 4.57 M
IOPS (ports 2.27 / 2.30 M), p99 2.74 ms, server busy 78%, client 90%,
no new kernel warning, the settled setting after.  Round 225 read 4.48
to 4.63 M on the same sunrpc.
