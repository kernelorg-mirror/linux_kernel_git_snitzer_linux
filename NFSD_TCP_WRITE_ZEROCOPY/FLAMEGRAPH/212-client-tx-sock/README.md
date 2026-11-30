# Round 212: the client's transmit queue and socket locks, by path

Mike, 28 November: "yes, do step 1 from t2-r1871's profile for both
locks, so you can pick between them".  Round 211 left two of the
client's kworker locks untried: the NIC transmit queue's lock in
`sch_direct_xmit` (0.11 us a READ) and the socket's in `release_sock`
(0.20 us).  No new run: [locks212.sh](locks212.sh) splits round 210's
client profile (t2-r1871, `/dev/shm/zc-c161-1871.data` on the client,
one sample 0.0289 us a READ) by the path that took each lock, the
process and the leaf, across every process (an ACK or a softirq can run
in any).  The client's modules have been swapped since, so perf reads
the modules that ran from `/root/zc-ckern/updates-b44504fc86054/`
through a `--symfs` (`/dev/shm/symfs212`), with `--no-inline`.

## The transmit queue's lock: 0.118 us a READ

| path | process | leaf | us a READ |
|---|---|---|---|
| an RPC's send (`xs_tcp_send_request`) | kworker | `_raw_spin_lock` | 0.098 |
| the same | kworker | the contended slowpath | 0.004 |
| `__dev_queue_xmit` from `ip_output`, no TCP caller seen | kworker | `_raw_spin_lock` | 0.008 |
| sends from the receive path (`tcp_v4_rcv`, ACKs among them) | kworker, fio, idle | `_raw_spin_lock` | 0.006 |

## The socket's lock: 0.278 us a READ

| path | process | leaf | us a READ |
|---|---|---|---|
| `release_sock` after `tcp_recvmsg` (the receiving kworker) | kworker | `_raw_spin_lock_bh` | 0.204 |
| `release_sock` after an RPC's send | kworker | `_raw_spin_lock_bh` | 0.036 |
| `lock_sock` for an RPC's send | kworker | the contended slowpath | 0.013 |
| `lock_sock` for `tcp_recvmsg` | kworker | the contended slowpath | 0.001 |
| `tcp_v4_rcv`'s `bh_lock_sock` (the softirq) | kworker, fio, idle | `_raw_spin_lock` | 0.009 |

## What it says

- **Neither lock is waited for.**  96% of the transmit queue's samples
  and 94% of the socket's are on the uncontended path, the locked
  instruction itself: what they cost is the lock's cache line coming
  from the CPU that last wrote it, not a holder.
- **The transmit queue's line is moved by the sends, not the ACKs.**
  The ACKs and other receive-driven sends are 0.006 us.  A transport's
  sends come from the CPUs of the jobs that round-robin onto it (about
  six), and the socket keeps one transmit queue while it has packets in
  flight, so the queue's lock line goes from sender to sender.
