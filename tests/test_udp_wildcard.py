import asyncio
import ipaddress
import os
import socket
import struct
import sys
from contextlib import contextmanager
from functools import cache

from .support import (
	LISTEN_HOST,
	PROXY_PORT,
	PROXY_V2_SIG,
	SkipTest,
	parse_proxy_v2_udp4_packet,
	run_tinyproxy_with_conf,
)


@contextmanager
def udp_socket(family: int = socket.AF_INET):
	host = "::1" if family == socket.AF_INET6 else LISTEN_HOST
	if family == socket.AF_INET6 and not socket.has_ipv6:
		raise SkipTest("IPv6 unavailable")
	with socket.socket(family, socket.SOCK_DGRAM) as sock:
		try:
			sock.bind((host, 0))
		except OSError as exc:
			if family == socket.AF_INET6:
				raise SkipTest(f"IPv6 loopback unavailable: {exc}") from exc
			raise
		sock.settimeout(3)
		yield sock


def windows_ipv4_targets() -> list[str]:
	# Windows can bind 127.0.0.2 yet reject it as an IP_PKTINFO source
	# (WSAEADDRNOTAVAIL). Winsock's ..localmachine lists registered addresses.
	# Pass bytes so Python doesn't try to IDNA-encode the empty labels.
	entries = socket.getaddrinfo(b"..localmachine", 0, socket.AF_INET, socket.SOCK_DGRAM)
	for entry in entries:
		host = entry[4][0]
		ip = ipaddress.IPv4Address(host)
		if ip.is_loopback or ip.is_unspecified or ip.is_multicast or ip.is_link_local:
			continue

		# Check this local path independently before starting tinyproxy.
		with udp_socket() as client, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
			client.settimeout(1)
			probe.settimeout(1)
			try:
				probe.bind((host, 0))
				client.sendto(b"probe", probe.getsockname())
				data, peer = probe.recvfrom(16)
				if (data, peer) != (b"probe", client.getsockname()):
					continue
				probe.sendto(data, peer)
				if client.recvfrom(16) == (data, probe.getsockname()):
					return [LISTEN_HOST, host]
			except OSError as exc:
				print(f"Local UDP probe for {host} failed: {exc}")

	if os.environ.get("GITHUB_ACTIONS") == "true":
		raise AssertionError("Windows runner needs a reachable second local IPv4 address")
	return [LISTEN_HOST]


@cache
def ipv4_targets() -> list[str]:
	if sys.platform == "win32":
		return windows_ipv4_targets()

	# Darwin and FreeBSD require an explicit lo0 alias for 127.0.0.2.
	with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
		try:
			probe.bind(("127.0.0.2", 0))
		except OSError:
			return [LISTEN_HOST]
	return [LISTEN_HOST, "127.0.0.2"]


async def receive(sock: socket.socket) -> tuple[bytes, tuple[str, int]]:
	# Also works on Python versions without loop.sock_recvfrom().
	data, addr = await asyncio.to_thread(sock.recvfrom, 1024)
	return data, addr[:2]


def check_proxy_header(packet: bytes, client: socket.socket, target: tuple[str, int]) -> bytes:
	if client.family == socket.AF_INET:
		src, dst, payload = parse_proxy_v2_udp4_packet(packet)
		assert src == client.getsockname()
		assert dst == target, f"PROXY v2 destination {dst}, expected {target}"
		return payload

	# The IPv6 header makes an accidental wildcard destination visible even
	# when ::1 is the only available IPv6 address on the test machine.
	host, port = client.getsockname()[:2]
	expected = (
		PROXY_V2_SIG + struct.pack("!BBH", 0x21, 0x22, 36)
		+ socket.inet_pton(socket.AF_INET6, host)
		+ socket.inet_pton(socket.AF_INET6, target[0])
		+ struct.pack("!HH", port, target[1])
	)
	assert packet.startswith(expected), f"bad UDP6 PROXY header: {packet[:52]!r}"
	return packet[len(expected):]


async def check_wildcard_forwarding(family: int, hosts: list[str], proxy_v2: bool) -> None:
	wildcard = "[::]" if family == socket.AF_INET6 else "0.0.0.0"
	with udp_socket() as backend, udp_socket(family) as client:
		options = " proxy_v2" if proxy_v2 else ""
		conf = (
			f"listen udp {wildcard}:{PROXY_PORT} "
			f"udp {LISTEN_HOST}:{backend.getsockname()[1]}{options}\n"
		)
		async with run_tinyproxy_with_conf(
			os.environ["TINYPROXY_BIN"], conf, args=["-w", "2"], proto="udp",
		):
			requests = []
			for host in hosts:
				target = (host, PROXY_PORT)
				client.sendto(host.encode(), target)
				payload, peer = await receive(backend)
				if proxy_v2:
					payload = check_proxy_header(payload, client, target)
				assert payload == host.encode()
				requests.append((payload, peer, target))

			# Leave both requests outstanding from the same client IP and port.
			for payload, peer, target in reversed(requests):
				backend.sendto(payload, peer)
				try:
					got, source = await receive(client)
				except TimeoutError as exc:
					raise AssertionError(
						f"backend replied to {peer}, client {client.getsockname()} "
						f"timed out waiting for {target} (proxy_v2={proxy_v2})"
					) from exc
				assert got == payload
				assert source == target, f"reply from {source}, expected {target}"


async def test_udp_wildcard_loopback() -> None:
	await check_wildcard_forwarding(socket.AF_INET, [LISTEN_HOST], proxy_v2=False)


async def test_udp_wildcard_reply_source() -> None:
	hosts = ipv4_targets()
	if len(hosts) < 2:
		raise SkipTest("multi-address test requires a second local IPv4 address")
	print(f"UDP wildcard targets: {hosts}")
	await check_wildcard_forwarding(socket.AF_INET, hosts, proxy_v2=False)


async def test_udp_wildcard_proxy_v2() -> None:
	await check_wildcard_forwarding(socket.AF_INET, ipv4_targets(), proxy_v2=True)


async def test_udp6_wildcard_roundtrip() -> None:
	await check_wildcard_forwarding(socket.AF_INET6, ["::1"], proxy_v2=False)


async def test_udp6_wildcard_proxy_v2() -> None:
	await check_wildcard_forwarding(socket.AF_INET6, ["::1"], proxy_v2=True)


async def test_udp_wildcard_builtin() -> None:
	conf = f"listen udp 0.0.0.0:{PROXY_PORT} builtin client_addr\n"
	with udp_socket() as client:
		async with run_tinyproxy_with_conf(os.environ["TINYPROXY_BIN"], conf, proto="udp"):
			target = (ipv4_targets()[-1], PROXY_PORT)
			client.sendto(b"hello", target)
			got, source = await receive(client)
			assert got == f"{LISTEN_HOST}:{client.getsockname()[1]}\n".encode()
			assert source == target, f"reply from {source}, expected {target}"


TESTS = [
	("test_udp_wildcard_loopback", test_udp_wildcard_loopback),
	("test_udp_wildcard_reply_source", test_udp_wildcard_reply_source),
	("test_udp_wildcard_proxy_v2", test_udp_wildcard_proxy_v2),
	("test_udp6_wildcard_roundtrip", test_udp6_wildcard_roundtrip),
	("test_udp6_wildcard_proxy_v2", test_udp6_wildcard_proxy_v2),
	("test_udp_wildcard_builtin", test_udp_wildcard_builtin),
]
