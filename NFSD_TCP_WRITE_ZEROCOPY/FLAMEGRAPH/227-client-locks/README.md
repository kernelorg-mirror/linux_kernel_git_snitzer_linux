# FLAMEGRAPH round 227: the client's spin locks by caller

Mike, 30 November: "yes, start round 227 for the lock callers".  Round
226: the client's cost a READ is steady, 9.45 to 9.52 us (9.54 to 9.68
by the profile), and its largest leaf is the spin lock, 1.58 us a READ
(16%): `_raw_spin_lock` 0.95, `_raw_spin_lock_bh` 0.25,
`_raw_spin_lock_irqsave` 0.15 and `native_queued_spin_lock_slowpath`
0.23.  Round 226's stages charge a lock to its caller's stage and do
not name it.  Round 207 found the slow path spread over the run queue's
lock, the workqueue pool's, the transport's receive queue and the
mount's iostats.

## The run

[lock227.sh](lock227.sh): two settled-iops.sh runs of nfs4k.sh at
iodepth 96 as round 226's (`RUNTIME=35`, the server on sunrpc 7C99, the
client on build 554's own modules), each with 8 s from the load's
eighth second of `perf record -a -g` at 999 Hz on the client and its
READs counted.  [locks227.awk](locks227.awk) takes every sample whose
leaf is spin-lock code and charges it to the first frame up the chain
that is not (skipping `lock_sock_nested`, `__lock_sock` and the
`_raw_` and queued functions), with that frame's own caller beside it;
in us of the client's CPU a READ.

## Results

(as they come in)
