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

| run | what | result |
|---|---|---|
