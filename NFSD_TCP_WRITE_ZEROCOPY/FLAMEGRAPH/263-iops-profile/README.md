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
