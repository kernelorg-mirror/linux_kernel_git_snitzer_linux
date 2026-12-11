# Round 204: which CPU the receive pass runs on, and what shares it

Mike, 27 November: "find which CPU the receive pass runs on and what
shares it".  Round 203's step 2 found the IOPS level follows the wait
of a call in the server's socket before a receive pass reads it (360
to 450 us of a 680 to 810 us round trip), with nfsd's CPUs 8 to 55
97% busy in every run.

A connection's receive pass is its rtc work item (`svc_rtc_work()` or
`svc_rtc_work_alt()`, running `svc_rtc_pass()`), placed on one of
`svc_rtc_cpus` (8 to 55) by `svc_rtc_place()`.  One pass runs the
connection's completions (each reply encoded), then up to
`SVC_RTC_RECV_BUDGET` (four) receives, each call processed by
`svc_rtc_fast()`, then its sends, and kicks itself again if more is
left.  Each drive queue's interrupt has one CPU (nvme0q1 on CPU 1,
nvme0q13 on 14, and so on), so a READ's completion interrupt is on the
CPU that submitted it; RFS steers a connection's frames to the CPU that
last sent on it, the work CPU.

## The runs

[iops-cpu.sh](iops-cpu.sh) `1759 1760`: round 203's IOPS run
(`settled-iops.sh run nfs4k.sh <n>:96`), with `/proc/interrupts` and
`/proc/softirqs` read at the load's seconds 5 and 15 and the client's
mountstats over the same 10 s (untraced), nfs4k.sh's mpstat (8 to 18),
and [cpu-pass.bt](cpu-pass.bt) from second 19 for 5 s: on each CPU,
the passes' wait from their queueing (`workqueue_queue_work`) to
`svc_rtc_pass()`, the pass's length and its parts, and the NET_RX and
BLOCK softirq and hard IRQ time.  [cpu-read.sh](cpu-read.sh) reads a
run.  The parts nest: hard IRQs can fall inside a pass or a softirq.

## The result: the work CPU is full, and a pass waits for the other connection's

27 November 15:17 to 15:24, the settled setting before and after each
run, no new kernel warning.  fio 3.67 and 3.66 M IOPS, low for the
trace's 5 s; untraced, the client saw 3.90 and 3.95 M READs a second
at a round trip of 800 and 786 us.

Untraced:

| | t2-r1759 | t2-r1760 |
|---|---|---|
| work CPUs 8 to 55 busy (sys, soft) | 97.5% (77.7, 19.8) | 98.4% (78.6, 19.8) |
| other CPUs busy (sys, soft) | 12.3% (0.2, 11.7) | 14.0% (0.3, 13.5) |
| drive interrupts a second, all on the work CPUs | 1.29 M | 1.31 M |
| NET_RX softirqs a second on the work CPUs (others) | 2.07 M (1.23 M) | 2.13 M (1.23 M) |
| other interrupts on the work CPUs (the RFS IPIs) | 2.08 M | 2.14 M |

Traced, mean over the 48 work CPUs (range):

| | t2-r1759 | t2-r1760 |
|---|---|---|
| connections a CPU | 2.0 (2 to 2) | 2.0 (2 to 2) |
| passes on other CPUs | 0 | 0 |
| passes queued from the work CPU itself | 100% | 100% |
| passes a CPU | 13.4 (12.6 to 15.1) k/s | 14.1 (13.3 to 14.8) k/s |
| calls taken a pass / replies a pass | 4.0 / 4.0 | 4.0 / 4.0 |
| a pass | 64.8 (55.6 to 69.0) us | 65.1 (62.2 to 69.1) us |
| wait from queueing to the pass | 71.8 (61.9 to 93.5) us | 72.0 (67.8 to 94.0) us |
| passes, % of the CPU | 86.5 | 91.8 |
| in them: calls processed (`svc_rtc_fast()`) | 44.1 | 46.8 |
| in them: sends (`svc_rtc_drain_sends()`) | 14.3 | 15.2 |
| in them: receive step (`svc_rtc_recv_step()`) | 6.3 | 6.8 |
| in them: completions (`svc_rtc_process_resume()`) | 3.8 | 4.1 |
| in them: the rest | 18.0 | 18.9 |
| NET_RX softirq, % of the CPU | 12.9 | 13.8 |
| hard IRQs, % of the CPU | 6.1 | 6.4 |

The wait's histogram (t2-r1760): 1.03 M between 64 and 128 us, 2.25 M
between 128 and 256, 60 k between 256 and 512, and 28 k below 64; 433
negative (a queueing time left from an earlier work) are left out.

- **Each receive pass runs on its connection's work CPU, one of 8 to
  55, two connections to a CPU**, and never elsewhere; every queueing
  of a pass is from that CPU itself (its own kick, or the RFS-steered
  receive there).
- **What shares the CPU:** the other connection's passes; both
  connections' TCP receive (NET_RX, 13 to 14%, each frame handed over
  from a ring CPU with an IPI, about 43 k a second a CPU); and the
  drive completions of the READs the CPU submitted (6%, 27 k interrupts
  a second a CPU).  Nothing else of note: no BLOCK softirq (the
  completions are handled in the interrupt), RCU, SCHED and TIMER under
  6 k a second all told.
- **Every pass takes its whole budget**, four calls and four replies,
  in 65 us, so a connection is always left with calls in its socket
  and kicks itself again.  Its next pass waits about 72 us, the length
  of the other connection's pass: the two take turns on a full CPU.  A
  call waits several such turns in the socket (round 203: 170 to 250
  READs a socket at about 4 a pass).
- **Of a pass, the calls' processing is half** (decode, the READ's
  lookups and its submit); the sends 15%, the receive step 7%, the
  completions 4%, and 18 to 19% is the pass's own work outside those
  functions (the completions' list walk and its loop, the kicks).

So the level is set by the work CPUs' time: the 48 are full, and a
call is read when its connection's turn comes.  A faster run (round
203's t2-r1757) is one where the same CPUs got through their turns
sooner.  What would free them is in the table: the NET_RX share and
its IPIs, the 18% of a pass outside its parts, the sends.  Earlier
rounds on these (RFS and RPS in rounds 104 and 105, the receive budget
in round 184, the send path in 201) are to be read before anything is
proposed.
