#include "rudp_flow.h"
#include "bind.h"

#include <stdlib.h>
#include <string.h>
#include <sodium.h>

/* The route selects the wire format. Protected peers use TR1H/S/D.
 * Plain peers use TR1O/P and never negotiate an upgrade or downgrade.
 * Both use the same packet numbers, stream framing and loss recovery. */
#define HEADER 20
#define TAG crypto_aead_chacha20poly1305_ietf_ABYTES
#define MAX_PACKET (HEADER + 1 + RUDP_BODY + TAG)
#define IDLE_MS 60000

static bool same_peer(const struct rudp_peer *a, const struct rudp_peer *b)
{
	return a->len == b->len && !evutil_sockaddr_cmp(
		(const struct sockaddr *)&a->address, (const struct sockaddr *)&b->address, 1);
}

static int send_packet(struct rudp_route *r, const struct rudp_peer *peer,
	const unsigned char *data, size_t len)
{
	int n = sendto(r->fd, compat_send_buf(data), compat_send_len(len), 0,
		(const struct sockaddr *)&peer->address, peer->len);
	/* A congested socket behaves like a lost datagram. RUDP retains the
	 * unacknowledged information and regenerates it on its own timer. */
	return n == (int)len || (n < 0 && socket_err_is_retriable(EVUTIL_SOCKET_ERROR())) ? 0 : -1;
}

bool rudp_first(struct rudp_window *w, uint64_t n)
{
	if (!n || (n <= w->high && w->high - n >= RUDP_HISTORY) ||
	    w->seen[n % RUDP_HISTORY] == n)
		return false;
	if (n > w->high)
		w->high = n;
	w->seen[n % RUDP_HISTORY] = n;
	return true;
}

static void derive(struct rudp_route *r, struct rudp_keys *keys, const unsigned char *response)
{
	/* Distinct domains for proof of possession and both traffic directions.
	 * Include both fresh randoms and the version in all traffic keys. */
	unsigned char input[69];
	memcpy(input, response, 68);
	memcpy(keys->id, response + 36, sizeof(keys->id));
	input[68] = r->server;
	crypto_auth_hmacsha256(keys->tx, input, sizeof(input), r->psk);
	input[68] = !r->server;
	crypto_auth_hmacsha256(keys->rx, input, sizeof(input), r->psk);
}

static void begin_handshake(struct rudp_route *r)
{
	memcpy(r->hello, "TR1H", 4);
	randombytes_buf(r->hello + 4, 32);
	crypto_auth_hmacsha256(r->hello + 36, r->hello, 36, r->psk);
	r->hello_sent = 0;
	r->next_hello = 0;
	r->retry_ms = 250;
}

static void challenge(struct rudp_route *r, const struct rudp_peer *from,
	const unsigned char *hello, uint64_t now)
{
	if (crypto_auth_hmacsha256_verify(hello + 36, hello, 36, r->psk))
		return;
	/* A replayed hello must never replace a working association. Keep one
	 * bounded candidate until a packet proves knowledge of its fresh key. */
	if (r->challenge_until <= now || !same_peer(from, &r->candidate) ||
	    memcmp(r->response + 4, hello + 4, 32)) {
		memcpy(r->response, "TR1S", 4);
		memcpy(r->response + 4, hello + 4, 32);
		randombytes_buf(r->response + 36, 32);
		crypto_auth_hmacsha256(r->response + 68, r->response, 68, r->psk);
		derive(r, &r->pending, r->response);
		r->candidate = *from;
		r->challenge_until = now + 5000;
	}
	send_packet(r, from, r->response, sizeof(r->response));
}

