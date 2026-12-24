# tinyproxy reliable UDP link

This experimental transport carries TCP streams between two tinyproxy instances.
A client speaks ordinary TCP to A. For each stream B either opens a TCP
connection to the backend or runs a local builtin. Only the A–B hop uses UDP.
Direct links can use plaintext. [Reverse links](#reverse-rudp) require authentication.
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
- SNI sniffing, broadcast mode, Unix sockets and raw UDP clients
  are outside the scope of these routes. Plain `udp` routes remain separate.

## Reverse RUDP

Use this mode when the origin can reach a public edge but has no fixed
public IP or inbound port forwarding. Install a build with reverse support
at both ends. Provision a fresh key as above for this edge route and all
of its trusted origins. Anyone with this key can register to receive clients.
The key in the repository is public and only for local testing.

**A, the edge** accepts TCP on 443 and binds a second socket on UDP 33000.
The registration listener inherits the TCP address, including its IP family.
A wildcard edge replies from the destination IP of the registration packet.

```text
listen tcp 0.0.0.0:443 builtin origin origin=rudp:33000,secure=chacha20-poly1305:/etc/tinyproxy/link.key,proxy_v2,keep_alive
```

**B, the origin** binds local UDP 31380 and registers with the edge at startup.
Replace 192.0.2.10 with the edge's numeric IP. For IPv6 use matching local
and remote families, e.g. `listen rudp [::]:31380` and `edge=[2001:db8::10]:33000`.
The TCP backend can use either address family.

```text
listen rudp :31380 tcp 10.0.2.14:443 accept_secure=chacha20-poly1305:/etc/tinyproxy/link.key,edge=192.0.2.10:33000,proxy_v2,keep_alive
```

- Allow inbound TCP 443 and UDP 33000 at the edge. The origin needs outbound
  UDP to the edge and return traffic. A wildcard origin can register again
  after a local IP change. A specific bind address must remain assigned.
- The origin only accepts the configured edge's replies on the bound port.
  Registration and heartbeats never open a backend connection. The edge
  opens a stream for each client, including silent clients waiting for a greeting.
- With `proxy_v2` on both sides, the origin validates and forwards one header
  to a TCP backend. A builtin uses the client address locally. `edge=` plus `proxy_v2`
  implies `accept_proxy_v2`. Use only `accept_proxy_v2` on B to strip A's
  header, or omit all PROXY options on both sides for an ordinary backend.
  The edge ignores registrations with a mismatched tunnel PROXY mode.
- Both file and repeated `-L` routes check the extra listener for conflicts
  with UDP, RUDP and other registrations. TCP and UDP can share a port number.
  `edge=` identifies a remote destination and reserves no additional port.
- An edge allows up to 64 origin slots, including pending registrations.
  Each confirmed source IP and port has its own session. New TCP connections
  rotate through live sessions. The edge closes new clients immediately when
  none are registered. Registration tests the tunnel only. It cannot tell
  whether the TCP backend will accept the next connection.
- The origin retries registration with backoff from 250 ms to 2 seconds.
  After confirmation it sends an authenticated heartbeat every 3 seconds.
  After 9 seconds without fresh authenticated traffic the session expires
  and the origin registers again. A clean shutdown sends a best-effort close.
  `keep_alive` affects TCP sockets only. The stream timeouts remain independent.
- A replacement from the same source must confirm fresh keys before it
  can displace a session. Losing a session closes its streams. Other origins
  continue serving their clients. Only new connections can fail over. Replaying
  a partial request could duplicate a write.

For a loopback test run `bin/tinyproxy -c examples/reverse-rudp.conf` from the
repository root. Once both endpoints report establishment, `nc 127.0.0.1 8443`
prints the client's TCP address as received by the demo backend.

## Builtin backends

Direct and reverse RUDP listeners can serve `http_ok`, `client_addr`,
`log_conn`, `close`, `discard` and `hang` without opening a backend socket.
`builtin origin` is reserved for the edge's TCP listener. Each builtin runs
once per stream, after validation of any required PROXY header. With
`accept_proxy_v2`, `client_addr` and `log_conn` use the original client
address. Otherwise they see the RUDP peer's IP and UDP port.

For a local HTTP probe, put these two routes in one config. The example key
is public, so keep both endpoints on loopback.

```text
listen tcp 127.0.0.1:32443 builtin origin origin=rudp:33000,secure=chacha20-poly1305:examples/example.key,proxy_v2,keep_alive
listen rudp 127.0.0.1:31380 builtin http_ok accept_secure=chacha20-poly1305:examples/example.key,edge=127.0.0.1:33000,proxy_v2,keep_alive
```

After registration, `curl -i http://127.0.0.1:32443/` returns HTTP 200 with
the body `OK`. The response and FIN use the same retransmission and
acknowledgement path as TCP backend replies.

## Session and failure behavior

The following cache and handshake rules apply to direct routes.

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
The direct TR1 handshake and segment format are unchanged. Upgrade both
endpoints to enable the larger window. Existing route options and keys still work.

| Packet | Fields in order |
| --- | --- |
| Plain opener | `TR1O`, session ID (8), packet number (8), type and body |
| Plain traffic | `TR1P`, session ID (8), packet number (8), type and body |
| Hello | `TR1H`, A random (32 bytes), HMAC-SHA256 (32 bytes) |
| Challenge | `TR1S`, A random (32), B random (32), HMAC-SHA256 (32) |
| Reverse hello | `TR1R`, PROXY mode (1), B random (31), HMAC-SHA256 (32) |
| Reverse challenge | `TR1E`, echoed mode and B random (32), A random (32), HMAC-SHA256 (32) |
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
The session ID is the first eight bytes of the responder's random. On
direct links B keeps one candidate for up to five seconds and promotes it
only on a valid protected packet. Normally the first stream segment serves
as confirmation. A can confirm separately
while waiting for an incoming PROXY header. There is no forward secrecy.

In reverse mode B sends the hello and A responds. The first byte after
`TR1R` is 1 if B requires a PROXY header and 0 otherwise. A checks that
byte against its own `proxy_v2` setting before sending a challenge.
The distinct handshake prefixes separate registration from direct sessions.
The direction byte still describes application flow. A holds a candidate
for up to five seconds and requires an empty protected Confirm before
assigning clients.
B repeats Confirm every 500 ms until it receives a protected reply, then
uses Confirm as its heartbeat. A answers each fresh Confirm with one Confirm.
Only A answers, so the exchange ends there.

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
| 6 Confirm | Empty, confirms a handshake or probes a reverse registration |
| 7 Window | Empty, advertises support for 2048 receive slots and extended ACKs |

A assigns increasing nonzero stream IDs. The sequence starts at zero independently
in each direction. A's segment zero begins with a one-byte length and 0, 28 or
52 bytes of PROXY information. B validates this before connecting or running
a builtin. B's segment zero signals readiness. Either opener can carry application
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

Reverse tests cover automatic registration, dropped handshake packets,
multiple origins, stale registrations, NAT remapping, wildcard reply
addresses, PROXY forwarding, IPv6 and local listener conflicts.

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
