# Handoff (26 November, 21:00; marks updated 27 November, 19:50): where READ stands

The goal (Mike): reliably READ 83 GB/s or more, WRITE 78 or more, 4 KiB
READ IOPS 4.0 M or more.  Every READ figure is framed against local fio
(104.58 GB/s from the drives) and iperf3 (98.31 on the wire), per
AGENTS.md.

## Where each mark stands

| mark | goal | now, on the settled setting | runs |
|---|---|---|---|
| READ pass | 83 GB/s | **81.54 and 82.90** with RFS off (settled since 27 November); 79.77 to 82.3 before | t2-r1768, r1770 (round 206); t2-r1741 to r1744, r1750, r1752, r1767, r1769 |
| WRITE pass | 78 GB/s | **78.73** with RFS off (met); 78.8 to 78.9 before | t2-r1771 (round 206); t2-r1718, r1731, r1738 |
| IOPS | 4.0 M | **4.34 to 4.46 M, mean 4.42** with RFS off (met, six runs); 3.81 to 4.04 M, mean 3.95, before | t2-r1764, r1766, r1772 to r1775 (round 206); t2-r1719 to r1723, r1732, r1733, r1739, r1740, r1763, r1765 |

**Since 27 November RFS is off (round 206, Mike: "yes, settle RFS off
in settled.sh").**  Round 204 found nfsd's 48 work CPUs full, 13 to 14%
of each in the NET_RX that RFS steered there with an IPI a hand-off,
the ring CPUs 12 to 14% busy.  Off, TCP's receive stays on the ring
CPUs (43 to 44% busy), the work CPUs are 91 to 93%, and a call's wait
in the server's socket falls from 377 to 493 us to 190 to 223: IOPS
4.34 and 4.42 M against 3.81 and 3.96 in turns, READ 81.54 and 82.90
GB/s against 79.77 and 81.66, WRITE 78.73, and the READ passes'
retransmits 1 and 1 against 348 and 1,307.  The account is
`FLAMEGRAPH/206-rfs-off-iops/README.md`.

Before RFS off, IOPS had not dropped since round 184.  On the settled EF5C stack with
nothing else on the hosts it reads 3.89 to 4.04 M, mean 3.95, sd 0.04
(12 runs, 24 and 26 November); the lower figures of 24 November were
older stacks, round 185's A/B of other budgets and traced runs.  4.04
and 4.08 (3767) are the top of that 1% spread, not a level since lost.
The account is "The spread from run to run" at the end of `IOPS.md`.

## The host (tardis2) and the client, as left

- Kernel build 550 (`7.3.3-16.hs.550.canary`), sunrpc **EF5C**
  (`EF5C4F276ACB7ADF5A4CCA3`, stack `/var/tmp/zc-run-logs/sunrpc-184-bvec/stackF`),
  nfsd 3B32.  Nothing changed in code today; every change is a setting.
- `settled.sh audit rest`: the settled setting.  No NFS client
  connected, nothing running.  Root volume 6.2 GB free.
- The branch is `kernel-7.3/canary`; Mike pushed it at `776d31d1dc937`
  as `kernel-7.3/canary-WIP7` for the stage 1 kernel (round 205), and
  the docs commits since are local.
- **RFS is off** (`settled.sh`'s `RFS_SETTLED` 0 since 27 November):
  no flow table, no RPS on any receive queue.
- **On the client:** its two NFS ports' RX rings are at 256 entries,
  set at boot by `/etc/udev/rules.d/99-zc-rx-ring.rules` (new today).
  **bpftrace 0.21.1 is installed** (new today, from the distribution's
  repos with `local-*` and `snitm-kernel` disabled, since those are
  unreachable; it brought python3-bcc and lldb), with
  `/root/zc-cack.bt` and `/root/zc-cack2.bt`.  No perf probe is left
  defined.

## Settled today (26 November), each with its WRITE and IOPS passes

| setting | from | to | round | why |
|---|---|---|---|---|
| `common.sh` `TWO_WSIZE`, `TWO_WINDOW` | 512 KiB, 10 | **256 KiB, 20** | 196 | WRITE 78.76 to 78.92 against 77.7 to 77.9; 1.56 bytes of memory a byte written against 1.60 |
| client RX rings (`settled.sh` `CLI_RX_RING`, audited) | 1024 | **256** | 199 | client CPU -17% a READ, client memory 2.75 bytes a byte read against 4.0; READ about 1 GB/s lower than at 1024 (Mike: "the correct way forward") |
| `net.ipv4.tcp_limit_output_bytes` | 256 KiB | **128 KiB** | 201 | the rings' CPUs 26 to 28% busy against 30 to 35%, rate unchanged (`settled-iops.sh` keeps its own 1 MiB) |
| RFS (`settled.sh` `RFS_SETTLED`), 27 November | 32768 | **0 (off)** | 206 | IOPS 4.34 and 4.42 M against 3.81 and 3.96; READ 81.54 and 82.90 against 79.77 and 81.66; WRITE 78.73; retransmits near nil |
| `sunrpc.svc_rtc_send_max` | 1.5 MiB | **1.25 MiB** | 201 | each socket's Send-Q halved (0.38 to 0.47 MB against 0.83 to 0.87), server memory 1.21 to 1.30 bytes a byte sent against 1.50, drives deeper (12.6 to 14.3 against 10.7), rate unchanged |

## The frame, now against round 198's (before today's settings)

| run | GB/s | DMA | server memory | a byte sent | cache fills | below TCP a socket | Send-Q a socket (not sent) | drives' reads in flight |
|---|---|---|---|---|---|---|---|---|
| local fio alone (contrast-c1) | 104.58 | 104.6 | 103.9 | | 106.3 | | | up to 64 |
| iperf3 `-Z` alone (contrast-c2) | (wire 98.31) | 98.3 | 97.6 | 0.99 | 7.0 | | | |
| t2-r1706 (round 198: 1024 rings, 256 KiB, 1.5 MiB) | 82.58 | 165.2 | 109.7 | 1.33 | 94.4 | 0.18 MB | 0.61 MB (0.35) | 11.8 |
| **t2-r1742 (settled now)** | **82.19** | **164.4** | **96.7** | **1.18** | **94.6** | **0.09 MB** | **0.35 MB (0.17)** | **13.2** |

Today's settings cut what the server's memory carries a byte sent from
1.33 to 1.18 and its rings' CPU by about a sixth, and the client's CPU
and memory by a sixth and a third, but the READ rate has not moved.

## The limit: each drive command slowed by the memory

Round 201, step 6 (`FLAMEGRAPH/201-tsq-128k/depth-fio.sh`), the same
drives read locally at the depth NFS gives them:

| | GB/s, all eight | each drive | in flight | each 256 KiB read | memory |
|---|---|---|---|---|---|
| fio, 14 deep | 100.39 | 12.5 | 13.5 | 0.280 ms | 11.7 GB/s |
| fio, 32 deep | 104.96 | 13.1 | 31.3 | 0.627 ms | 74.9 GB/s |
| NFS READ, t2-r1742 | 82.19 | 10.2 | 12.3 to 15.3 | 0.31 to 0.39 ms | 96.7 GB/s |

**The drives are not the limit and neither are the ports** (Mike: "for
the 30th time"): at NFS's depth a drive reads 12.5 GB/s alone and 10.2
under NFS, each command a quarter slower.  The memory follows what is
in flight against the 32 MiB system cache: fio 14 deep holds 28 MiB on
11.7 GB/s of memory; NFS holds about 26 MiB on the drives and 11 MB in
its sockets, about 37 MB, on 96.7.  The mesh (t2-r1742): the drives
write 82.4 GB/s into it, the NIC reads 85.1, and 64.9 of the memory's
97.6 GB/s of requests are the system cache's evictions, dead replies
written back (rounds 192 to 194).  The host cannot drop them
(`dc ivac` writes back, round 194): that is the E1's, X10.

## What has been tried, and what it says

| lever | round | outcome |
|---|---|---|
| the drives' depth apart from the send bound (three ways of counting) | 187 to 189 | dropped: 61.59, 75.76 GB/s; the depth follows the transmit rate |
| a host discard of sent lines (`dc ivac`) | 194 | writes back on this mesh, no saving |
| client RX rings 256 / 512 / 1024 | 199 | 512 reads as 1024 (82.69, 83.21) at 7% less client CPU; 256 is about 1 GB/s lower; 256 settled |
| `tcp_limit_output_bytes` 128 KiB | 201 | moves the wait into the socket; rings' CPU down; settled |
| send bound 1.25 MiB | 201 | halves the sockets' wait, drives deeper, rate unchanged; settled |
| send bound 1 MiB | 201 | 71.32 GB/s FAIL: starves the connections; stopped after one pair |
| the client's ACKs | 202 | 1.86 a READ at 256 and 1.64 at 512, nearly all the read's delayed ACK (more than one segment unacked), none a window update or empty: TCP's own, nothing to cut |
| where nfsd's time goes in IOPS (stages, socket waits, the work CPUs) | 203, 204 | the level follows a call's wait in the server's socket for its connection's pass on a full work CPU |
| RFS off | 206 | settled: IOPS +13%, READ and WRITE held |
| the TX idea, stage 0 (bytes the NIC has sent that TCP holds) | 205 | 0.09 to 0.16 MB a socket, 3 to 5 MB of the ~37 in flight, ACK 64 to 128 us after the completion |
| the server's qdisc, transmit queues, XPS | 07, 31, 32, 135 | not candidates again |
| the DRC for WRITEs | 100 | not to be weakened (Mike) |

Withdrawn today, in their READMEs: round 202 step 1's "20% of the
server's ACKs acknowledge nothing" (those are the READ calls the server
trace took as pure ACKs), and t2-r1750's client counts (its window ran
about 16 s).

## What is open

0. **Order of work (Mike, 27 November): round 205's stage 1 on the
   gitlab kernel first, then round 208 on the client:
   `nfs_fattr_init` and `nfs_pgheader_init` (0.41 us of the client's
   10.06 a READ), then `sch_direct_xmit` (0.11)**, from round 207's
   profile (the client is CPU-bound at 4.33 M IOPS with RFS off).  The
   plan is "What comes next" in `FLAMEGRAPH/207-client-profile/README.md`.
   **The TX idea, stage 1 (round 205)**: a reply's pages reused once the
   NIC has sent them (`sunrpc.svc_reply_tx_volatile`, default N; TCP
   resets rather than retransmit such data).  Four commits, built, not
   run; Mike is building the kernel from `kernel-7.3/canary-WIP7`.  The
   plan after the boot is in round 205's README: integrity with forced
   loss first, then the A/B.

1. **X10, the email to Xsight early next week (Mike, 26 November:
   "a succinct email ... that really focuses primarily on X10").**
   `xeu-rig/XSIGHT-FOLLOWUP.md`'s X10 is the raw record: questions 1
   to 6 (a NIC read that invalidates, a CPU discard, the system cache's
   policy for device traffic, the mixed-DMA ceiling, a drive read that
   invalidates, a device write when the cache is full of dirty lines)
   with their measurements, today's drive comparison among them.
   Nothing is decided for it; nothing goes to Xsight except through
   Mike.
2. **Bytes in flight under the cache, this side of the E1.**  About
   37 MB against 32 MiB.  The send bound cannot go lower (1 MiB
   starves); what remains is the replies' wait itself (the NIC drains
   at what the write-backs leave it) and the drives' share.  No
   candidate is queued.