- **The socket's line is lost inside each `tcp_recvmsg()`.**  The
  receiving kworker's `lock_sock` costs 0.002 us and its `release_sock`
  0.204: between the two, another CPU wrote the lock's line.  The
  softirq does that when it takes `bh_lock_sock` to deliver a packet
  (to the socket's backlog while the kworker owns it), and the senders
  do it with `lock_sock`.  That the softirq is on another CPU at all
  means the receiving kworker often runs elsewhere than the receive
  interrupt; not yet measured.
- **The cost is one line move per `tcp_recvmsg()`.**  `xs_read_stream()`
  calls it more than once a reply (the record marker, the header, the
  data), so it is paid several times a READ.

## The candidates

1. **The socket's lock: read more per hold.**  Read replies under one
   `lock_sock` hold, as `->read_sock` does (the series' server side
   receives its records that way): one line move for many replies
   instead of several a reply.  The ceiling is most of the 0.204 us,
   about 2% of the client's 9.73 us a READ.  A change to
   `xs_read_stream()`'s receive, the larger of the two.
2. **The socket's lock: keep the receiving kworker on the interrupt's
   CPU.**  Measure first where it runs against the CPU of its socket's
   receive queue.  If they differ, the softirq's backlog writes move
   the line, and placing the work with the interrupt removes that
   share without new code in the receive path.
3. **The transmit queue's lock: fewer sending CPUs a transport.**  The
   only way to keep the line still is fewer CPUs sending on a socket,
   which is what the per-CPU choice did and lost (round 211, part 1:
   41% of IOPS to imbalance).  The ceiling is 0.098 us, about 1%.  Not
   recommended on its own.

## Candidate 2: where the receiving kworker runs (29 November, 00:01 to 00:05)

Mike: "yes, do 2 first then 1".  [rx-place.sh](rx-place.sh) ran
[rx-place.bt](rx-place.bt) for 4 s of one IOPS run (t2-r1884, 4.15 M
IOPS with the probes on, not a result): for each of the 96 sunrpc
sockets, the CPUs `xs_data_ready()` ran on (its packets' arrival, or
a backlog processed in `release_sock()`) and the CPUs `tcp_recvmsg()`
read it on.

| measure | t2-r1884 |
|---|---|
| reads on the CPU of the socket's last arrival | 46.42 M of 50.91 M, **91.2%** |
| a socket's arrivals on its top CPU | 93.3% (6.35 M arrivals) |
| `tcp_recvmsg()` calls a READ | about 3.1 |
| `xs_data_ready()` calls a READ | about 0.38: one wakeup reads about 2.6 replies |

**The receiving kworker already runs on its socket's interrupt CPU**
(xprtiod at scope `cpu`, strict, is queued from the softirq), so the
softirq is not what moves the socket lock's line, and there is nothing
to place.  What moves it are the senders: an RPC's send takes
`lock_sock()` and `release_sock()` on the CPU of the job that sends,
about six of them a socket.  Candidate 2 is closed.

It sharpens candidate 1: 3.1 lock and release pairs a READ (the
record marker, the header, the data, and the `-EAGAIN` that ends a
wakeup) against 0.38 for one hold a wakeup, an eighth as many lines
for a sender to have taken, and as many fewer of `tcp_recvmsg()`'s
fixed costs.

## Candidate 1: the client reads its stream with ->read_sock (29 November)

`b171560bd0e01` "SUNRPC: Receive a TCP stream's replies with
->read_sock": a TCP transport without TLS reads under one
`lock_sock()` hold for every 64 KiB, `->read_sock`'s actor running the
record parser over each skb's part of the stream, its receive
primitives copying from that skb with `skb_copy_datagram_iter()` in
place of `recvmsg()`.  TLS and AF_LOCAL transports keep `recvmsg()`.
The server side's model is Chuck Lever's `9ff18ea6ff217` "SUNRPC:
Receive RPC records with ->read_sock": urgent data closes the
connection, and the end of the stream shuts the socket down as
`recvmsg()` returning 0 did.  checkpatch clean but for the file's own
alignment; built on the client with `cbuild136.sh` in
`/root/zc-ckern/HR` (sunrpc `F238951205CC4D86160F24B`, 8 notes as
always).

**Its data first** ([verify-rs.sh](verify-rs.sh)): fio with crc32c
checksums over an export of its own, mounted as the rig mounts.  4 KiB
random writes, 4.00 GiB, read back and checked; 256 KiB, 8.00 GiB; then
both read again at iodepth 64, 4.00 and 8.00 GiB: no error, no new
kernel warning.  (The first run of it read fio's terse output wrong
and counted the module swaps' KUnit symbol lines as warnings; it now
keeps fio's JSON and reports the bytes.)

**The A/B** ([ab-rs.sh](ab-rs.sh), 00:12 to 00:30):

| run | arm | IOPS | p99 ms a / b | client us a READ | server us a READ |
|---|---|---|---|---|---|
| `t2-r1885` | B | 4.32 M | 3.56 / 2.80 | 9.89 | 11.56 |
| `t2-r1886` | R | 4.42 M | 2.74 / 2.74 | 9.56 | 11.73 |
| `t2-r1887` | B | 4.57 M | 2.61 / 2.80 | 9.56 | 11.06 |
| `t2-r1888` | R | 4.53 M | 2.70 / 2.74 | 9.54 | 11.02 |
| mean | B | 4.45 M | | 9.73 | |
| mean | R | 4.48 M (+0.7%) | | 9.55 | |
| `t2-r1889` | R, profiled | 4.37 M | 2.80 / 2.74 | 9.78 | 11.72 |

Within B's own spread (4.32 to 4.57 M).  The profile against round
210's (t2-r1871), each made while its own modules were loaded:

| kworker leaf, us a READ | t2-r1871 B | t2-r1889 R |
|---|---|---|
| `_raw_spin_lock_bh` (the socket's lock) | 0.246 | 0.040 |
| `lock_sock_nested` | 0.138 | 0.058 |
| the copy | 0.104 | 0.145 |
| `_raw_spin_lock` | 0.902 | **1.094** |
| all the client's CPU a READ | 10.15 | 9.85 |

The socket's lock fell by 0.29 us a READ, as meant, and
`_raw_spin_lock` rose by 0.19.  By caller (perf given a kallsyms
without the modules' lines, so that it names the modules' frames from
the `.ko` files that ran: given today's kallsyms it had named R's
sunrpc with the installed one's symbols), the rise is
`xs_read_stream()`'s `queue_lock`: 1284 samples to 7430.  The actor is
given one skb at a time and a reply often spans two, and each piece
looked its request up again under `queue_lock`, pinned it, and took
`queue_lock` again to record its length and unpin it.  `recvmsg()` read
across skbs, so a reply was most often one piece.

`1da5adfe9811c` "SUNRPC: Keep a reply's request pinned for the rest of
a read_sock hold" keeps the pinned request from one piece to the next
and lets it go when the hold ends, so a pin never outlives a hold.
Built in `/root/zc-ckern/HP` (sunrpc `8E284BB677DDAC0704EB87E`).
[ab-rs2.sh](ab-rs2.sh): its data checked as above, then B P B P and a
profile on P.

**P's data** checked clean (4.00, 8.00, 4.00 and 8.00 GiB, no error,
no new kernel warning), then **its A/B** (00:34 to 00:54):

| run | arm | IOPS | p99 ms a / b | client us a READ | server us a READ |
|---|---|---|---|---|---|
| `t2-r1890` | B | 4.51 M | 2.80 / 2.74 | 9.69 | 11.07 |
| `t2-r1891` | P | 4.34 M | 2.77 / 2.74 | 9.73 | 11.80 |
| `t2-r1892` | B | 4.52 M | 2.64 / 2.80 | 9.66 | 11.04 |
| `t2-r1893` | P | 4.48 M | 2.80 / 2.83 | 9.75 | 11.14 |
| mean | B | 4.52 M | | 9.68 | |
| mean | P | 4.41 M (-2.3%) | | 9.74 | |
| `t2-r1894` | P, profiled | 4.43 M | 2.80 / 2.77 | 9.75 | 11.41 |

**The pin changed nothing**: `xs_read_stream()`'s `queue_lock` has
7148 samples in t2-r1894 against R's 7430.  What moved is where one
cache miss is paid.  In t2-r1871 (B) `xprt_lookup_rqst` (0.098 us a
READ), `xprt_complete_rqst` (0.052) and `xprt_pin_rqst` (0.030) are
among the kworkers' 60 largest leaves; in t2-r1894 none of them is (the
60th is 0.016).  The lock and the lookups together are about 0.22 us a
READ in both: the miss on the request lookup's lines is taken at the
lock instruction instead of inside the lookup, and nothing was added.
So `1da5adfe9811c` is to be dropped.

What `->read_sock` itself does, then: the socket's lock 0.384 us a
READ in t2-r1871 against 0.095 to 0.098 in t2-r1889 and r1894, and
all the client's CPU 10.15 us a READ in the first against 9.85 in
both of the others, about 0.3 us (3%).  The A/Bs cannot see it: B
alone read 4.32 to 4.57 M, and the two builds read +0.7% and -2.3%
against it, their client CPU a READ 9.55 against 9.73 and 9.74
against 9.68.

## What the queue_lock rise is: the copy's stores (29 November, 01:00 to 01:40)

Mike: "Keep b171560bd0e01 for now, but revisit how to address the
additional locking that 1da5adfe9811c was meant to.  Since your
analysis was wrong, do better."  `1da5adfe9811c` is dropped from the
branch (the tip before is `.pre-drop-pin`).  **Both explanations above
were wrong**: that the senders move the socket lock's line ("What it
says", and candidate 2's "the senders move it"), and that the request
lookup's miss moved to the lock.  The second came from the profile
script's leaf tables, which name a swapped-in sunrpc's frames from
the installed `sunrpc.ko`, so their sunrpc leaves for R and P are
wrong; their kernel leaves, and the caller splits made with each
run's own modules, stand.  Measured instead:

1. **How often** ([c2c-rs.sh](c2c-rs.sh), [qlock.bt](qlock.bt), 4 s
   of kprobe counts, t2-r1895 B and r1896 R): `xprt_lookup_rqst` 1.111
   and 1.154 a reply, `xprt_pin_rqst` 1.096 and 1.137,
   `xprt_unpin_rqst` 2.096 and 2.137 (`xprt_transmit` pins and unpins
   too), `tcp_recvmsg` 3.06 and 0, `tcp_read_sock` 0 and 0.140 (a hold
   reads about seven replies).  The same count of acquisitions, so
   each costs more: about 17 ns on B and 90 on R.
2. **Not the line.**  `perf c2c` cannot see it: Intel's load-latency
   sampling almost never samples a locked `cmpxchg` (23 of 35 k HITM
   samples locked), and the HITMs overall are the same on both (35.2 k,
   35.6 k).  [qprev.sh](qprev.sh) and [qprev.bt](qprev.bt) (t2-r1897
   B, r1898 R) record each transport's last probed `queue_lock` user:
   at a receive-side lookup it ran on the same CPU 88.4% of the time
   on B and 88.3% on R, at a completion 91.4% and 93.0%, mostly the
   previous reply's completion and this reply's lookup, 256 ns to 1 us
   before.  The line is as local on R as on B.
3. **The call site.**  Of R's `queue_lock` samples in
   `xs_read_stream()`, the lookup's acquisition (line 715) has 523, as
   on B (533); the completion's (line 726, right after
   `xs_read_stream_request()` copies the reply) has 6636, against B's
   535.  On B, `release_sock()` at the end of `tcp_recvmsg()` has 5164
   samples after the data (`xs_read_bvec()`), 1594 after the head
   (`xs_read_kvec()`) and 303 after the record marker.

**So the cost is the copy's stores, paid at the next locked
instruction.**  The copy writes 4 KiB, 64 lines, into fio's buffers,
which the CPU does not hold.  The stores retire into the store buffer
at once, and an x86 locked instruction waits for every store before it
to complete.  On B that is `release_sock()`'s `spin_lock_bh()` at the
end of the data's `recvmsg()` (0.149 us a READ, of the 0.204 that
round 211 and this README called the socket's lock); on R it is the
completion's `queue_lock`, the first locked instruction after the
copy.  Nothing was added to `queue_lock`, and no pinning could take it
away.  What `->read_sock` saves is the lock and release pairs
themselves, about 0.3 us a READ in the profiles' totals.

What remains is the copy's write cost, about 0.15 us a READ of stall
and 0.1 in the copy.  The IOPS runs' fio does not read the data, so
the destination lines are fetched only to be written.  A copy with
non-temporal stores would not fetch them; whether a locked
instruction still waits for such stores to drain on this CPU is to be
measured, not assumed.

## Option 1 sized, option 2 built, and the client lost to it (29 November, 01:20 to 01:40)

Mike: "yes, try 1 first then 2".  **1, the drain put where it overlaps,
was not built**: [ntstore/ntstore.c](ntstore/ntstore.c) on the idle
client (CPU 10; 34 the same within a few ns), a 4 KiB `rep movsb` into
a cold block, then work that takes no lock, then `lock xadd`: with 26
or 33 ns of work the lock still waits 418 and 414 ns (433 with none),
with 236 ns 216, and only about 500 ns of work hides it, while the
total (copy, work and lock) stays 512 to 583 ns.  The stall moves into
whatever runs next, and the receive path's next locked instruction
(the next reply's lookup, a reference) comes within tens of ns.  The
kernel's `__memcpy_flushcache()` loop (4x8 `movnti`) costs 154 ns to
issue and leaves the lock 165 ns, 332 ns in all against `rep movsb`'s
531 (AVX-512 non-temporal stores: 56 and 251, 322); an `sfence` before
the lock changes nothing.

**2 is `8fd042f80ad60`** ("SUNRPC: Copy a TCP reply's pages with
non-temporal stores on x86-64"), built as `/root/zc-ckern/HN` (sunrpc
`1303B973D2B489418777FF0`).  [ab-nt.sh](ab-nt.sh) swapped it in at
01:29:22 for verify-rs.sh, and within 40 s the client stopped
answering (fio: "Timeout, server 10.20.12.106 not responding"; no
ping, no ssh).  There is no console log of the client: netconsole runs
from tardis2 to the client, not back.  **The cause, from the code**:
`skb_seq_read()` returns the rest of the current block (the head or a
whole frag), not clipped to the end given to `skb_prepare_seq_read()`,
and the copy wrote all of it, past the end of the reply's bvec array
into pages that are not the request's.  `ef517c6196926` ("SUNRPC: Clip
a non-temporal reply copy to the bytes requested") clips each block,
releases the read's mapping and fails a short copy; it has been
neither built nor run.  The A/B (t2-r1899 to r1903) did not run.  The
client needs a power reset (Mike); its `updates/` stack is unchanged
(HC), and the swap to HN was not persistent, so it boots on HC.

## The non-temporal copy with its fix: no gain, 0.3 us a READ more (29 November, 01:39 to 01:57)

After the client's power reset (it came back on HC, at the settled
setting, with no record of the crash), HN was rebuilt with
`ef517c6196926` (sunrpc `B2231C62110DCC942DC1FA7`; the logs of the run
that took the client down are kept with the suffix `.crash-0129`).
verify-rs.sh passed on it: 4 KiB and 256 KiB random writes verified
(4.00 and 8.00 GiB), both read back verified (4.00 and 8.00 GiB), no
error and no new kernel warning.  Then [ab-nt.sh](ab-nt.sh), R against N
at 4 KiB random READs, iodepth 96:

| run | arm | IOPS | client busy | server us a READ | client us a READ |
|---|---|---|---|---|---|
| t2-r1899 | R | 4.48 M | 88% | 11.14 | 9.43 |
| t2-r1900 | N | 4.48 M | 91% | 11.43 | 9.75 |
| t2-r1901 | R | 4.45 M | 88% | 11.65 | 9.49 |
| t2-r1902 | N | 4.51 M | 92% | 11.35 | 9.79 |
| t2-r1903 | N, profiled | 4.36 M | 90% | 11.45 | 9.91 |

The same rate within the noise (4.465 against 4.495 M), and about 0.3 us
more client CPU a READ on N (9.46 against 9.77), the two runs of each
arm agreeing.  The profile (t2-r1903, kworker leaves, against R's
t2-r1889) says why: `_raw_spin_lock` did not fall (1.094 us a READ on
R, 1.211 on N), and the copy grew, `memcpy` 0.375 and `_copy_to_iter`
0.071 on R against `__memcpy_flushcache` 0.640 and `memcpy` 0.198 on N.
With N's own modules, `_raw_spin_lock`'s largest caller is still the
completion's acquisition right after the copy
(`xs_read_stream.constprop.0+0x1af`, 10821 of 256677 kworker samples).

So **the locked instruction waits for non-temporal stores too, and
under load longer than ntstore.c's idle 165 ns**: a write-combining
store is done only once it reaches memory, so the fetch it avoids is
traded for a write it waits on, while the `movnti` loop costs more to
issue than `rep movsb`.  The stall is the copy's stores, however they
are made; only a copy that is not made, or not waited on by this CPU,
removes it.  8fd042f80ad60 and ef517c6196926 are not worth keeping.

**Dropped (Mike, 29 November: "yes, drop 8fd042f80ad60 and
ef517c6196926 but save them in patches/client/dropped/ and then rebase
commit history so they are simply dropped").**  The two commits are
off the branch, and the kernel source is as it was before them (the
tip before is `kernel-7.3/canary.pre-drop-nt`); the SHAs above name
the patches in `patches/client/dropped/`,
`0002-SUNRPC-Copy-a-TCP-reply-s-pages-with-non-temporal-st.patch` and
`0003-SUNRPC-Clip-a-non-temporal-reply-copy-to-the-bytes-r.patch`.
Built on the client as `/root/zc-ckern/HN`, never installed.

## `->read_sock` dropped too (29 November)

Mike asked whether `b171560bd0e01` is worth keeping, given the analysis
above that was wrong.  Corrected, what it removes is the socket's lock
and release pairs (`lock_sock_nested` and `_raw_spin_lock_bh`, 0.384 us
a READ on B against 0.098 on R, t2-r1871 and r1889), while the copy's
store stall it seemed to remove only moved to the completion's
`queue_lock` (`_raw_spin_lock` 0.902 to 1.094): about 0.1 us a READ net
in the profile.  The runs: client CPU a READ 9.89, 9.56, 9.69 and 9.66
on B (t2-r1885, r1887, r1890, r1892) against 9.56, 9.54, 9.43 and 9.49
on R (t2-r1886, r1888, r1899, r1901), about 0.2 us, inside the spread
between sessions (the pin's build, R's cost, read 9.73 and 9.75), and
IOPS the same (4.48 M on B, 4.47 on R).  For a second TCP receive path
beside `recvmsg()`, no gain shown.  Mike: "just drop b171560bd0e01 to
patches/client/dropped/ too and rebase so that it isn't in the commit
history".  It is off the branch (the tip before is
`kernel-7.3/canary.pre-drop-rs`), the kernel source is as it was before
it, and the SHA above names
`patches/client/dropped/0004-SUNRPC-Receive-a-TCP-stream-s-replies-with-read_sock.patch`.
0002 and 0003 apply on top of it.  The client's `updates/` never held
it (HR, HP and HN were built, none installed).
