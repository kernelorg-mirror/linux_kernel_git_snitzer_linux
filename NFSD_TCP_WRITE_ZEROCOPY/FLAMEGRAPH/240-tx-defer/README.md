# Round 240: `skb_tx_defer_max` again, with the reply recycle

## Why

Round 239 (t2-r2067, sunrpc A70F): of the server's 108.95 us a READ,
the reply page's lines cost about 7.2 us across two CPUs: the ring CPU
that takes the ACK frees the reply skb (`skb_release_data` 3.92 us, a
leaf, from `skb_attempt_defer_free_tx` at `skb_tx_defer_max` 0), and
the nfsd CPU takes the recycled page back (`svc_reply_recycle_take`
3.30).  Mike, 1 December: "yes, start round 240 for skb_tx_defer_max".

Looked up first:

- Round 104 (15 November, build 534) added `skb_tx_defer_max` (free an
  acknowledged skb on the CPU that built it): at 128 the zone lock was
  no longer contended, but READs lost 3.4 GB/s (60.3 against 63.5 to
  64.1), the frees moving to the sending CPUs, the rtc's connections
  filling and READs falling back to nfsd.  That was before the reply
  recycle (round 178), the rtc pool's floor (225) and the drives at
  their present rates.
- Round 177 noted the reply page crossing CPUs at IOPS; round 205's
  `svc_reply_tx_volatile` Y took the take away but raised the splice
  (+1.48 us), not kept.

What it can buy is server CPU, which bounds IOPS; READ GB/s is the
drives' while they are the limit (round 239).

## What it runs

[ab240.sh](ab240.sh), sunrpc A70F, client 559, interleaved (round 238:
the drives' state drifts): READ passes (`read-check.sh`, its own
`RUNTIME=40`) at 0, 128, 0, 128, each with 8 s of the server's profile
from the load's 25th second: us a READ by stage, `skb_release_data` on
the rings and `svc_reply_recycle_take` on nfsd's CPUs.  Then IOPS
(`settled-iops.sh`, nfs4k.sh at iodepth 96) at 0, 128, 0, 128 with
CPU a READ; the WRITE pass at 128; then `settled.sh apply` back to 0.
`EXP_SKB_TX_DEFER_MAX` holds each run's audit to its arm.

What would decide it: at 128, server CPU a READ lower in both pairs,
IOPS up in both, READ passes in the drives' spread, the WRITE pass at
77.6 or more, no new warning.

## Results

READ passes, each with the server's profile (us a READ):

| defer | run | READ GB/s | drives a / b, GB/s each | server (nfsd, rings) | `skb_release_data`, rings | `svc_reply_recycle_take`, nfsd |
|---|---|---|---|---|---|---|
| 0 | `t2-r2068` | 81.18, PASS | 10.3 to 10.5 / 9.9 to 10.0 | 110.39 (71.56, 38.83) | 3.873 | 3.451 |
| 128 | `t2-r2069` | 72.87, FAIL | 9.1 / 9.1 | 132.17 (85.90, 46.27) | 0.602 | 0.775 |
| 0 | `t2-r2070` | 81.73, PASS | 10.4 to 10.5 / 10.0 | 110.59 (71.69, 38.90) | 4.031 | 3.401 |
| 128 | `t2-r2071` | 72.64, FAIL | 9.1 / 9.1 | 132.62 (86.26, 46.35) | 0.589 | 0.803 |

At 128 the two targets fall as meant, but the stage "skb and page
free" doubles (8.34 and 8.56 us a READ at 0, 15.88 and 16.21 at 128)
and moves onto nfsd's CPUs (1.15 to 12.61 and 12.88): nfsd's top
leaves at 128 are `skb_release_data` (5.87, 6.01),
`__list_del_entry_valid_or_report` (3.77, 3.80) and
`svc_reply_recycle_shrink` (3.46, 3.52).  The skb freed on the CPU
that built it gives its page back there, so each nfsd CPU's recycle
stack fills faster than the CPU takes from it and is shrunk.  All
eight drives read an even 9.1 GB/s in both: the server, not the
drives, sets the rate.

IOPS (`settled-iops.sh`), CPU a READ:

| defer | run | M IOPS | server us | client us |
|---|---|---|---|---|
| 0 | `t2-r2072` | 4.41 | 11.03 | 9.69 |
| 128 | `t2-r2073` | 4.50 | 11.09 | 9.49 |
| 0 | `t2-r2074` | 4.57 | 10.92 | 9.45 |
| 128 | `t2-r2075` | 4.55 | 10.97 | 9.49 |

WRITE pass at 128: `t2-r2076`, 78.93 GB/s, PASS, no drive stepped
down.  No new kernel warning in any run.  `skb_tx_defer_max` back at
0 and `settled.sh audit rest` "the settled setting" at 00:19:32.

## Conclusion

Not kept; `settled.sh` holds `skb_tx_defer_max` at 0 as before.  At
128 READs fail by 8.6 GB/s in both pairs (server 132.4 us a READ
against 110.5), IOPS do not move (4.50 and 4.55 M against 4.41 and
4.57, server CPU a READ within 0.06 us), and WRITEs hold.  The same
verdict as round 104, now for a new reason: with the reply recycle,
the free on the building CPU hands nfsd's CPU the page it must then
shrink off its stack.  The reply page's 7.2 us is not reached by
moving the free; what would reach it is the page never crossing CPUs
(the recycle stack fed by the CPU that frees, without the shrink), a
change to the recycle, not to this setting.