3. **The client's rings at 512 instead of 256**, if the rate matters
   more than the client's CPU: 512 read as 1024 in round 199 and sends
   12% fewer ACKs a READ than 256 (round 202).  Mike settled 256.
4. **A larger TSO than 64 KiB** (the port's `tso_max_size`, xeu's):
   each 256 KiB reply leaves as four skbs or more, each paying the
   send path; whether the E1 can segment more is a question for
   Xsight, not yet written into X10.

## Where the accounts are

- Round 196 (`FLAMEGRAPH/196-write-writebacks/`): the 256 KiB WRITEs.
- Round 198 (`FLAMEGRAPH/198-read-profile/`): the READ pass profiled
  at 1024 rings; the drives "not the limit" correction.
- Round 199 (`FLAMEGRAPH/199-client-rings/`): IOPS check, the client's
  rings.
- Round 200 (`FLAMEGRAPH/200-read-profile-256/`): both hosts profiled
  at 256.
- Round 201 (`FLAMEGRAPH/201-tsq-128k/`): TSQ, the send bound, the
  drives' profile and the fio depth sweep.
- Round 202 (`FLAMEGRAPH/202-client-acks/`): the client's ACKs.
- Rounds 203 and 204 (`FLAMEGRAPH/203-iops-spread/`,
  `204-rx-pass-cpu/`): IOPS's spread, a READ's stages and waits, the
  work CPUs.
- Round 205 (`FLAMEGRAPH/205-tx-volatile/`): the TX idea, stages 0 and 1.
- Round 206 (`FLAMEGRAPH/206-rfs-off-iops/`): RFS off, settled.
- Round 207 (`FLAMEGRAPH/207-client-profile/`): the client's profile at
  4.33 M, and what comes next.

## Working notes for the next session

- **Run numbers:** the next free is t2-r1776.
- **perf samples overstate time on this host** two to three times
  against mpstat; read a profile's shares, or scale by mpstat busy.
- **`nfs:nfs_initiate_read` on the client can fire twice a READ RPC**
  (t2-r1750); take READs from the pass's rate.
- **An A/B script's exit trap and `settled.sh`:** do not edit
  `settled.sh` while a script's trap may run (round 201: the trap
  applied the old value and audited against the new), and an IOPS
  run's own restore can make the trap's audit read one item BAD for a
  moment; audit again before believing it.
- **A script that changes the client's rings** (round 199's
  `ab-rings*.sh`, `passes-rings.sh`) puts 1024 back on exit, as was
  settled when they ran: run again, they leave the client off the
  setting.  Round 202's put 256 back.
