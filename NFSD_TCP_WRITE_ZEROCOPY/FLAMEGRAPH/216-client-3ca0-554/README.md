# FLAMEGRAPH round 216: the 3CA0 client stack on build 554

Mike, 29 November: "so with the same kernel that is on the server,
what was the fastest READ pass using that server kernel? prior to
upgrading the client kernel", then "Can we try reverting the client
back to the equivalent of 545?" and "yes, build 3CA0 for 554 after
round 215".

## READ passes on the server's build 553

The server's sunrpc 4DC9, nfsd 547A and xeu 4FE2 throughout, the same
modules as now.

| run | when | client | READ GB/s | each drive reads GB/s |
|---|---|---|---|---|
| `t2-r1851` | 28 Nov 15:52 | 545, nfs 3CA0 | 75.30 (FAIL; the first pass after the boot) | |
| `t2-r1866` | 28 Nov 21:22 | 545, nfs 3CA0 | 80.65 | 10.2 to 10.5 |
| `t2-r1867` | 28 Nov 21:27 | 545, nfs 3CA0 | **82.41** | 10.2 to 10.5 |
| `t2-r1910` | 29 Nov 17:13 | 554's own | 78.83 | 9.7 to 10.1 |
| `t2-r1917` | 29 Nov 17:43 | 554's own | 79.22 | 9.7 to 10.1 |
| `t2-r1918` | 29 Nov 17:49 | 554's own | 79.38 | 9.7 to 10.1 |

## What 545's client was, and what 554 changes

t2-r1867's client: build 545's kernel (source `193e54d5f2918`) with
the 3CA0 stack in its `updates/` (`/root/zc-ckern/HF`, kept as
`/root/zc-ckern/updates-b44504fc86054/`): `0474c66d0e5fc`, whose code
is `193e54d5f2918`'s, with round 208's `ac8e88107b21d`.  nfs
`3CA0F76EBA5CA58A299C280`, sunrpc `3CECD056E5F3BA0A42D7359`.

Build 554 is `ee74e02f9fee3`, nothing in its `updates/`.  Its configs
differ from 545's only in the build salt and
`CONFIG_SUNRPC_REPLY_RECYCLE_KUNIT_TEST`.  What its source changes on
the client:

- **In the NFS and SUNRPC modules**: round 211's `b15d858f0e062` (the
  attribute generation from the monotonic clock, `fs/nfs/inode.c`;
  never in a READ pass on server 553), 2 lines of `fs/nfs/direct.c`,
  10 of `net/sunrpc/xprtsock.c` (`b00a34b3b5bb2`, `d6fef942a5a4f`: the
  flush loops skipped when flushing is free, as it is on x86), and
  sunrpc's server side.  3CA0 on 554 takes all of this back.
- **In the kernel image**, which `updates/` cannot take back: TCP's
  volatile send (`754c5078c5026`, `938e97d2f1c1d`), behind
  `unlikely(tp->tx_volatile)` that only the server's sunrpc sets, but
  with four new fields in `struct tcp_sock`; and arm64's cacheflush and
  rx_loan changes, which the x86 client does not run.

## The run

[c3ca0-216.sh](c3ca0-216.sh): 3CA0's source built with `cbuild136.sh`
against build 554 on the client into `/root/zc-ckern/HF554` (nfs and
sunrpc came out 3CA0 and 3CEC, the same source; 17 modules, the 8
warnings compiler and pahole notes), loaded from its module root with
`cswap131.sh` and not installed, then the WRITE pass, two READ passes
and three IOPS runs, and the client back on 554's own modules.

## Results (29 November, from 23:27)

| run | what | result |
|---|---|---|
| `t2-r1941` | WRITE pass | PASS, 78.82 GB/s, no drive stepped down, no new kernel warning |
| `t2-r1942`, `t2-r1943` | READ passes | running |
| `t2-r1944` to `t2-r1946` | IOPS, iodepth 96 | to come |

## What it decides

- READ back near 82 on 3CA0: the regression is in the client's NFS or
  SUNRPC modules; an A/B of `b15d858f0e062` and of the xprtsock change
  on 554 tells which.
- READ still near 79: the cause is in 554's kernel image (`struct
  tcp_sock`'s layout first); the comparison is then build 545 itself
  with 3CA0, t2-r1867's client exactly.
- The IOPS runs show what 3CA0 costs on 554 against 554's own (round
  213: 4.48 to 4.59 M, client 9.41 to 9.64 us a READ).
