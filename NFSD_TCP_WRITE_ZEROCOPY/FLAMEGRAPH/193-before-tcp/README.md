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
