# Round 169: the server on build 541 again

Mike, 20 November: "commit the analysis ... then run the passes".

Six boots of build 545 lost port a, four of them port b too (the
analysis is "Why 545 loses its ports" in
`../../HANDOFF-reboot-5dff696.md`).  The server is back on build 541,
whose first boot after them brought both ports up.  These passes give
that boot a starting point and repeat round 168's on a fresh boot.

## The stacks

Round 168's, unchanged:

- **Server:** build 541, `7.3.3-16.hs.541.canary`, with the old stack
  in `updates/` (sunrpc `FF8835E8473FBC55068D0B9`, nfsd
  `78F201D2B9A190D3A538FA9`).  `bringup.sh 32768 256` and `settled.sh
  apply` ended in "the settled setting"; kdump armed.
- **Client:** build 545, with the tip's 17 modules in `updates/`
  (sunrpc `3CECD056E5F3BA0A42D7359`).

## Runs

`passes.sh`:

- the WRITE pass, `t2-r1276`;
- the READ pass, `t2-r1277`;
- one IOPS run at `settled-iops.sh`, `t2-r1278`.

Compared with round 168's `t2-r1273` (WRITE 77.85), `t2-r1274` (READ
83.06) and `t2-r1275` (3.45 M IOPS, 14.10 µs server CPU a READ).
