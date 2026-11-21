# Round 174: the kernel built at `ee747d2` (build 546)

`HANDOFF-reboot-ee747d2.md`: tardis2 on build 546
(`7.3.3-16.hs.546.canary`), the cleaned-up tip with round 172's batch
and round 173's flush commits in the kernel, no A/B switch, nothing in
`updates/`.  The client stays on build 545 with its `updates/`
(`0474c66d0e5fc`, sunrpc `3CECD056E5F3BA0A42D7359`).

## The boot

Second boot into build 546, after the power reset for the first
(which lost port b; `PORT-DEAD-AFTER-BOOT.md`).

- Kernel checks of the handoff's step 1 pass: `__flush_dcache_folio`
  present, no `flush_dcache_page` or `flush_dcache_folio`, no
  `batch_ab` or `skip_ab`, no `updates/`.
- Both ports answer, from the server and from the client
  (`port-dead/546-boot2/`).
- `bringup.sh 32768 256`: kdump armed (`kexec_crash_loaded` 1), the
  eight drives mounted, both ports' rings and the region bound.
- `xeu` from the rpm set (`extra/xsight/xeu.ko`, srcversion
  `4FE2E7FF217385CDB5D4BB2`), kmod-xsight release 17.
- `settled.sh apply`: "the settled setting".

## The passes

Against build 545 at Y (round 173): WRITE `t2-r1326` 77.90 GB/s,
READ `t2-r1327` 82.75.

- WRITE: `write-check.sh 1328`.
- READ: `read-check.sh 1329`.
- IOPS, at the end (Mike, 21 November: "just do a single IOPS run at
  96 as part of the current round at the end, after WRITE and READ
  passes"): `iops.sh`, one 4 KiB random-READ run at `settled-iops.sh`
  (`nfs4k.sh`, iodepth 96, nconnect 12), `t2-r1330`, against round
  173's `ab-loops.sh` Y on build 545 (3.60 to 3.76 M, mean 3.71).

## Results

Build 546's own modules (sunrpc `C3BB561BFF5B361D9077BFC`, nfsd
`23C5A706EC192748630B902`), nothing in `updates/`; the client on build
545 with its `updates/`.  The settled setting before and after each.

- **WRITE `t2-r1328`: 78.07 GB/s, PASS** (mark 77.6; build 545 at Y
  77.90), no drive stepped down, no new kernel warning.  Port a 39.08
  (wire 39.48), b 38.99 (wire 39.33); each drive 9.7 to 9.8 GB/s.
- **READ `t2-r1329`: 83.11 GB/s, PASS** (mark 77.6; build 545 at Y
  82.75), no new kernel warning.  Port a 41.54, b 41.57; each drive
  reading 10.3 to 10.5 GB/s, the busiest 100% busy.  Against fio and
  iperf3: 79% of the drives' 104.58 GB/s, 85% of the wire's 98.31.
- **IOPS `t2-r1330`: 3.69 M** (ports 1.76 / 1.93 M), completion
  1.51 / 3.36 ms mean / p99 on a, 1.38 / 2.97 on b; server 13.01 µs,
  client 10.41 µs of CPU a READ; 2.49 replies a pass,
  budget_exhausted 2.5% of passes, send_nospace 0; no new kernel
  warning.

| run | kernel | IOPS | a / b M | replies a pass | server µs a READ | client µs |
|---|---|---|---|---|---|---|
| `t2-r1317` | 545, Y | 3.60 M | 1.75 / 1.85 | 2.43 | 13.87 | 10.40 |
| `t2-r1319` | 545, Y | 3.76 M | 1.92 / 1.84 | 3.21 | 13.45 | 10.34 |
| `t2-r1321` | 545, Y | 3.72 M | 1.89 / 1.84 | 3.24 | 13.42 | 10.45 |
| `t2-r1323` | 545, Y | 3.74 M | 1.88 / 1.86 | 3.30 | 13.35 | 10.40 |
| `t2-r1330` | 546 | 3.69 M | 1.76 / 1.93 | 2.49 | 13.01 | 10.41 |

What it says: build 546 carries what round 173's Y carried on build
545 by swapping in modules.  Both passes are at or above 545's, and
the one IOPS run is inside 545's Y spread (3.60 to 3.76, mean 3.71),
at 0.3 to 0.9 µs less server CPU a READ than any of them.  One run
says nothing about the slow runs of round 172: its 2.49 replies a
pass and the uneven ports are like `t2-r1317`, 545's slowest Y.

## Then: a second IOPS run and a profile

Mike, 21 November: "do another IOPS run, then do the profile run after
to select next round".  `iops.sh 1331`, then round 165's
`profile-net.sh 1332` (8 s of `perf record -a -g` in an IOPS run at
the settled setting, the stage table and the network stages), then
(Mike: "profile run needs to be of both server and client") round
161's `profile-client.sh 1333`, the client's side in a run of its own
as round 171 did, so that neither host's perf is in the other's
figure.  Read together to choose round 175's target.
