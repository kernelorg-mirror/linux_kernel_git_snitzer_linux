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

(2 December, 12:41 to 13:05; the setting back at GSO 256 KiB after,
audit "the settled setting".)

| run | GSO | READ pass | drives each, GB/s | nfsd CPUs: staged + idle loop = all / perf stat, k cycles a READ | rings: the same |
|---|---|---|---|---|---|
| t2-r2105 | 64 KiB | RERUN, 80.87 | a 10.0 to 10.2, b 10.1 to 10.2 | 62.60 + 24.16 = 86.76 / 86.74 | 48.60 + 12.72 = 61.32 / 61.50 |
| t2-r2106 | 256 KiB | FAIL, 79.61 | **a 9.5**, b 10.4 to 10.5 | 44.25 + 22.07 = 66.32 / 66.24 | 38.85 + 12.17 = 51.02 / 51.11 |
| t2-r2107 | 64 KiB | PASS, 82.65 | a 10.3 to 10.5, b 10.2 to 10.4 | 60.07 + 23.94 = 84.01 / 84.18 | 49.38 + 12.61 = 61.99 / 61.89 |
| t2-r2108 | 256 KiB | PASS, 83.43 | a 10.3 to 10.4, b 10.4 to 10.6 | 47.53 + 22.90 = 70.43 / 70.61 | 36.86 + 10.50 = 47.36 / 47.33 |

No new kernel warning in any.  t2-r2106's 79.61 is port a's four
drives at 9.5 GB/s each, 100% busy, no drive stepped down: the drives'
slow state on the settled setting, which read 82.11 and 82.25 an hour
before (round 246) and 83.43 two passes after.  The profile agrees with
perf stat within 0.4% on every pass.

**By stage, us a READ at 2.0 GHz, the mean of each pair:**

| stage | nfsd 64 | nfsd 256 | change | rings 64 | rings 256 | change |
|---|---|---|---|---|---|---|
| TCP/IP send | 9.27 | 4.65 | **-4.62** | 6.53 | 3.19 | **-3.34** |
| skb and page free | 0.55 | 0.32 | -0.23 | 4.58 | 2.65 | **-1.94** |
| NIC driver (xeu) | 1.39 | 0.93 | -0.45 | 4.71 | 4.16 | -0.55 |
| nfsd READ and XDR | 2.93 | 2.42 | -0.51 | | | |
| block, NVMe, iomap | 3.88 | 3.46 | -0.43 | | | |
| sunrpc (rtc, dispatch) | 3.41 | 3.07 | -0.34 | 0.90 | 0.73 | -0.17 |
| RPC receive (socket) | 2.96 | 2.63 | -0.33 | | | |
| XFS | 1.63 | 1.30 | -0.33 | | | |
| TCP ACK processing | 0.42 | 0.25 | -0.17 | 1.21 | 1.50 | +0.30 |
| TCP/IP receive | 0.40 | 0.25 | -0.15 | 2.71 | 2.54 | -0.17 |
| fh_verify, export, DRC | 0.90 | 0.75 | -0.15 | | | |
| softirq (other) | 0.24 | 0.21 | -0.02 | 3.08 | 3.34 | +0.26 |
| auth, scheduler, workqueue, RPC send, other | 2.70 | 2.71 | +0.01 | 0.75 | 0.80 | +0.05 |
| **staged, k cycles a READ** | **61.34** | **45.89** | **-15.45** | **48.99** | **37.86** | **-11.14** |
| idle loop (interrupts on idle CPUs) | 24.05 | 22.49 | -1.57 | 12.67 | 11.34 | -1.33 |
| **perf stat, k cycles a READ** | **85.46** | **68.43** | **-17.04 (-20%)** | **61.70** | **49.22** | **-12.48 (-20%)** |

The idle loop's split (`idle.txt`) is round 246's on every pass:
`default_idle_call`'s unmask 17.9 to 19.8 k on nfsd's CPUs, 10.5 to
12.7 on the rings; `schedule_idle` 3.6 to 3.9; nohz 0.2.

## Conclusion

**GSO 256 KiB saves 17.0 k cycles a READ on nfsd's CPUs (20%, 8.5 us)
and 12.5 k on the rings' (20%, 6.2 us)**, both pairs agreeing to
within about 3 k.  That is more than round 244's 12 k (14%, 6.0 us).
Of nfsd's, 15.5 k is staged work and 1.6 k fewer interrupt cycles on
idle CPUs.

**No stage on nfsd's CPUs rose.**  TCP/IP send is 4.62 us of the 7.7,
and every other stage fell 0.15 to 0.51 us: block, NVMe and iomap
-0.43, nfsd's READ -0.51, sunrpc -0.34, XFS -0.33.  So round 243's
"block rose 8 to 12%" was the `-F` profile's weighting, as round 244
said, and not colder calls.  The smaller sends leave the rest of a
READ cheaper too, likely through less of the cache taken by the send
path.  On the rings, TCP/IP send -3.34 and the skb free -1.94 (fewer,
larger skbs freed at the ACK); ACK processing (+0.30) and softirq
(+0.26) rose a little.

256 KiB stays settled, as kept in round 243 (kmod-xsight Release 18).
Round 244's README carries round 245's qualification; its sizes are
superseded by this table.