int rudp_emit(struct rudp_route *r, enum packet_kind kind, const void *body, size_t len)
{
	unsigned char wire[MAX_PACKET], nonce[12] = {0};
	if (!r->ready || len > RUDP_BODY || r->tx == UINT64_MAX)
		return -1;
	memcpy(wire + 4, r->keys.id, 8);
	put64(wire + 12, ++r->tx);
	wire[HEADER] = (unsigned char)kind;
	if (len)
		memcpy(wire + HEADER + 1, body, len);
	if (!r->psk) {
		/* Only an opener sent before the first reply can create a
		 * session. Retries use the same ID and a new packet number. */
		bool open = !r->server && !r->packets.high && kind == PK_SEGMENT &&
			len > SEG_HEADER && !get64((const unsigned char *)body + 4);
		memcpy(wire, open ? "TR1O" : "TR1P", 4);
		return send_packet(r, &r->peer, wire, HEADER + 1 + len);
	}
	memcpy(wire, "TR1D", 4);
	memcpy(nonce + 4, wire + 12, 8);
	if (crypto_aead_chacha20poly1305_ietf_encrypt(wire + HEADER, NULL,
	    wire + HEADER, len + 1, wire, HEADER, NULL, nonce, r->keys.tx))
		return -1;
	return send_packet(r, &r->peer, wire, HEADER + 1 + len + TAG);
}

void rudp_disconnect(struct rudp_route *r)
{
	if (r->ready && r->server && !r->psk)
		r->retired[r->retire_at++ % RUDP_RETIRED] = get64(r->keys.id);
	r->ready = false;
	evtimer_del(r->pump);
	rudp_drop_flows(r);
	sodium_memzero(&r->keys, sizeof(r->keys));
	r->last_id = 0;
	r->next_hello = 0;
}

static void establish(struct rudp_route *r, const struct rudp_peer *peer, uint64_t now)
{
	if (r->ready)
		rudp_disconnect(r);
	r->keys = r->pending;
	sodium_memzero(&r->pending, sizeof(r->pending));
	r->challenge_until = 0;
	r->peer = *peer;
	r->tx = 0;
	memset(&r->packets, 0, sizeof(r->packets));
	memset(&r->streams, 0, sizeof(r->streams));
	memset(r->closed, 0, sizeof(r->closed));
	r->last_rx = r->idle_since = now;
	r->path = (struct rudp_path){ .cwnd = 10, .threshold = RUDP_MAX_CWND, .rto = 1000 };
	/* Sample only a first-attempt handshake. A delayed reply to an
	 * earlier attempt would underestimate the round trip. */
	if (!r->server && r->retry_ms == 500 && now > r->hello_sent &&
	    now - r->hello_sent < 5000) {
		unsigned int sample = (unsigned int)(now - r->hello_sent);
		r->path.srtt = sample;
		r->path.variation = sample / 2;
		r->path.rto = sample < 34 ? 100 : 3 * sample;
	}
	r->ready = true;
	LOG_INFO("RUDP link established", "line", _LOGV(r->route->line_no));
	if (!r->server) {
		/* PROXY input can take longer than the listener's challenge
		 * lifetime. Normally the first segment already confirms it. */
		if (r->psk && r->route->opts.accept_proxy_v2)
			rudp_emit(r, PK_CONFIRM, NULL, 0);
		rudp_activate(r);
	}
}

static bool accept_protected(struct rudp_route *r, const struct rudp_peer *from,
	unsigned char *wire, size_t n, uint64_t now)
{
	if (r->server && n == sizeof(r->hello) && !memcmp(wire, "TR1H", 4)) {
		challenge(r, from, wire, now);
		return false;
	}
	if (!r->server && !r->ready && r->count && n == sizeof(r->response) &&
	    !memcmp(wire, "TR1S", 4) && same_peer(from, &r->peer) &&
	    !memcmp(wire + 4, r->hello + 4, 32) &&
	    !crypto_auth_hmacsha256_verify(wire + 68, wire, 68, r->psk)) {
		derive(r, &r->pending, wire);
		establish(r, from, now);
		return false;
	}
	if (n < HEADER + TAG + 1 || n > MAX_PACKET || memcmp(wire, "TR1D", 4))
		return false;
	bool pending = r->server && now < r->challenge_until &&
		same_peer(from, &r->candidate) && !memcmp(wire + 4, r->pending.id, 8);
	if (!pending && (!r->ready || !same_peer(from, &r->peer) ||
	    memcmp(wire + 4, r->keys.id, 8)))
		return false;
	unsigned char nonce[12] = {0};
	memcpy(nonce + 4, wire + 12, 8);
	const unsigned char *key = pending ? r->pending.rx : r->keys.rx;
	if (crypto_aead_chacha20poly1305_ietf_decrypt(wire + HEADER, NULL, NULL,
	    wire + HEADER, n - HEADER, wire, HEADER, nonce, key))
		return false;
	if (pending)
		establish(r, from, now);
	return true;
}

