# Round 247: GSO 64 against 256 KiB, in counted cycles

## Why

Mike, 2 December: "do both, start with the idle loop" (round 246),
then this.  Round 243 kept xeu's TSO size at 256 KiB (kmod-xsight
Release 18) on a `-F 999` profile, and round 244 corrected it with
`perf stat` cycles.  Those included the idle loop (round 245), so its
per-stage sizes and its 14% (6.0 us) saving on nfsd's CPUs need
measuring again.  Round 246 found the idle loop to be the hard
interrupts on idle CPUs, so a stage table now has that line beside it.

## What it runs

[`ab247.sh`](ab247.sh) `2105`: four READ passes through
`xeu-rig/prof-read.sh` at GSO 64, 256, 64 and 256 KiB (t2-r2105 to
r2108).  The 64 KiB passes hold the ports' GSO with `EXP_GSO_MAX`; xeu
472A stays loaded, and the last pass is the settled setting.  Each
pass gets round 245's stages in counted cycles and its check against
`perf stat`, and round 246's `idle246.awk` split of the idle loop.

What would decide it: the k cycles a READ by stage at each size, on
nfsd's CPUs and the rings', the idle loop apart, with both pairs
agreeing.  Nothing is changed, so there is no keep or drop: 256 KiB
stays settled unless this shows it costs.  The READ, IOPS and WRITE
passes at 256 KiB are round 243's.

## Results
