import asyncio
import errno
import ipaddress
import os
import socket
import struct
import sys
from contextlib import contextmanager
from functools import cache
from itertools import combinations

from .support import (
	LISTEN_HOST,
	PROXY_PORT,
	PROXY_V2_SIG,
	SkipTest,
	parse_proxy_v2_udp4_packet,
	run_tinyproxy_with_conf,
)


@contextmanager
def udp_socket(host: str = LISTEN_HOST):
	family = socket.AF_INET6 if ":" in host else socket.AF_INET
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


def udp_path_works(source: str, target: str) -> bool:
	# Bind both ends before sending. Only the local test environment is probed.
	try:
		with udp_socket(source) as client, udp_socket(target) as probe:
			client.settimeout(1)
			probe.settimeout(1)
			client.sendto(b"probe", probe.getsockname())
			if probe.recvfrom(16) != (b"probe", client.getsockname()):
				return False
			probe.sendto(b"reply", client.getsockname())
			return client.recvfrom(16) == (b"reply", probe.getsockname())
	except OSError as exc:
		# UCRT errno values may differ from the Winsock codes in winerror.
		unreachable = exc.errno in (
			errno.EADDRNOTAVAIL, errno.ENETUNREACH, errno.EHOSTUNREACH,
			errno.ENETDOWN, errno.EACCES,
		) or getattr(exc, "winerror", None) in (10049, 10051, 10065, 10050, 10013)
		if not unreachable and not isinstance(exc, (TimeoutError, ConnectionError)):
			raise
		print(f"Local UDP probe {source} <-> {target} failed: {exc}")
		return False


def windows_ipv4_targets() -> list[str]:
	# Windows can bind 127.0.0.2 yet reject it as an IP_PKTINFO source
	# (WSAEADDRNOTAVAIL). Winsock's ..localmachine lists registered addresses.
	# Pass bytes so Python doesn't try to IDNA-encode the empty labels.
	entries = socket.getaddrinfo(b"..localmachine", 0, socket.AF_INET, socket.SOCK_DGRAM)
	hosts = []
	for entry in entries:
		host = entry[4][0]
		ip = ipaddress.IPv4Address(host)
		if ip.is_loopback or ip.is_unspecified or ip.is_multicast or ip.is_link_local:
			continue
		if host not in hosts and udp_path_works(host, host):
			hosts.append(host)

	# A client bound to 127.0.0.1 may have no route to a local adapter.
	# Prefer two registered adapter addresses. The first is also the client.
	for source, target in combinations(hosts, 2):
		if udp_path_works(source, target):
			return [source, target]
	for host in hosts:
		if udp_path_works(host, LISTEN_HOST):
			return [host, LISTEN_HOST]

	# Single-address hosts still exercise forwarding, PROXY v2 and builtins.
	return hosts[:1] or [LISTEN_HOST]


@cache
def ipv4_targets() -> list[str]:
	"""Return local destinations reachable from a client bound to the first one."""
	# CI provisions a specific pair on one adapter. Never substitute another
	# address or downgrade to a single-address test if setup or routing fails.
	configured = os.environ.get("TINYPROXY_UDP_TEST_IPV4")
	if configured is not None:
		hosts = [str(ipaddress.IPv4Address(ip.strip())) for ip in configured.split(",")]
		if len(hosts) != 2 or hosts[0] == hosts[1] or "0.0.0.0" in hosts:
			raise AssertionError("TINYPROXY_UDP_TEST_IPV4 requires two distinct local IPv4 addresses")
		if not udp_path_works(*hosts):
			raise AssertionError(f"UDP wildcard test addresses cannot exchange datagrams: {hosts}")
		return hosts

	if sys.platform == "win32":
		if os.environ.get("GITHUB_ACTIONS") == "true":
			raise AssertionError("Windows CI did not provision TINYPROXY_UDP_TEST_IPV4")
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


async def check_wildcard_forwarding(hosts: list[str], proxy_v2: bool) -> None:
	with udp_socket() as backend, udp_socket(hosts[0]) as client:
		wildcard = "[::]" if client.family == socket.AF_INET6 else "0.0.0.0"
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
	await check_wildcard_forwarding([LISTEN_HOST], proxy_v2=False)


async def test_udp_wildcard_reply_source() -> None:
	hosts = ipv4_targets()
	if len(hosts) < 2:
		raise SkipTest(f"no second local IPv4 address reachable from {hosts[0]}")
	print(f"UDP wildcard targets: {hosts}")
	await check_wildcard_forwarding(hosts, proxy_v2=False)


async def test_udp_wildcard_proxy_v2() -> None:
	await check_wildcard_forwarding(ipv4_targets(), proxy_v2=True)


async def test_udp6_wildcard_roundtrip() -> None:
	await check_wildcard_forwarding(["::1"], proxy_v2=False)


async def test_udp6_wildcard_proxy_v2() -> None:
	await check_wildcard_forwarding(["::1"], proxy_v2=True)


async def test_udp_wildcard_builtin() -> None:
	conf = f"listen udp 0.0.0.0:{PROXY_PORT} builtin client_addr\n"
	hosts = ipv4_targets()
	with udp_socket(hosts[0]) as client:
		async with run_tinyproxy_with_conf(os.environ["TINYPROXY_BIN"], conf, proto="udp"):
			target = (hosts[-1], PROXY_PORT)
			client.sendto(b"hello", target)
			got, source = await receive(client)
			assert got == f"{hosts[0]}:{client.getsockname()[1]}\n".encode()
			assert source == target, f"reply from {source}, expected {target}"


TESTS = [
	("test_udp_wildcard_loopback", test_udp_wildcard_loopback),
	("test_udp_wildcard_reply_source", test_udp_wildcard_reply_source),
	("test_udp_wildcard_proxy_v2", test_udp_wildcard_proxy_v2),
	("test_udp6_wildcard_roundtrip", test_udp6_wildcard_roundtrip),
	("test_udp6_wildcard_proxy_v2", test_udp6_wildcard_proxy_v2),
	("test_udp_wildcard_builtin", test_udp_wildcard_builtin),
]
