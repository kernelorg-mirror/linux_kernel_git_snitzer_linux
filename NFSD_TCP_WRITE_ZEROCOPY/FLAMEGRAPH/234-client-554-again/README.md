# Round 234: the client back on 554, against today's drives

## Why

Rounds 232 and 233: on client build 559 the READ pass reads a mean
79.90 GB/s over eight passes (one at 81.0 or more) against 554's 81.75
over seven on 30 November, while the client's profile shows no new
outlier and its CPU a READ does not follow the rate.  The drives'
state may have moved between the two days as well as the client.
Mike, 1 December: "reboot the client into 554 (with its updates/ which
should already be in place) and run 2 regular READ passes and 2
profile passes".

The client boots 554 (`7.3.3-16.hs.554.canary.el9.x86_64`) once
(`grub2-reboot`; 559 stays its default).  554's `updates/` is empty,
as when it was settled (round 213) and when t2-r2006 to r2012 ran: its
own NFS client stack.  `settled.sh` holds the client to 559, so the
runs pass `EXP_CLI_KERNEL=7.3.3-16.hs.554.canary.el9.x86_64`.

## What it runs

Round 232's `read232.sh` twice, then round 233's `cprof233.sh` (two
READ passes with the client's profile, as t2-r2030 and r2031), each
with that `EXP_CLI_KERNEL`.

## What would decide it

- 554 reads about 80 today too: the drives' state moved, and 559 is
  cleared.
- 554 reads 81.5 or more: 559 costs READs, and the 554 profiles are
  the like-for-like reference for 559's.

## Results

The client came back on 554 at 18:41 (sunrpc `4DC92C60011BA8F7805BA28`,
554's own, `updates/` empty); both ports answer; the audit at rest with
`EXP_CLI_KERNEL` read the settled setting.

| run | client | READ GB/s | drives a / b, GB/s each | client busy |
|---|---|---|---|---|
| `t2-r2032` | 554 | **79.29**, FAIL | 9.9 to 10.0 / 10.0 to 10.1 | 62.5% |
| `t2-r2033` | 554 | **79.85**, FAIL | 9.9 to 10.0 / 10.0 to 10.2 | 62.9% |
