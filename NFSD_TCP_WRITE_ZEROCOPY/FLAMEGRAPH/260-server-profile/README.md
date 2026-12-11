# Round 260: a READ pass profiled, the server's costs, to pick next round

## Why

Mike, 3 December: "ok, run a READ pass with profiling on server to
determine next round".  Since round 257's profile (t2-r2179) the client
runs round 259's stack (H259: READs and WRITEs batched, a batch's pages
without a reference), which changes nothing on the server.  The server
is as in rounds 248 and 257: sunrpc FEAD, kmod-xsight Release 18 (GSO
256 KiB), no trims, every flow placed (round 256).

## What it runs

`xeu-rig/prof-read.sh` `2189`: one READ pass, counted cycles on both
hosts (round 245), the server by stage, leaf and flame graph (nfsd's
CPUs and the rings), set beside round 257's.  The client's profile is
taken too, as the script does, but the round is read for the server.
Before a round is proposed, earlier rounds are searched for it
(AGENTS.md), and the proposal says what they found.  The pass's rate is
the mesh's luck of the pass (round 256): the profile is read for CPU a
READ.

## Results

**t2-r2189 (3 December, 02:28 to 02:35): PASS, 84.32 GB/s**, drives
10.5 to 10.6 GB/s each, no new kernel warning.  The profile against
perf stat: nfsd CPUs 47.33 + 22.15 = 69.48 / 69.62 k cycles a READ,
rings 39.58 + 12.15 = 51.73 / 51.71; client 535.32 / 535.18.

**The best READ pass on record**, above t2-r2111's 83.84 and
t2-r2179's 83.83 (every `read check` line in `/var/tmp/zc-run-logs`).
Nothing a READ takes changed since round 257 (the client's new stack,
round 259, batches WRITEs; the server is the same, 43.46 us a READ
against 43.15), and 0.48 GB/s is inside a pass's luck on the mesh
(round 256): every drive read 10.5 to 10.6 GB/s.

| CPU a READ, staged | round 257 (t2-r2179) | round 260 (t2-r2189) |
|---|---|---|
| server, nfsd CPUs + rings | 43.15 us (23.77 + 19.37) | 43.46 us (23.67 + 19.79) |
| server, the idle loop (hard interrupts on idle CPUs, round 246) | 17.4 us | 17.2 us (nfsd 11.1, rings 6.1) |
| client | 90.94 us | 86.93 us (round 258's references gone) |

The server's stages: TCP/IP send 8.01 us, xeu 5.42, sunrpc 4.28, block
NVMe iomap 3.46, softirq (other) 3.29, skb and page free 3.13, TCP/IP
receive 3.02, RPC receive 2.69, nfsd READ and XDR 2.53, TCP ACK 1.92.
The leaves: on nfsd's CPUs `skb_splice_from_iter` 1.02,
`finish_task_switch` 0.78, `xeu_tx_tso` 0.57, `_raw_spin_unlock_irq`
0.57, `svc_reply_recycle_take` 0.45; on the rings `handle_softirqs`
2.63 (self), `xeu_tx_poll` 1.45, `skb_release_data` 1.44,
`_raw_spin_unlock_irqrestore` 1.23, `queue_work_on` 0.77,
`__pskb_trim_head` 0.72, `xeu_tx_tso` 0.66, `tcp_wfree` 0.54.

## Candidates, each looked up

| candidate | us a READ | earlier rounds |
|---|---|---|
| **the interrupts, placed: a pseudo-NMI boot's profile** | idle loop 17.2, plus `handle_softirqs` 2.63 and the unmasks (`_raw_spin_unlock_irq*`) 1.8 | 246: the idle loop is hard interrupts charged at the unmask (NVMe completions and IPIs on nfsd's CPUs, NAPI's deferral timer on the rings); which costs what "needs a pseudo-NMI boot", as 48 and 61 (WRITEs, build 507) |
| **`__pskb_trim_head`, rings** | 0.72 (and its share of `skb_release_data`) | none: absent at 64 KiB GSO (t2-r2078), 0.67 to 0.72 in every profile since round 244's 256 KiB (t2-r2102, r2109, r2179, r2189).  TCP trims the acknowledged head of a TSO skb an ACK covers only part of (`tcp_tso_acked()`), more often with 256 KiB skbs |
| the reply page crossing CPUs (`skb_release_data` 1.44, `svc_reply_recycle_take` 0.45) | about 1.9 | 240: "what would reach it is the page never crossing CPUs (the recycle stack fed by the CPU that frees, without the shrink)"; 241 prefetched instead (kept); not tried |
| `queue_work_on` on the rings | 0.77 | 104, 105, 111, 112, 155, 184, 186, 244: the wake of the send's worker; 184's loop takes up to four calls a pass |
| TCP/IP send, xeu TX | 8.0, 5.4 | 104 to 192, 205, 243: worked over; 243's GSO 256 KiB the last gain |
| auth, fh and export borrows | 1.0, 0.8 | 110 to 122, 150, 175 to 177, 185: the borrows themselves |

READs are not limited by the server's CPU (the mesh, round 256); a
saving here buys IOPS and headroom, not READ rate.
