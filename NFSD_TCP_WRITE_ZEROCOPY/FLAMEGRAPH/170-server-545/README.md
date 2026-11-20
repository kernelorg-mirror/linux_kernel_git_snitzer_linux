# Round 170: the server on build 545, its seventh boot

Mike, 20 November: "please run a WRITE, READ and IOPS pass".

Build 545's seventh boot brought both ports up (the first six lost a
port; see "The seventh boot into 545" in
`../../HANDOFF-reboot-5dff696.md`).  These passes give 545 its first
starting point on the server, against round 169's on build 541.

## The stacks

- **Server:** build 545, `7.3.3-16.hs.545.canary`, on its own
  modules: `updates/` is empty (sunrpc `05B22055F4D6F32EBB42B89`,
  nfsd `23C5A706EC192748630B902`).  xeu kmod-xsight Release 17
  (`4FE2E7FF217385CDB5D4BB2`, `num_rings` 4).  `bringup.sh 32768 256`
  and `settled.sh apply` ended in "the settled setting"; kdump armed.
  The function-by-function comparison of `build-svcstack.sh`'s stack
  with 545's own was not run first (Mike asked for the passes); it
  is still owed.
- **Client:** build 545, with the tip's 17 modules in `updates/`
  (sunrpc `3CECD056E5F3BA0A42D7359`), as in rounds 168 and 169.

## Runs

`passes.sh`:

- the WRITE pass, `t2-r1280`;
- the READ pass, `t2-r1281`;
- one IOPS run at `settled-iops.sh`, `t2-r1282`.
