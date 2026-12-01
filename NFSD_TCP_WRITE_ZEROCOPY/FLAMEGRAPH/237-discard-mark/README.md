# Round 237: the discard mark skipped until it is used

## Why

Round 236's profile of a READ pass on build 558 (t2-r2049): of 109.22
us of server CPU a READ, `svc_reply_tx_discard_mark` took 1.05 us on
nfsd's CPUs with `sunrpc.svc_reply_tx_discard` N.  558 carries round
205's RI prototype (the `DROP:` commits); the mark is called for every
reply and, with nothing to mark, walks each of a 256 KiB reply's 16
pages through `svc_reply_page_keepable()` and `PageChecked()` to clear
a mark nothing set.  Mike, 1 December: "yes, start round 237 for the
discard mark fix".

Looked up first: no round has measured or changed the mark's cost
with the switch off; round 205 built it and measured RI with it on.

## The change

`fbd95263895f8` ("DROP: SUNRPC: skip the discard mark until
svc_reply_tx_discard is set"), a DROP commit, since it changes the
prototype's own: a static key, enabled from the parameter's set op the
first time it is set to Y and never disabled, and the mark returns
before anything else while it is off.  Only sunrpc makes a socket read
once (`svc_tcp_tx_volatile()`, only while the parameter is Y as a
connection is accepted), so no page can carry the mark before the key
is on; once it is, the walk runs as before and a recycled page that
carries the mark still has it cleared.  First written with a bool set
at the first mark; Mike: "why use a bool rather than a jump_label?",
and the key costs nothing at all on a server that never sets it.  At
load (`modprobe sunrpc svc_reply_tx_discard=Y`) `parse_args()` runs
after `prepare_coming_module()` has registered the module's jump
entries, so the key is patched as usual.

## What it runs

[ab237.sh](ab237.sh): A, 558's sunrpc source (HEAD's `net/sunrpc` is
`origin/kernel-7.3/hs-7.3.7-18.canary`'s, no difference) built with
`build-sunrpc.sh` (4CA9; an external build never has the kernel's own
85BF); B, the same with the change (A70F); exports the same, so each
goes into `updates/` alone with `swap-sunrpc.sh`.  A B A B, each a
READ pass at `RUNTIME=55` with 8 s of the server's profile from the
load's 25th second (round 236's step): us a READ by stage and the
mark's leaf.  Then on B the WRITE pass, the READ pass and one IOPS
run, and the server put back on its own sunrpc until Mike decides.

What decides it: the mark gone from B's profile and nfsd's us a READ
down by about 1 at A's level, with the WRITE pass at 77.6 or more, the
READ pass at 81.0 (or its rerun band, as the drives allow; the rate is
theirs, not the CPU's) and IOPS at 4.5 M or so, as on 558 today.

## Results

| arm | run | READ GB/s | drives a / b, GB/s each | server us a READ (nfsd, rings) | mark, us a READ |
|---|---|---|---|---|---|
| A (4CA9) | `t2-r2050` | 81.00, PASS | 10.2 to 10.4 / 10.0 to 10.1 | 110.81 (71.90, 38.91) | 0.903 |
| B (A70F) | `t2-r2051` | 81.19, PASS | 9.9 to 10.0 / 10.3 to 10.5 | 110.01 (71.19, 38.83) | about 0.002 (6 samples on the stack, against 2233 in A) |
| A (4CA9) | `t2-r2052` | 79.90, FAIL (A, the base) | 10.1 to 10.2 / 9.8 to 10.0 | 111.29 (72.15, 39.14) | 0.912 (2230 samples on the stack) |
