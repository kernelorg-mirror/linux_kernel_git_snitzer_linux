# Round 186: the READ pass profiled on both hosts

Mike, 24 November: "please profile the READ pass on both the server
and client to see if there is any apparent thing to improve on for the
next round.  But I'd like to ensure that IOPS stays at or above 4.0 M,
and would really like to get WRITE up to reliably over 78GB/s.  So we
still have more work in general, reliable performance of: READ 83 GB/s
or more, WRITE 78 GB/s or more, READ IOPS 4.0 M IOPS or more".

Where each stands on EF5C (round 184): READ pass 82.55 GB/s
(t2-r1601), WRITE pass 77.81 (t2-r1600), IOPS 3.93 to 4.04 M
(t2-r1602 to r1606).

[readprof-both.sh](readprof-both.sh): two READ passes at `RUNTIME=55`,
each host profiled in its own (not passes of record): t2-r1616 with
twoport's `PROFILE=1` on the server, t2-r1617 with 8 s of `perf
record` on the client from the load's 25th second, charged to stages
by round 161's `cstages.awk`.  sunrpc EF5C, nfsd 3B32.

## The two profiled passes (24 November, 19:24 to 19:34)

| run | profiled | GB/s | each drive | busiest drive | rings a / b | nfsd's CPUs | client |
|---|---|---|---|---|---|---|---|
| t2-r1616 | server | 82.57 | 10.2 to 10.4 | 100% | 22 / 24% | 26% | 79% |
| t2-r1617 | client | 82.27 | 10.2 to 10.4 | 100% | 22 / 24% | 26% | 79% |

Both PASS, no new kernel warning, settled after.

**The server is not the limit.**  On the rings' CPUs `default_idle_call`
is 22% of cycles and on nfsd's 14%; what runs is TX completion on the
rings (`tcp_wfree` 4.4%, `_raw_spin_unlock_irqrestore` 6.5%, the
qdisc lock 2.8%) and on nfsd's CPUs context switches
(`finish_task_switch` 5.5%), `queue_work_on` 1.4%, the reply recycle
1.1%.

**The client spends 126 us of CPU a 256 KiB READ** (2.50 M READs in
8 s, 313 k a second), 102 of them in kworkers: TCP/IP receive 66.6,
the NFS client 24.6, mlx5 12.2.  **`memcpy` is 51.9 us a READ, 41% of
it**: the copy from the received skbs into fio's registered buffers,
about 5 GB/s a core, a copy from DRAM; 35% and 33% of every CPU's
cycles on the two nodes, so not a far-node copy.  The client's ports
have 48 channels of 1024 RX entries; at 82 GB/s the data cannot wait
in the LLC's DDIO ways until it is copied.  Then `nfs_page_create`
and `nfs_page_create_from_page` (5.3 us a READ, in the submitter), the
NFS page group's locks and `nfs_direct_read_completion` (3.1).  The
client's kworkers take 26.3 CPUs and fio 5.9 of 48, the clocks at 3600
MHz: it has room.

**The drives' queues run shallow.**  The READ pass keeps 16 jobs 16
deep at 1 MiB (4 READs of 256 KiB each), yet round 181's sampled pass
(t2-r1531) held 2.1 to 2.6 reads in flight a drive on average, against
round 104's local fio, one reader a drive 16 deep at 1 MiB (64
commands of 256 KiB), at 13 GB/s a drive.  What holds the depth down
is to be measured: the send bound (`svc_rtc_send_max` 1.5 MiB a
connection, which counts a parked READ's reply from its submit) is the
first suspect.  Round 106 found that 2 MiB spills the replies waiting
for the NIC past the 32 MiB L3 (t2-r855, 76.12 GB/s against 79.03 at
1.5 MiB), so the bound guards the cache.

Next: [frame.sh](frame.sh), t2-r1618, an unprofiled READ pass framed
with round 106's columns (mesh memory and cache fills, the sockets'
queues) and every drive's reads in flight each second.

## t2-r1618: the READ pass framed (24 November, 19:39 to 19:42)

**82.28 GB/s**, PASS, no new kernel warning, settled after.

| run | drives GB/s | wire GB/s | DMA GB/s | memory GB/s | memory a byte sent | cache fills GB/s | below TCP a socket | Send-Q a socket |
|---|---|---|---|---|---|---|---|---|
| `contrast-c1`, local fio alone | 104.58 | 0 | 104.6 | 103.9 | | 106.3 | | |
| `contrast-c2`, iperf3 `-Z` alone | 0 | 98.31 | 98.3 | 97.6 | 0.99 | 7.0 | | |
| `contrast-c6`, both, fio capped at 70 | 70.00 | 67.59 | 137.6 | 140.8 | | | | |
| `t2-r815`, NFS settled (round 104) | 73.02 | 73.02 | 146.0 | 116.5 | 1.60 | 85.3 | | |
| `t2-r854`, NFS at the 1.5 MiB bound (round 106) | 79.03 | 79.03 | 158.1 | 78.0 | 0.99 | 90.5 | 0.09 MB | 0.40 MB |
| **`t2-r1618`, NFS on EF5C** | **82.28** | **82.28** | **164.6** | **107.9** | **1.31** | **94.4** | **0.18 MB** | **0.64 MB** (0.36 not sent) |

The two devices together move 164.6 GB/s of DMA on 107.9 GB/s of
memory: some 57 GB/s of the NIC's reads come from the cache where the
drives' writes landed.  Memory's mixed ceiling is about 140 GB/s
(c6), so memory is not the wall yet; 1.31 bytes a byte sent at 140
would allow about 107 GB/s.

**The drives' depth, every second of the load (inflight.tsv): 11.7
reads in flight a drive on average** (10.2 to 13.7 by drive, 8 to 18
by second), not round 181's 2.3, which averaged in its idle seconds.
At 10.3 GB/s and 11.7 commands of 256 KiB each read takes about 300
us.  Local fio reached 13 GB/s a drive at up to 64 commands.

**The send bound is full, split about evenly.**  32 connections at
1.5 MiB promise 48 MiB at once: the drives hold about 8 x 11.7 x 256
KiB = 24 MiB of it in flight and the sockets about 32 x (0.64 + 0.18)
= 26 MB of replies.  The bound counts a READ from its submit, so the
drives' depth and TCP's backlog share one budget, and raising it grows
both: round 106's 2 MiB spilled the backlog past the L3.

## What the next rounds could take on

Toward READ 83 GB/s or more, reliably (82.27 to 82.57 in this round;
82.21 to 82.55 since round 181):

1. **The drives' depth apart from the replies' backlog.**  Count
   against the send bound only the replies whose READ has completed
   (what the cache has to hold), and bound the READs on the drives
   apart, by a count of parked READs a connection or a device, set to
   let each drive run 20 or more deep.  The backlog TCP holds stays
   where round 106 put it; the drives get the depth local fio had.  It
   moves `svc_rtc_queue_reply()`'s promise (round 184's
   `321a5acb13cb9`) and the park's promise, so the svc_rtc suite's
   send-bound cases change with it, and the WRITE pass (WRITEs do not
   park) and IOPS (4 KiB READs, the bound far off) are checked.
2. **The client's copy** (41% of its 126 us a READ): not the limit at
   82 GB/s, with 16 of its 48 CPUs to spare, but the largest single
   cost on either host.  Fewer, smaller RX rings or channels on the
   client's mlx5 ports (48 x 1024 now) could keep more of the data in
   the LLC until the kworker copies it; a setting on the client,
   measured by `memcpy` a READ.

Toward WRITE 78 GB/s or more, reliably (77.67 to 77.99 in the last
twelve passes, 78.07 once, t2-r1328): every pass has each drive at 9.7
to 9.8 GB/s and 98% busy, and local fio writes 81.6 on all eight
(round 56), so it is the drives' feed again; the same depth sampling
on a WRITE pass (the loan budget, 8198 pages for 64 WRITEs, and the
client's 16 x 16 x 8 MiB) is the first step.

IOPS (4.0 M or more): EF5C reads 3.93 to 4.04 at 12.1 to 12.4 us of
the server's CPU a READ; neither of the above touches the 4 KiB path
but the bound's change, which the IOPS runs would check.

Whether the client's copy could be removed rather than made cheaper
(RDMA, the client's NIC placing the data, ConnectX-7's NVMe/TCP
offload reused for NFS) is set out as a possible research project in
`../../NVIDIA_DDP_RPC_NFS.md` (Mike, 24 November: "add a new
NVIDIA_DDP_RPC_NFS.md that covers all of this as a potential future
research project").
