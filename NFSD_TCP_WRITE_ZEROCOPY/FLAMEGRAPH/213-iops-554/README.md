# FLAMEGRAPH round 213: IOPS on the client's build 554

Mike, 29 November: "run 3 IOPS passes, and a profile IOPS pass for
client and server, focus for next round is to get IOPS up to 4.5M
consistently".

The client booted build 554 (`7.3.3-16.hs.554.canary.el9.x86_64`), built
by Mike from the tip pushed to hs-gitlab after round 212
(`ee74e02f9fee3`), with nothing in its `updates/`: sunrpc
`4DC92C60011BA8F7805BA28`.  Its boot checks: both ports answer (the
client's MTU 9000, the server's 7792), the client audit ok but for its
kernel (`settled.sh` still holds build 545), no kdump armed on the
client, `nvme4n1` one read error at boot, and nfsd not loaded (it needs
`kunit`, from `kernel-modules-internal`, which Mike installed after the
boot; it carries `nfsd_rtc_kunit` and `nfsd_export_borrow_kunit`, which
would run at its load, so it was not started).  The server stays on
build 553.

[base213.sh](base213.sh): three settled-iops.sh runs of nfs4k.sh at
iodepth 96 (t2-r1904 to r1906), then a server profile (t2-r1907,
round 165's profile-net.sh) and a client profile (t2-r1908, round 161's
profile-client.sh), held to build 554 with `EXP_CLI_KERNEL`.

## Results (29 November, 16:35 to 16:55)

| run | what | IOPS | ports a / b M | server busy (busiest) | client busy (busiest) | server us a READ | client us a READ |
|---|---|---|---|---|---|---|---|
| t2-r1904 | IOPS | 4.53 M | 2.29 / 2.25 | 78% (94%) | 91% (97%) | 11.02 | 9.64 |
| t2-r1905 | IOPS | 4.59 M | 2.29 / 2.30 | 78% (93%) | 90% (94%) | 10.88 | 9.41 |
| t2-r1906 | IOPS | 4.48 M | 2.23 / 2.25 | 82% (97%) | 89% (99%) | 11.71 | 9.54 |
| t2-r1907 | server profile | 4.42 M | 2.23 / 2.19 | 81% (98%) | 88% (96%) | 11.73 | 9.56 |
| t2-r1908 | client profile | 4.44 M | 2.23 / 2.21 | 81% (97%) | 90% (94%) | 11.68 | 9.73 |

The three IOPS runs average 4.53 M, against 4.28 to 4.57 on build 545
with its `updates/` stack; no new kernel warning.  The run-to-run spread
follows the server, not the client: the client's CPU a READ stays 9.41
to 9.73 us, while the server's is 10.88 and 11.02 in the two runs above
4.5 M and 11.68 to 11.73 in the three below.  The server's nfsd CPUs
(8 to 63) average 83% busy in the first two and 86 to 87% in the other
three; its ring CPUs (0, 2, 4 and 6) read 70 to 86% in all five.

**The server** (t2-r1907, stages.txt): 13.44 us a READ from samples,
10.64 on nfsd's CPUs and 2.80 on the rings.  TCP/IP send 1.87, sunrpc
(rtc, dispatch) 1.81, RPC receive 1.56, nfsd READ and XDR 1.51, block
and NVMe 1.10, XFS 1.01, auth and creds 0.72, fh_verify, export and DRC
0.53.  nfsd's leaves: `xfs_iext_lookup_extent` 0.252, `down_read_trylock`
0.235 and `__up_read` 0.227 (the inode's ilock, shared, on every READ of
the same files), `percpu_counter_add_batch` 0.222, `_raw_spin_lock`
0.194, `nfsd_fh_borrow` 0.186, `nfsd_exp_borrow` 0.153.  The rings':
`handle_softirqs` 0.322, `skb_release_data` 0.287, `xeu_tx_poll` 0.249.

**The client** (t2-r1908, cstages.txt): 9.80 us a READ from samples, fio
2.36 and the kworkers 7.02.  sunrpc client 3.04, NFS client 1.16,
TCP/IP receive 1.11, TCP/IP send 0.92, scheduler and wakeups 0.75, mlx5
0.61, workqueue 0.57.  The kworkers' leaves: `_raw_spin_lock` 0.915
(round 212: in part the reply copy's stores, paid at the next lock),
`memcpy` 0.325, `_raw_spin_lock_bh` 0.238, the queued slow path 0.214,
`lock_sock_nested` 0.140, `_raw_spin_lock_irqsave` 0.131.
