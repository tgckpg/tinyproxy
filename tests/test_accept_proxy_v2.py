import asyncio
import ipaddress
import os
import struct

from .support import LISTEN_HOST, PROXY_V2_SIG, run_tinyproxy_with_conf

PORT = 31275
BACKEND = 41275


def header(src: str = "198.51.100.9", dst: str = "203.0.113.3",
           src_port: int = 12345, dst_port: int = 443,
           tlv: bytes = b"", command: int = 0x21) -> bytes:
	addresses = (ipaddress.ip_address(src).packed + ipaddress.ip_address(dst).packed
	             + struct.pack("!HH", src_port, dst_port)) if command == 0x21 else b""
	family = 0x11 if ":" not in src else 0x21
	return PROXY_V2_SIG + bytes((command, family)) + struct.pack("!H", len(addresses + tlv)) + addresses + tlv


async def test_accept_and_forward_addresses() -> None:
	seen = asyncio.get_running_loop().create_future()

	async def backend(reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
		try:
			data = await reader.readexactly(28)
			payload = await reader.readexactly(5)
			seen.set_result((data, payload))
			writer.write(b"reply")
			await writer.drain()
		finally:
			writer.close()

	server = await asyncio.start_server(backend, LISTEN_HOST, BACKEND)
	try:
		conf = (f"listen tcp {LISTEN_HOST}:{PORT} tcp {LISTEN_HOST}:{BACKEND} "
		        "accept_proxy_v2,proxy_v2\n")
		async with run_tinyproxy_with_conf(os.environ["TINYPROXY_BIN"], conf,
		                                   listen_port=PORT):
			reader, writer = await asyncio.open_connection(LISTEN_HOST, PORT)
			original = header(tlv=b"\xe0\x00\x01X")
			writer.write(original[:7])
			await writer.drain()
			await asyncio.sleep(0.02)
			writer.write(original[7:] + b"hello")
			await writer.drain()
			assert await asyncio.wait_for(reader.readexactly(5), 3) == b"reply"
			upstream_header, payload = await asyncio.wait_for(seen, 3)
			assert upstream_header == header(), (upstream_header, header())
			assert payload == b"hello"
			writer.close()
			await writer.wait_closed()
	finally:
		server.close()
		await server.wait_closed()


async def test_builtin_and_invalid_header() -> None:
	conf = f"listen tcp {LISTEN_HOST}:{PORT} builtin client_addr accept_proxy_v2\n"
	async with run_tinyproxy_with_conf(os.environ["TINYPROXY_BIN"], conf,
	                                   listen_port=PORT):
		for h, expected in ((header(), b"198.51.100.9:12345"),
		                    (header(command=0x20), b"127.0.0.1:")):
			reader, writer = await asyncio.open_connection(LISTEN_HOST, PORT)
			writer.write(h)
			await writer.drain()
			got = await asyncio.wait_for(reader.read(256), 3)
			assert expected in got, got
			writer.close()
			await writer.wait_closed()
		for malformed in (b"hello", header()[:12] + b"\x21\x12\x00\x00",
		                  header()[:12] + b"\x21\x11\x00\x01X"):
			reader, writer = await asyncio.open_connection(LISTEN_HOST, PORT)
			writer.write(malformed)
			await writer.drain()
			assert await asyncio.wait_for(reader.read(256), 3) == b""
			writer.close()
			await writer.wait_closed()


TESTS = [
	("test_accept_and_forward_addresses", test_accept_and_forward_addresses),
	("test_builtin_and_invalid_header", test_builtin_and_invalid_header),
]
