# Round 239: a READ pass profiled on A70F, to pick the next round

## Why

Mike, 1 December, late: "run a READ pass with profiling on A70F, pick
next round".  Round 237 kept sunrpc A70F (the RI prototype's discard
mark skipped by a static key); round 236's profile on 558's own sunrpc
(t2-r2049) found the mark and nothing else new.  This one is to choose
what to work on next, from both hosts' profiles.

## What it runs

Round 236's [prof236.sh](../236-read-profile-558/prof236.sh)
unchanged: one READ pass at `RUNTIME=55`, 8 s of `perf record -a -g`
at 999 Hz on the server and the client at once, stages, leaves and
flame graphs for each.  Round 238: a pass's rate is the drives' state
at the time, so the profile is read for CPU a READ, not the rate.

Before a candidate is proposed, earlier rounds are searched for it
(AGENTS.md), and the proposal says what they found.

## Results (1 December, 23:25 to 23:32)

**t2-r2067: PASS, 82.44 GB/s**, no new kernel warning, drives a 10.4
to 10.5, b 10.1 to 10.2 GB/s each (Mike: "ha, 82.44 when profiles..
riiiiiight"; round 238 found the profile lifts nothing, the drives'
state decides).  Server 108.95 us a READ (nfsd's CPUs 70.30, the rings
38.66) against t2-r2057's 110.10 on A70F and t2-r2049's 109.22 on
558's own; client 105.73 against 107.15.  No new stage or leaf on
either host.

The largest costs, each looked up:

| cost, us a READ | where | earlier rounds |
|---|---|---|
| client `memcpy` 36.70 | the client's TCP receive copy | rounds 200, 233: the same; the client 64% busy, not the limit |
| server `skb_release_data` 3.92 (rings) + `svc_reply_recycle_take` 3.30 (nfsd) | the reply page's lines: freed at the ACK on a ring CPU, taken again on nfsd's | 104 (`skb_tx_defer_max` 128 lost 3.4 GB/s on build 534, before the recycle), 166, 177, 178 (the recycle), 205 (`svc_reply_tx_volatile` Y: the take gone, the splice +1.48) |
| server `skb_splice_from_iter` 2.53 | the reply's pages into the skb | 106, 165, 172, 205 |
| client `nfs_page_create` 3.36, `nfs_clear_request` 2.05 | a READ's page requests | 136, 186, 227, 233, 234: no change found worth it |

None of it limits READs: the drives are 100% busy at 10.1 to 10.5
GB/s each, each command a quarter slower than alone, with the memory
the cause (`HANDOFF-read-1126.md`, "The limit"; the dead replies'
write-backs, which only the E1's read-invalidate, X10, would drop).
