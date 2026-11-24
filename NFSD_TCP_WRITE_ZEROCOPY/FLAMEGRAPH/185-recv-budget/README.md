# Round 185: the rtc pass's receive budget

Mike, 24 November: "start round 185 with the receive budget A/B, 2+2",
from round 184's profile run t2-r1604 (EF5C, 3.93 M IOPS, 12.38 us of
the server's CPU a READ): a pass takes 3.67 calls of its budget of
four (`SVC_RTC_RECV_BUDGET`, `net/sunrpc/svc_xprt.c`), and the reply
batch, which carried round 184's gain, is held to the same four (3.96
replies a batch).  See "The profile run on EF5C: choosing round 185"
at the end of `../184-recv-again/README.md`.

The budget is a `#define`, not a parameter.  Asked whether it should
be one, Mike: "I hear you, less is more.  But its also hard to predict
one size-fits-all.  Anyway, run the A/B with the two builds".

## The builds

From the tip (`9f79e3ecdd1f8`, the tree's own sunrpc EF5C's source),
`build-sunrpc.sh` with only the `#define` changed in the tree for the
build and put back after (no commit):

| stack | budget | sunrpc | build |
|---|---|---|---|
| F | 4 | `EF5C4F276ACB7ADF5A4CCA3` | `/var/tmp/zc-run-logs/sunrpc-184-bvec/stackF` |
| G | 8 | `C48057F7887A1B2D085200A` | `/var/tmp/zc-run-logs/sunrpc-185-budget8/stack` |
| H | 16 | `2F652B298E172EE79DACAE5` | `/var/tmp/zc-run-logs/sunrpc-185-budget16/stack` |

G's and H's exports are EF5C's (`Module.symvers` the same), and each
stack is stackF with that one `sunrpc.ko`.  No warning but the
compiler notice every build gives.

## The A/B

[ab-budget.sh](ab-budget.sh): two runs each, in turns, t2-r1605 G,
r1606 F, r1607 H, r1608 G, r1609 F, r1610 H, each `profile-place.sh`
at settled-iops with `RTC_SNAP=1`; F put back after.  The svc_rtc
suite does not run on G or H (`rtc_e2e_pass_takes_next` counts passes
for a budget of 4); the build kept gets the suite, with the case's
budget matched, and the WRITE and READ passes.
