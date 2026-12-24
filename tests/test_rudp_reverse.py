"""Origin-initiated RUDP links with TCP and builtin backends."""
import asyncio
import os
import socket

from .test_accept_proxy_v2 import header
from .test_rudp import BACK, BIN, FRONT, HOST, LINK, RELAY, RUDPTestCase
from .test_udp_wildcard import ipv4_targets

ORIGIN = 31380
HTTP_OK = b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nOK"


class ReverseRUDP(RUDPTestCase):
	def edge(self, host=HOST, port=FRONT):
		return (f"listen tcp {host}:{port} builtin origin origin=rudp:{LINK},"
		        f"secure=chacha20-poly1305:{self.root}/link")

	def origin(self, dest=LINK, local=ORIGIN, backend=BACK, host=HOST, key="link", builtin=None):
		upstream = f"builtin {builtin}" if builtin else f"tcp {HOST}:{backend}"
		return (f"listen rudp :{local} {upstream} "
		        f"accept_secure=chacha20-poly1305:{self.root}/{key},edge={host}:{dest}")

	async def wait_log(self, log, message=b"RUDP link established", count=1, timeout=5):
		async def wait():
			while os.pread(log.fileno(), 65536, 0).count(message) < count:
				await asyncio.sleep(0.01)
		try:
			await asyncio.wait_for(wait(), timeout)
		except TimeoutError:
			self.fail(f"Expected {count} x {message!r}: {os.pread(log.fileno(), 65536, 0)!r}")

	async def test_builtin_http_ok(self):
		# Both routes in one config, with no third TCP listener. A normal
		# HTTP client waits for the response without half-closing first.
		opts = ",proxy_v2,keep_alive"
		conf = self.root / "http.conf"
		conf.write_text(self.edge("") + opts + "\n" + self.origin(builtin="http_ok") + opts + "\n")

		async def request():
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			try:
				writer.write(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
				self.assertEqual(await asyncio.wait_for(reader.read(), 4), HTTP_OK)
			finally:
				writer.close()

		async with self.proxy(conf, config=True) as log:
			await self.wait_log(log, count=2)
			await asyncio.gather(*(request() for _ in range(12)))

	async def test_builtin_lost_response(self):
		relay = await self.relay()
		replies = []

		def drop_first(data, dest, server):
			# The origin sends a single encrypted segment with HTTP + FIN.
			if not server and data.startswith(b"TR1D") and len(data) == 50 + len(HTTP_OK):
				replies.append(data)
				return len(replies) == 1
			return False

		relay.hook = drop_first
		async with self.proxy(self.edge()) as log, self.proxy(self.origin(RELAY, builtin="http_ok")):
			await self.wait_log(log)
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			try:
				writer.write_eof()
				self.assertEqual(await asyncio.wait_for(reader.read(), 5), HTTP_OK)
				self.assertGreaterEqual(len(replies), 2)
			finally:
				writer.close()

	async def test_builtin_client_addr(self):
		for sent, accepted, expected in (
			(",proxy_v2", ",proxy_v2", None),
			(",accept_proxy_v2,proxy_v2", ",accept_proxy_v2", "198.51.100.9:12345"),
			("", "", f"{HOST}:{LINK}"),
		):
			async with self.proxy(self.edge() + sent) as log, self.proxy(
				self.origin(builtin="client_addr") + accepted
			):
				await self.wait_log(log)
				reader, writer = await asyncio.open_connection(HOST, FRONT)
				try:
					if "accept_proxy_v2" in sent:
						writer.write(header())
					addr = expected or f"{HOST}:{writer.get_extra_info('sockname')[1]}"
					self.assertEqual(await asyncio.wait_for(reader.read(), 3), (addr + "\n").encode())
				finally:
					writer.close()

	async def test_builtin_silent_and_close(self):
		for name in ("discard", "hang", "close", "log_conn"):
			async with self.proxy(self.edge() + ",proxy_v2") as edge, self.proxy(
				self.origin(builtin=name) + ",proxy_v2"
			) as log:
				await self.wait_log(edge)
				reader, writer = await asyncio.open_connection(HOST, FRONT)
				try:
					if name in ("discard", "hang"):
						writer.write(b"x" * (512 * 1024))
						await writer.drain()
						with self.assertRaises(asyncio.TimeoutError):
							await asyncio.wait_for(reader.read(1), 0.1)
						writer.write_eof()
					self.assertEqual(await asyncio.wait_for(reader.read(), 5), b"")
					if name == "log_conn":
						port = writer.get_extra_info("sockname")[1]
						entries = os.pread(log.fileno(), 8192, 0)
						self.assertEqual(entries.count(b'msg="log_conn"'), 1)
						self.assertIn(f'client_addr="{HOST}:{port}"'.encode(), entries)
				finally:
					writer.close()

	async def test_wildcard_proxy_v2(self):
		# Reach a wildcard listener through a second IP when available.
		target = ipv4_targets()[-1]
		seen = asyncio.Queue()

		async def backend(reader, writer):
			try:
				await seen.put(await reader.read())
				writer.write(b"ok")
				await writer.drain()
			finally:
				writer.close()

		opts = ",proxy_v2,keep_alive"
		async with await asyncio.start_server(backend, HOST, BACK), self.proxy(
			self.edge("0.0.0.0") + opts
		) as log, self.proxy(self.origin(host=target) + opts):
			await self.wait_log(log)
			self.assertIn(f":{ORIGIN}".encode(), os.pread(log.fileno(), 8192, 0))
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			try:
				h = header(HOST, HOST, writer.get_extra_info("sockname")[1], FRONT)
				body = os.urandom(128 * 1024 + 77)
				writer.write(body)
				writer.write_eof()
				self.assertEqual(await asyncio.wait_for(reader.read(), 5), b"ok")
				self.assertEqual(seen.get_nowait(), h + body)
			finally:
				writer.close()

	async def test_proxy_mode_agreement_and_strip(self):
		relay = await self.relay()
		async with await asyncio.start_server(self.echo, HOST, BACK):
			for sent, accepted in ((",proxy_v2", ""), ("", ",proxy_v2")):
				relay.clients.clear()
				async with self.proxy(self.edge() + sent) as log, self.proxy(self.origin(RELAY) + accepted):
					# Observe a real registration retry, without a challenge.
					async def retried():
						while len(relay.clients) < 2:
							await asyncio.sleep(0.01)
					await asyncio.wait_for(retried(), 4)
					self.assertFalse(relay.replies)
					self.assertNotIn(b"RUDP link established", os.pread(log.fileno(), 8192, 0))
					await self.expect_closed()
			async with self.proxy(self.edge() + ",proxy_v2") as log, self.proxy(
				self.origin() + ",accept_proxy_v2"
			):
				await self.wait_log(log)
				await self.exchange(b"header stripped")

	async def test_registration_loss_and_multiplex(self):
		relay = await self.relay()
		lost = set()

		def drop_once(data, dest, server):
			tag = (data[:4], server)
			if tag in lost:
				return False
			lost.add(tag)
			return True

		relay.hook = drop_once
		async with await asyncio.start_server(self.echo, HOST, BACK), self.proxy(
			self.edge()
		) as log, self.proxy(self.origin(RELAY)):
			await self.wait_log(log)
			await self.wait_confirmation_retry(relay)
			self.assertEqual(lost, {(b"TR1R", False), (b"TR1E", True),
			                        (b"TR1D", False), (b"TR1D", True)})
			self.assertEqual(relay.client, (HOST, ORIGIN))
			relay.hook = None
			self.assertEqual(relay.clients[0][:4], b"TR1R")
			await asyncio.gather(*(self.exchange(os.urandom(16384 + i)) for i in range(12)))
			self.assertEqual(os.pread(log.fileno(), 65536, 0).count(b"RUDP link established"), 1)

	async def wait_confirmation_retry(self, relay):
		async def wait():
			while sum(p.startswith(b"TR1D") for p in relay.replies) < 2:
				await asyncio.sleep(0.01)
		await asyncio.wait_for(wait(), 3)

	async def test_restart_without_shutdown_packet(self):
		# An idle origin must re-register without keep_alive or a new client.
		relay = await self.relay()
		async with await asyncio.start_server(self.echo, HOST, BACK), self.proxy(self.origin(RELAY)):
			async with self.proxy(self.edge()) as log:
				await self.wait_log(log)
				await self.exchange(b"before crash")
				relay.hook = lambda data, dest, server: server
			async with self.proxy(self.edge()) as log:
				relay.hook = None
				await self.wait_log(log, timeout=15)
				await self.exchange(b"after crash")

	async def test_nat_rebinding(self):
		relay = await self.relay()

		# Keep the private address fixed. Replace the public UDP source
		# and drop replies to the old mapping, including any close packet.
		class NewMapping(asyncio.DatagramProtocol):
			def datagram_received(self, data, addr):
				if addr == (HOST, LINK):
					relay.transport.sendto(data, relay.client)

		new, _ = await asyncio.get_running_loop().create_datagram_endpoint(
			NewMapping, local_addr=(ipv4_targets()[-1], 0))
		self.addCleanup(new.close)

		def rebind(data, dest, server):
			if not server:
				new.sendto(data, dest)
			return True

		async with await asyncio.start_server(self.echo, HOST, BACK), self.proxy(
			self.edge()
		) as log, self.proxy(self.origin(RELAY)):
			await self.wait_log(log)
			await self.exchange(b"first mapping")
			relay.hook = rebind
			await self.wait_log(log, count=2, timeout=15)
			await self.wait_log(log, b"RUDP registration expired")
			new_host, port = new.get_extra_info("sockname")[:2]
			self.assertIn(f"{new_host}:{port}".encode(), os.pread(log.fileno(), 65536, 0))
			for _ in range(3):
				await self.exchange(b"fresh mapping")

	async def test_replayed_registration_cannot_evict_or_reopen(self):
		relay = await self.relay()
		server = await asyncio.start_server(self.echo, HOST, BACK)
		async with server, self.proxy(self.edge()) as log:
			async with self.proxy(self.origin(RELAY)):
				await self.wait_log(log)
				hello, proof = relay.clients[:2]
				reader, writer = await asyncio.open_connection(HOST, FRONT)
				try:
					self.assertEqual(await asyncio.wait_for(reader.readexactly(2), 3), b"hi")
					for data in (hello, proof, proof[:-1] + bytes([proof[-1] ^ 1])):
						relay.transport.sendto(data, (HOST, LINK))
					await self.exchange(b"new")
					writer.write(b"open")
					writer.write_eof()
					self.assertEqual(await asyncio.wait_for(reader.read(), 3), b"nepo")
				finally:
					writer.close()
			await self.wait_log(log, b"RUDP link disconnected")
			for data in (hello, proof):
				relay.transport.sendto(data, (HOST, LINK))
			await asyncio.sleep(0.1)
			await self.expect_closed()
			self.assertEqual(os.pread(log.fileno(), 65536, 0).count(b"RUDP link established"), 1)

	async def test_round_robin_and_disconnect(self):
		async def identify(reader, writer):
			try:
				port = writer.get_extra_info("sockname")[1]
				writer.write(bytes([port - BACK]))
				writer.write(await reader.read())
				await writer.drain()
			except ConnectionResetError:
				pass
			finally:
				writer.close()

		async def open_client(expected):
			reader, writer = await asyncio.open_connection(HOST, FRONT)
			self.addCleanup(writer.close)
			self.assertEqual(await asyncio.wait_for(reader.readexactly(1), 3), bytes([expected]))
			return reader, writer

		async with await asyncio.start_server(identify, HOST, BACK), await asyncio.start_server(
			identify, HOST, BACK + 1
		), self.proxy(self.edge()) as log, self.proxy(self.origin()):
			await self.wait_log(log)
			async with self.proxy(self.origin(local=ORIGIN + 1, backend=BACK + 1)):
				await self.wait_log(log, count=2)
				live, writer = await open_client(0)
				lost, _ = await open_client(1)
				await open_client(0)
				await open_client(1)
			await self.wait_log(log, b"RUDP link disconnected")
			try:
				self.assertEqual(await asyncio.wait_for(lost.read(1), 3), b"")
			except ConnectionResetError:
				pass
			writer.write(b"pinned")
			writer.write_eof()
			self.assertEqual(await asyncio.wait_for(live.read(), 3), b"pinned")
			await open_client(0)
			await open_client(0)

	async def test_no_origin_wrong_key_and_direct_dialer(self):
		calls = []

		async def backend(reader, writer):
			calls.append(True)
			writer.close()

		async with await asyncio.start_server(backend, HOST, BACK), self.proxy(self.edge()) as log:
			await self.expect_closed()
			async with self.proxy(self.origin(key="wrong")):
				await asyncio.sleep(0.35)
				await self.expect_closed()
			async with self.proxy(self.origin()):
				await self.wait_log(log)
				# Ordinary authenticated dialers cannot connect to the origin's local bind.
				direct = self.dialer(ORIGIN).replace(f":{FRONT} ", f":{FRONT + 4} ")
				async with self.proxy(direct + ",connect_timeout=1"):
					reader, writer = await asyncio.open_connection(HOST, FRONT + 4)
					try:
						self.assertEqual(await asyncio.wait_for(reader.read(1), 3), b"")
					except ConnectionResetError:
						pass
					finally:
						writer.close()
			self.assertFalse(calls)

	async def test_ipv6(self):
		try:
			with socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as sock:
				sock.bind(("::1", 0))
		except OSError as exc:
			self.skipTest(str(exc))
		origin = self.origin(host="[::1]").replace("rudp :", "rudp [::1]:")
		async with await asyncio.start_server(self.echo, HOST, BACK), self.proxy(
			self.edge("[::1]")
		) as log, self.proxy(origin):
			await self.wait_log(log)
			reader, writer = await asyncio.open_connection("::1", FRONT)
			try:
				self.assertEqual(await asyncio.wait_for(reader.readexactly(2), 3), b"hi")
				writer.write(b"ipv6")
				writer.write_eof()
				self.assertEqual(await asyncio.wait_for(reader.read(), 3), b"6vpi")
			finally:
				writer.close()

	async def rejected(self, *args):
		process = await asyncio.create_subprocess_exec(BIN, *args, stderr=asyncio.subprocess.PIPE)
		try:
			_, err = await asyncio.wait_for(process.communicate(), 3)
			self.assertGreater(process.returncode, 0, args)
			self.assertNotIn(b"route started", err)
			return err
		finally:
			if process.returncode is None:
				process.kill()
				await process.wait()

	async def test_bad_routes(self):
		for route in (
			self.edge().split(",secure=")[0],
			self.origin().split(" accept_secure=")[0] + f" edge={HOST}:{LINK}",
			self.edge().replace(f"origin=rudp:{LINK},", ""),
			self.edge().replace("builtin origin", "builtin close"),
			self.edge().replace("tcp ", "udp "),
			self.edge().replace("secure=", "accept_secure="),
			self.origin().replace("accept_secure=", "secure="),
			self.origin().replace("rudp ", "tcp "),
			self.origin(builtin="origin"),
			self.origin(builtin="http_ok").replace("builtin http_ok", f"udp {HOST}:{BACK}"),
			self.origin(builtin="http_ok").replace("builtin http_ok", "file /tmp/data"),
			self.origin(builtin="http_ok").split(" accept_secure=")[0] + f" edge={HOST}:{LINK}",
			self.edge() + f",edge={HOST}:{LINK}",
			self.edge() + f",origin=rudp:{LINK}",
			self.origin() + f",edge={HOST}:{LINK}",
			self.edge() + ",sni_sniff",
			self.origin() + ",broadcast_reply",
			*(self.edge().replace(f"rudp:{LINK}", value) for value in
			  ("tcp:1234", "rudp:0", "rudp:65536", "rudp:-1", "rudp:12:34")),
			*(self.origin().replace(f"edge={HOST}:{LINK}", "edge=" + value) for value in
			  ("invalid:80", "127.0.0.1", ":80", "0.0.0.0:80", "[::1]:80", "127.0.0.1:0")),
		):
			with self.subTest(route=route):
				await self.rejected("-L", route)

	async def test_listener_conflicts(self):
		conf = self.root / "collision.conf"
		for left, right in (
			(self.edge(), f"listen udp {HOST}:{LINK} builtin discard"),
			(self.edge(), self.listener()),
			(self.edge(), self.edge(port=FRONT + 1)),
			(self.edge("0.0.0.0"), self.listener()),
			(self.edge(), f"udp :{LINK} builtin discard"),
			(self.edge("[::1]"), f"udp [0:0:0:0:0:0:0:1]:{LINK} builtin discard"),
			(self.edge("[::]"), f"udp [::1]:{LINK} builtin discard"),
		):
			for first, second in ((left, right), (right, left)):
				conf.write_text(f"{first}\n{second}\n")
				for args in (("-c", conf), ("-L", first, "-L", second)):
					with self.subTest(args=args, first=first, second=second):
						err = await self.rejected(*args)
						self.assertIn(b"conflicting", err)
						self.assertIn(b"line=2", err)
						self.assertIn(b"conflicts_with_line=1", err)
						self.assertIn(f":{LINK}".encode(), err)

	async def test_registration_port_in_use(self):
		with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as other:
			other.bind((HOST, LINK))
			err = await self.rejected("-L", self.edge())
			self.assertIn(f"rudp://{HOST}:{LINK}".encode(), err)
			async with self.proxy(self.edge() + ",bind_wait=5", ready=b"waiting to bind") as log:
				other.close()
				await self.wait_log(log, b"route started")
				self.assertIn(f"rudp://{HOST}:{LINK}".encode(), os.pread(log.fileno(), 8192, 0))

	async def test_tcp_udp_same_port_and_remote_edge(self):
		# edge= is a destination. Only origin= adds a second listener.
		conf = self.root / "pair.conf"
		conf.write_text(self.edge(port=LINK) + "\n" + self.origin() + "\n")
		async with await asyncio.start_server(self.echo, HOST, BACK), self.proxy(conf, config=True) as log:
			await self.wait_log(log, count=2)
			await self.exchange(b"shared port", port=LINK)
