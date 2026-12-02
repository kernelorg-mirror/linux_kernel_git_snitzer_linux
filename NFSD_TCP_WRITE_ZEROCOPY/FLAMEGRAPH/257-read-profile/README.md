# Round 257: a READ pass profiled, to pick the next round

## Why

Mike, 2 December: "run a READ pass with profiling, pick next round".
Since round 248's profile (t2-r2109) the client runs round 255's stack
(H255: O_DIRECT READs batched into one header by RPC, NOWAIT READs from
a bvec batched too), and the rig trims nothing and places every flow
(round 256).  The server is as in round 248: sunrpc FEAD, kmod-xsight
Release 18 (GSO 256 KiB).

## What it runs

`xeu-rig/prof-read.sh` `2179`: one READ pass, counted cycles on both
hosts (round 245), stages, leaves and flame graphs.  The client's stages
now with batching; the server's against round 248's.  Before a round
is proposed, earlier rounds are searched for it (AGENTS.md), and the
proposal says what they found.  The pass's rate is the mesh's luck of
the pass (round 256): the profile is read for CPU a READ.

## Results
