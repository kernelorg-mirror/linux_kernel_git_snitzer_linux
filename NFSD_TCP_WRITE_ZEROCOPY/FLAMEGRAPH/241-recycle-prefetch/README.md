# Round 241: the recycled reply pages prefetched before the take

## Why

Round 240 found that moving the reply skb's free (`skb_tx_defer_max`
128) does not reach the reply page's cost; it moves it onto nfsd's
CPUs and adds the recycle's shrink.  What is left of that cost on
nfsd's side is `svc_reply_recycle_take`, 3.30 us a READ in t2-r2067
(round 239), 3.45 and 3.40 at defer 0 in round 240.  The take tests
each page's reference count at its FIFO's head; the count was last
written by the ring CPU that took the ACK, so each test is a remote
miss, and the loop takes them one after another: seventeen pages for a
256 KiB READ at 16 KiB pages, about 200 ns each.  Mike, 2 December:
"yes, start round 241 for the recycle fix".

Looked up first:

- Round 104's recycle (16 November) did what round 240's conclusion
  first named: a reply sent zero copy under a `ubuf_info` whose
  completion gave the pages back to the sending CPU, the skbs holding
  no page references.  It lost READs (62 to 65 GB/s against about 71,
  the NIC draining the recycled pages more slowly) and was dropped; and
  a descriptor a reply would break up `svc_tcp_sendto_batch()`'s one
  `sock_sendmsg()` a pass (round 178).  Not tried again.
- Round 205's `svc_reply_tx_volatile` removed the take but raised the
  splice by 1.48 us; not kept.
- Round 220 counted the take's L2 refills at IOPS (4.00 and 4.64 a
  READ, one page a READ there).
- Prefetch rounds (14, 16, 24, 27, 28, 33, 39, 78, 86, among others)
  were all on the receive and release paths; none on the recycle's
  take.

So the change is the smaller one: `eb86e77433932` "SUNRPC: Prefetch
the recycled reply pages before taking them", `prefetchw()` on every
page the fill can take before the loop tests the first, so the misses
overlap.  The ring CPU's side (`skb_release_data`, 3.87 to 4.03 us) is
untouched.

## What it runs

[ab241.sh](ab241.sh).  A: sunrpc A70F (tardis2's, in `updates/`); B:
A70F with `eb86e77433932`, built with `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-241-prefetch`, sunrpc
`FEAD08D980F59D4267F27C2`, its 470 exports A70F's.  Swapped with
`swap-sunrpc.sh`, client 559, interleaved: READ passes
(`read-check.sh`) A B A B, each with 8 s of the server's profile from
the load's 25th second (us a READ by stage, the take's leaf on nfsd's
CPUs, `skb_release_data` on the rings); IOPS (`settled-iops.sh`,
nfs4k.sh at iodepth 96) A B A B with CPU a READ; the WRITE pass on B;
then A70F put back and the audit.

What would decide it: on B the take's leaf lower in both READ pairs
and nfsd's CPU a READ lower by about as much, READ passes in the
drives' spread, IOPS no lower, the WRITE pass at 77.6 or more, no new
warning.

## Results

READ passes, each with the server's profile (us a READ):

| arm | run | READ GB/s | drives a / b, GB/s each | server (nfsd, rings) | `svc_reply_recycle_take`, nfsd | `skb_release_data`, rings |
|---|---|---|---|---|---|---|
| A | `t2-r2077` | 82.95, PASS | 10.3 to 10.5 / 10.3 to 10.5 | 108.40 (70.42, 37.99) | 2.680 | 3.335 |
| B | `t2-r2078` | 81.12, PASS | 9.9 to 10.0 / 10.3 to 10.4 | 109.93 (70.84, 39.09) | 1.147 | 3.551 |
| A | `t2-r2079` | 78.47, FAIL | 10.0 to 10.1 / 9.8 to 9.9 | 114.11 (74.15, 39.96) | 2.831 | 3.622 |
| B | `t2-r2080` | 81.09, PASS | 10.0 to 10.1 / 10.2 to 10.4 | 110.67 (71.49, 39.17) | 1.126 | 3.623 |

IOPS (`settled-iops.sh`), CPU a READ:

| arm | run | M IOPS | server us | client us | p99 ms, ports a / b |
|---|---|---|---|---|---|
| A | `t2-r2081` | 4.54 | 10.85 | 9.52 | 2.80 / 2.80 |
| B | `t2-r2082` | 4.50 | 10.95 | 9.49 | 2.77 / 2.80 |
| A | `t2-r2083` | 4.54 | 10.85 | 9.41 | 2.70 / 2.74 |
| B | `t2-r2084` | 4.53 | 10.88 | 9.54 | 2.77 / 2.77 |

WRITE pass on B: `t2-r2085`, 79.04 GB/s, PASS, no drive stepped down,
no new kernel warning.
A70F put back at 01:53:36, `settled.sh audit rest` "the settled
setting".

## Conclusion

The prefetch does what it is for: `svc_reply_recycle_take` falls from
2.68 and 2.83 us a READ to 1.15 and 1.13, and sunrpc's stage on
nfsd's CPUs from 9.83 and 9.54 to 8.15 and 7.72, in both pairs.  Its
saving, about 1.6 us of nfsd's 70 to 74, is smaller than the spread
of nfsd's whole a READ from pass to pass (70.42 to 74.15 here), which
follows the drives' state: B's whole is 0.42 higher in the first pair
and 2.66 lower in the second.  READ passes on B 81.12 and 81.09, both
PASS; A's 82.95 and 78.47 are the drives' drift on the kept module.
IOPS do not move (4.50 and 4.53 M on B against 4.54 twice on A,
server CPU a READ within 0.1 us): one page a READ there.  WRITE pass
79.04.  The ring CPU's half (`skb_release_data`, 3.34 to 3.62) is as
it was.  Keeping FEAD in `updates/` is Mike's to decide; tardis2 runs
A70F until then.

**Kept (Mike, 2 December: "keep it"):** FEAD is in build 558's
`updates/` in place of A70F, loaded with `swap-sunrpc.sh` (no client
connected), `settled.sh audit rest` "the settled setting".
