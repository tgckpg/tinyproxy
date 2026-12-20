# tinyproxy reliable UDP link

This experimental transport carries TCP streams between two tinyproxy instances.
A client still speaks ordinary TCP to A. B opens one TCP connection to the
configured backend per stream. Only the A–B hop uses UDP. Encryption is optional.
HTTP, TLS and server-first protocols can run inside it.

Use this on a test route first. The protocol and congestion controller are new
and have had no independent security review. Both proxies see the application
bytes. Use end-to-end TLS where the application requires it.

```sh
make
make test-rudp
```

## Plaintext on loopback

Omit both key options to forward TCP streams over plaintext RUDP. For two
local HTTP apps, put both routes in one file and run `bin/tinyproxy -c local.conf`.
Point the client at `http://127.0.0.1:8000/` with its HTTP backend on port 8080.

```text
listen rudp 127.0.0.1:9443 tcp 127.0.0.1:8080
listen tcp 127.0.0.1:8000 rudp 127.0.0.1:9443
```

The routes can also run in separate processes. Plaintext has no key file,
handshake, authentication or encryption. All data and any PROXY v2 addresses
are visible. Anyone able to reach the listener can attempt to connect to the
backend. Local processes may also have access to loopback. A party on the
path can forge data, ACKs or resets, or replay a request. Use plaintext only
where you accept those risks. Startup logs warn about each plaintext route.

## Encrypted links

Set `secure` on A and `accept_secure` on B. The mode is fixed per route.
A key on just one end prevents communication. An invalid key configuration
fails startup. Protected routes never negotiate down to plaintext.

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
  The peer header has the same protection as the rest of the link.
- SNI sniffing, broadcast mode, Unix sockets, builtins and raw UDP clients
  are outside the scope of these routes. Plain `udp` routes remain separate.

## Session and failure behavior

In plaintext mode A sends a stream opener as soon as a TCP client arrives
and any required incoming PROXY header is complete. Queued application bytes
can travel with that opener. B accepts a new session only while idle. If A
crashes with live streams, a replacement may have to wait for B's idle timeout.

In encrypted mode A sends its first handshake when a TCP client arrives. One A–B round trip
establishes keys. A can then send the first request bytes immediately, without
waiting for a backend-ready reply. A warm session skips the handshake for
subsequent TCP clients. No application data travels in a handshake packet.

Once the last stream closes, A caches the session for 60 seconds and B for
90 seconds. No idle heartbeats are sent. Each listener has one dialer at
a time. A new authenticated session displaces the old one and closes its
streams. Keep UDP routing stable and avoid load balancing across replicas.
A NAT port change, peer crash or lost shutdown packet may cause a client to
fail before a new connection starts a fresh session.

A stream that fails is never restarted automatically on another session.
After a disconnect a POST may already have taken effect. Applications that
retry operations with side effects still need their own idempotency mechanism.

## TR1 wire format

All integers use network byte order. Datagram payloads are at most 1200 bytes.
Both modes share stream framing and loss recovery. Plaintext omits the
16-byte tag and keeps the same body limit, for a maximum of 1184 bytes.
The TR1 handshake and segment format are unchanged. Upgrade both endpoints
to enable the larger window. Existing route options and keys still work.

| Packet | Fields in order |
| --- | --- |
| Plain opener | `TR1O`, session ID (8), packet number (8), type and body |
| Plain traffic | `TR1P`, session ID (8), packet number (8), type and body |
| Hello | `TR1H`, A random (32 bytes), HMAC-SHA256 (32 bytes) |
| Challenge | `TR1S`, A random (32), B random (32), HMAC-SHA256 (32) |
| Protected | `TR1D`, session ID (8), packet number (8), encrypted type and body, tag (16) |

For plaintext, A picks a random nonzero 64-bit session ID. Before receiving
a reply, A marks sequence-zero segments as `TR1O`, including retries. Only
these can start a session. Later traffic uses `TR1P`. Each side checks the
source address, port, session ID and packet number. B remembers 64 retired
IDs to ignore delayed openers. This history disappears on restart. A replayed
opener can repeat a request, including a POST, after restart or eviction.

For encrypted routes, the pre-shared key authenticates every byte before each handshake MAC. Each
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

| Type | Body |
| --- | --- |
| 1 Segment | Stream ID (4), sequence (8), flags (1), up to 1150 bytes |
| 2 ACK | Stream ID (4), next deliverable sequence (8), selective bitmap (1–32 words of 8 bytes) |
| 3 Probe | Stream ID (4), requests a fresh ACK after a blocked receive window |
| 4 Reset | Stream ID (4), abort this stream |
| 5 Close | Empty, best-effort session shutdown |
| 6 Confirm | Empty, confirms a pending encrypted handshake |
| 7 Window | Empty, advertises support for 2048 receive slots and extended ACKs |