static bool accept_plain(struct rudp_route *r, const struct rudp_peer *from,
	const unsigned char *wire, size_t n, uint64_t now)
{
	if (n < HEADER + 1 || n > MAX_PACKET - TAG || !get64(wire + 12))
		return false;
	bool open = !memcmp(wire, "TR1O", 4);
	if (!open && memcmp(wire, "TR1P", 4))
		return false;
	if (wire[HEADER] < PK_SEGMENT || (wire[HEADER] > PK_CLOSE && wire[HEADER] != PK_WINDOW))
		return false;
	if (open) {
		const unsigned char *p = wire + HEADER + 1;
		size_t len = n - HEADER - 1;
		if (!r->server || wire[HEADER] != PK_SEGMENT || len <= SEG_HEADER)
			return false;
		uint32_t stream_id;
		memcpy(&stream_id, p, sizeof(stream_id));
		if (!stream_id || get64(p + 4) || (p[12] & ~SEG_FIN) ||
		    p[SEG_HEADER] >= len - SEG_HEADER)
			return false;
	}
	uint64_t id = get64(wire + 4);
	if (r->ready && id == get64(r->keys.id))
		return same_peer(from, &r->peer);
	/* A different peer cannot interrupt active streams. Delayed control
	 * packets and data from a warm link cannot reopen a closed session. */
	if (!open || !id || r->count)
		return false;
	for (unsigned int i = 0; i < RUDP_RETIRED; ++i)
		if (r->retired[i] == id)
			return false;
	memcpy(r->pending.id, wire + 4, sizeof(r->pending.id));
	establish(r, from, now);
	return true;
}

static void receive_packet(struct rudp_route *r, const struct rudp_peer *from,
	unsigned char *wire, size_t n)
{
	uint64_t now = rudp_now(r);
	if (r->psk) {
		if (!accept_protected(r, from, wire, n, now))
			return;
		n -= TAG;
	} else if (!accept_plain(r, from, wire, n, now)) {
		return;
	}
	uint64_t seq = get64(wire + 12);
	if (!rudp_first(&r->packets, seq))
		return;
	r->last_rx = now;
	enum packet_kind kind = wire[HEADER];
	size_t len = n - HEADER - 1;
	if (kind == PK_CLOSE && !len)
		rudp_disconnect(r);
	else if (kind == PK_WINDOW && !len && !r->path.wide) {
		r->path.wide = true;
		rudp_activate(r);
	} else if (kind >= PK_SEGMENT && kind <= PK_RESET)
		rudp_dispatch(r, kind, wire + HEADER + 1, len);
}

static void read_cb(evutil_socket_t fd, short events, void *arg)
{
	(void)events;
	struct rudp_route *r = arg;
	for (int i = 0; i < 64; ++i) {
		struct rudp_peer from = {0};
		from.len = sizeof(from.address);
		unsigned char data[MAX_PACKET + 1];
		int n = recvfrom(fd, (char *)data, sizeof(data), 0,
			(struct sockaddr *)&from.address, &from.len);
		if (n < 0)
			break;
		receive_packet(r, &from, data, (size_t)n);
	}
}

void rudp_demand(struct rudp_route *r)
{
	if (r->ready || r->server || !r->count)
		return;
	uint64_t now = rudp_now(r);
	if (!r->psk) {
		do {
			randombytes_buf(r->pending.id, sizeof(r->pending.id));
		} while (!get64(r->pending.id));
		establish(r, &r->peer, now);
		return;
	}
	if (now < r->next_hello)
		return;
	if (!r->next_hello)
		begin_handshake(r);
	r->hello_sent = now;
	send_packet(r, &r->peer, r->hello, sizeof(r->hello));
	r->next_hello = now + r->retry_ms;
	if (r->retry_ms < 2000)
		r->retry_ms *= 2;
}

