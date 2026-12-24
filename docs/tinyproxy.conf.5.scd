tinyproxy.conf(5)

# NAME

tinyproxy.conf - tinyproxy configuration file

# DESCRIPTION

tinyproxy.conf defines TCP and UDP forwarding routes.

# GLOBAL OPTIONS

TINYPROXY_RUNTIME_DIR="/tmp/tinyproxy"

# ROUTES

listen <listen-proto> <listen-endpoint> <backend-proto> <backend-endpoint> [options...]

# OPTIONS

proxy_v2
	Send PROXY protocol v2 to the upstream (TCP or UDP). For TCP routes
	with accept_proxy_v2, forward the original source and destination.
	Default: false

accept_proxy_v2
	Require a PROXY protocol v2 header from the incoming TCP connection.
	The header is removed before forwarding data. IPv4 and IPv6 TCP
	addresses, the LOCAL command, the UNSPEC family, and extra TLVs are accepted.
	Restrict this listener to trusted senders. Without accept_secure the
	header is unauthenticated and can claim any client address. Direct
	clients without a header are rejected. Default: false.

secure=chacha20-poly1305:KEY_FILE
	Protect the outgoing TCP or RUDP connection to a tinyproxy peer. Both directions
	are encrypted and authenticated, including the optional proxy_v2 header.
	The peer must enable accept_secure with the same suite and key. Default: off.

accept_secure=chacha20-poly1305:KEY_FILE
	Require an authenticated tinyproxy connection on this TCP or RUDP listener.
	If the sender uses proxy_v2, enable accept_proxy_v2 here. The two peers
	must agree on PROXY mode. Each handshake uses connect_timeout seconds.
	Plain connections and incorrect keys are rejected. Default: off.

	For either option use a file containing 64 random hexadecimal digits
	(32 bytes, optional trailing LF or CRLF). Read once at startup. Generate
	with openssl rand -hex 32 and protect the file from other users. Use a
	separate key per link. The experimental protocol has no forward secrecy.

origin=rudp:PORT
	With a TCP listener and builtin origin, bind UDP PORT on the same IP
	for authenticated origin registrations. Requires secure. This socket
	uses bind_wait and owns the UDP port exclusively.

edge=IP:PORT
	With a RUDP listener and TCP or builtin upstream, register with this numeric edge
	address from the local UDP listener. Use brackets for IPv6. Requires
	accept_secure. Registration retries automatically even without keep_alive.
	On this route proxy_v2 implies accept_proxy_v2. A TCP backend receives
	one validated header. Use accept_proxy_v2 alone to strip it. Builtins
	consume the header locally and use the original client address.

sni_sniff
	Enable passive SNI sniffing for TLS traffic.

	When enabled, tinyproxy inspects bytes already read from the client's
	TLS ClientHello and logs the observed Server Name Indication as
	client_sni=. TLS traffic is not decrypted or modified.

	If no usable SNI is observed, client_sni= contains a bracketed status
	such as <missing>, <not_tls>, <not_observed>, or <parse_error>.

	This option is mainly intended for debugging routes with shared TLS
	upstreams, such as investigating which hostname is associated with
	upstream timeout or reset errors.

	Do not enable this option on stable routes unless the extra diagnostic
	logging is needed. It adds a small bounded parsing cost to client reads.

	Default: false

keep_alive
	Enable keep alive for tcp.
	Default: false

idle_timeout=SECONDS
	Idle timeout for both listen and upstream.
	Default: 60

connect_timeout=SECONDS
	Connection timeout for both listen and upstream.
	Default: 5

bind_wait=SECONDS
	Wait up to SECONDS for the listen address to become available when
	bind(2) fails with EADDRINUSE.

	This is useful during rolling restarts where a replacement process may
	start before the previous process has released the listen port. If the
	address becomes available before the timeout expires, tinyproxy binds it
	and continues startup. Otherwise startup fails.

	The default is 0, which fails immediately.

broadcast_reply=listen
	UDP only. Send upstream replies back to the original client from the listening endpoint.

broadcast_reply=upstream
	UDP/IPv4 only. Forward broadcast requests to the configured upstream and
	send upstream replies back to the original client using raw IPv4 packets
	whose source address and port are the upstream endpoint.

	This lets broadcast-based discovery advertise the upstream address directly,
	so clients can connect to the upstream after discovery instead of sending
	gameplay traffic through tinyproxy. Linux only; requires CAP_NET_RAW.

