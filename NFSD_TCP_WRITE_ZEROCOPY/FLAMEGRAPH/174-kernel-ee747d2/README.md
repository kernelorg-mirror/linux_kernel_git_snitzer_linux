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
