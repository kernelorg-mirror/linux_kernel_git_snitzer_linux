# FLAMEGRAPH round 225: the pool's floor in the code

Mike, 30 November: "do the code fix, start round 225 for the code
fix", then "also rework the svc_rtc_kunit pool tests for the new
floor", "yes, run svc_rtc_kunit after the A/B passes" and "yes, keep
it".  Round 224: at 1152 threads the rtc's pool holds 1152 and every
second runs fast.

## The change

`c36fb6f294654` ("SUNRPC: Keep spare run-to-completion rqsts above the
thread count"): `svc_rtc_pool_floor()`, the headroom of one call a
thread, `threads + max(threads / 2, SVC_RTC_POOL_STEP)`, replaces the
thread count wherever the pool is sized (`svc_rtc_pool_size()`), filled
(`svc_rtc_pool_fill()`'s condition) and decayed
(`svc_rtc_pool_decay()`).  768 threads hold 1152 rqsts.  The parked
calls' growth and its cap (`svc_rtc_parked_max()`) are unchanged.

`9cdf2f65acbce` ("SUNRPC: Size the rtc pool tests to the pool's
floor"): the pool tests expect `rtc_pool_floor()` (10 for two threads,
9 for one) where they expected the thread count, and park the floor's
rqsts where they need the pool empty.

## The A/B

[ab225.sh](ab225.sh) at settled-iops.sh's 768 threads: A, build 553's
sunrpc source (`938e97d2f1c1d`) built as an external module (9812;
the tree's own HEAD builds F0F0, carrying the RI-only DROP commit
`1ef0862fefaa7`); B, the same with the fix (7C99); each put in
`updates/` with `swap-sunrpc.sh`, A B A B A B, one nfs4k.sh run at
iodepth 96 each with 12 s of nfsd's L2 refills a READ by second
([l2sec.py](l2sec.py)) and the pool's size.  Then the WRITE and READ
passes on B, and the server back on its kernel's own sunrpc.  Client
build 554's own modules.

## Results (30 November, 03:22 to 03:53)

| run | arm | IOPS | server us a READ | client us a READ | nfsd L2 refills a READ by second | pool |
|---|---|---|---|---|---|---|
| `t2-r1972` | A | 4.47 M | 11.45 | 9.45 | 310 296 290 282 297 291 293 292 296 287 294 290 | 768 |
| `t2-r1973` | B | 4.63 M | 10.78 | 9.33 | 244 227 226 226 228 223 225 225 227 226 225 230 | 1152 |
| `t2-r1974` | A | 4.46 M | 11.62 | 9.69 | 328 300 306 302 297 300 309 298 307 305 310 | 768 |
| `t2-r1975` | B | 4.48 M | 10.86 | 9.54 | 244 235 238 237 237 234 235 239 229 243 238 234 | 1152 |
| `t2-r1976` | A | 4.47 M | 11.60 | 9.56 | 332 293 300 299 294 304 300 299 299 301 300 302 | 768 |
| `t2-r1977` | B | 4.53 M | 11.02 | 9.54 | 242 233 238 233 234 234 237 235 233 234 238 231 | 1152 |

| pass on B | run | result |
|---|---|---|
| WRITE | `t2-r1978` | PASS, 78.85 GB/s, no drive stepped down, no new kernel warning |
| READ | `t2-r1979` | PASS, 80.59 GB/s, no new kernel warning |

**The fix holds the fast state at 768 threads**: every second of every
B run at 223 to 244 refills a READ, every second of every A run at 282
to 332.  Server CPU a READ 10.78 to 11.02 us against 11.45 to 11.62,
about 6% less; IOPS 4.48 to 4.63 M (mean 4.55) against 4.46 to 4.47.
What still spreads IOPS is the client's own cost: t2-r1975 ran the
server as cheaply and read 4.48 M on a client at 9.54 us.  The READ
pass at 80.59 is above every pass since 29 November (78.83 to 80.09,
round 218); one pass does not say the fix did that.

## svc_rtc_kunit

[kunit225.sh](kunit225.sh), once the A/B was done: the suite built from
553's source with both commits (sunrpc.ko 7C99, the same as B), run
alone as round 175's kunit-all.sh ran it (kunit reloaded enable=1, nfsd
unloaded, the suite insmodded with filter `*`).  **sunrpc_svc_rtc:
pass 47, fail 0, skip 0**; no kernel warning from its first step to the
last; then the kernel's own sunrpc and the services back, the audit
clean.

## Kept

Mike: "yes, keep it".  7C99 is in build 553's `updates/` since 30
November (`/var/tmp/zc-run-logs/sunrpc-225-k`, put there by
`swap-sunrpc.sh` with no client connected; its exports the kernel's own
4DC9's, so it goes in alone); sunrpc 7C99 and nfsd 547A running, the
audit at the settled setting.  AGENTS.md says so.  Not measured: the
memory the 384 more rqsts hold (round 224's 0.6 GB includes 384 more
threads).
