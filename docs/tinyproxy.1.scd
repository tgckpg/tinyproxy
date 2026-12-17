tinyproxy(1)

# NAME

tinyproxy - lightweight TCP/UDP proxy

# SYNOPSIS

*tinyproxy* [options]

# DESCRIPTION

tinyproxy forwards TCP and UDP traffic between endpoints.

Supported endpoint types:
- TCP
- UDP
- RUDP (experimental TCP relay over UDP with optional encryption)
- UNIX stream sockets
- UNIX datagram sockets
- file backends
- Some builtin backends

Features:
- PROXY protocol v2
- idle and connect timeouts
- keep-alive support
- multiple routes
- IPv4 and IPv6

Routes may be configured using a config file or directly from the command line with *-L*.

# OPTIONS

*-w* <workers>
	Number of worker threads.

	0 = auto

	The main thread is not counted. For example, -w 1 creates
	one worker thread and one main thread.

	Default: 1

*-c* <config>
	Load configuration file.

*-L* <route>
	Add a route using the same syntax as one config file line.
	May be specified multiple times.

*-v*
	Show version information.

*-h*
	Show help.

# CONFIGURATION

Each route uses the following syntax:

	listen <listen-proto> <listen-endpoint> <backend-proto> <backend-endpoint> [options...]

Supported protocols:
- tcp
- udp
- rudp
- unix
- unix-dgram
- file

# CONFIGURATION EXAMPLES

Forward TCP traffic:

	listen tcp 0.0.0.0:80 tcp 10.0.1.1:80

Enable PROXY protocol v2 and keep-alive:

	listen tcp 0.0.0.0:443 tcp 10.0.1.1:443 proxy_v2 keep_alive

Accept v2 from a trusted load balancer and send v2 upstream:

	listen tcp 127.0.0.1:443 tcp 10.0.1.1:443 accept_proxy_v2,proxy_v2

Protect a link between tinyproxy instances using a shared key file:

	listen tcp :443 tcp 10.0.0.2:9443 secure=chacha20-poly1305:/etc/tinyproxy/edge.key

On the receiving host:

	listen tcp 10.0.0.2:9443 tcp 127.0.0.1:443 accept_secure=chacha20-poly1305:/etc/tinyproxy/edge.key

Forward UDP traffic:

	listen udp 0.0.0.0:5353 udp 10.0.1.1:53

Forward to UNIX socket:

	listen tcp 127.0.0.1:8080 unix /tmp/backend.sock

Serve static HTTP response from file:

	listen tcp 127.0.0.1:8080 file /tmp/response.http

# COMMAND LINE EXAMPLES

Run with config file:

	tinyproxy -c /etc/tinyproxy.conf

Define routes directly from the command line:

	tinyproxy \
		-L "tcp 0.0.0.0:80 tcp 10.0.1.1:80" \
		-L "tcp 0.0.0.0:443 tcp 10.0.1.1:443 proxy_v2"

# EXIT STATUS

*0*
	Success.

*1*
	Failure.

# SEE ALSO

	https://github.com/tgckpg/tinyproxy

# AUTHORS

Penguin ts
