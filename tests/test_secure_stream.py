import asyncio
import os
import tempfile
from contextlib import asynccontextmanager
from pathlib import Path

from .support import LISTEN_HOST as HOST, run_tinyproxy_with_conf
from .test_accept_proxy_v2 import header

# Keep proxy listeners outside the usual ephemeral port range. Python
# listeners bind to port 0 so prior tests cannot occupy their ports.
FRONT, LINK = 31310, 31311
ALGORITHM = "chacha20-poly1305"


@asynccontextmanager
async def routes(lines, port=FRONT):
	with tempfile.TemporaryDirectory() as tmp:
		key = Path(tmp) / "shared.key"
		key.write_text(os.urandom(32).hex() + "\n")
		conf = lines.replace("@key", f"{ALGORITHM}:{key}")
		async with run_tinyproxy_with_conf(os.environ["TINYPROXY_BIN"], conf,
		                                   listen_port=port, args=["-w", "2"]):
			yield


async def test_secure_proxy_roundtrip():
	# Two protected hops, original address propagation, server greeting,
	# significant backpressure, and a response after a client half-close.
	result = asyncio.get_running_loop().create_future()
	payload = os.urandom(2 * 1024 * 1024 + 137)

	async def backend(reader, writer):
		try:
			identity = await reader.readexactly(28)
			writer.write(b"hello")
			await writer.drain()
			await asyncio.sleep(0.05)
			body = await reader.read()
			result.set_result((identity, body))
			writer.write(body[::-1])
			await writer.drain()
		except Exception as exc:
			if not result.done():
				result.set_exception(exc)
		finally:
			writer.close()

	server = await asyncio.start_server(backend, HOST, 0)
	back = server.sockets[0].getsockname()[1]
	conf = (
		f"listen tcp {HOST}:{FRONT} tcp {HOST}:{LINK} accept_proxy_v2,proxy_v2,secure=@key\n"
		f"listen tcp {HOST}:{LINK} tcp {HOST}:{LINK+1} accept_secure=@key,accept_proxy_v2,proxy_v2,secure=@key\n"
		f"listen tcp {HOST}:{LINK+1} tcp {HOST}:{back} accept_secure=@key,accept_proxy_v2,proxy_v2\n"
	)
	async with server, routes(conf):
		reader, writer = await asyncio.open_connection(HOST, FRONT)
		try:
			writer.write(header() + payload[:7])
			assert await asyncio.wait_for(reader.readexactly(5), 5) == b"hello"
			writer.write(payload[7:])
			await writer.drain()
			writer.write_eof()
			assert await asyncio.wait_for(result, 10) == (header(), payload)
			assert await asyncio.wait_for(reader.read(), 10) == payload[::-1]
		finally:
			writer.close()


async def test_secure_file_response():
	with tempfile.TemporaryDirectory() as tmp:
		path = Path(tmp) / "reply.bin"
		body = os.urandom(400000)
		path.write_bytes(body)
		conf = (
			f"listen tcp {HOST}:{FRONT} tcp {HOST}:{LINK} secure=@key\n"
			f"listen tcp {HOST}:{LINK} file {path} accept_secure=@key\n"
		)
		async with routes(conf, LINK):
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			try:
				writer.write(b"GET / HTTP/1.0\r\n\r\n")
				writer.write_eof()
				assert await asyncio.wait_for(reader.read(), 5) == body
			finally:
				writer.close()


async def test_secure_server_first():
	conf = (
		f"listen tcp {HOST}:{FRONT} tcp {HOST}:{LINK} secure=@key,proxy_v2\n"
		f"listen tcp {HOST}:{LINK} builtin client_addr accept_secure=@key,accept_proxy_v2\n"
	)
	async with routes(conf):
		reader, writer = await asyncio.open_connection(HOST, FRONT)
		port = writer.get_extra_info("sockname")[1]
		try:
			assert await asyncio.wait_for(reader.read(), 5) == f"{HOST}:{port}\n".encode()
		finally:
			writer.close()


async def closed(reader):
	try:
		data = await asyncio.wait_for(reader.read(1), 3)
	except ConnectionError:
		return
	assert not data, "unauthenticated bytes reached the peer"


async def test_secure_reject_bad_config():
	with tempfile.TemporaryDirectory() as tmp:
		key = Path(tmp) / "bad.key"
		for opts, contents, reason in (
			(f"secure={ALGORITHM}:{key}", b"1234\n", b"got 4 bytes"),
			(f"accept_secure={ALGORITHM}:{key}", b"f" * 63 + b"z\r\n", b"invalid character"),
			(f"secure={ALGORITHM}:{key}", b"f" * 100, b"key file too long"),
			(f"accept_secure={ALGORITHM}:{key}.missing", None, b".missing"),
			(f"secure=unknown:{key}", None, None),
			(f"secure={ALGORITHM}:", None, None),
		):
			if contents:
				key.write_bytes(contents)
			proc = await asyncio.create_subprocess_exec(
				os.environ["TINYPROXY_BIN"], "-L", f"tcp {HOST}:{FRONT} tcp {HOST}:{LINK} {opts}",
				stderr=asyncio.subprocess.PIPE)
			try:
				_, err = await asyncio.wait_for(proc.communicate(), 3)
				assert proc.returncode in (1, 2)
				if reason:
					assert reason in err and b"bad.key" in err, err
					assert f'option="{opts.split("=")[0]}"'.encode() in err, err
				if contents:
					assert b"64 ASCII hex digits" in err, err
					if len(contents) >= 64:
						assert contents.strip() not in err
			finally:
				if proc.returncode is None:
					proc.kill()
					await proc.wait()


