# tinyproxy reliable UDP link

This experimental transport carries TCP streams between two tinyproxy instances.
A client still speaks ordinary TCP to A. B opens one TCP connection to the
configured backend per stream. Only the A–B hop uses encrypted UDP.
HTTP, TLS and server-first protocols can run inside it.

Use this on a test route first. The protocol and congestion controller are new
and have had no independent security review. Both proxies see the application
bytes. Use end-to-end TLS where the application requires it.

```sh
make
make test-rudp
```

Generate one fresh, random 32-byte pre-shared key for the pair. The key file
contains 64 hex digits. Keep it separate from TCP keys and other routes.
Use a new path so the command cannot overwrite another link's secret.

```sh
umask 077
python3 -c 'import secrets; open("link.key","x").write(secrets.token_hex(32)+"\n")'
```

Run each proxy in its own terminal in that directory. With an HTTP backend
already listening on TCP 8080, start B first.

```sh
bin/tinyproxy -L 'rudp 127.0.0.1:9443 tcp 127.0.0.1:8080 accept_secure=chacha20-poly1305:link.key'
```

Start A and point the client at TCP 8000.

```sh
bin/tinyproxy -L 'tcp 127.0.0.1:8000 rudp 127.0.0.1:9443 secure=chacha20-poly1305:link.key'
```

```sh
curl -v http://127.0.0.1:8000/
```

For separate hosts, provision the same secret securely at both ends. Replace
the two RUDP addresses with B's local listening address and the address A uses
to reach B, respectively. Allow UDP 9443 from A. Leave the client and backend
listeners on loopback unless other machines need them. Use a dedicated UDP
port for each pair. Example configuration files follow.

**A** accepts TCP clients and dials B.

```text
listen tcp 127.0.0.1:8000 rudp 192.0.2.10:9443 secure=chacha20-poly1305:/etc/tinyproxy/link.key
```

**B** accepts the UDP route and connects to the backend.

```text
listen rudp 0.0.0.0:9443 tcp 127.0.0.1:8080 accept_secure=chacha20-poly1305:/etc/tinyproxy/link.key
```

- Both sides support IPv4 and IPv6. Use brackets for IPv6 literals.
- The TCP legs support `keep_alive`. The route supports `bind_wait`,
  `connect_timeout` (5 seconds by default) and per-stream `idle_timeout`
  (60 seconds by default). A's setup deadline includes authentication and
  waiting for B to connect. Set it to allow for the real path delay.
- To send client addresses, add `,proxy_v2` on A and `,accept_proxy_v2` on B.
  Add `,proxy_v2` on B as well only if the backend understands PROXY v2.
  A can consume an incoming header with `,accept_proxy_v2` on a trusted listener.
  The peer header travels inside the authenticated stream.
- SNI sniffing, broadcast mode, Unix sockets, builtins and raw UDP clients
  are outside the scope of these routes. Plain `udp` routes remain separate.

## Session and failure behavior

A sends its first handshake only when a TCP client arrives. One A–B round trip
establishes keys. A can then send the first request bytes immediately, without
waiting for a backend-ready reply. A warm session skips the handshake for
subsequent TCP clients. No application data travels in a handshake packet.

Once the last stream closes, A caches the session for 60 seconds and B for
90 seconds. No idle heartbeats are sent. A listener accepts one authenticated
dialer at a time. A new proven session displaces the old one and closes its
streams. Keep UDP routing stable and avoid load balancing across replicas.
A NAT port change, peer crash or lost shutdown packet may cause a client to
fail before a new connection negotiates fresh keys.

A stream that fails is never restarted automatically on another session.
After a disconnect a POST may already have taken effect. Applications that
retry operations with side effects still need their own idempotency mechanism.

## TR1 wire format

All integers use network byte order. Datagram payloads are at most 1200 bytes.
The protocol uses the existing key file format and libsodium primitives. It has
its own wire format. Peers must run compatible builds.

