# FLAMEGRAPH round 201: tcp_limit_output_bytes at 128 KiB

Mike, 26 November: "start round 201 with the tcp_limit_output_bytes
128K A/B, then make The client's ACKs round 202".  From round 200
(`../200-read-profile-256/README.md`): with the client's RX rings at
256, the server holds more of each socket's data below TCP (0.26 MB
against 0.18 at 1024) and in the socket (0.79 against 0.61), and its
memory carries 1.50 bytes a byte sent against 1.33, the rate 0.5 to 1
GB/s lower.  TCP small queues bound the bytes a socket has below TCP
(`net.ipv4.tcp_limit_output_bytes`, 256 KiB on tardis2 since round
105, which swept 256 KiB to 4 MiB before the send bound came in; it
has not run under 256 KiB).

[ab-lob.sh](ab-lob.sh): round 186's `frame.sh` READ passes in turns,
256 KiB (A: t2-r1727, r1729) and 128 KiB (B, `EXP_TCP_LOB=131072`:
t2-r1728, r1730), the client's rings at the settled 256; the client's
memory, the CPUs busy and the server's retransmissions beside each.
`settled.sh apply` puts 256 KiB back after each B pass.