# ENDPOINTS

tcp [ADDR]:PORT
	Support IPv4, IPv6

udp [ADDR]:PORT
	Support IPv4, IPv6

rudp [ADDR]:PORT
	Experimental reliable UDP link. Use tcp to rudp on the dialer and
	rudp to tcp or builtin on the listener. Without keys the link is plaintext,
	unauthenticated and vulnerable to replay. Use only on trusted paths.
	To encrypt, set secure on the dialer and accept_secure on the
	listener with the same dedicated key. Modes must match. Use a
	dedicated UDP port per pair. A new authenticated dialer replaces the old one.
	Both endpoints support IPv4 and IPv6.

unix /tmp/backend.sock
	Unix sock

unix-dgram /tmp/socket.sock
	Unix sock datagram

file /path/to/file
	File contents in raw bytes

## Builtin

RUDP listeners can run any of the following builtins except origin.
Without PROXY v2, client_addr and log_conn see the RUDP peer address.

builtin origin
	Send each new TCP connection to a registered origin in round-robin
	order. Requires origin=rudp:PORT and secure. If no origin is available,
	close the client. A lost connection is never replayed on another origin.

builtin client_addr
	Returns the observed client address as plain text, then closes.

	Example response: 127.0.0.1:54321

builtin discard
	- TCP: reads and discards client data until the client closes or timeout expires.
	- UDP: silently drops each datagram.

builtin hang
	Accepts the connection/datagram and intentionally produces no response.

	- TCP: the connection remains open until the client closes or the route idle timeout expires.
	- UDP: this is effectively a silent drop.

builtin close
	- TCP: Accepts the connection and immediately closes it without reading or writing.
	- UDP: this is equivalent to discard/drop because UDP has no connection to close.

builtin http_ok
	Returns "HTTP/1.1 200 OK\\r\\nContent-Length: 2\\r\\nConnection: close\\r\\n\\r\\nOK".
	Waits for client to close the connection.

	Useful for probing

builtin log_conn
	Logs the connection.

# EXAMPLES

Forward HTTPS:

	Direct tcp forward with default settings
	- listen tcp 0.0.0.0:443 tcp 10.0.1.10:443

	Upstream accepts proxy protocol v2
	- listen tcp 0.0.0.0:443 tcp 10.0.1.10:443 proxy_v2

	Trusted load balancer sends proxy v2, upstream also accepts it
	- listen tcp 127.0.0.1:443 tcp 10.0.1.10:443 accept_proxy_v2,proxy_v2

Reverse RUDP with a private key shared by both hosts:

	Edge server
	- listen tcp :443 builtin origin origin=rudp:33000,secure=chacha20-poly1305:/etc/tinyproxy/link.key

	Origin server
	- listen rudp :31380 tcp 10.0.2.14:443 accept_secure=chacha20-poly1305:/etc/tinyproxy/link.key,edge=192.0.2.10:33000

Redirect UDP:

	- listen udp 0.0.0.0:53 udp 1.1.1.1:53

Serve a fixed HTTP response:

	$ printf 'HTTP/1.1 200 OK\\r\\nContent-Type: text/plain\\r\\nContent-Length: 14\\r\\nConnection: close\\r\\n\\r\\nhello, world!\\n' > response.http

	- listen tcp 0.0.0.0:8080 file response.http

Rule chaining:

```
Multiple rules can be chained together. This is useful for testing mixed
endpoint paths. For example, the following setup sends a client request
through TCP, UNIX stream sockets, more TCP hops, and finally a static file
backend:

client
	=> tcp :14001
	=> unix /tmp/tinyproxy-chain-4.sock
	=> tcp 127.0.0.1:13003
	=> tcp 127.0.0.1:13002
	=> unix /tmp/tinyproxy-chain-1.sock
	=> file examples/http-response.txt

Configuration:

listen unix /tmp/tinyproxy-chain-1.sock file examples/http-response.txt
listen tcp  :13002                      unix /tmp/tinyproxy-chain-1.sock
listen tcp  :13003                      tcp  127.0.0.1:13002
listen unix /tmp/tinyproxy-chain-4.sock tcp  127.0.0.1:13003
listen tcp  :14001                      unix /tmp/tinyproxy-chain-4.sock
```


# FILES

/etc/tinyproxy.conf

# SEE ALSO

tinyproxy(1)
