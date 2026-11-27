# Round 207: what limits IOPS on the client now

Mike, 27 November: "profile the client to see what limits IOPS now".
With RFS off (round 206) IOPS reads 4.34 to 4.46 M, mean 4.42, the
server's work CPUs 88 to 93% busy and the client 90 to 91%, its busiest
CPU 96 to 99%.  Round 161 profiled the client at 3.47 M (t2-r1232,
11.48 us of CPU a READ by mpstat): network 32%, the sunrpc client 31%,
scheduler and workqueue 15%, the NFS client 13%, fio's side 9%; by
command the kworkers (rpciod, xprtiod) 71%, fio 23%.

## Step 1

Round 161's own script, unchanged, at the settled setting:
`../161-client-cost/profile-client.sh 1776`: one settled-iops.sh run of
nfs4k.sh at iodepth 96, and from the load's eighth second 8 s of
`perf record -a -g` at 999 Hz on the client, its READs counted beside
it; `cstages.awk` charges each sample to a stage and groups by command.
