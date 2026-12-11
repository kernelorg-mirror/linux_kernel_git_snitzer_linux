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

## Results (20 November, 17:09 to 17:24)

| Run | Pass | GB/s | Mark | | Round 168 |
|---|---|---|---|---|---|
| `t2-r1276` | WRITE | 77.87 | 77.6 | PASS, no drive stepped down, no new kernel warning | 77.85 (`t2-r1273`) |
| `t2-r1277` | READ | 82.45 | 77.6 | PASS, no new kernel warning | 83.06 (`t2-r1274`) |

| Run | IOPS | a / b M | p99 ms a / b | Server µs a READ | Client µs a READ |
|---|---|---|---|---|---|
| `t2-r1270` (166) | 3.43 M | 1.63 / 1.81 | | 14.55 | |
| `t2-r1271` (166) | 3.51 M | 1.77 / 1.74 | | 14.40 | |
| `t2-r1272` (167, profiled) | 3.50 M | | 2.93 / 3.19 | 14.45 | |
| `t2-r1275` (168) | 3.45 M | 1.77 / 1.68 | 3.16 / 3.16 | 14.10 | 10.71 |
| **`t2-r1278`** | **3.30 M** | 1.64 / 1.66 | 3.36 / 3.16 | 14.74 | 10.76 |

- The WRITE and READ passes are where round 168's were.
- The IOPS run is 4% below the lowest of the four before it (3.43 M)
  and its server CPU a READ, 14.74 µs, is above their 14.10 to 14.55.
  The client's 10.76 µs is the same as round 168's.  It is one run,
  on a fresh boot with the same stacks; whether it is the spread
  from boot to boot needs a second run.
- Server busy 76% (busiest CPU 100%), client 74% (busiest 97%), no
  new kernel warning.  The audit after reads the settled setting.
- The end-of-run audit inside each pass reads the client's workqueue
  scope and irqbalance BAD, as every run's has since `t2-r1270`;
  the re-apply after puts both back.

**Against fio and iperf3** (round 104's frame): the drives read
104.58 GB/s with local fio and the ports send 98.31 with iperf3
`-Z`; the READ pass's 82.45 is 79% of the drives and 84% of the
wire.  These passes take no memory or cache-fill counts, so the
frame's other rows are not filled in for this round.

## A second IOPS run

Mike, 20 November: "run a second IOPS run".  `t2-r1279`, the same as
`t2-r1278`, nothing changed on either host:

    ./step.sh /var/tmp/zc-run-logs/541 s541-1279 ./settled-iops.sh run \
        ../FLAMEGRAPH/108-4k-randread/nfs4k.sh 1279:96

| Run | IOPS | a / b M | p99 ms a / b | Server µs a READ | Client µs a READ |
|---|---|---|---|---|---|
| `t2-r1278` | 3.30 M | 1.64 / 1.66 | 3.36 / 3.16 | 14.74 | 10.76 |
| **`t2-r1279`** | **3.43 M** | 1.74 / 1.69 | 3.06 / 3.19 | 14.55 | 10.78 |

- `t2-r1279` is inside the spread of `t2-r1270` to r1275 (3.43 to
  3.51 M, 14.10 to 14.55 µs), at its low end.  So `t2-r1278`'s
  3.30 M is taken as the spread between runs, not a change: the two
  hosts ran the same stacks and settings for both.
- Server busy 78% (busiest CPU 100%), client 77% (busiest 92%), no
  new kernel warning; the audit after reads the settled setting.
- `t2-r1278` laid out its files before the run and `t2-r1279` kept
  them; `t2-r1275` laid them out too and read 3.45 M, so that does
  not explain the difference.

So build 541's fresh boot is at round 168's starting point: WRITE
77.87, READ 82.45, IOPS 3.30 and 3.43 M.
