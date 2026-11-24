# Round 195: the WRITE pass over 78

Mike, 24 November: "start a round on the WRITE pass getting over 78".
The WRITE pass (`xeu-rig/write-check.sh`) has read 77.67 to 77.99 GB/s
in the last twelve passes, 78.07 once (t2-r1328), with each drive at
9.7 to 9.8 GB/s and `/sys/block` 98% busy.  Local fio writes 81.6 GB/s
on the same eight drives (1 MiB, 4 jobs at iodepth 32 a drive, round
56), and round 98 found 81 GB/s the drives' ceiling with nothing above
it.  So the pass is about 4% under what the drives take.  Round 98 also
found `/sys/block`'s busy figure misleading (a requeued request counts
twice): what counts is how deep each drive runs and whether it ever
runs dry.

## Step 1: the WRITE pass framed

[wframe.sh](wframe.sh) `<n>`: one `write-check.sh` at the settled
setting on EF5C, and from the load's 4th and 5th seconds: every half
second each drive's writes in flight and nfsd's threads by state
(running, in I/O wait, idle), 5 s of the mesh's memory and cache fills,
ten samples of the server sockets' Recv-Q (received, not yet read by
nfsd).  Against the client's 16 jobs a port at iodepth 16 of 8 MiB
(4,096 WRITE RPCs of 512 KiB a port in flight at most) and the loan
budget's 64 loaned 1 MiB WRITEs: which of them sets the drives' depth.
t2-r1630.
