# Round 260: a READ pass profiled, the server's costs, to pick next round

## Why

Mike, 3 December: "ok, run a READ pass with profiling on server to
determine next round".  Since round 257's profile (t2-r2179) the client
runs round 259's stack (H259: READs and WRITEs batched, a batch's pages
without a reference), which changes nothing on the server.  The server
is as in rounds 248 and 257: sunrpc FEAD, kmod-xsight Release 18 (GSO
256 KiB), no trims, every flow placed (round 256).

## What it runs

`xeu-rig/prof-read.sh` `2189`: one READ pass, counted cycles on both
hosts (round 245), the server by stage, leaf and flame graph (nfsd's
CPUs and the rings), set beside round 257's.  The client's profile is
taken too, as the script does, but the round is read for the server.
Before a round is proposed, earlier rounds are searched for it
(AGENTS.md), and the proposal says what they found.  The pass's rate is
the mesh's luck of the pass (round 256): the profile is read for CPU a
READ.

## Results
