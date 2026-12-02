# Round 242: a READ pass profiled on FEAD, to pick the next round

## Why

Mike, 2 December: "run a READ pass with profiling on FEAD, pick next
round".  Round 241 kept sunrpc FEAD (A70F with the recycle take's
prefetch).  Rounds 240 and 241 worked the reply page's two halves;
this profile is to choose what to work on next, from both hosts.

## What it runs

Round 236's [prof236.sh](../236-read-profile-558/prof236.sh)
unchanged: one READ pass at `RUNTIME=55`, 8 s of `perf record -a -g`
at 999 Hz on the server and the client at once, stages, leaves and
flame graphs for each.  Round 238: the pass's rate is the drives'
state at the time, so the profile is read for CPU a READ, against
round 239's t2-r2067 (A70F: server 108.95 us a READ, client 105.73).

Before a candidate is proposed, earlier rounds are searched for it
(AGENTS.md), and the proposal says what they found.

## Results

**t2-r2086 (2 December, 02:06 to 02:12): 80.13 GB/s, FAIL** (80.0 to
80.99 is the rerun band), drives a and b 9.9 to 10.0 GB/s each, their
slow state.  The one new kernel warning is the management port's
driver, not the NFS path: `xemi_tx_poll ... exceeded budget in poll`
(`net/core/netpoll.c:151`, `xsl_emi`) as netconsole sent lines after
the run, as in rounds 106 and 184.

Server 112.28 us a READ (nfsd's CPUs 72.74, the rings 39.54) against
t2-r2067's 108.95 on A70F with the drives fast; client 105.43 against
105.73.  Against t2-r2067, leaves that moved by more than 0.2 us:

| leaf | t2-r2067 | t2-r2086 | |
|---|---|---|---|
| `svc_reply_recycle_take`, nfsd | 3.303 | 1.054 | round 241 |
| `skb_splice_from_iter`, nfsd | 2.526 | 2.274 | -0.25 |
| `skb_release_data`, rings | 3.921 | 3.573 | -0.35 |
| `handle_softirqs`, rings | 4.077 | 4.610 | +0.53 |
| `xeu_tx_poll`, rings | 2.319 | 2.570 | +0.25 |

No new stage or leaf on either host.  sunrpc's stage on nfsd's CPUs is
8.14 us (9.89 on A70F), as round 241 found.

## The next round

Round 239's table still holds for what is left: the client's
`memcpy` (36.7 us, the client not the limit), the splice (rounds 106,
165, 172, 205), the reply page's free on the rings (rounds 104, 240).
What no round has tried is the size of the reply's skbs.  TCP/IP send
is the largest stage (32.26 us, 22.49 of it on nfsd's CPUs), and with
the NIC driver (11.23), the ACKs (3.20) and the free on the rings
(7.02) much of it is paid once an skb: allocation, `__tcp_transmit_skb`,
the qdisc's lock, `xeu_tx_tso`, the completion, `skb_release_data`.

Both ports have `tso_max_size` 65536: xeu sets `tso_max_segs` 256
(`netif_set_tso_max_segs`) but never `netif_set_tso_max_size`, so the
kernel's legacy 64 KiB stands, and a 256 KiB reply goes out as at
least four skbs.  xeu builds each segment's descriptors itself
(`xeu_tx_tso`: a header template, the segment's buffers, TSO first and
last marks, the last segment's length), and its buffer length field is
20 bits, so nothing seen in it is bound to 64 KiB.

Looked up first: round 09 raised the server's GRO limits for WRITEs
(nothing larger arrived: the client's own TSO is 64 KiB); round 41
named the client's TSO size for WRITEs as Mike's to decide.  Nothing
on the server's TSO size for READ replies (`grep -rli
'tso_max\|gso_ipv4_max_size\|big tcp'`: rounds 09, 11, 41, all
receive).

Proposed round 243: xeu with `netif_set_tso_max_size()` (256 KiB, as
`XEU_MAX_TSO_SEGS` times the MTU's MSS allows), reloaded (round 205
reloaded xeu twice with both ports answering), and the ports'
`gso_max_size` and `gso_ipv4_max_size` raised to 128 and 256 KiB in
`settled.sh` as an A/B arm.  Above 64 KiB IPv4 is BIG TCP (the IP
header's total length 0), so the first step is integrity: whether the
E1 writes each segment's IP length itself or copies the template's, a
READ run with fio's verify at each size, before any A/B.  Then READ
passes with profiles and IOPS interleaved against 64 KiB, and the
WRITE pass (an xeu change).  What would decide it: server CPU a READ
lower in every pair, READ and IOPS held, WRITE at 77.6.
