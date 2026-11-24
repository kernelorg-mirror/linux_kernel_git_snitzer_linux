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
