# Round 261: `__pskb_trim_head` on the rings

## Why

Mike, 3 December: "yes, start round 261 for __pskb_trim_head", from
round 260's profile (t2-r2189).  `__pskb_trim_head` costs the rings
0.67 to 0.72 us a READ in every profile since round 244 (256 KiB TSO,
round 243) and is absent from round 241's at 64 KiB (t2-r2078).  No
round has looked at it.

When an ACK covers only part of a TSO skb on the retransmit queue,
`tcp_clean_rtx_queue()` calls `tcp_tso_acked()`, which trims the
acknowledged head off it (`tcp_trim_head()`): `__pskb_trim_head()`
drops a reference on each frag wholly acknowledged
(`skb_frag_unref()`, the reply's pages) and shifts the rest down.
Before that, `tcp_trim_head()` unclones the skb if it is still cloned
(`skb_unclone_keeptruesize()` → `pskb_expand_head()`: a new head, the
frag table copied and a reference taken on every page): the NIC holds
the transmit clone until its completion, 66 to 87 us after the send
(round 191), and an ACK can come first.  A 256 KiB skb is acknowledged
in parts more often than a 64 KiB one.

What earlier rounds say about the ACKs: round 202, the client's ACKs
are TCP's own (1.86 a READ, nearly all its read's delayed ACK), and
fewer of them would open the server's window later; none is waste.  So
the ACKs stay; the question is the trim.

**What the trim's cost may be.**  Its page drops are reply pages last
touched on nfsd's CPU, so its leaf may be where round 240's "page
crossing CPUs" cost now lands: skipping the trim would move those
drops to `skb_release_data`, not remove them.  An unclone, if
frequent, is a cost of its own that a trim later (after the
completion) would not pay.

## Step 1: count (no code)

[`trim261.sh`](trim261.sh) `2190`: a READ pass with
[`trim261.bt`](trim261.bt) for 8 s from the load's 25th second: a READ,
TSO skbs sent (`xeu_tx_tso`), ACKs that clean the queue
(`tcp_clean_rtx_queue`), trims (`tcp_trim_head`), the bytes each trims
and the skb's length and frags, how many were still cloned, and
`pskb_expand_head` calls.  The probes cost the rings some CPU in the
window, so the pass's rate is recorded, not judged.

**What would decide step 2:** if many trims find the skb cloned (an
unclone each), a trim deferred until the clone is released could save
the copy; if they are mostly page drops, the trim only moves them and
the round ends with the account.

## Results
