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
