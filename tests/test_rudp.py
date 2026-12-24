"""End-to-end tests with two independent processes and ephemeral credentials."""
import asyncio
import os
import socket
import tempfile
import unittest
from contextlib import asynccontextmanager
from pathlib import Path

from .test_accept_proxy_v2 import header

HOST = "127.0.0.1"
FRONT, RELAY, LINK, BACK = 31330, 31331, 31332, 41330
BIN = os.environ.get("TINYPROXY_BIN", "bin/tinyproxy")


class Relay(asyncio.DatagramProtocol):
	"""Drop selected packets in both directions after the handshake."""
	def connection_made(self, transport):
		self.transport = transport
		self.client = None
		self.drop = False
		self.capture = True
		self.clients = []
		self.replies = []
		self.hook = None
		self.reordered = self.duplicated = 0
		self.count = self.lost = 0

	def datagram_received(self, data, addr):
		if addr == (HOST, LINK):
			dest = self.client
		else:
			self.client = addr
			dest = (HOST, LINK)
		server = addr == (HOST, LINK)
		if self.capture:
			(self.replies if server else self.clients).append(data)
		if self.hook and self.hook(data, dest, server):
			return
		self.count += 1
		if self.drop and self.count % 43 == 0:
			self.lost += 1
			return
		if self.drop and self.count % 11 == 0:
			self.reordered += 1
			asyncio.get_running_loop().call_later(0.005, self.transport.sendto, data, dest)
			return
		if self.drop and self.count % 17 == 0:
			self.duplicated += 1
			self.transport.sendto(data, dest)
		self.transport.sendto(data, dest)


@unittest.skipUnless(hasattr(os, "pread"), "requires POSIX subprocess logging")
class RUDPTestCase(unittest.IsolatedAsyncioTestCase):
	@classmethod
	def setUpClass(cls):
		tmp = tempfile.TemporaryDirectory()
		cls.addClassCleanup(tmp.cleanup)
		cls.root = Path(tmp.name)
		for name in ("link", "wrong"):
			(cls.root / name).write_text(os.urandom(32).hex() + "\n")

	def dialer(self, port=LINK, key="link"):
		route = f"tcp {HOST}:{FRONT} rudp {HOST}:{port}"
		return route if key is None else route + f" secure=chacha20-poly1305:{self.root}/{key}"

	def listener(self, key="link"):
		route = f"rudp {HOST}:{LINK} tcp {HOST}:{BACK}"
		return route if key is None else route + f" accept_secure=chacha20-poly1305:{self.root}/{key}"

	@asynccontextmanager
	async def proxy(self, route, *, config=False, ready=b"route started"):
		with tempfile.TemporaryFile() as log:
			process = await asyncio.create_subprocess_exec(BIN, "-c" if config else "-L", route, stderr=log)
			try:
				for _ in range(200):
					if process.returncode is not None or ready in os.pread(log.fileno(), 8192, 0):
						break
					await asyncio.sleep(0.01)
				self.assertIn(ready, os.pread(log.fileno(), 8192, 0))
				yield log
			finally:
				if process.returncode is None:
					process.terminate()
				try:
					await asyncio.wait_for(process.wait(), 5)
				except TimeoutError:
					process.kill()
					await process.wait()
					raise
				log.seek(0)
				self.assertEqual(process.returncode, 0, log.read())

	async def expect_closed(self):
		# A fast rejection can reset the socket while open_connection()
		# is setting TCP_NODELAY. Use the socket directly for this probe.
		loop = asyncio.get_running_loop()

		async def probe():
			with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
				sock.setblocking(False)
				await loop.sock_connect(sock, (HOST, FRONT))
				await loop.sock_sendall(sock, b"request")
				self.assertEqual(await loop.sock_recv(sock, 1), b"")

		try:
			await asyncio.wait_for(probe(), 4)
		except (ConnectionResetError, BrokenPipeError):
			pass

	async def exchange(self, data, port=FRONT):
		reader, writer = await asyncio.open_connection(HOST, port)
		try:
			self.assertEqual(await asyncio.wait_for(reader.readexactly(2), 5), b"hi")
			writer.write(data)
			await asyncio.wait_for(writer.drain(), 10)
			writer.write_eof()
			self.assertEqual(await asyncio.wait_for(reader.read(), 15), data[::-1])
		finally:
			writer.close()

	async def echo(self, reader, writer):
		try:
			writer.write(b"hi")
			body = await reader.read()
			writer.write(body[::-1])
			await writer.drain()
		except ConnectionResetError:
			pass  # Idle expiry and connection aborts deliberately reset TCP.
		finally:
			writer.close()

	async def relay(self):
		transport, relay = await asyncio.get_running_loop().create_datagram_endpoint(
			Relay, local_addr=(HOST, RELAY))
		self.addCleanup(transport.close)
		return relay


