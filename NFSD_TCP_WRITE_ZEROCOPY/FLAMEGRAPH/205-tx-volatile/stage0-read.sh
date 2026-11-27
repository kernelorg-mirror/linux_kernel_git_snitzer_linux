#!/bin/bash
# stage0-read.sh <run dir>: stage0.sh's reading of txack.txt.
O=${1:?stage0-read.sh <run dir>}
s=$(cat $O/socks.txt)
awk -v s=$s '
	/^@freeable: / {f = $2} /^@inflight: / {i = $2} /^@notsent: / {u = $2} /^@done_to_ack: / {d = $2}
	/^@wfree_bytes: / {wb = $2} /^@wfrees: / {wn = $2}
	/^@retrans\[/ {r = r $0 " "}
	END {printf "traced 5 s, %d sockets: the NIC finished with %.1f GB/s in %.0f k completions a second (%.0f KiB each)\n", s, wb / 5e9, wn / 5000, wb / wn / 1024
		printf "a socket at each ACK: sent and unacknowledged %.2f MB, of it the NIC finished with %.2f MB (the freeable); not yet sent %.2f MB\n", i / 1e6, f / 1e6, u / 1e6
		printf "all sockets: freeable %.1f MB of %.1f MB sent and unacknowledged, %.1f MB not yet sent\n", f * s / 1e6, i * s / 1e6, u * s / 1e6
		printf "transmit completion to the ACK that covers it: %.0f us mean\n", d / 1000
		printf "retransmits: %s\n", r ? r : "none"}' $O/txack.txt
awk '/^@done_to_ack_us:/ {h = 1; next} h && /^\[/ && $0 !~ / 0 \|/ {sub(/ *\|.*/, ""); printf "%s  ", $0} h && /^$/ {h = 0} END {print ""}' $O/txack.txt | sed 's/^/completion to ACK, us: /'
