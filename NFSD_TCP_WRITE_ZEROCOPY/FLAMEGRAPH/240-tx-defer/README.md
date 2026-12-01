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
