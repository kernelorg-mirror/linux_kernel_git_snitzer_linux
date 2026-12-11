# NFS READs placed by the client's NIC: a possible research project

Mike, 24 November, after FLAMEGRAPH round 186's client profile: "why
can't the NFS client simply use fio's buffers directly?", then "couldn't
we do something similar to the server's rx page_pool [on the client]?",
"we're using mlx5, so maybe?", "why does server side matter at all?",
and "can we lift [ConnectX-7's NVMe/TCP offload] for reuse by both
NVMe/TCP and NFS/TCP?".  This document gathers the answers as a
possible future research project.  **Nothing here is planned work**;
it is not on the path to the current marks (READ 83 GB/s, WRITE 78
GB/s, 4.0 M IOPS), and what is said of NVIDIA's offload and its
upstream status is to be confirmed with NVIDIA before anything is
built on it.

## The cost this is about

FLAMEGRAPH round 186, t2-r1617 (`FLAMEGRAPH/186-read-pass-profile/`):
a READ pass at 82.27 GB/s, the client (Xeon Gold 6542Y, 48 CPUs on two
nodes, two ConnectX-7 ports on mlx5) profiled for 8 s.

| what | us of client CPU a 256 KiB READ |
|---|---|
| all | 125.9 |
| TCP/IP receive | 66.6 |
| NFS client | 24.6 |
| NIC driver (mlx5) | 12.2 |
| of these, `memcpy` (skb to fio's buffer) | 51.9 (41%) |

The copy runs at about 5 GB/s a core, a copy from DRAM: the client
receives in a kworker (`xs_data_ready()` queues
`xs_stream_data_receive_workfn()`), by when the payload the NIC wrote
has left the LLC.  It costs 35% and 33% of every CPU's cycles on the
two nodes alike, so it is not a far-node copy.  At 82 GB/s the client
still has about 16 of its 48 CPUs to spare: **the copy costs client
CPU, it does not cap READ GB/s today.**  Its weight is larger for
4 KiB IOPS, where the client spends about 10.2 us a READ and is
closer to its limit.

## Why the copy is there

fio already avoids every copy it can.  With `direct=1` the NFS client
builds each READ's receive buffer from fio's own pages (no page cache,
which would be a second copy), and io_uring's registered buffers
(`fixedbufs`) pin those pages once instead of on every READ (round 107:
a quarter less of the client's submission cost, none of its pinning).
io_uring's zero-copy features do not reach this: `IORING_OP_SEND_ZC`
is for sends, and zero-copy receive (zcrx, `TCP_ZEROCOPY_RECEIVE`)
serves a TCP socket the application reads itself, handing it the
buffers the NIC filled.  An NFS READ is a file read on the kernel's
own sunrpc socket, and it names the address every byte must land at.

The one copy left is TCP's: the NIC writes each segment into its own
receive buffers (mlx5's page_pool) as it arrives, knowing only the
segment's place in the byte stream.  Which RPC reply the bytes belong
to, and where in fio's buffer they go, is known only after the stream
is reassembled and the RPC header parsed, by when the data is already
in the NIC's buffers.

## Why the server's page_pool does not carry over

The server's WRITE path avoids its copy by receiving into a fixed
region of pages and lending them to XFS and the block layer
(`README.md`, `PROJECT.md`).  That works because the consumer takes
the data where it lies: NVMe drives with SGLs "take arbitrary pieces",
so a payload split across ~34 segments at arbitrary offsets in pages
the NIC chose is a scatter list the drive DMAs from.  On the client
the consumer is the application's buffer, one contiguous range at an
address it chose.  A client-side pool shared with the application
would need one of:

1. **The NIC placing the data at its final address**: direct data
   placement, below.
2. **The application taking the data where the NIC put it**, as zcrx
   does for sockets: an NFS read that completes by returning pool pages
   as a scatter list (io_uring's provided-buffer rings already let the
   kernel choose the buffer), with header-data split on the NIC (mlx5
   has `tcp-data-split`), an MSS that is a multiple of the page and the
   server putting each reply's payload on a segment boundary to keep it
   page-aligned: the server's WRITE alignment analysis in reverse.
   Possible for a purpose-built client; fio's O_DIRECT reads and
   ordinary applications would not use it.
3. **Page flipping**: replacing the pages under the application's
   mapping.  Registered buffers are pinned, so their pages cannot be
   replaced, and at 313 k READs a second of 64 pages each (4 KiB on the
   client) the remaps and TLB shootdowns would cost more than the copy.

## Why the sender matters for placement by the receiving NIC

For the client's NIC to skip the copy it has to know, as each packet
arrives, which address its bytes belong to, and only the packet can
say.  A TCP segment says only where it sits in the byte stream.  An
RDMA Write packet carries its destination in its header (a memory key
the client registered and a virtual address), and the client's NIC
DMAs the payload there: the receiving NIC does the placement, but only
because the sender emitted packets that say where.

- **NFS over RDMA** is the standard copy-free design for this.  The
  client side is ready: ConnectX-7 does RoCE in hardware and the NFS
  client supports RDMA.  tardis2's Xsight E1 is exposed only as an
  Ethernet NIC (no device in `/sys/class/infiniband`, though `rpcrdma`
  and `ib_core` are loaded); its descriptor format has a RoCE/ICRC
  datapath (`PROJECT.md`, "RoCE/ICRC datapath", `RX_CR_IN_ROCE`), so
  whether Xsight has or plans an RDMA driver for it is a question for
  `xeu-rig/XSIGHT-FOLLOWUP.md`.  Soft-RoCE (`rdma_rxe`) on the server
  would interoperate with the client's hardware RoCE and give the
  client its placement, at a software CRC and data handling per packet
  on the server that at 82 GB/s would likely cost more than the client
  saves, and RoCE wants ECN or PFC on the network.  It is also a
  different transport from the TCP the whole server series is built on
  (page loans, the rtc READ path, the send batch); svcrdma would need
  its own work.
- **Direct data placement on TCP** (below) is the only form where the
  receiving NIC alone carries the hardware: it parses the TCP stream
  itself, and the sender only has to send in a format it can parse.

## ConnectX-7's NVMe/TCP offload

ConnectX-7 offloads data placement (and the data digest) for NVMe/TCP.
As we understand it, to be confirmed with NVIDIA:

- The engine follows NVMe/TCP's framing in the TCP stream: every PDU
  begins with a fixed 8-byte common header (type, header length, data
  offset, total length), from which the NIC knows where this PDU's data
  begins and where the next PDU starts.
- A C2HData PDU names its command ID.  Before each READ the host
  driver registers a scatter list for that ID, and the NIC DMAs the
  PDU's data straight into it.
- When the NIC loses its place (a retransmit, reordering) it asks the
  driver to confirm where a PDU begins and picks up again from there
  (resync).
- On the kernel side NVIDIA posted a generic interface for such
  offloads, `ulp_ddp` (`net/core/ulp_ddp.c`, `include/net/ulp_ddp.h`),
  and the mlx5 NVMe/TCP offload on it, over many versions in several
  years.  As far as we know they have not been merged; neither is in
  this tree (no `ulp_ddp` anywhere in it).

## Why NFS over TCP does not fit as it is

ONC RPC over TCP has a 4-byte record marker (a last-fragment bit and a
length) and nothing else the NIC could follow: where a READ reply's
data begins inside the record depends on the reply, the verifier's
length and whether attributes follow.  The engine's parser is NVIDIA's
firmware and knows only NVMe/TCP.  We cannot extend it ourselves.

Two observations make a fit less far off than it looks:

- **An NFSv3 READ reply's header can be made fixed-length.**  With
  AUTH_NULL or AUTH_UNIX replies (an empty verifier) and the server
  always sending the post-op attributes, the record marker, RPC reply
  header, `nfsstat3`, `post_op_attr` (4 + 84 bytes), `count`, `eof`
  and the opaque length come to 132 bytes before the data, every
  time.  A parser told "NFSv3 READ reply" would know the data offset
  without reading the reply.
- **The server can frame its replies however the two ends agree**, in
  software, with no change to its NIC.

## The research idea: RPC replies framed as NVMe/TCP PDUs

The server wraps each READ reply's payload in NVMe/TCP-shaped PDUs: a
C2HData header whose command ID maps to the RPC's XID (a table on the
client, as the command IDs are 16 bits), with the data offset set to
where the payload begins.  The client's ConnectX-7 then places NFS
READ data into fio's registered buffers as it does NVMe data, and the
client's CPU never copies it.  Only software changes on the server;
on the client, a new sunrpc transport over the offload.

What it would take, and the risks:

1. **A new wire protocol.**  Both ends must agree, per connection,
   that the stream is no longer plain RPC over TCP: a new sunrpc
   transport on the client and on nfsd, with its own negotiation (a
   distinct port, or an upgrade like RPC-with-TLS's).  No standard NFS
   client or server would talk to it.  Calls (client to server) can
   stay plain RPC framing if the offload is receive-only on the
   client.
2. **An unmerged kernel interface.**  `ulp_ddp` and the mlx5 NVMe/TCP
   offload driver would have to be carried out of tree, with an
   RPC user added beside nvme-tcp.
3. **Firmware and setup are NVIDIA's.**  The offload is set up per
   queue with NVMe-specific parameters and may need a firmware feature
   or licence enabled on the card.  Whether it accepts a stream that is
   not really NVMe (no ICReq/ICResp exchange of its own, command IDs
   that are XIDs in disguise), and how its resync behaves on this
   traffic, only testing on the card or NVIDIA can say.
4. **Upstream.**  Framing RPC as fake NVMe PDUs would be a hard sell;
   the upstream-shaped form is NVIDIA adding an ONC RPC (or NFSv3 READ
   reply) parser beside NVMe/TCP in the same framework, with a real
   sunrpc user of `ulp_ddp`.

## Within reach without any of this

On the client, with TCP and the server unchanged, the copy can be made
cheaper though not removed: copy a READ's payload into fio's pinned
pages in the receive softirq, as the server's rx path does its work,
while DDIO has the data in the LLC, instead of in a kworker after it
has gone to DRAM.  A change to sunrpc's `xprtsock.c` on the client
(whose stack this project builds into its `updates/`), measured by
`memcpy` a READ and the client's CPU a READ, on the READ pass and in
the IOPS runs.  Fewer or smaller RX rings on the client's ports (48
channels of 1024 entries now) are a setting to try beside it.

## First steps, if it is taken up

1. Ask NVIDIA: can ConnectX-7 firmware's DDP engine be driven for a
   ULP other than NVMe/TCP, and on what setup; is an ONC RPC or NFS
   parser possible; what is the state of the `ulp_ddp` series.
2. Ask Xsight: is there, or will there be, an RDMA (RoCE) driver for
   the E1.
3. Measure the prize first: the client's CPU a READ and a 4 KiB READ
   with the softirq copy above, to see how much of the copy's cost is
   left to remove at all.
