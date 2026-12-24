# tinyproxy

An L4 proxy designed to act as a tiny transparent shim.

## Philosophy

1. Should feel like an inet utility.
2. Be simple and effective.
3. Be performant and explicit.
4. Run in the foreground.

## Configuration

Configuration is line-based:

```text
listen <listen-proto> <listen-endpoint> <backend-proto> <backend-endpoint> [options...]
```

Example routes:

```sh
tinyproxy \
    -L "tcp :31232 tcp 127.0.0.1:41232" \
    -L "udp :31232 udp 127.0.0.1:41232"
```

Docker example:

```sh
docker run --rm ghcr.io/tgckpg/tinyproxy:v0.2.8-debian-slim \
  -L "tcp :443 tcp 10.0.1.1:443 proxy_v2,keep_alive"
```

To receive PROXY protocol v2 from a trusted TCP load balancer and preserve
its client IP when forwarding to another v2-aware server:

```sh
tinyproxy -L "tcp 127.0.0.1:443 tcp 10.0.1.1:443 accept_proxy_v2,proxy_v2"
```

`accept_proxy_v2` requires a v2 header on every connection. Limit access to
this listener to trusted senders; a PROXY header can claim any source IP.

Minecraft Bedrock public-to-LAN proxy

Makes a remote Minecraft Bedrock server appear as a LAN server.

```sh
tinyproxy \
    -L "udp :19132 udp 123.123.123.123:19132 broadcast_reply=listen"
```

Run with config file:

```sh
tinyproxy -c tinyproxy.conf
```

check example/tinyproxy.conf or use `man 5 tinyproxy` after `make install-man` for details

## Protected TCP links (experimental)

Build with libevent, libsodium and pkg-config. Two tinyproxy processes can
authenticate and encrypt a TCP hop, including its optional PROXY v2 header.
Use `secure` on the dialer and `accept_secure` on the listener with the same
random key file. For example, place one route on each host.

```text
listen tcp :443 tcp 10.0.0.2:9443 secure=chacha20-poly1305:/etc/tinyproxy/edge.key,proxy_v2
listen tcp 10.0.0.2:9443 tcp 127.0.0.1:443 accept_secure=chacha20-poly1305:/etc/tinyproxy/edge.key,accept_proxy_v2
```

See [key generation, a local test and the wire format](docs/secure-stream.md).
Use a different key per link. The protocol has no forward secrecy.

## Reliable UDP between two tinyproxy instances

The experimental [RUDP transport](docs/rudp.md) carries independent TCP
streams over a UDP route between two peers. Omit both key options for
plaintext on a trusted link. Use `secure` on the dialer and `accept_secure`
on the listener for authenticated encryption. The modes must match.

### Reverse RUDP for an origin behind NAT

The origin can initiate the encrypted link before any TCP clients arrive.
Put the first line on the edge and the second on the origin. Replace the
example edge IP and backend, and install the same private key on both hosts.

```text
listen tcp 0.0.0.0:443 builtin origin origin=rudp:33000,secure=chacha20-poly1305:/etc/tinyproxy/link.key,proxy_v2,keep_alive
listen rudp :31380 tcp 10.0.2.14:443 accept_secure=chacha20-poly1305:/etc/tinyproxy/link.key,edge=192.0.2.10:33000,proxy_v2,keep_alive
```

Allow TCP 443 and UDP 33000 at the edge. Remove `proxy_v2` on both sides
if the backend expects plain TCP or TLS. See the [loopback demo](examples/reverse-rudp.conf)
and [registration and failover rules](docs/rudp.md#reverse-rudp).

## Non-goals

- TLS termination
- HTTP routing
- general-purpose load balancing beyond round-robin origin selection
- service discovery
- QUIC awareness (just forward 443 udp)
- full HAProxy compatibility

Use HAProxy, Envoy, nginx, Cilium, or a real load balancer if you need those.

## Development status

Before releasing v1.0.0

I'm testing this in prod right now. This might take a long time since I'm one person.

If you found this useful and want to help please do. I really need some help on writing the man pages.

### TODO

These are features that would be nice to have, but I don't need them in my Kubernetes environment.

- Config auto-reload
  - Resolution: just restart it.
  - This ensures a cleaner state. Reloading configuration is hard to handle properly.

- Health checks
  - Resolution: let Kubernetes handle them.

- Domain support
  - Resolution: use an external tool to rewrite the config and restart the proxy.
  - For my setup, I would use initContainers for this.
  - In general, when something requires hostname resolution, I usually end up using a full-featured server instead, such as HAProxy or nginx.
