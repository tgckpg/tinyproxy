tinyproxy-protocols(7)

# NAME

tinyproxy-protocols - protocol behavior and forwarding semantics

# DESCRIPTION

This document describes how tinyproxy handles supported transport protocols
and Proxy Protocol v2 forwarding behavior.

# TCP

TCP routes accept client connections and forward bytes to the configured upstream.

Each accepted client connection creates one upstream connection.

## Protected TCP links

The optional `secure` and `accept_secure` settings enable the tinyproxy
TPS v1 protocol between cooperating TCP peers. Both peers exchange random
challenges and prove possession of a shared key. A separate key per direction
protects ordered records using ChaCha20-Poly1305. The receiver verifies each
record before forwarding bytes. An authenticated empty record ends each
direction. The optional PROXY v2 header travels inside the protected stream.

The link adds about one round trip for authentication and 18 bytes per
record of up to 16384 payload bytes. An intermediary terminating a protected
link sees the plaintext. The protocol has no forward secrecy.

# RUDP

The experimental rudp endpoint connects two tinyproxy instances over UDP.
Without key options the link carries plaintext and skips the handshake.
Anyone with access to the path can read, inject or replay traffic.
For authenticated encryption, configure secure on the dialer and
accept_secure on the listener with a shared key. An authenticated handshake
establishes directional ChaCha20-Poly1305 keys. There is no automatic fallback.

Multiple independent TCP streams share the route. Each stream has
ordered delivery, selective acknowledgements and bidirectional half-close.
Every retransmission uses a fresh packet number. A direct route has one peer.
An authenticated replacement closes existing streams. Plaintext sessions
can only replace idle sessions. There is no forward secrecy.

The direct dialer retains idle session state for 60 seconds without sending keepalives.
The listener allows a further 30 seconds. Processing runs on the main
event loop. See docs/rudp.md for configuration and protocol limits.

## Reverse RUDP

With builtin origin the edge accepts TCP clients and authenticated UDP
registrations. The origin initiates the handshake from its RUDP listener
to the configured edge. The edge still uses secure and the origin uses
accept_secure. Both are required. The edge assigns each new client to one
of up to 64 origins in round-robin order. Stream IDs, congestion control
and replay windows belong to the selected session.

The origin sends a protected heartbeat every 3 seconds. A session expires
after 9 seconds of silence. The origin re-registers automatically. Loss of
a session closes its streams and leaves the other sessions running.

# UDP

UDP routes listen for datagrams and forward them to the configured upstream.

UDP is connectionless, but the proxy keeps a small per-client mapping internally so upstream replies can be sent back to the correct original client address.

The current UDP implementation is intentionally simple:

- IPv4 and IPv6 wildcard listeners (0.0.0.0 and [::]) send unicast
  replies from the local IP that received the request. Linux, macOS,
  FreeBSD and Windows support this for assigned unicast addresses.
  On Windows, binding a socket to another loopback address such as
  127.0.0.2 can succeed even when Winsock rejects that reply source
  with WSAEADDRNOTAVAIL (10049).
- Each client address, client port and local receiving IP has its own
  upstream socket so delayed replies retain the correct source address.
  The broadcast_reply=upstream option still uses the upstream endpoint.
- Idle client mappings are expired after a timeout.
- No attempt is made to provide delivery guarantees.
- No attempt is made to reassemble fragmented UDP traffic.

# Proxy Protocol V2

tinyproxy adds a Proxy Protocol v2 header so the upstream can recover:

- source IP
- source port
- destination IP
- destination port
- transport protocol

The `proxy_v2` option makes tinyproxy send a Proxy Protocol v2 header to the upstream server.

This is useful when the upstream server needs to know the original client address and port, but the proxy itself would otherwise hide that information.

## TCP Proxy Protocol v2

For TCP routes, tinyproxy writes one Proxy Protocol v2 header before forwarding the client stream.

With `accept_proxy_v2`, the TCP listener first requires and consumes an incoming
v2 header. The received client and destination addresses are used for
logging, `builtin client_addr`, and any new upstream `proxy_v2` header. Remaining client
bytes are forwarded unchanged. Configure `accept_proxy_v2,proxy_v2` to relay
the connection information across two proxy hops. Restrict the incoming
listener to trusted senders. Without `accept_secure` the header is unauthenticated.

The upstream must understand Proxy Protocol v2. If it does not, the upstream will see binary header bytes before the application payload and will likely fail.

## UDP Proxy Protocol v2

For UDP routes, tinyproxy prepends a Proxy Protocol v2 header to each forwarded client datagram.

The upstream receives:

```
PROXY_V2_HEADER + ORIGINAL_UDP_PAYLOAD
```

The header records the local destination IP and port for unicast requests.
IPv6 uses INET6/DGRAM with a 36-byte address block.

For IPv4 UDP, the header uses:

```
version/command = PROXY
family/proto    = INET/DGRAM
address length  = 12
```

This behavior is intended to match the useful subset of Proxy Protocol v2 used by load balancers that need to preserve client address information for UDP services.

AWS documents Proxy Protocol v2 support on Network Load Balancer target groups, and its AWS networking blog notes that UDP is supported even though the walkthrough focuses on TCP:

<https://aws.amazon.com/blogs/networking-and-content-delivery/preserving-client-ip-address-with-proxy-protocol-v2-and-network-load-balancer/>

<https://docs.aws.amazon.com/elasticloadbalancing/latest/network/load-balancer-target-groups.html>

# SEE ALSO

tinyproxy(1), tinyproxy.conf(5)
