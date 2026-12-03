# FLAMEGRAPH round 217: build 545 with 3CA0 on the client, READ passes

Mike, 29 November: "yes, boot 545 with 3CA0 on client after round
216", then "yes, trim 217 to three READ passes only".  Round 216's 3CA0
modules on build 554 read 79.69 and 79.58 GB/s; t2-r1867 read 82.41
with the client on build 545 and 3CA0.  This puts t2-r1867's client
back exactly.

[b545-217.sh](b545-217.sh) set a one-shot boot into 545
(`grub2-reboot`; `saved_entry` stays 554) and rebooted the client at
23:51.  It was stopped before any pass for the trim, and
[r545-217.sh](r545-217.sh) took over: the client up on
`7.3.3-16.hs.545.canary.el9.x86_64`, both ports answering, 3CA0 loaded
from `/root/zc-ckern/HF/root/` (nfs `3CA0F76EBA5CA58A299C280`, sunrpc
`3CECD056E5F3BA0A42D7359`; 545's `updates/`, BAEF, not changed), the
audit held to 545 with `EXP_CLI_KERNEL` at the settled setting, three
READ passes, then 545's own `updates/` again and a reboot into 554,
which came up on its own modules (nfs 2872), both ports answering, the
audit clean.  The server unchanged throughout: build 553, sunrpc 4DC9,
nfsd 547A, xeu 4FE2.

## Results (29 and 30 November, 23:53 to 00:11)

| run | client | READ GB/s | each drive reads GB/s |
|---|---|---|---|
| `t2-r1947` | 545 + 3CA0 | 79.57 | a 9.9 to 10.1, b 10.0 to 10.2 |
| `t2-r1948` | 545 + 3CA0 | 79.71 | a 10.0 to 10.1, b 9.9 to 10.0 |
| `t2-r1949` | 545 + 3CA0 | 80.05 | a 10.0 to 10.1, b 9.9 to 10.0 |

All PASS, no new kernel warning.  Beside them:

| client | when | READ passes, GB/s |
|---|---|---|
| 545 + 3CA0 | 28 November (`t2-r1866`, `t2-r1867`) | 80.65, 82.41 |
| 554's own | 29 November (`t2-r1910`, `r1917`, `r1918`) | 78.83, 79.22, 79.38 |
| 554 + 3CA0 | 29 November (round 216) | 79.69, 79.58 |
| 545 + 3CA0 | 29 and 30 November (this round) | 79.57, 79.71, 80.05 |
| 554's own, framed | 30 November (round 218) | 80.09, 79.76 |

**The client is not the cause.**  t2-r1867's own client reads as 554
does.

**Nothing on the server changed between** (checked 30 November): the
same boot of build 553 (up since 28 November, 15:27), the same
modules, `settled.sh`'s audit line for line the same as t2-r1867's but
for the date, and no commit to the server's setting.  Every step run on
the server since t2-r1867 (the journal's `zc-step` lines) is a rig run:
53 `settled-iops.sh` IOPS runs, the WRITE and READ passes, perf and
bpftrace profiles; no `setpci` write, no module loaded, no NVMe reset
or timeout, no AER error.  Round 209's `steerdump.ko`, which wrote only
the steering tables' indirect-access row and control registers to read
them, ran at 18:52 on 28 November, before t2-r1866 and r1867.  The
drives' links are at 32 GT/s x4 (their maximum), their payload and
read-request sizes as before (`210f`), 33 to 47 C, no time above the
warning temperature, no media error.  The rsize is 256 KiB in every
pass (each run's `geometry.txt` the same as t2-r1867's).

Round 218 reads the drives alone and frames two passes: the drives are
as they were, and the passes since are within what t2-r1866 and r1867
themselves spread over.
