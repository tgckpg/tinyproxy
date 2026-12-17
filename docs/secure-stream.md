# Protected TCP links (TPS v1)

This is an experimental tinyproxy-to-tinyproxy transport. It authenticates
both proxies using a shared secret and protects every byte between them,
including an optional PROXY v2 header. The two outside connections still
speak their original application protocol. A proxy with the key can claim
any address, so only grant a key to a trusted peer.

## Setup

Build with libevent, libsodium and pkg-config. For example, on Debian install
`build-essential pkg-config libevent-dev libsodium-dev`. On macOS use
`brew install pkgconf libevent libsodium`. Run `make clean all` after updating.

Generate a separate 32-byte key for each pair of endpoints. Run the following
once in a private directory, then securely install the same file on both hosts
as `/etc/tinyproxy/edge.key`. Make it readable only by the service account.
Use a fresh filename to avoid overwriting a key.

```sh
umask 077
openssl rand -hex 32 > edge.key
```

Keys are exactly 64 hex characters with an optional LF or CRLF. Use a path
without whitespace, comma or `#`. In Kubernetes, mount the same Secret as a
file at each end. Key files are loaded at startup. Rotate by updating both
ends and restarting. There is no key lookup per connection or plaintext
fallback.

The edge proxy listens for ordinary TCP and sends PROXY v2 to its peer
inside the encrypted stream. The peer consumes the header and sends ordinary
TCP to the application.

```text
# Edge
listen tcp :443 tcp 10.0.0.2:9443 secure=chacha20-poly1305:/etc/tinyproxy/edge.key,proxy_v2
# Peer on 10.0.0.2
listen tcp 10.0.0.2:9443 tcp 127.0.0.1:443 accept_secure=chacha20-poly1305:/etc/tinyproxy/edge.key,accept_proxy_v2
```

Remove both PROXY options if client addresses are unnecessary. To forward
the original address to a PROXY-aware application, also enable `proxy_v2`
on the second route. A relay can use both `accept_secure` and `secure` on one
route, with a different key on each hop. The relay has access to plaintext.

For a local smoke test use the following routes together in a config file.
Connect to 127.0.0.1:9000 with netcat. The reply should contain the original
client's loopback address and ephemeral port.

```text
listen tcp 127.0.0.1:9000 tcp 127.0.0.1:9001 secure=chacha20-poly1305:edge.key,proxy_v2
listen tcp 127.0.0.1:9001 builtin client_addr accept_secure=chacha20-poly1305:edge.key,accept_proxy_v2
```

## Wire format

After TCP connects both peers immediately send a 39-byte hello. All integers
are unsigned and big endian. Each peer checks the first six bytes against
its own configuration and requires the opposite role. There is no negotiation.

| Offset | Size | Value |
| --- | --- | --- |
| 0 | 4 | ASCII TPS and byte 0x01 |
| 4 | 1 | Suite 1 for IETF ChaCha20-Poly1305 |
| 5 | 1 | PROXY v2 mode, 0 or 1 |
| 6 | 1 | Sender role, 0 for dialer, 1 for listener |
| 7 | 32 | Fresh random bytes from libsodium |

Each sender uses a separate traffic key. With `||` denoting concatenation
and the final sender role encoded as one byte, the key is

```text
HMAC-SHA-256(PSK, dialer_hello || listener_hello || sender_role)
```

Both complete hellos are included in that order. The initial exchange
typically adds one round trip to TCP connection setup. Each side must
verify its peer's empty record at sequence 0 before releasing data. The
listener waits for authentication and the requested PROXY header before
opening the backend. Each handshake has an absolute `connect_timeout` budget
(default 5 seconds) separate from the TCP connect timeout.

A record is a two-byte plaintext length, ciphertext of that length, and a
16-byte tag. The two length bytes are authenticated as associated data.
The nonce is four zero bytes followed by the 64-bit sequence number. Each
direction counts records independently starting at zero. The counter is
implicit, never wraps, and is never reset with the same traffic key.

Subsequent records carry 1 to 16,384 bytes or an empty authenticated
half-close. When enabled, PROXY v2 is the first part of the dialer's
plaintext. Record boundaries are independent of socket reads. After a
half-close the sender drains its output and shuts down that direction of
TCP. The receiver requires a valid final record before accepting TCP EOF.
The opposite direction may continue. Authentication errors, record
reordering, replay, oversized lengths and unexpected EOF abort the link.
A TCP reset is requested on failure. Previously verified data may already
have reached the application.

## Limits and extensions

The protocol exposes lengths, timing and hello metadata. It has no forward
secrecy. Anyone who obtains the PSK can derive the keys for recorded sessions.
It requires a working system random source and distinct keys per trust boundary.
It does not authenticate an original client to the application, prevent a
trusted peer from lying, or stop an attacker from dropping traffic. The
cryptographic primitives come from libsodium. This protocol has not been
independently audited.

To add an AEAD suite, implement the `secure_cipher` callbacks and add a
unique name and wire ID to the registry in `src/secure_cipher.c`. V1
provides a 32-byte directional key, an implicit sequence and the length
bytes. The implementation supplies the tag size and maps sequence numbers
to unique nonces. It must authenticate empty records, support verification
with NULL output for them, and enforce the cipher's usage limits. Changes
to the handshake, KDF or framing require a new protocol version.
