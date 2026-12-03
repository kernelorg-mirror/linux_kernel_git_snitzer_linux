# Round 264: the client's rpciod and xprtiod round trips

## Why

Mike, 3 December: "do 3 additional unprofiled IOPS passes, and then
start a round to cut the client's rpciod and xprtiod round trips".
IOPS is the client's CPU (round 263: 90% busy, the busiest CPU 98 to
100%, the server 73%), and every named lock and setting on the
client's path has been tried (rounds 227 and 228).  What is left is
the path's shape: in round 263's profile (t2-r2191) the kworkers take
7.29 of the client's 10.13 us a 4 KiB READ, fio 2.37; by stage the
scheduler and wakeups 0.74, the workqueue 0.63.

## What was done before

- **rpciod per CPU** (`ccaaf769083fe`, David Flynn), **xprtiod at
  scope `cpu`** (round 112, `settled-iops.sh`), nfsiod sharing its
  pools (round 112): the workqueue pools' locks, IOPS.md.
- **The first leg in the caller** (`50eee8803afc5`,
  `RPC_TASK_INLINE_OK`): an O_DIRECT READ's first FSM leg (encode,
  transmit) runs in the submitter instead of on rpciod, but not for a
  NOWAIT READ (`NFS_IOHDR_NOWAIT`), and io_uring issues every READ
  NOWAIT first (IOPS.md, "io_uring and `50eee8803afc5`"): at IOPS the
  first leg still goes to rpciod.
- **A sent task handed from sending to pending without a requeue**
  (`ba5642ee4cac2`): one rpciod trip fewer.
- **Rounds 131 to 133:** the call counters per CPU.  **Round 211:** one
  CPU a transport (`nconnect_percpu`): -41% of IOPS, dropped.

## Step 1: count the trips (no code)

[`trips264.sh`](trips264.sh): an IOPS run (`settled-iops.sh`, nfs4k.sh
at iodepth 96) with [`trips264.bt`](trips264.bt) on the client for 8 s:
every work item queued, by workqueue and function, context switches,
`rpc_run_task`, `rpc_async_schedule`, `rpc_async_release`, xprtiod's
receive, and io-wq's submissions, each against the client's READ calls
in the window.  The probes cost the client CPU, so its IOPS are not
compared.

Then, from the counts, step 2 names which trip to cut first and how;
the candidates as the code stands:

1. **A NOWAIT READ's first leg in the caller**: what keeps it on rpciod
   is that a NOWAIT submitter must not block; the leg could run inline
   when it would not (the transport's send lock and the socket free),
   and go to rpciod as now otherwise.
2. **The reply's leg on the receiving worker**: xprtiod finds the reply
   and wakes the task onto rpciod (`rpc_make_runnable()` queues
   `rpc_async_schedule`), which decodes and completes it; xprtiod could
   run that leg itself.
3. **The release on nfsiod** (`rpc_async_release`), if it is still a
   trip a READ.

## Results

### The three unprofiled IOPS runs (round 263's request)
