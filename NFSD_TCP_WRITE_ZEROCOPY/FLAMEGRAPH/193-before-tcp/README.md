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