static void tick_cb(evutil_socket_t fd, short events, void *arg)
{
	(void)fd;
	(void)events;
	struct rudp_route *r = arg;
	uint64_t now = rudp_now(r);
	if (r->challenge_until && now >= r->challenge_until) {
		sodium_memzero(&r->pending, sizeof(r->pending));
		r->challenge_until = 0;
	}
	/* The listener keeps a grace period so an opener at the idle
	 * boundary can still use the old association. No idle heartbeats. */
	if (r->ready && !r->count &&
	    now - r->idle_since >= IDLE_MS + (r->server ? 30000 : 0))
		rudp_disconnect(r);
	rudp_demand(r);
}

int rudp_start(struct stream_route_ctx *ctx)
{
	const struct route *route = ctx->route;
	struct rudp_route *r = calloc(1, sizeof(*r));
	if (!r)
		return -ENOMEM;
	ctx->rudp = r;
	r->fd = EVUTIL_INVALID_SOCKET;
	r->route = route;
	r->base = ctx->accept_base;
	r->server = route->listen.proto == PROTO_RUDP;
	const struct secure_config *config = r->server ? &route->opts.accept_secure : &route->opts.secure;
	r->psk = config->cipher ? config->key : NULL;
	if (!r->psk) {
		/* Plain dialers still use libsodium's RNG for session IDs. */
		if (!r->server && sodium_init() < 0) {
			rudp_stop(ctx);
			return -EIO;
		}
		LOG_WARN("RUDP plaintext, no authentication", "line", _LOGV(route->line_no));
	}
	struct rudp_peer local;
	int rc = -EINVAL;
	if (endpoint_to_sockaddr(&route->listen, &local.address, &local.len) ||
	    endpoint_to_sockaddr(&route->upstream, &r->backend.address, &r->backend.len))
		goto fail;
	r->peer = r->backend;
	r->fd = socket(r->server ? local.address.ss_family : r->peer.address.ss_family,
		SOCK_DGRAM, 0);
	if (r->fd == EVUTIL_INVALID_SOCKET || evutil_make_socket_nonblocking(r->fd)) {
		rc = -compat_socket_errno();
		goto fail;
	}
	/* Absorb bursts while the event loop handles the TCP legs. The OS
	 * may clamp these requests or leave its defaults in place. */
	int size = 2 * 1024 * 1024;
	setsockopt(r->fd, SOL_SOCKET, SO_RCVBUF, compat_setsockopt_optval(&size), sizeof(size));
	setsockopt(r->fd, SOL_SOCKET, SO_SNDBUF, compat_setsockopt_optval(&size), sizeof(size));
	if (r->server) {
		rc = bind_with_wait(r->fd, (struct sockaddr *)&local.address, local.len, route);
		if (rc)
			goto fail;
	}
	struct timeval tv = { .tv_usec = 250000 };
	r->pump = evtimer_new(r->base, rudp_pump, r);
	r->read = event_new(r->base, r->fd, EV_READ | EV_PERSIST, read_cb, r);
	r->tick = event_new(r->base, -1, EV_PERSIST, tick_cb, r);
	if (!r->pump || !r->read || !r->tick || event_add(r->read, NULL) || event_add(r->tick, &tv)) {
		rc = -ENOMEM;
		goto fail;
	}
	tick_cb(-1, 0, r);
	return 0;
fail:
	rudp_stop(ctx);
	return rc;
}

void rudp_stop(struct stream_route_ctx *ctx)
{
	struct rudp_route *r = ctx->rudp;
	if (!r)
		return;
	if (r->ready)
		rudp_emit(r, PK_CLOSE, NULL, 0);
	r->ready = false;
	rudp_drop_flows(r);
	if (r->pump)
		event_free(r->pump);
	if (r->read)
		event_free(r->read);
	if (r->tick)
		event_free(r->tick);
	if (r->fd != EVUTIL_INVALID_SOCKET)
		evutil_closesocket(r->fd);
	sodium_memzero(r, sizeof(*r));
	free(r);
	ctx->rudp = NULL;
}