A assigns increasing nonzero stream IDs. The sequence starts at zero independently
in each direction. A's segment zero begins with a one-byte length and 0, 28 or
52 bytes of PROXY information. B validates this before connecting. B's segment
zero signals a successful connection. Either opener can carry application
bytes. Flag bit 0 marks the last segment of one direction. The local TCP write
side closes after the corresponding bytes drain. A bounded history of completed
streams allows a lost final ACK to be sent again.

## Sequencing and limits

- Every session starts with the original 64 slots per stream and direction.
  Each receiver sends a Window packet on each of its first three incoming
  stream segments. This adds no round trip. Receipt allows the sender to
  use up to 2048 slots on all streams in that direction. Older TR1 peers
  ignore Window. If all offers are lost, the sender stays at 64 slots
  until the next session. The two directions upgrade independently.
- The ACK body stays at 20 bytes for in-order traffic. Bit 0 of the first
  word describes the base. Bit j of word i describes base + 64*i + j,
  starting with the least significant bit of each network-order word.
  Trailing zero words can be omitted. A receiver appends words only if a
  segment at offset 64 or higher is buffered, which a legacy sender cannot
  transmit. Selective ACKs release sender copies. Only advancing the base
  grants more receive space. A blocked TCP leg holds back its own stream.
- In-order bulk ACKs are batched every four segments or 2 ms. Openers,
  gaps, duplicates, FIN, probes and TCP window updates get immediate ACKs.
  Rings grow on demand. Each route buffers up to 16384 out-of-order or
  TCP-blocked segments across all streams, in addition to TCP buffers.
  The UDP socket requests 2 MiB per direction, subject to OS limits.
- Three newly acknowledged higher segments trigger one fast retransmission
  of a missing segment. After its first retry, only a timeout can trigger
  another retry. Timers use smoothed RTT and variation, skip ambiguous
  samples, and back off after loss. The timeout floor is 100 ms, with at
  least 50 ms of slack above the smoothed RTT in normal operation. A
  segment gets at most 12 retries.
  The stream deadline may expire sooner.
- The shared congestion window starts at 10 segments in each direction.
  The cap rises from 256 to 4096 after a Window offer. Fast loss recovery
  retains 70% of the window, while a timeout reduces it to two segments.
  The controller cuts the window at most once per recovery interval.
  Round-robin scheduling and pacing apply across streams. New segments and
  retries share a burst cap of 128 per millisecond (64 before an offer).
- At 100 ms RTT the new window limits alone allow at most 188.4 Mbit/s
  for a single stream and 376.8 Mbit/s across the route, versus 5.9 and
  23.6 Mbit/s with legacy limits. These are bounds for full segments.
  Actual throughput depends on loss, CPU, buffers, pacing and the TCP legs.
- The main libevent loop owns the UDP socket, stream state and TCP legs.
  Increasing `-w` does not parallelize this transport. Each route allows up
  to 4096 active streams. Size file descriptor and memory limits accordingly.
  Exhausting the 32-bit ID space requires draining the session before reuse.

## Verification

`make test-rudp` uses Python's standard library on POSIX. It launches separate
proxy processes and a UDP relay that injects loss, reordering, duplication,
tampering and replay. Tests check byte equality, half-close, lost final ACK,
backpressure, server greetings, concurrent streams, restart behavior, invalid
configurations, PROXY v2, wrong keys and IPv6 when available. Plaintext
tests also check a cold HTTP request with all replies withheld, packet loss,
retired sessions, malformed openers and mismatches in both directions.

The registry simulator uses two encrypted proxies with PROXY v2, a
loopback UDP delay relay and an HTTP/1.1 backend. It exercises POST,
PATCH and digest-checked PUT over each persistent connection, with one
large layer and five concurrent layers, including a run with three injected
drops. It requires neither a Docker daemon nor registry credentials. It
does not simulate compression, TLS, registry storage or rate limiting.

To compare builds, run this from the patched tree for each binary. Times
include setup and finalization. The relay itself can limit throughput.
The default suite uses a 4 MiB layer and 40 ms of added round-trip delay.

```sh
TINYPROXY_BIN=bin/tinyproxy RUDP_TEST_REPORT=1 \
  RUDP_TEST_LAYER_MIB=16 RUDP_TEST_RTT_MS=40 \
  python3 -m unittest -v tests.test_rudp_push.RegistryPush
```

A separate plaintext test holds back a segment and selective ACKs until
the reported bitmap reaches offset 300, then verifies exact delivery.
Another suppresses every Window offer and checks the legacy limit.

For a latency check, insert a relay delaying each UDP direction by 50 ms.
Use a local HTTP backend, open a fresh client TCP connection per request
and time through receipt of the full response. Separate the first connection
from the next 20. A warm link should need one A–B round trip for a small
request and response on a lossless path. Only a cold encrypted link adds one for key setup.
