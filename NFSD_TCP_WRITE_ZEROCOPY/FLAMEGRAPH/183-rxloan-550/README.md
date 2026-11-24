# Round 183: build 550, the gitlab kernel with the rx_loan copy counters

Build 550 (built from `9677f79cfb4c2`: the copy counters
`605737aaa7b73`/`8df8d481cef33` in vmlinux, round 180's `rq_stime`,
the `ili_lock` change as `bc8ddcfc26ffc` with no switch) with round
182's stack in `updates/` (sunrpc BEBF, nfsd 3B32), on its third boot
(`HANDOFF-reboot-rxloan.md`).  Mike, 24 November: "please run 1 IOPS
run, then a WRITE and a READ pass, then 2 more IOPS runs".
[seq.sh](seq.sh) ran them, 06:06 to 06:30: every run with no new
kernel warning and the audit at the settled setting before it.

## The runs

| run | what | result | server us a READ | client us a READ | mean / p99 ms |
|---|---|---|---|---|---|
| t2-r1571 | IOPS (settled-iops, profile-place.sh) | 3.86 M IOPS (1.96 / 1.89) | 12.44 | 10.45 | 1.36 / 2.90; 1.41 / 3.26 |
| t2-r1572 | WRITE pass | **PASS, 77.94 GB/s**, no drive stepped down | | | |
| t2-r1573 | READ pass | **PASS, 82.43 GB/s** (41.23 / 41.20), each drive 10.2 to 10.4, rings 25%, nfsd 26% busy | | | |
| t2-r1574 | IOPS | 3.86 M IOPS (1.92 / 1.94) | 12.77 | 10.45 | 1.39 / 2.90; 1.37 / 2.90 |
| t2-r1575 | IOPS | 3.85 M IOPS (1.91 / 1.94) | 12.63 | 10.47 | 1.39 / 3.00; 1.38 / 3.00 |

Against build 546 with the same stack (round 182, t2-r1560 to r1566
on BEBF: 3.74 to 3.88 M IOPS at 12.54 to 12.93 us; WRITE pass t2-r1568
77.86, READ pass t2-r1569 82.32): the same.

## The copy counters' cost

`rx_loan_copies_count` in each run's `leaf-nfsd.txt`, against round
179's t2-r1513 (0.069 us a READ, 0.61%):

| run | us a READ | share of nfsd's samples |
|---|---|---|
| t2-r1571 | (0.039) | 0.60% |
| t2-r1574 | 0.064 | 0.58% |
| t2-r1575 | 0.062 | 0.56% |

t2-r1571's cycles record holds 6.39 us a READ on nfsd's CPUs where
r1574 and r1575 hold 11.20 and 11.08: its shares stand, its us do
not.  The counters cost what they did on build 546.

Round 182's parked.awk (us a READ on nfsd's CPUs; the shard and the
count, as round 182's BEBF rows, 0.074 to 0.080 together):

| run | after_process own | unpark own | shard dequeue | together |
|---|---|---|---|---|
| t2-r1574 | 0.042 | 0.020 | 0.014 | 0.075 |
| t2-r1575 | 0.050 | 0.020 | 0.013 | 0.082 |

Next (Mike: "then do a profile run to use to select the focus for the
next round"): t2-r1576, profile-place.sh at settled-iops.
