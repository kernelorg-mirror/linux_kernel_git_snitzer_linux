# Round 193: the ~185 us before a reply reaches TCP

Mike, 24 November: "start round 193 tracing the 185 us before TCP",
after round 192 (`../192-nic-dram/README.md`): a reply is 248 us old
when the NIC is handed its skb, and the NIC reads about 40% of its
data from DRAM, the replies that outlive the cache's ~360 us
turnover.  Rounds 190 and 191 account for about 60 us of the 248 in
TCP and below it; the rest, about 185 us, is before the reply's
sendmsg and was never measured.

## The pass

A connection's work item (`svc_rtc_pass()`) runs its completions
first (`svc_rtc_run_completions()`: each READ's completion processed
and its reply encoded and queued), then up to four receives
(`svc_rtc_recv_step()`, each of which may submit a new READ), and
only then drains the send FIFO (`svc_rtc_drain_sends()`), at most 8
replies a batch (`SVC_RTC_SEND_BUDGET`).  Replies past the budget wait
for the next pass (`budget_exhausted`, 60% of passes in round 185).

## The trace

[before-tcp.bt](before-tcp.bt), every rtc READ by its rqstp:

| stage | from | to |
|---|---|---|
| wake | `svc_rtc_complete()`, the drive's completion | the start of the pass that processes it |
| pick | the pass's start | `svc_rtc_process_resume()`: its completion processed |
| encode | `svc_rtc_process_resume()` | `svc_rtc_after_process()`: its reply queued |
| fifo | `svc_rtc_after_process()` | `svc_tcp_sendto_batch()` (or `svc_tcp_sendto()`) with it |

A completion that came while a pass was running counts from the
completion to its processing (`in_pass`).  Per pass: its start to
`svc_rtc_drain_sends()`, the receives taken, each batch's replies.

[before-tcp.sh](before-tcp.sh) `<n>`: one READ pass with round 186's
`frame.sh`, the trace from the load's 27th second for 8 s.  On EF5C
at the settled setting: t2-r1628.

## t2-r1628: 30 us before TCP, not 185

24 November, 22:27 to 22:32, EF5C at the settled setting.  **82.04
GB/s, PASS**, no new kernel warning, "the settled setting" after.
Frame: DMA 164.1 GB/s, memory 105.5 GB/s (1.29 a byte), cache fills
94.2, below TCP 0.15 MB, Send-Q 0.57, not sent 0.32 a socket, the
drives 11.6 reads in flight.

| stage | mean | spread | READs |
|---|---|---|---|
| **completion to sendmsg** | **30 us** | 8 to 64 us for 94% | 2.53 M |
| wake: completion to the pass's start | 9 us | 2 to 32 | 2.23 M |
| pick: the pass's start to processing | 4 us | 2 to 16 | 2.24 M |
| or, completed while a pass ran: to processing | 16 us | 4 to 32 | 0.55 M |
| encode | 2 us | 1 to 4 | 2.64 M |
| fifo: queued to the batch that sends it | 11 us | 2 to 64 | 2.51 M |

- A pass takes 17 us from its start to its drain (4.58 M passes, 3.13
  M receive steps in 8 s).
- Batches are small: 1 reply in 84%, 2 in 14%, 3 or more in 2%.

**So round 192's "about 185 us before TCP" is wrong.**  It was the
248 us age at xmit less round 190's ~60 us in TCP and IP, and a
reply's whole time from the drive's completion to sendmsg is 30.
With round 190's 57 us unsent in TCP and 8 through IP and the qdisc,
a reply would be about 95 us old at xmit, not 248.  Either round
192's completion stamps are on the wrong pages (a page sent without
being stamped by its own READ carries an earlier READ's stamp, and
reads older), or a wait between sendmsg and xmit is missed by round
190's sampling.

## The cross-check (t2-r1629)

[age-check.bt](age-check.bt) is round 192's `age.bt` with each
reply's pages also stamped at its `svc_tcp_sendto_batch()`, from the
reply's `rq_res` (the first four replies of a batch).  At xmit an
skb's frag then gives both its age from the drive's completion and
its time from its reply's sendmsg, and at the send the age of the
reply's first page from the completion.  If the age at send is about
30 us, the completion stamps are right and about 200 us lies between
sendmsg and xmit; if it is about 220, the stamps are wrong.
`BT=age-check.bt before-tcp.sh 1629`.

## t2-r1629: the stamps are right; ~200 us is between sendmsg and xmit

24 November, 22:33 to 22:38, EF5C at the settled setting.  **81.23
GB/s, PASS**, no new kernel warning, "the settled setting" after.
Frame: DMA 162.5 GB/s, memory 110.5 GB/s (1.36 a byte), cache fills
94.4, below TCP 0.18 MB, Send-Q 0.69, **not sent 0.38 MB a socket**,
the drives 11.0 reads in flight.

| | mean | spread | samples |
|---|---|---|---|
| age at the reply's sendmsg | 78 us | 8 to 128 us for 94%; 0.5 to 4 ms for 4.6% | 2.49 M |
| **sendmsg to xmit** | **197 us** | 64 to 512 us for 85% | 4.83 M |
| age at xmit | 300 us | 128 to 512 for 77% | 4.81 M |
| age at transmit completion | 357 us | 256 to 512 for 58% | 4.64 M |

The completion stamps are right: at the send a reply's first page is
mostly 8 to 128 us old, as round 193's trace has a READ from its
completion to its sendmsg (30 us on average; nearly none over 256 us).
The 4.6% at 0.5 to 4 ms are not seen there, so they are likely pages
whose first stamp is not their own READ's, and they lift this mean
from about 35 to 78.

**The time is between sendmsg and xmit, about 200 us.**  Little's law
on the frame says so too: 0.38 MB not sent and 0.18 below TCP a
socket, at 2.54 GB/s a socket, wait about 150 and 70 us.  Round 190's
"57 us unsent in TCP" (`../190-tx-wait/`) was its sampling: one send
a socket at a time, started at a `tcp_push()` and ended when an skb
reached that send's end, under-sampled the longer waits.  Its other
stages stand.

So a reply's data, from the drive's write to the NIC's read:

| where | about |
|---|---|
| completion to sendmsg (round 193) | 30 us |
| unsent in TCP, held by TSQ | 150 us |
| below TCP to xmit | some of below TCP's 70 |
| in the NIC's queue to its read (round 191) | up to 66 us |
| **in all** | **about 250 to 300 us**, against the cache's ~360 us turnover |

The wait is TCP's unsent backlog, held by TSQ until the NIC's queue
drains, and the NIC's queue drains at what the drives' writes leave
the NIC's reads (round 191).
