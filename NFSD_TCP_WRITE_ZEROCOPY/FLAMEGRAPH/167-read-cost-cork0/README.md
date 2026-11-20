# Round 167: where the 14.4 µs a READ goes, autocorking off

Mike, 20 November: "profile where the 14.4 us per READ goes now".  The
IOPS setting since round 166 holds `net.ipv4.tcp_autocorking` at 0
(t2-r1270, r1271: 14.55 and 14.40 µs of the server's CPU a READ).  One
run of round 165's `profile-net.sh` (round 160's profile and stage
table, then the network by path), `t2-r1272`, set beside round 165's
t2-r1253 (autocorking 1, 14.9 µs).  Server sunrpc
`FF8835E8473FBC55068D0B9`, nfsd `78F201D2B9A190D3A538FA9`.
