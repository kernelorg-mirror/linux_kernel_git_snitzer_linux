# Round 248: a READ pass profiled on both hosts, the client first

## Why

Mike, 2 December: "do a new READ profile on both server and client to
pick next round.  But given how much the server has improved, it would
seem that the client is overdue to keep pace by reducing its cpu usage
per READ?"  Since round 239's profile, the server has gained
sunrpc FEAD (round 241's prefetch, -1.6 us) and GSO 256 KiB (round
247: -8.5 us on nfsd's CPUs and -6.2 on the rings').  It is now
about 68 k cycles a READ on nfsd's CPUs and 49 k on the rings' at
2.0 GHz, 59 us in all.  The client is 541 to 567 k cycles a READ at
3.6 GHz, about 150 us, of it 157 to 187 k in `idle=poll`'s loop
(rounds 245 to 247).

## What it runs

One READ pass, t2-r2109, through `xeu-rig/prof-read.sh` at the
settled setting: counted cycles on both hosts (round 245), the
client's stages by `161-client-cost/cstages.awk`, leaves and flame
graphs.  The client's largest costs are set against the client rounds
before (161, 186, 207 to 211, 226 to 228, 232 to 234) before a round
is proposed.
