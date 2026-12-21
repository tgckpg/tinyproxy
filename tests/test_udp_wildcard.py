import asyncio
import os
import socket
import sys

from .support import (
	LISTEN_HOST,
	PROXY_PORT,
	SkipTest,
	parse_proxy_v2_udp4_packet,
	run_tinyproxy_with_conf,
)


def udp_socket() -> socket.socket:
	if not sys.platform.startswith("linux"):
		raise SkipTest("uses Linux 127/8 loopback addresses")

	sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
	sock.bind((LISTEN_HOST, 0))
	sock.setblocking(False)
	return sock


async def receive(sock: socket.socket) -> tuple[bytes, tuple[str, int]]:
	return await asyncio.wait_for(
		asyncio.get_running_loop().sock_recvfrom(sock, 1024), timeout=3.0
	)


async def check_wildcard_forwarding(proxy_v2: bool) -> None:
	# Leave both requests outstanding from the same client IP and port.
	with udp_socket() as backend, udp_socket() as client:
		options = " proxy_v2" if proxy_v2 else ""
		conf = (
			f"listen udp 0.0.0.0:{PROXY_PORT} "
			f"udp {LISTEN_HOST}:{backend.getsockname()[1]}{options}\n"
		)
		async with run_tinyproxy_with_conf(
			os.environ["TINYPROXY_BIN"], conf, args=["-w", "2"], proto="udp",
		):
			requests = []
			for host in ("127.0.0.2", "127.0.0.3"):
				target = (host, PROXY_PORT)
				client.sendto(host.encode(), target)
				payload, peer = await receive(backend)
				if proxy_v2:
					src, dst, payload = parse_proxy_v2_udp4_packet(payload)
					assert src == client.getsockname()
					assert dst == target, f"PROXY v2 destination {dst}, expected {target}"
				assert payload == host.encode()
				requests.append((payload, peer, target))

			# A single remembered address per listener or per peer is insufficient.
			for payload, peer, target in reversed(requests):
				backend.sendto(payload, peer)
				got, source = await receive(client)
				assert got == payload
				assert source == target, f"reply from {source}, expected {target}"


async def test_udp_wildcard_reply_source() -> None:
	await check_wildcard_forwarding(proxy_v2=False)


async def test_udp_wildcard_proxy_v2() -> None:
	await check_wildcard_forwarding(proxy_v2=True)


async def test_udp_wildcard_builtin() -> None:
	conf = f"listen udp 0.0.0.0:{PROXY_PORT} builtin client_addr\n"
	with udp_socket() as client:
		async with run_tinyproxy_with_conf(os.environ["TINYPROXY_BIN"], conf, proto="udp"):
			target = ("127.0.0.2", PROXY_PORT)
			client.sendto(b"hello", target)
			got, source = await receive(client)
			assert got == f"{LISTEN_HOST}:{client.getsockname()[1]}\n".encode()
			assert source == target, f"reply from {source}, expected {target}"


TESTS = [
	("test_udp_wildcard_reply_source", test_udp_wildcard_reply_source),
	("test_udp_wildcard_proxy_v2", test_udp_wildcard_proxy_v2),
	("test_udp_wildcard_builtin", test_udp_wildcard_builtin),
]