class ReliableUDP(RUDPTestCase):
	async def test_direct_builtin(self):
		for key in ("link", None):
			listener = self.listener(key).replace(f"tcp {HOST}:{BACK}", "builtin client_addr")
			sep = "," if key else " "
			async with self.proxy(listener + sep + "accept_proxy_v2"), self.proxy(
				self.dialer(key=key) + sep + "proxy_v2"
			):
				reader, writer = await asyncio.open_connection(HOST, FRONT)
				try:
					port = writer.get_extra_info("sockname")[1]
					self.assertEqual(await asyncio.wait_for(reader.read(), 3), f"{HOST}:{port}\n".encode())
				finally:
					writer.close()

	async def test_loss_multiplex_and_half_close(self):
		await self.check_loss("link")

	async def test_plain_loss_multiplex_and_half_close(self):
		await self.check_loss(None)

	async def check_loss(self, key):
		relay = await self.relay()
		server = await asyncio.start_server(self.echo, HOST, BACK)
		async with server, self.proxy(self.listener(key)), self.proxy(self.dialer(RELAY, key)) as log:
			await self.exchange(b"")
			relay.drop = True
			await self.exchange(os.urandom(512 * 1024 + 7))
			self.assertGreater(relay.lost, 0)
			self.assertGreater(relay.reordered, 0)
			self.assertGreater(relay.duplicated, 0)
			relay.drop = False
			await asyncio.gather(*(self.exchange(os.urandom(32768 + i)) for i in range(24)))
			self.assertEqual(os.pread(log.fileno(), 65536, 0).count(b"RUDP link established"), 1)

	async def test_one_fast_retry_per_missing_segment(self):
		relay = await self.relay()
		loop = asyncio.get_running_loop()
		attempts = 0
		queued = []
		released = False

		def release(data, dest):
			nonlocal released
			released = True
			relay.transport.sendto(data, dest)

		def reorder(data, dest, server):
			nonlocal attempts
			# Plain frames expose the segment sequence at bytes 25..32.
			if server or released or data[20] != 1:
				return False
			seq = int.from_bytes(data[25:33], "big")
			if seq == 1:
				attempts += 1
				if attempts == 1:
					return True  # Lose the first data segment after OPEN.
				if attempts == 2:
					# ACKs for 2..4 triggered the fast retry. Let 5..7
					# arrive ahead of it, reporting the very same gap.
					for packet in queued:
						relay.transport.sendto(packet, dest)
					# Hold the retry for less than the 100 ms minimum
					# backoff. Count only attempts before its release.
					loop.call_later(0.020, release, data, dest)
				return True
			if seq >= 5 and attempts < 2:
				queued.append(data)
				return True
			return False

		relay.hook = reorder
		server = await asyncio.start_server(self.echo, HOST, BACK)
		async with server, self.proxy(self.listener(None)), self.proxy(self.dialer(RELAY, None)):
			await self.exchange(os.urandom(8 * 1150))
			self.assertEqual(attempts, 2)

	async def test_blocked_stream_does_not_stop_other_clients(self):
		blocked = asyncio.Event()
		release = asyncio.Event()

		async def backend(reader, writer):
			if blocked.is_set():
				return await self.echo(reader, writer)
			blocked.set()
			try:
				await release.wait()
				await reader.read()
			except ConnectionResetError:
				pass
			finally:
				writer.close()

		server = await asyncio.start_server(backend, HOST, BACK)
		async with server, self.proxy(self.listener()), self.proxy(self.dialer()):
			_, slow = await asyncio.open_connection(HOST, FRONT)
			try:
				await asyncio.wait_for(blocked.wait(), 5)
				slow.write(os.urandom(8 * 1024 * 1024))
				await asyncio.sleep(0.1)
				await self.exchange(b"same route")
			finally:
				release.set()
				slow.transport.abort()
			await self.exchange(b"after abort")

	async def test_proxy_v2_and_backpressure(self):
		await self.check_proxy_v2("link")

	async def test_plain_proxy_v2_and_backpressure(self):
		await self.check_proxy_v2(None)

	async def check_proxy_v2(self, key):
		async def reply(reader, writer):
			try:
				await asyncio.sleep(0.1)
				writer.write(await reader.read())
				await writer.drain()
			finally:
				writer.close()

		server = await asyncio.start_server(reply, HOST, BACK)
		opts = ("," if key else " ") + "accept_proxy_v2,proxy_v2"
		async with server, self.proxy(self.listener(key) + opts), self.proxy(self.dialer(key=key) + opts):
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			try:
				body = os.urandom(3 * 1024 * 1024 + 17)
				h = header(src="2001:db8::1", dst="2001:db8::2")
				writer.write(h[:7])
				await asyncio.sleep(0.02)
				writer.write(h[7:] + body)
				await asyncio.wait_for(writer.drain(), 10)
				writer.write_eof()
				got = await asyncio.wait_for(reader.read(), 10)
				self.assertTrue(got == h + body, len(got))
			finally:
				writer.close()

	async def test_reject_wrong_identity_and_mode(self):
		connected = asyncio.Event()

		async def unexpected(reader, writer):
			connected.set()
			writer.close()

		async with await asyncio.start_server(unexpected, HOST, BACK):
			for listener, dialer in [
				(self.listener(), self.dialer(key=None) + " connect_timeout=1"),
				(self.listener(None), self.dialer() + ",connect_timeout=1"),
				(self.listener(key="wrong"), self.dialer() + ",connect_timeout=1"),
				(self.listener(), self.dialer() + ",proxy_v2"),
				(self.listener() + ",accept_proxy_v2", self.dialer()),
			]:
				with self.subTest(listener=listener, dialer=dialer):
					connected.clear()
					async with self.proxy(listener), self.proxy(dialer):
						await self.expect_closed()
					self.assertFalse(connected.is_set())

	async def test_recover_after_handshake_timeout_and_refused_backend(self):
		async with self.proxy(self.dialer() + ",connect_timeout=1"):
			await self.expect_closed()
			async with self.proxy(self.listener()):
				await self.expect_closed()
				async with await asyncio.start_server(self.echo, HOST, BACK):
					await self.exchange(b"next stream")

	async def test_idle_stream_and_listener_restart(self):
		async with await asyncio.start_server(self.echo, HOST, BACK), self.proxy(
			self.dialer() + ",idle_timeout=1"
		) as log:
			async with self.proxy(self.listener()):
				reader, writer = await asyncio.open_connection(HOST, FRONT)
				try:
					self.assertEqual(await asyncio.wait_for(reader.readexactly(2), 3), b"hi")
					await asyncio.sleep(0.65)
					await self.exchange(b"active")
					try:
						self.assertEqual(await asyncio.wait_for(reader.read(1), 2), b"")
					except ConnectionResetError:
						pass
					await self.exchange(b"still alive")
				finally:
					writer.close()
			async with self.proxy(self.listener()):
				await self.exchange(b"new session")
			self.assertEqual(os.pread(log.fileno(), 65536, 0).count(b"RUDP link established"), 2)

	async def test_ipv6_transport(self):
		try:
			with socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as udp:
				udp.bind(("::1", 0))
		except OSError as exc:
			self.skipTest(str(exc))
		rudp4, rudp6 = f"rudp {HOST}:", "rudp [::1]:"
		server = await asyncio.start_server(self.echo, HOST, BACK)
		async with server, self.proxy(self.listener().replace(rudp4, rudp6)), self.proxy(
			self.dialer().replace(rudp4, rudp6)
		):
			await self.exchange(b"IPv6")

	async def test_bad_routes(self):
		for route in [
			self.dialer(key=None) + " secure=",
			self.listener("missing"),
			self.dialer(key=None) + " secure=unknown:key",
			self.listener(None) + " proxy_v2",
			self.dialer().replace("tcp ", "udp "),
			self.listener() + ",proxy_v2",
			self.dialer().replace("secure=", "accept_secure="),
			self.listener().replace("accept_secure=", "secure="),
			self.dialer() + ",broadcast_reply",
		]:
			p = await asyncio.create_subprocess_exec(BIN, "-L", route, stderr=asyncio.subprocess.PIPE)
			try:
				await asyncio.wait_for(p.communicate(), 3)
				self.assertGreater(p.returncode, 0, route)
			finally:
				if p.returncode is None:
					p.kill()
					await p.wait()

	async def test_reencrypted_retry_and_replay(self):
		relay = await self.relay()
		attempts = []
		requests = []
		payload = os.urandom(181)

		async def backend(reader, writer):
			requests.append(await reader.read())
			writer.write(b"ok")
			await writer.drain()
			writer.close()

		def corrupt_first(data, dest, server):
			if server or len(data) < len(payload):
				return False
			attempts.append(data)
			if len(attempts) == 1:
				# A forged high sequence must not advance the replay window.
				relay.transport.sendto(data[:12] + b"\xff" * 8 + data[20:], dest)
				relay.transport.sendto(data[:-1] + bytes([data[-1] ^ 1]), dest)
				return True
			return False

		relay.hook = corrupt_first
		server = await asyncio.start_server(backend, HOST, BACK)
		async with server, self.proxy(self.listener()), self.proxy(self.dialer(RELAY)):
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			try:
				writer.write(payload)
				writer.write_eof()
				self.assertEqual(await asyncio.wait_for(reader.read(), 5), b"ok")
				self.assertGreaterEqual(len(attempts), 2)
				a, b = attempts[:2]
				self.assertEqual(len(a), len(b))
				self.assertNotIn(payload, a)
				self.assertNotEqual(a[12:20], b[12:20])
				self.assertNotEqual(a[20:-16], b[20:-16])
				# Replay even the valid original that B never saw.
				for wire in list(relay.clients):
					relay.transport.sendto(wire, (HOST, LINK))
				await asyncio.sleep(0.15)
				self.assertEqual(requests, [payload])
			finally:
				writer.close()

	async def test_old_session_after_restart(self):
		relay = await self.relay()
		calls = []

		async def backend(reader, writer):
			calls.append(True)
			await self.echo(reader, writer)

		server = await asyncio.start_server(backend, HOST, BACK)
		async with server, self.proxy(self.dialer(RELAY)):
			async with self.proxy(self.listener()):
				await self.exchange(b"once")
				old = list(relay.clients)
			async with self.proxy(self.listener()):
				for wire in old:
					relay.transport.sendto(wire, (HOST, LINK))
				await asyncio.sleep(0.1)
				self.assertEqual(len(calls), 1)
				await self.exchange(b"twice")
				self.assertEqual(len(calls), 2)

	async def test_request_before_any_reverse_packet_on_warm_link(self):
		relay = await self.relay()
		bodies = asyncio.Queue()

		async def backend(reader, writer):
			body = await reader.read()
			await bodies.put(body)
			writer.write(b"OK")
			await writer.drain()
			writer.close()

		async def request(body):
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			writer.write(body)
			writer.write_eof()
			try:
				self.assertEqual(await asyncio.wait_for(bodies.get(), 3), body)
				relay.hook = None
				self.assertEqual(await asyncio.wait_for(reader.read(), 5), b"OK")
			finally:
				writer.close()

		server = await asyncio.start_server(backend, HOST, BACK)
		async with server, self.proxy(self.listener()), self.proxy(self.dialer(RELAY)):
			await request(b"warm up")
			relay.hook = lambda data, dest, server: server
			await request(b"GET / HTTP/1.0\r\n\r\n")
			self.assertEqual(sum(p.startswith(b"TR1H") for p in relay.clients), 1)

	async def test_lost_challenge_and_stale_session(self):
		relay = await self.relay()
		lost = False

		def drop_challenge(data, dest, server):
			nonlocal lost
			if server and not lost and data.startswith(b"TR1S"):
				lost = True
				return True
			return False

		relay.hook = drop_challenge
		server = await asyncio.start_server(self.echo, HOST, BACK)
		async with server, self.proxy(self.dialer(RELAY) + ",connect_timeout=2"):
			async with self.proxy(self.listener()):
				await self.exchange(b"first")
				self.assertTrue(lost)
				self.assertGreaterEqual(sum(p.startswith(b"TR1H") for p in relay.clients), 2)
				# Simulate B crashing without an authenticated shutdown.
				relay.hook = lambda data, dest, server: server
			relay.hook = None
			async with self.proxy(self.listener()):
				await asyncio.gather(self.expect_closed(), self.expect_closed())
				await self.exchange(b"fresh")

	async def test_lost_final_ack(self):
		relay = await self.relay()
		accepted = []
		acks = []
		recovered = asyncio.Event()

		async def backend(reader, writer):
			accepted.append(await reader.readexactly(4))
			writer.write(b"done")
			await writer.drain()
			await reader.read()
			writer.close()

		def drop_ack(data, dest, server):
			# A FIN-only segment is 50 bytes. Arm after the request
			# reached B, so the next ACK acknowledges that FIN.
			if server and len(data) == 57:
				acks.append(data)
				if len(acks) == 1:
					return True
				recovered.set()
			return False

		server = await asyncio.start_server(backend, HOST, BACK)
		async with server, self.proxy(self.listener()), self.proxy(self.dialer(RELAY)):
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			try:
				writer.write(b"once")
				self.assertEqual(await asyncio.wait_for(reader.readexactly(4), 3), b"done")
				relay.hook = drop_ack
				writer.write_eof()
				self.assertEqual(await asyncio.wait_for(reader.read(), 3), b"")
				await asyncio.wait_for(recovered.wait(), 3)
				self.assertEqual(accepted, [b"once"])
				self.assertGreaterEqual(sum(len(p) == 50 for p in relay.clients), 2)
			finally:
				writer.close()

	async def test_plain_cold_http_without_reverse_packet(self):
		relay = await self.relay()
		request = b"GET /shim HTTP/1.0\r\nHost: localhost\r\n\r\n"
		response = b"HTTP/1.0 200 OK\r\nContent-Length: 2\r\n\r\nOK"
		seen = asyncio.Queue()

		async def backend(reader, writer):
			try:
				await seen.put(await reader.readuntil(b"\r\n\r\n"))
				writer.write(response)
				await writer.drain()
			finally:
				writer.close()

		# Hold every return packet until the backend receives the entire
		# first HTTP request, proving the cold path needs no handshake.
		relay.hook = lambda data, dest, server: server
		server = await asyncio.start_server(backend, HOST, BACK)
		async with server, self.proxy(self.listener(None)), self.proxy(self.dialer(RELAY, None)) as log:
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			try:
				writer.write(request)
				self.assertEqual(await asyncio.wait_for(seen.get(), 3), request)
				relay.hook = None
				for packet in list(relay.replies):
					relay.transport.sendto(packet, relay.client)
				self.assertEqual(await asyncio.wait_for(reader.read(), 4), response)
				self.assertEqual(relay.clients[0][:4], b"TR1O")
				self.assertTrue(all(p[:4] in (b"TR1O", b"TR1P") for p in relay.clients))
				self.assertIn(request, b"".join(p[34:] for p in relay.clients if p[20] == 1))
				self.assertIn(response, b"".join(p[34:] for p in relay.replies if p[20] == 1))
				self.assertIn(b"RUDP plaintext", os.pread(log.fileno(), 8192, 0))
			finally:
				writer.close()

	async def test_plain_lost_opener_and_retired_id(self):
		relay = await self.relay()
		calls = []
		opens = []

		async def backend(reader, writer):
			calls.append(True)
			await self.echo(reader, writer)

		def lose_first(data, dest, server):
			if data.startswith(b"TR1O"):
				opens.append(data)
				return len(opens) == 1
			return False

		relay.hook = lose_first
		server = await asyncio.start_server(backend, HOST, BACK)
		async with server, self.proxy(self.listener(None)):
			async with self.proxy(self.dialer(RELAY, None)):
				await self.exchange(b"hello")
				self.assertGreaterEqual(len(opens), 2)
				self.assertEqual(opens[0][4:12], opens[1][4:12])
				self.assertNotEqual(opens[0][12:20], opens[1][12:20])
			await asyncio.sleep(0.05)
			relay.transport.sendto(opens[0], (HOST, LINK))
			await asyncio.sleep(0.05)
			self.assertEqual(len(calls), 1)
			async with self.proxy(self.dialer(RELAY, None)):
				await self.exchange(b"new")
				self.assertNotEqual(opens[0][4:12], opens[-1][4:12])
				self.assertEqual(len(calls), 2)

	async def test_plain_invalid_open_and_busy_peer(self):
		relay = await self.relay()
		connected = asyncio.Event()

		async def backend(reader, writer):
			connected.set()
			await self.echo(reader, writer)

		server = await asyncio.start_server(backend, HOST, BACK)
		async with server, self.proxy(self.listener(None)), self.proxy(self.dialer(RELAY, None)):
			# Session 9, packet 1, stream 1, sequence 0, no flags or PROXY.
			opener = b"TR1O" + (9).to_bytes(8, "big") + (1).to_bytes(8, "big")
			opener += b"\1\0\0\0\1" + bytes(10)
			for invalid in (opener[:4], opener[:-1], b"TR1P" + opener[4:],
			                opener[:-1] + b"\xff", opener + bytes(1200)):
				relay.transport.sendto(invalid, (HOST, LINK))
			await asyncio.sleep(0.05)
			self.assertFalse(connected.is_set())
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			try:
				self.assertEqual(await asyncio.wait_for(reader.readexactly(2), 3), b"hi")
				relay.transport.sendto(opener, (HOST, LINK))
				writer.write(b"keep")
				writer.write_eof()
				self.assertEqual(await asyncio.wait_for(reader.read(), 3), b"peek")
			finally:
				writer.close()
