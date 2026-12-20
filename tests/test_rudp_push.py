"""Registry-style bulk uploads over two actual proxy processes."""
import asyncio
import hashlib
import os
import socket

from .test_accept_proxy_v2 import header
from .test_rudp import BACK, FRONT, HOST, LINK, RELAY, RUDPTestCase

UPLOAD = "/v2/test/image/blobs/uploads/"


class BulkTransfer(RUDPTestCase):
	async def bulk_relay(self):
		loop = asyncio.get_running_loop()
		# Debug traces for thousands of relay timers can dominate the simulated RTT.
		self.addCleanup(loop.set_debug, loop.get_debug())
		loop.set_debug(False)
		relay = await self.relay()
		relay.capture = False
		try:
			relay.transport.get_extra_info("socket").setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2**21)
		except OSError:
			pass  # Some platforms cap the receive buffer below 2 MiB.
		return relay


class RegistryPush(BulkTransfer):
	async def test_large_layer(self):
		mib = int(os.getenv("RUDP_TEST_LAYER_MIB", "4"))
		await self.push([mib * 1024 * 1024 + 17])

	async def test_parallel_layers(self):
		await self.push([1024 * 1024 + i * 123 for i in range(5)])

	async def test_parallel_layers_with_loss(self):
		await self.push([1024 * 1024 + i * 123 for i in range(5)], loss=True)

	async def push(self, sizes, loss=False):
		loop = asyncio.get_running_loop()
		relay = await self.bulk_relay()
		rtt = int(os.getenv("RUDP_TEST_RTT_MS", "40"))
		full = dropped = 0

		def forward(data, dest):
			# A delayed close packet can outlive the relay during teardown.
			if not relay.transport.is_closing():
				relay.transport.sendto(data, dest)

		def delay(data, dest, server):
			nonlocal full, dropped
			if not server and len(data) == 1200:
				full += 1
				if loss and full in (400, 1800, 3000):
					dropped += 1
					return True
			loop.call_later(rtt / 2000, forward, data, dest)
			return True

		relay.hook = delay
		layers = [os.urandom(size) for size in sizes]
		committed = []
		clients = set()
		errors = []

		async def registry(reader, writer):
			try:
				# A generates the header, B validates and forwards it once.
				proxy = await reader.readexactly(28)
				port = int.from_bytes(proxy[24:26], "big")
				self.assertEqual(proxy, header(HOST, HOST, port, FRONT))
				clients.add(port)
				location = UPLOAD + str(port)
				digest = hashlib.sha256()
				for method, status in [("POST", "202 Accepted"), ("PATCH", "202 Accepted"),
				                       ("PUT", "201 Created")]:
					target = UPLOAD if method == "POST" else location
					if method == "PUT":
						target += "?digest=sha256:" + digest.hexdigest()
					self.assertEqual(await reader.readline(), f"{method} {target} HTTP/1.1\r\n".encode())
					self.assertEqual(await reader.readline(), b"Host: registry.test\r\n")
					size = int((await reader.readline()).split(b":")[1])
					self.assertEqual(await reader.readline(), b"\r\n")
					self.assertEqual(size > 0, method == "PATCH")
					while size:
						chunk = await reader.readexactly(min(size, 65536))
						digest.update(chunk)
						size -= len(chunk)
					if method == "PUT":
						committed.append(digest.digest())
					writer.write(f"HTTP/1.1 {status}\r\nLocation: {location}\r\nContent-Length: 0\r\n\r\n".encode())
					await writer.drain()
			except Exception as exc:
				errors.append(exc)
			finally:
				writer.close()

		async def upload(body):
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			try:
				location = UPLOAD + str(writer.get_extra_info("sockname")[1])
				target = location + "?digest=sha256:" + hashlib.sha256(body).hexdigest()
				for method, path, payload, status in [
					("POST", UPLOAD, b"", b"202"), ("PATCH", location, body, b"202"),
					("PUT", target, b"", b"201")
				]:
					writer.write(f"{method} {path} HTTP/1.1\r\nHost: registry.test\r\nContent-Length: {len(payload)}\r\n\r\n".encode())
					for offset in range(0, len(payload), 65536):
						writer.write(payload[offset:offset + 65536])
						await writer.drain()
					response = await reader.readuntil(b"\r\n\r\n")
					self.assertEqual(response.split()[1], status)
					self.assertIn(f"Location: {location}\r\n".encode(), response)
				self.assertEqual(await reader.read(), b"")
			finally:
				writer.close()

		server = await asyncio.start_server(registry, HOST, BACK)
		a = self.dialer(RELAY) + ",proxy_v2,keep_alive,connect_timeout=15"
		b = self.listener() + ",accept_proxy_v2,proxy_v2,keep_alive,connect_timeout=15,bind_wait=60"
		async with server, self.proxy(b), self.proxy(a) as log:
			start = loop.time()
			try:
				# Leave room to benchmark the original 64-packet window too.
				timeout = 45 + 2 * sum(sizes) * rtt / (64 * 1150 * 1000)
				await asyncio.wait_for(asyncio.gather(*(upload(body) for body in layers)), timeout)
			finally:
				if errors:
					raise errors[0]
			elapsed = loop.time() - start
			self.assertEqual(len(clients), len(layers))
			self.assertCountEqual(committed, [hashlib.sha256(body).digest() for body in layers])
			self.assertEqual(os.pread(log.fileno(), 65536, 0).count(b"RUDP link established"), 1)
			if loss:
				self.assertEqual(dropped, 3)
			if os.getenv("RUDP_TEST_REPORT"):
				print(f"{len(layers)} layer(s), {rtt} ms RTT, {dropped} drops, "
				      f"{elapsed:.3f} s, {sum(sizes) * 8 / elapsed / 1e6:.2f} Mbit/s", flush=True)


class WindowTests(BulkTransfer):
	async def test_wide_selective_ack(self):
		await self.check_window(True)

	async def test_lost_window_offers(self):
		await self.check_window(False)

	async def check_window(self, wide):
		# Withhold one segment and its selective ACKs to fill the
		# window. A 256-segment congestion cap also fails this test.
		loop = asyncio.get_running_loop()
		relay = await self.bulk_relay()
		held = None
		released = False
		max_offset = 0
		missing = 513

		def intercept(data, dest, server):
			nonlocal held, max_offset
			if data[20] == 7:
				return not wide
			if server and data[20] == 2 and int.from_bytes(data[25:33], "big") == missing:
				for pos in range(33, len(data), 8):
					word = int.from_bytes(data[pos:pos + 8], "big")
					if word:
						max_offset = max(max_offset, (pos - 33) * 8 + word.bit_length() - 1)
				if wide and max_offset < 300:
					return True
				# In legacy mode allow cumulative progress up to the gap.
				if wide or max_offset >= 63:
					release()
			if not server and data[20] == 1 and int.from_bytes(data[25:33], "big") == missing and not released:
				if held is None:
					held = data
					# Let a regression finish and fail on the measured offset.
					loop.call_later(0.5, release)
				return True
			return False

		def release():
			nonlocal released
			if not released:
				released = True
				relay.transport.sendto(held, (HOST, LINK))

		relay.hook = intercept
		server = await asyncio.start_server(self.echo, HOST, BACK)
		async with server, self.proxy(self.listener(None)), self.proxy(self.dialer(RELAY, None)):
			await self.exchange(os.urandom(1024 * 1024 + 1))
			if wide:
				self.assertGreaterEqual(max_offset, 300)
			else:
				self.assertEqual(max_offset, 63)
