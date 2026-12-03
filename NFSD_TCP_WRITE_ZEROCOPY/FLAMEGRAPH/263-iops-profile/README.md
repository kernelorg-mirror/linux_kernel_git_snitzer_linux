# Round 263: an IOPS run profiled, to pick next round

## Why

Mike, 3 December: "run a profiled IOPS pass to pick next round", after
round 262 found the READ pass's server costs worked out.  The last IOPS
profiles (rounds 175 to 178's `profile-place.sh`) were taken at a
frequency (`-F`) before round 245's counted cycles, on an older stack;
IOPS has since gone from 3.8 to 4.5 M (rounds 206, 225, 241, 255).
Client on H259, server on sunrpc FEAD, kmod-xsight Release 18.

## What it runs

`xeu-rig/prof-iops.sh` `2191` (new: `prof-read.sh`'s method around
`settled-iops.sh run nfs4k.sh <n>:96`, 4 KiB random READs on io_uring
with registered buffers, iodepth 96, nconnect 12, WARM=5 RUNTIME=20):
8 s of counted cycles on both hosts from the load's eighth second, the
server by stage and leaf for nfsd's CPUs and the rings, the client by
stage and leaf, each a READ, perf stat beside the profile.  Earlier
rounds are searched for each candidate before one is proposed.

## Results

**t2-r2191, profiled: 4.30 M IOPS** (2.22 / 2.07 M), p99 2.90 / 3.33
ms, server 73% busy (busiest 92%), client 90% (busiest 100%), no new
kernel warning.  Server 11.15 us a READ (nfsd 9.06, rings 2.08), client
10.13.  The profile against perf stat: nfsd 19.16 / 19.08 k cycles a
READ, rings 4.83 / 4.82, client 40.17 / 40.15.

**t2-r2192, the same without the profile: 4.46 M** (2.21 / 2.26 M),
client 90% (busiest 99%): the profile costs about 0.16 M.  The record
is 4.66 M (t2-r2093, round 243, client HC), then 4.63 (t2-r2094,
r1971, r1973); round 255 read 4.55 and 4.50 on H255.  Rounds 258 and
259 ran no IOPS, holding that a 4 KiB READ never batches.  Mike asked
to check that: [`batch263.sh`](batch263.sh) `2193`, an IOPS run on
H259 with [`batch263.bt`](batch263.bt) on the client for 8 s counting
the READs scheduled (and their size), the batch path's calls and what
they returned, batched headers, per-page extractions and `nfs_page`s
created, against the client's READ calls in the same 8 s.  The probes
cost the client CPU, so that run's IOPS are not compared.