| Packet | Fields in order |
| --- | --- |
| Hello | `TR1H`, A random (32 bytes), HMAC-SHA256 (32 bytes) |
| Challenge | `TR1S`, A random (32), B random (32), HMAC-SHA256 (32) |
| Protected | `TR1D`, session ID (8), packet number (8), encrypted type and body, tag (16) |

The pre-shared key authenticates every byte before each handshake MAC. Each
traffic key is HMAC-SHA256 with the same secret over the first 68 challenge
bytes followed by a single direction byte, 0 for A to B or 1 for B to A.
The session ID is the first eight bytes of B's random. B keeps one candidate for
up to five seconds and promotes it only on a valid protected packet. Normally
the first stream segment serves as confirmation. A can confirm separately
while waiting for an incoming PROXY header. There is no forward secrecy.

Each direction numbers protected packets from 1. ChaCha20-Poly1305 IETF uses
four zero bytes followed by the packet number as its nonce. The 20-byte header
is authenticated associated data. The receiver verifies the tag before updating
its 4096-packet replay window. A retry keeps the stream sequence and takes a
fresh packet number, so its ciphertext changes. Packet lengths and timing
remain visible.

| Encrypted type | Body |
| --- | --- |
| 1 Segment | Stream ID (4), sequence (8), flags (1), up to 1150 bytes |
| 2 ACK | Stream ID (4), next deliverable sequence (8), selective bitmap (8) |
| 3 Probe | Stream ID (4), requests a fresh ACK after a blocked receive window |
| 4 Reset | Stream ID (4), abort this stream |
| 5 Close | Empty, best-effort session shutdown |
| 6 Confirm | Empty, confirms a pending handshake |

A assigns increasing nonzero stream IDs. The sequence starts at zero independently
in each direction. A's segment zero begins with a one-byte length and 0, 28 or
52 bytes of PROXY information. B validates this before connecting. B's segment
zero signals a successful connection. Either opener can carry application
bytes. Flag bit 0 marks the last segment of one direction. The local TCP write
side closes after the corresponding bytes drain. A bounded history of completed
streams allows a lost final ACK to be sent again.

## Sequencing and limits

- Each direction holds up to 64 segments per stream. Bitmap bit 0 describes
  the ACK's base sequence. A selective ACK releases the sender's copy. Only
  advancing the base grants more receive space. TCP backpressure can therefore
  stop one stream while other streams make progress.
- Three newly acknowledged higher segments trigger fast retransmission.
  Timers use smoothed RTT and variation, skip ambiguous samples, and back off
  after loss. A segment gets at most 12 retries. The stream deadline may
  expire sooner.
- The send queue rotates among streams. Each direction starts with a shared
  10-segment congestion window, grows to at most 256 and cuts the window on
  loss. New data and retries share a burst limit. The controller is experimental.
- At 100 ms RTT the 64 × 1150-byte window bounds one full-size stream at about
  5.9 Mbit/s before losses. The aggregate 256-segment ceiling is about
  23.6 Mbit/s at that RTT. This design favors short exchanges. Measure bulk
  throughput, CPU and loss on the actual route before switching traffic.
- The main libevent loop owns the UDP socket, stream state and TCP legs.
  Increasing `-w` does not parallelize this transport. Each route allows up
  to 4096 active streams. Size file descriptor and memory limits accordingly.
  Exhausting the 32-bit ID space requires draining the session before reuse.

## Verification

`make test-rudp` uses Python's standard library on POSIX. It launches separate
proxy processes and a UDP relay that injects loss, reordering, duplication,
tampering and replay. Tests check byte equality, half-close, lost final ACK,
backpressure, server greetings, concurrent streams, restart behavior, invalid
configurations, PROXY v2, wrong keys and IPv6 when available.

For a latency check, insert a relay delaying each UDP direction by 50 ms.
Use a local HTTP backend, open a fresh client TCP connection per request
and time through receipt of the full response. Separate the first connection
from the next 20. A warm link should need one A–B round trip for a small
request and response on a lossless path. A cold link adds one for key setup.
