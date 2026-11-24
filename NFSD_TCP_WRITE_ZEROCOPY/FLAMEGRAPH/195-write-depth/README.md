# Round 195: the WRITE pass over 78

Mike, 24 November: "start a round on the WRITE pass getting over 78".
The WRITE pass (`xeu-rig/write-check.sh`) has read 77.67 to 77.99 GB/s
in the last twelve passes, 78.07 once (t2-r1328), with each drive at
9.7 to 9.8 GB/s and `/sys/block` 98% busy.  Local fio writes 81.6 GB/s
on the same eight drives (1 MiB, 4 jobs at iodepth 32 a drive, round
56), and round 98 found 81 GB/s the drives' ceiling with nothing above
it.  So the pass is about 4% under what the drives take.  Round 98 also
found `/sys/block`'s busy figure misleading (a requeued request counts
twice): what counts is how deep each drive runs and whether it ever
runs dry.

## Step 1: the WRITE pass framed

[wframe.sh](wframe.sh) `<n>`: one `write-check.sh` at the settled
setting on EF5C, and from the load's 4th and 5th seconds: every half
second each drive's writes in flight and nfsd's threads by state
(running, in I/O wait, idle), 5 s of the mesh's memory and cache fills,
ten samples of the server sockets' Recv-Q (received, not yet read by
nfsd).  Against the client's 16 jobs a port at iodepth 16 of 8 MiB
(4,096 WRITE RPCs of 512 KiB a port in flight at most) and the loan
budget's 64 loaned 1 MiB WRITEs: which of them sets the drives' depth.
t2-r1630.

## t2-r1630: the drives run ~10 deep and sit empty 4% of the time

24 November, 23:11 to 23:13, EF5C at the settled setting.  **78.02
GB/s, PASS**, no drive stepped down, no new kernel warning, "the
settled setting" after.

| | t2-r1630 | beside |
|---|---|---|
| drives | 9.7 GB/s each, `/sys/block` 98% busy | 81.6 GB/s with local fio, 1 MiB x 4 jobs x iodepth 32 a drive (round 56) |
| drives' writes in flight | **9.7 on average** (8.7 to 10.7 by drive, at most 15 to 19); **under 8 in a third of the samples, at 0 in 4%** | local fio: 128 1 MiB writes queued a drive |
| nfsd's 512 threads | 11 running, **45 in I/O wait**, 457 idle | |
| memory, a byte written | 124.2 GB/s, 1.59 | |
| cache fills | 90.6 GB/s | |
| sockets' Recv-Q | 0.13 MB a socket | the held receive buffer, 512 KiB |

- **nfsd is not short of threads, and it reads what arrives at once**
  (457 idle; 0.13 MB unread a socket).  About 45 WRITEs are on the
  drives at a time, 5.6 a drive, each 512 KiB in two 256 KiB commands:
  the 9.7 in flight.
- **The loan window allows 10 a drive** (`svc_tcp_rx_target_window`,
  `TWO_WINDOW` 10), and a drive averages 5.6, so the window is not
  reached on average.  But it is per export, and a record held by its
  drive's window waits unread on its connection: the 16 connections a
  port are shared by the port's four mounts (one server address), so
  the WRITEs behind it, for the other three drives, wait too.  That is
  one way a drive runs dry while the client has hundreds of WRITEs
  queued for it.
- **A drive at 0 in 4% of the samples is about the gap**: 78.02 against
  81.6 is 4.4%.

## Next: what empties a drive

Candidates, each an A/B of WRITE passes framed as t2-r1630 (drives'
depth and time at 0, the region's peak beside the rate, as AGENTS.md
asks of anything that holds pages longer):

1. **The window's head-of-line wait**: `SRV_ALIAS=1` mounts each drive
   from its own server address, so each has its own 16 connections and
   a held record blocks only its own drive.  Four times the
   connections, each with its held receive buffer.
2. **The window itself**: 10 against 14.  Round 99 found 14 0.5% faster
   on 54 MiB held against 48, so it grows the region's footprint.
3. **Counting first**: how often and how long a record waits on its
   target's window, and on which connections, before either.

## Step 2: counting the window's waits (Mike: "yes, count the window waits first")

The receive budget's stats already count them: `target_paused` 7.47 M
against 140.5 M records admitted since the boot, about 5%
(`/sys/module/sunrpc/parameters/svc_tcp_rx_budget_stats`).
[window.bt](window.bt) times them: a refused `svc_tcp_rx_target_admit()`
(compiled `.isra.0`, so only its return value is read) pauses a record
unread on its connection; the connection is the one the thread is
receiving from (`svc_tcp_recvfrom()`'s `rq_xprt`, or the rtc work's
`svc_rtc_recv_step()`).  A pause runs from its first refusal to the
connection's next admission, and the bytes received and unread on the
connection when it begins are the WRITEs held behind it, for its own
drive and the other three.  Also the window's wakes.

`BT=window.bt wframe.sh <n>`: the framed WRITE pass of step 1, with
the trace from the load's 5th second for 8 s and the budget's stats
before and after it.  t2-r1631.
