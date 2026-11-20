# Round 171: the server and the client profiled on build 545

Mike, 20 November: "profile the client and server to see what next
round should be", "using IOPS method".

Round 170 put both hosts on build 545 (server on its own modules,
client with the tip's 17 in `updates/`): 3.47 M IOPS at 14.20 µs of
the server's CPU and 10.65 µs of the client's a READ (`t2-r1282`).
This round profiles that setting, as rounds 160, 161 and 165 did:

- `t2-r1283`: the server, round 165's `profile-net.sh` (round 160's
  stage table, then the network by path);
- `t2-r1284`: the client, round 161's `profile-client.sh`.

Each is one `settled-iops.sh` run of `nfs4k.sh` at iodepth 96, with
8 s of `perf record -a -g` at 999 Hz from the load's eighth second.
They run one after the other (`profile-both.sh`), so that neither
host's perf is in the other's figure.
