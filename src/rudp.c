#include "rudp_flow.h"

#include <string.h>
#include <sodium.h>

/* Reverse registration has distinct hello and challenge domains (TR1R/E).
 * Both protected modes use TR1D with the same logical stream directions.
 * Plain peers use TR1O/P and never negotiate an upgrade or downgrade.
 * Both use the same packet numbers, stream framing and loss recovery. */
#define HEADER 20
#define TAG crypto_aead_chacha20poly1305_ietf_ABYTES
#define MAX_PACKET (HEADER + 1 + RUDP_BODY + TAG)

static bool same_peer(const struct rudp_peer *a, const struct rudp_peer *b)
{
	return a->len == b->len && udp_reply_addr_equal(&a->reply, &b->reply) &&
		!evutil_sockaddr_cmp((const struct sockaddr *)&a->address,
			(const struct sockaddr *)&b->address, 1);
}

static int send_packet(struct rudp_route *owner, const struct rudp_peer *peer,
	const unsigned char *data, size_t len)
{
	ssize_t n = compat_udp_send(owner->fd, &peer->reply, data, len,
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

static void derive(struct rudp_route *owner, struct rudp_keys *keys, const unsigned char *response)
{
	/* Distinct domains for proof of possession and both traffic directions.
	 * Include both fresh randoms and the version in all traffic keys. */
	unsigned char input[69];
	memcpy(input, response, 68);
	memcpy(keys->id, response + 36, sizeof(keys->id));
	input[68] = owner->backend_side;
	crypto_auth_hmacsha256(keys->tx, input, sizeof(input), owner->psk);
	input[68] = !owner->backend_side;
	crypto_auth_hmacsha256(keys->rx, input, sizeof(input), owner->psk);
}

static void begin_handshake(struct rudp_session *r)
{
	memcpy(r->hello, r->owner->reverse ? "TR1R" : "TR1H", 4);
	randombytes_buf(r->hello + 4, 32);
	/* In TR1R the echoed field is one PROXY mode byte and 31 random
	 * bytes. Bind the mode to the authenticated handshake and keys. */
	if (r->owner->reverse)
		r->hello[4] = r->owner->config->opts.accept_proxy_v2;
	crypto_auth_hmacsha256(r->hello + 36, r->hello, 36, r->owner->psk);
	r->hello_sent = 0;
	r->next_hello = 0;
	r->retry_ms = 250;
}

/* Direct RUDP has a single replaceable peer. Reverse RUDP reserves a
 * bounded slot per source, including concurrent handshakes behind one NAT. */
static struct rudp_slot *challenge_slot(struct rudp_route *owner,
	const struct rudp_peer *from, uint64_t now)
{
	if (!owner->reverse)
		return &owner->slots[0];
	struct rudp_slot *available = NULL;
	for (unsigned i = 0; i < owner->capacity; ++i) {
		struct rudp_slot *slot = &owner->slots[i];
		struct rudp_session *r = slot->session;
		if ((r && r->ready && same_peer(from, &r->peer)) ||
		    (now < slot->challenge_until && same_peer(from, &slot->candidate)))
			return slot;
		if (!available && (!r || !r->ready) && now >= slot->challenge_until)
			available = slot;
	}
	return available;
}

static void challenge(struct rudp_route *owner, const struct rudp_peer *from,
	const unsigned char *hello, uint64_t now)
{
	if (crypto_auth_hmacsha256_verify(hello + 36, hello, 36, owner->psk))
		return;
	/* A misconfigured origin would reset every stream assigned to it. */
	if (owner->reverse && hello[4] != owner->config->opts.proxy_v2)
		return;
	struct rudp_slot *slot = challenge_slot(owner, from, now);
	if (!slot)
		return;
	/* Never replace a working association on the strength of a hello. */
	unsigned char *response = slot->response;
	if (slot->challenge_until <= now || !same_peer(from, &slot->candidate) ||
	    memcmp(response + 4, hello + 4, 32)) {
		memcpy(response, owner->reverse ? "TR1E" : "TR1S", 4);
		memcpy(response + 4, hello + 4, 32);
		randombytes_buf(response + 36, 32);
		crypto_auth_hmacsha256(response + 68, response, 68, owner->psk);
		derive(owner, &slot->pending, response);
		slot->candidate = *from;
		slot->challenge_until = now + RUDP_CHALLENGE_MS;
	}
	send_packet(owner, from, response, sizeof(slot->response));
}

int rudp_emit(struct rudp_session *r, enum packet_kind kind, const void *body, size_t len)
{
	unsigned char wire[MAX_PACKET], nonce[12] = {0};
	if (!r->ready || len > RUDP_BODY || r->tx == UINT64_MAX)
		return -1;
	memcpy(wire + 4, r->keys.id, 8);
	put64(wire + 12, ++r->tx);
	wire[HEADER] = (unsigned char)kind;
	if (len)
		memcpy(wire + HEADER + 1, body, len);
	if (!r->owner->psk) {
		/* Only an opener sent before the first reply can create a
		 * session. Retries use the same ID and a new packet number. */
		bool open = !r->owner->backend_side && !r->packets.high && kind == PK_SEGMENT &&
			len > SEG_HEADER && !get64((const unsigned char *)body + 4);
		memcpy(wire, open ? "TR1O" : "TR1P", 4);
		return send_packet(r->owner, &r->peer, wire, HEADER + 1 + len);
	}
	memcpy(wire, "TR1D", 4);
	memcpy(nonce + 4, wire + 12, 8);
	if (crypto_aead_chacha20poly1305_ietf_encrypt(wire + HEADER, NULL,
	    wire + HEADER, len + 1, wire, HEADER, NULL, nonce, r->keys.tx))
		return -1;
	return send_packet(r->owner, &r->peer, wire, HEADER + 1 + len + TAG);
}

static void log_link(struct rudp_session *r, const char *message)
{
	char addr[TINYPROXY_SOCKADDR_FORMAT_BUFSIZE];
	LOG_INFO(message, "line", _LOGV(r->owner->config->line_no),
		"peer", _LOGV_SOCKADDR(&r->peer.address, r->peer.len, addr, sizeof(addr)));
}

void rudp_disconnect(struct rudp_session *r)
{
	if (r->ready && r->owner->reverse)
		log_link(r, "RUDP link disconnected");
	if (r->ready && r->owner->backend_side && !r->owner->psk)
		r->retired[r->retire_at++ % RUDP_RETIRED] = get64(r->keys.id);
	r->ready = false;
	evtimer_del(r->pump);
	rudp_drop_flows(r);
	sodium_memzero(&r->keys, sizeof(r->keys));
	r->last_id = 0;
	r->next_hello = 0;
}

static void establish(struct rudp_slot *slot, const struct rudp_peer *peer, uint64_t now)
{
	struct rudp_session *r = slot->session;
	struct rudp_route *owner = r->owner;
	if (r->ready)
		rudp_disconnect(r);
	r->keys = slot->pending;
	sodium_memzero(&slot->pending, sizeof(slot->pending));
	slot->challenge_until = 0;
	r->peer = *peer;
	r->tx = 0;
	memset(&r->packets, 0, sizeof(r->packets));
	memset(&r->streams, 0, sizeof(r->streams));
	memset(r->closed, 0, sizeof(r->closed));
	r->last_rx = r->idle_since = now;
	r->path = (struct rudp_path){ .cwnd = 10, .threshold = RUDP_MAX_CWND, .rto = 1000 };
	/* Sample only a first-attempt handshake. A delayed reply to an
	 * earlier attempt would underestimate the round trip. */
	if (rudp_initiates(owner) && r->retry_ms == 500 && now > r->hello_sent &&
	    now - r->hello_sent < 5000) {
		unsigned int sample = (unsigned int)(now - r->hello_sent);
		r->path.srtt = sample;
		r->path.variation = sample / 2;
		r->path.rto = sample < 34 ? 100 : 3 * sample;
	}
	r->ready = true;
	if (owner->reverse && owner->backend_side) {
		/* Log the origin as established only after the edge replies. */
		rudp_emit(r, PK_CONFIRM, NULL, 0);
		r->next_probe = now + 500;
		return;
	}
	log_link(r, "RUDP link established");
	if (!owner->reverse && !owner->backend_side) {
		/* PROXY input can take longer than the listener's challenge
		 * lifetime. Normally the first segment already confirms it. */
		if (owner->psk && owner->config->opts.accept_proxy_v2)
			rudp_emit(r, PK_CONFIRM, NULL, 0);
		rudp_activate(r);
	}
}

static struct rudp_session *accept_protected(struct rudp_route *owner,
	const struct rudp_peer *from, unsigned char *wire, size_t n, uint64_t now)
{
	struct rudp_slot *first = &owner->slots[0];
	if (!rudp_initiates(owner) && n == RUDP_HELLO_BYTES &&
	    !memcmp(wire, owner->reverse ? "TR1R" : "TR1H", 4)) {
		challenge(owner, from, wire, now);
		return NULL;
	}
	if (rudp_initiates(owner) && n == sizeof(first->response) &&
	    !memcmp(wire, owner->reverse ? "TR1E" : "TR1S", 4)) {
		struct rudp_session *r = first->session;
		if (!r->ready && r->next_hello && (owner->reverse || r->count) &&
		    same_peer(from, &r->peer) && !memcmp(wire + 4, r->hello + 4, 32) &&
		    !crypto_auth_hmacsha256_verify(wire + 68, wire, 68, owner->psk)) {
			derive(owner, &first->pending, wire);
			establish(first, from, now);
		}
		return NULL;
	}
	if (n < HEADER + TAG + 1 || n > MAX_PACKET || memcmp(wire, "TR1D", 4) ||
	    !get64(wire + 12))
		return NULL;
	for (unsigned i = 0; i < owner->capacity; ++i) {
		struct rudp_slot *slot = &owner->slots[i];
		struct rudp_session *r = slot->session;
		bool pending = now < slot->challenge_until &&
			!memcmp(wire + 4, slot->pending.id, 8) && same_peer(from, &slot->candidate);
		if (!pending && (!r || !r->ready || memcmp(wire + 4, r->keys.id, 8) ||
		    !same_peer(from, &r->peer)))
			continue;
		unsigned char nonce[12] = {0};
		memcpy(nonce + 4, wire + 12, 8);
		const unsigned char *key = pending ? slot->pending.rx : r->keys.rx;
		if (crypto_aead_chacha20poly1305_ietf_decrypt(wire + HEADER, NULL, NULL,
		    wire + HEADER, n - HEADER, wire, HEADER, nonce, key))
			return NULL;
		if (pending) {
			if (owner->reverse && (n != HEADER + TAG + 1 || wire[HEADER] != PK_CONFIRM))
				return NULL;
			if (!r) {
				r = rudp_new_session(owner);
				if (!r)
					return NULL;
				slot->session = r;
			}
			establish(slot, from, now);
		}
		return r;
	}
	return NULL;
}

static bool accept_plain(struct rudp_session *r, const struct rudp_peer *from,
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
		if (!r->owner->backend_side || wire[HEADER] != PK_SEGMENT || len <= SEG_HEADER)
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
	struct rudp_slot *slot = &r->owner->slots[0];
	memcpy(slot->pending.id, wire + 4, sizeof(slot->pending.id));
	establish(slot, from, now);
	return true;
}

static void receive_packet(struct rudp_route *owner, const struct rudp_peer *from,
	unsigned char *wire, size_t n)
{
	uint64_t now = rudp_time(owner);
	struct rudp_session *r = owner->slots[0].session;
	if (owner->psk) {
		r = accept_protected(owner, from, wire, n, now);
		if (!r)
			return;
		n -= TAG;
	} else if (!accept_plain(r, from, wire, n, now)) {
		return;
	}
	uint64_t seq = get64(wire + 12);
	bool first = !r->packets.high;
	if (!rudp_first(&r->packets, seq))
		return;
	r->last_rx = now;
	enum packet_kind kind = wire[HEADER];
	if (owner->reverse && owner->backend_side && first && kind != PK_CLOSE) {
		r->next_probe = now + RUDP_HEARTBEAT_MS;
		log_link(r, "RUDP link established");
	}
	size_t len = n - HEADER - 1;
	if (kind == PK_CLOSE && !len)
		rudp_disconnect(r);
	else if (kind == PK_CONFIRM && !len && owner->reverse && !owner->backend_side)
		rudp_emit(r, PK_CONFIRM, NULL, 0);
	else if (kind == PK_WINDOW && !len && !r->path.wide) {
		r->path.wide = true;
		rudp_activate(r);
	} else if (kind >= PK_SEGMENT && kind <= PK_RESET)
		rudp_dispatch(r, kind, wire + HEADER + 1, len);
}

void rudp_read(evutil_socket_t fd, short events, void *arg)
{
	(void)events;
	struct rudp_route *owner = arg;
	for (int i = 0; i < 64; ++i) {
		struct rudp_peer from = {0};
		from.len = sizeof(from.address);
		unsigned char data[MAX_PACKET + 1];
		ssize_t n = compat_udp_recv(fd, &owner->pktinfo, data, sizeof(data),
			&from.address, &from.len, &from.reply);
		if (n < 0)
			break;
		receive_packet(owner, &from, data, (size_t)n);
	}
}

void rudp_demand(struct rudp_session *r)
{
	struct rudp_route *owner = r->owner;
	if (r->ready || !rudp_initiates(owner) || (!owner->reverse && !r->count))
		return;
	uint64_t now = rudp_now(r);
	if (!owner->psk) {
		struct rudp_slot *slot = &owner->slots[0];
		do {
			randombytes_buf(slot->pending.id, sizeof(slot->pending.id));
		} while (!get64(slot->pending.id));
		establish(slot, &r->peer, now);
		return;
	}
	if (now < r->next_hello)
		return;
	if (!r->next_hello)
		begin_handshake(r);
	r->hello_sent = now;
	send_packet(r->owner, &r->peer, r->hello, sizeof(r->hello));
	r->next_hello = now + r->retry_ms;
	if (r->retry_ms < 2000)
		r->retry_ms *= 2;
}
