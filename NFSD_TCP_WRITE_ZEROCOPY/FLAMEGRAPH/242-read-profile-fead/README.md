# Round 242: a READ pass profiled on FEAD, to pick the next round

## Why

Mike, 2 December: "run a READ pass with profiling on FEAD, pick next
round".  Round 241 kept sunrpc FEAD (A70F with the recycle take's
prefetch).  Rounds 240 and 241 worked the reply page's two halves;
this profile is to choose what to work on next, from both hosts.

## What it runs

Round 236's [prof236.sh](../236-read-profile-558/prof236.sh)
unchanged: one READ pass at `RUNTIME=55`, 8 s of `perf record -a -g`
at 999 Hz on the server and the client at once, stages, leaves and
flame graphs for each.  Round 238: the pass's rate is the drives'
state at the time, so the profile is read for CPU a READ, against
round 239's t2-r2067 (A70F: server 108.95 us a READ, client 105.73).

Before a candidate is proposed, earlier rounds are searched for it
(AGENTS.md), and the proposal says what they found.

## Results