async def test_secure_wrong_key():
	with tempfile.TemporaryDirectory() as tmp:
		other = Path(tmp) / "other.key"
		other.write_text(os.urandom(32).hex())
		seen = asyncio.Queue()
		server = await asyncio.start_server(lambda r, w: seen.put_nowait(w), HOST, 0)
		back = server.sockets[0].getsockname()[1]
		conf = (
			f"listen tcp {HOST}:{FRONT} tcp {HOST}:{LINK} secure={ALGORITHM}:{other}\n"
			f"listen tcp {HOST}:{LINK} tcp {HOST}:{back} accept_secure=@key\n"
		)
		async with server, routes(conf):
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			try:
				writer.write(b"invalid key")
				await closed(reader)
				assert seen.empty(), "server dialled a backend with an unauthenticated key"
			finally:
				writer.close()


async def test_secure_setup_deadline():
	conf = f"listen tcp {HOST}:{LINK} builtin client_addr accept_secure=@key,connect_timeout=1\n"
	async with routes(conf, LINK):
		reader, writer = await asyncio.open_connection(HOST, LINK)
		try:
			await asyncio.wait_for(reader.readexactly(39), 3)
			writer.write(b"TPS")
			await closed(reader)
		finally:
			writer.close()


async def test_secure_wire():
	# Relay the actual wire bytes between two instances, without relying on
	# the C codec to tell us whether corrupted data was forwarded.
	links, backends = asyncio.Queue(), asyncio.Queue()
	async with (
		await asyncio.start_server(lambda r, w: links.put_nowait((r, w)), HOST, 0) as tap,
		await asyncio.start_server(lambda r, w: backends.put_nowait((r, w)), HOST, 0) as server,
	):
		tap_port = tap.sockets[0].getsockname()[1]
		back = server.sockets[0].getsockname()[1]
		conf = (
			f"listen tcp {HOST}:{FRONT} tcp {HOST}:{tap_port} secure=@key\n"
			f"listen tcp {HOST}:{LINK+1} tcp {HOST}:{back} accept_secure=@key\n"
			f"listen tcp {HOST}:{FRONT-1} tcp {HOST}:{tap_port} secure=@key,proxy_v2\n"
			f"listen tcp {HOST}:{LINK+2} tcp {HOST}:{back} accept_secure=@key,accept_proxy_v2\n"
		)
		await check_secure_wire(links, backends, conf)


async def check_secure_wire(links, backends, conf):
	async def record(reader):
		length = await asyncio.wait_for(reader.readexactly(2), 3)
		return length + await asyncio.wait_for(reader.readexactly(int.from_bytes(length, "big") + 16), 3)

	async def fragmented(writer, data):
		writer.write(data[:1])
		await writer.drain()
		await asyncio.sleep(0.01)
		writer.write(data[1:])
		await writer.drain()

	# Probe the accepting route only, so readiness checks never enter the tap.
	async with routes(conf, LINK+1):
		for attack in ("proxy", "tamper", "reverse", "duplicate", "reorder", "truncate", "replay"):
			proxy = attack == "proxy"
			client, cw = await asyncio.open_connection(HOST, FRONT-1 if proxy else FRONT)
			left, lw = await asyncio.wait_for(links.get(), 3)
			right, rw = await asyncio.open_connection(HOST, LINK+2 if proxy else LINK+1)
			writers = [cw, lw, rw]
			try:
				ch = await asyncio.wait_for(left.readexactly(39), 3)
				sh = await asyncio.wait_for(right.readexactly(39), 3)
				if attack == "replay":
					assert ch != saved_hello and sh != saved_server
					rw.write(saved_hello + saved_proof + saved_data)
					# A confirmation may already be in flight. No backend may open.
					try:
						await asyncio.wait_for(right.read(), 3)
					except ConnectionError:
						pass
					assert backends.empty()
					continue

				await fragmented(lw, sh)
				await fragmented(rw, ch)
				client_proof, server_proof = await record(left), await record(right)
				lw.write(server_proof)
				rw.write(client_proof)
				if proxy:
					frame = await record(left)
					assert len(frame) == 2 + 28 + 16
					rw.write(frame[:18] + bytes([frame[18] ^ 1]) + frame[19:])
					await closed(right)
					assert backends.empty(), "modified PROXY address reached the backend"
					continue
				backend, bw = await asyncio.wait_for(backends.get(), 3)
				writers.append(bw)
				message = b"authenticated payload"
				cw.write(message)
				data = await record(left)
				assert message not in data
				if attack == "tamper":
					rw.write(data[:2] + bytes([data[2] ^ 1]) + data[3:])
				elif attack == "reverse":
					bw.write(message)
					reply = await record(right)
					lw.write(reply[:-1] + bytes([reply[-1] ^ 1]))
					await closed(client)
					continue
				elif attack == "duplicate":
					await fragmented(rw, data)
					assert await asyncio.wait_for(backend.readexactly(len(message)), 3) == message
					rw.write(data)
				elif attack == "reorder":
					cw.write(b"next")
					rw.write(await record(left) + data)
				elif attack == "truncate":
					saved_hello, saved_server, saved_proof, saved_data = ch, sh, client_proof, data
					rw.write(data[:-1])
					rw.write_eof()
				await closed(backend)
			finally:
				for writer in writers:
					writer.close()


TESTS = [
	("test_secure_proxy_roundtrip", test_secure_proxy_roundtrip),
	("test_secure_server_first", test_secure_server_first),
	("test_secure_file_response", test_secure_file_response),
	("test_secure_reject_bad_config", test_secure_reject_bad_config),
	("test_secure_wrong_key", test_secure_wrong_key),
	("test_secure_setup_deadline", test_secure_setup_deadline),
	("test_secure_wire", test_secure_wire),
]
