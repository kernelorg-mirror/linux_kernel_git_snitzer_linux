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
  with 545's own was not run (Mike: "we can hold off on that
  comparison, since both ports are up").
- **Client:** build 545, with the tip's 17 modules in `updates/`
  (sunrpc `3CECD056E5F3BA0A42D7359`), as in rounds 168 and 169.

## Runs

`passes.sh`:

- the WRITE pass, `t2-r1280`;
- the READ pass, `t2-r1281`;
- one IOPS run at `settled-iops.sh`, `t2-r1282`.

## Results (20 November, 17:50 to 18:03)

| Run | Pass | GB/s | Mark | | Round 169 (541) |
|---|---|---|---|---|---|
| `t2-r1280` | WRITE | 77.95 | 77.6 | PASS, no drive stepped down, no new kernel warning | 77.87 (`t2-r1276`) |
| `t2-r1281` | READ | 82.90 | 77.6 | PASS, no new kernel warning | 82.45 (`t2-r1277`) |

| Run | IOPS | a / b M | p99 ms a / b | Server µs a READ | Client µs a READ |
|---|---|---|---|---|---|
| `t2-r1275` (168, 541) | 3.45 M | 1.77 / 1.68 | 3.16 / 3.16 | 14.10 | 10.71 |
| `t2-r1278` (169, 541) | 3.30 M | 1.64 / 1.66 | 3.36 / 3.16 | 14.74 | 10.76 |
| `t2-r1279` (169, 541) | 3.43 M | 1.74 / 1.69 | 3.06 / 3.19 | 14.55 | 10.78 |
| **`t2-r1282`** | **3.47 M** | 1.72 / 1.75 | 3.16 / 3.16 | 14.20 | 10.65 |

- Build 545 on its own modules is where build 541 with the old stack
  was: both passes a little above round 169's, and the IOPS run inside
  the spread of `t2-r1270` to r1279 (3.30 to 3.51 M), at 14.20 µs of
  server CPU a READ.
- Server busy 77% (busiest CPU 100%), client 77% (busiest 93%), no new
  kernel warning; the audit after reads the settled setting.

**Against fio and iperf3** (round 104's frame): the drives read
104.58 GB/s with local fio and the ports send 98.31 with iperf3
`-Z`; the READ pass's 82.90 is 79% of the drives and 84% of the
wire.  These passes take no memory or cache-fill counts, so the
frame's other rows are not filled in for this round.
