# Round 239: a READ pass profiled on A70F, to pick the next round

## Why

Mike, 1 December, late: "run a READ pass with profiling on A70F, pick
next round".  Round 237 kept sunrpc A70F (the RI prototype's discard
mark skipped by a static key); round 236's profile on 558's own sunrpc
(t2-r2049) found the mark and nothing else new.  This one is to choose
what to work on next, from both hosts' profiles.

## What it runs

Round 236's [prof236.sh](../236-read-profile-558/prof236.sh)
unchanged: one READ pass at `RUNTIME=55`, 8 s of `perf record -a -g`
at 999 Hz on the server and the client at once, stages, leaves and
flame graphs for each.  Round 238: a pass's rate is the drives' state
at the time, so the profile is read for CPU a READ, not the rate.

Before a candidate is proposed, earlier rounds are searched for it
(AGENTS.md), and the proposal says what they found.
