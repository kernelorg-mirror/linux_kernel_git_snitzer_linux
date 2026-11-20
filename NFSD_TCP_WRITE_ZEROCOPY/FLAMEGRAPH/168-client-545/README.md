# Round 168: the client on build 545, with the tip's modules

Mike, 20 November: "I have rebooted the client into the new kernel,
before I reboot this server into the kernel, please build the latest
client updates/ and then load the updated modules on the client..
then do a quick WRITE, READ and IOPS pass".

## The client's stack

- **Kernel:** build 545, `7.3.3-16.hs.545.canary.el9.x86_64` (built
  20 November, 04:38 UTC).
- **Branch:** Mike rebuilt `kernel-7.3/canary` on
  `origin/kernel-7.3/hs-7.3.3-16.canary` (`193e54d5f2918`), with
  rounds 165 to 167 cherry-picked on top.  Their code nets to nothing,
  since round 166's three commits are reverted.  The tip,
  `0474c66d0e5fc`, has the same client paths as `193e54d5f2918` and
  as `origin/kernel-7.3/canary-WIP` (07:37).
- **The modules:** the 17 NFS client modules, built on the client from
  the tip with `cbuild136.sh` into `/root/zc-ckern/T0474c66d0e5fc`.
  The built sources are git's blobs of the tip, except `fs/lockd`'s
  Makefile, which the script edits.  The sunrpc is
  `3CECD056E5F3BA0A42D7359`.
- **Build 545's own modules differ:** sunrpc, lockd, nfs, nfsv3, nfsv4,
  nfsidmap and nfs_localio have other srcversions, while the other ten
  match.  The parameters and symbols are the same, and the text sizes
  are within 200 bytes.  So build 545 came from client code a little
  before the tip.  Which commit it came from is not recorded in the
  rpm.
- **Installed:** in build 545's `updates/` (it was empty), with
  `COMMIT` and `README` beside the modules, and loaded with
  `cswap131.sh stock`.  nfsd is not built, so it is not loaded on the
  client.

## The client's audit

`settled.sh` now holds:

- the client kernel at build 545;
- `sunrpc.nconnect_percpu` at N, the balanced round-robin, which is
  what the reverted stack in build 541's `updates/` ran;
- `sunrpc.xprt_numa_map` at N.  The old Y needs `nconnect_percpu=Y`,
  and the reverted stack had neither parameter, so the audit skipped
  it.

The audit at rest reads the settled setting.

## Runs

`passes.sh`:

- the WRITE pass, `t2-r1273`;
- the READ pass, `t2-r1274`;
- one IOPS run at `settled-iops.sh`, `t2-r1275`.

The server is unchanged: build 541, sunrpc `FF8835E8473FBC55068D0B9`.
