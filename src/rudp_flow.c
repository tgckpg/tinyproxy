#include "rudp_flow.h"
#include "proxy_proto_v2.h"
#include "stream_builtin.h"
#include <stdlib.h>

static void reset_stream(struct rudp_session *r, uint32_t id)
{
	unsigned char msg[4];
	put_id(msg, id);
	rudp_emit(r, PK_RESET, msg, sizeof(msg));
}

void rudp_destroy(struct rudp_flow *f, bool notify)
{
	struct rudp_session *r = f->r;
	struct rudp_flow **link = &r->flows[f->id % RUDP_BUCKETS];
	while (*link != f)
		link = &(*link)->next;
	*link = f->next;
	--r->owner->count;
	if (!--r->count)
		r->idle_since = rudp_now(r);
	if (notify && r->ready)
		reset_stream(r, f->id);
	rudp_unlink(f);
	if (f->tcp) {
		evutil_socket_t fd = bufferevent_getfd(f->tcp);
		if (fd != EVUTIL_INVALID_SOCKET && !(f->shutdown && f->sent_fin && f->base == f->next_tx)) {
			struct linger reset = { 1, 0 };
			setsockopt(fd, SOL_SOCKET, SO_LINGER, compat_setsockopt_optval(&reset), sizeof(reset));
		}
		bufferevent_free(f->tcp);
	} else if (f->input) {
		evbuffer_free(f->input);
	}
	if (f->timer)
		event_free(f->timer);
	if (f->ack_timer)
		event_free(f->ack_timer);
	if (f->deadline)
		event_free(f->deadline);
	free(f);
}

void rudp_drop_flows(struct rudp_session *r)
{
	for (int i = 0; i < RUDP_BUCKETS; ++i)
		while (r->flows[i])
			rudp_destroy(r->flows[i], false);
}

void rudp_progress(struct rudp_flow *f)
{
	if (f->ready) {
		struct timeval tv = { .tv_sec = f->r->owner->config->opts.idle_timeout_sec };
		evtimer_add(f->deadline, &tv);
	}
}

static size_t pending_output(const struct rudp_flow *f)
{
	return f->tcp ? evbuffer_get_length(bufferevent_get_output(f->tcp)) : 0;
}

void rudp_finish(struct rudp_flow *f)
{
	if (f->connected && f->received_fin && !f->shutdown && !pending_output(f)) {
		if (f->tcp) {
#ifdef _WIN32
			shutdown(bufferevent_getfd(f->tcp), SD_SEND);
#else
			shutdown(bufferevent_getfd(f->tcp), SHUT_WR);
#endif
		} else if (!f->eof) {
			/* Silent builtins finish only after the client sends FIN. */
			f->eof = true;
			rudp_enqueue(f);
		}
		f->shutdown = true;
	}
	if (f->shutdown && f->sent_fin && f->base == f->next_tx) {
		/* A lost final ACK must not cause a second backend connection. */
		unsigned int i = f->id % RUDP_HISTORY;
		f->r->closed[i].id = f->id;
		f->r->closed[i].end = f->next_rx;
		rudp_destroy(f, false);
	}
}

static void expire(evutil_socket_t fd, short events, void *arg)
{
	(void)fd;
	(void)events;
	struct rudp_flow *f = arg;
	/* A vanished peer cannot answer. Retire a stale cached session
	 * after setup failure so the next client can negotiate fresh keys. */
	struct rudp_session *r = f->r;
	if (!f->ready && !r->owner->backend_side && !r->owner->reverse && f->next_tx &&
	    rudp_now(r) - r->last_rx >= (uint64_t)r->owner->config->opts.connect_timeout_sec * 1000) {
		rudp_disconnect(r);
		return;
	}
	rudp_destroy(f, true);
}

static int tcp_connected(struct rudp_flow *f)
{
	int on = 1;
	if (f->r->owner->config->opts.keep_alive && setsockopt(bufferevent_getfd(f->tcp),
	    SOL_SOCKET, SO_KEEPALIVE, compat_setsockopt_optval(&on), sizeof(on)))
		return -1;
	f->connected = true;
	return bufferevent_enable(f->tcp, EV_READ | EV_WRITE);
}

static void tcp_event(struct bufferevent *bev, short events, void *arg)
{
	struct rudp_flow *f = arg;
	if (events & (BEV_EVENT_ERROR | BEV_EVENT_TIMEOUT))
		goto fail;
	if (events & BEV_EVENT_CONNECTED) {
		if (tcp_connected(f))
			goto fail;
		f->ready = true;
		rudp_progress(f);
	}
	if (events & BEV_EVENT_EOF) {
		f->eof = true;
		bufferevent_disable(bev, EV_READ);
	}
	rudp_enqueue(f);
	rudp_finish(f);
	return;
fail:
	rudp_destroy(f, true);
}

static void tcp_read(struct bufferevent *bev, void *arg)
{
	(void)bev;
	rudp_enqueue(arg);
}

static void tcp_write(struct bufferevent *bev, void *arg)
{
	(void)bev;
	struct rudp_flow *f = arg;
	uint64_t old = f->next_rx;
	if (rudp_drain(f)) {
		rudp_destroy(f, true);
		return;
	}
	if (old != f->next_rx)
		rudp_send_ack(f);
	rudp_finish(f);
}

static void ack_timeout(evutil_socket_t fd, short events, void *arg)
{
	(void)fd;
	(void)events;
	rudp_send_ack(arg);
}

static struct rudp_flow *create(struct rudp_session *r, uint32_t id, evutil_socket_t fd)
{
	struct rudp_flow *f = r->owner->count < RUDP_FLOW_LIMIT ? calloc(1, sizeof(*f)) : NULL;
	if (!f) {
		if (fd != EVUTIL_INVALID_SOCKET)
			evutil_closesocket(fd);
		return NULL;
	}
	f->id = id;
	f->r = r;
	f->next = r->flows[id % RUDP_BUCKETS];
	r->flows[id % RUDP_BUCKETS] = f;
	++r->count;
	++r->owner->count;
	if (r->owner->backend_side && r->owner->config->upstream.proto == PROTO_BUILTIN) {
		f->input = evbuffer_new();
	} else {
		f->tcp = bufferevent_socket_new(r->owner->base, fd, BEV_OPT_CLOSE_ON_FREE);
		if (!f->tcp) {
			if (fd != EVUTIL_INVALID_SOCKET)
				evutil_closesocket(fd);
			goto fail;
		}
		f->input = bufferevent_get_input(f->tcp);
		bufferevent_setwatermark(f->tcp, EV_READ, 1, STREAM_READ_HIGH_WATER);
		bufferevent_setcb(f->tcp, tcp_read, tcp_write, tcp_event, f);
	}
	f->timer = evtimer_new(r->owner->base, rudp_retry, f);
	f->ack_timer = evtimer_new(r->owner->base, ack_timeout, f);
	f->deadline = evtimer_new(r->owner->base, expire, f);
	struct timeval tv = { .tv_sec = r->owner->config->opts.connect_timeout_sec };
	if (!f->input || !f->deadline || !f->ack_timer || !f->timer || evtimer_add(f->deadline, &tv))
		goto fail;
	if (!r->owner->backend_side && tcp_connected(f))
		goto fail;
	return f;
fail:
	rudp_destroy(f, false);
	return NULL;
}

/* Send OPEN even for a silent TCP client, so greeting-first servers work.
 * A trusted incoming PROXY header must be complete before forwarding. */
static int open_header(struct rudp_flow *f, unsigned char *msg)
{
	const struct route_options *o = &f->r->owner->config->opts;
	struct sockaddr_storage src, dst;
	socklen_t slen = sizeof(src), dlen = sizeof(dst);
	bool addresses = false;
	if (o->accept_proxy_v2) {
		struct evbuffer *in = f->input;
		size_t n = evbuffer_get_length(in), used;
		if (n > PROXY_V2_MAX_HEADER)
			n = PROXY_V2_MAX_HEADER;
		if (!n)
			return f->eof ? -1 : 0;
		unsigned char *header = evbuffer_pullup(in, n);
		if (!header)
			return -1;
		int rc = proxy_v2_parse_tcp(header, n,
			&src, &slen, &dst, &dlen, &used, &addresses);
		if (rc == -EAGAIN && !f->eof)
			return 0;
		if (rc)
			return -1;
		evbuffer_drain(in, used);
	}

	size_t n = 0;
	if (o->proxy_v2) {
		evutil_socket_t fd = bufferevent_getfd(f->tcp);
		if (!addresses && (getpeername(fd, (struct sockaddr *)&src, &slen) ||
		    getsockname(fd, (struct sockaddr *)&dst, &dlen)))
			return -1;
		if (proxy_v2_build(msg + 1, 52,
		    (struct sockaddr *)&src, slen, (struct sockaddr *)&dst, dlen,
		    SOCK_STREAM, &n))
			return -1;
	}
	msg[0] = (unsigned char)n;
	return 1 + (int)n;
}

/* Run once, on the in-order OPEN. The normal send window retains the
 * response and FIN for retransmission without repeating builtin actions. */
static int start_builtin(struct rudp_flow *f, const struct sockaddr_storage *peer)
{
	struct x_builtin_response res;
	if (stream_builtin_response(f->r->owner->config, peer, &res))
		return -1;
	switch (res.action) {
	case X_BUILTIN_ACTION_HTTP_RESP:
	case X_BUILTIN_ACTION_CLOSE:
		if (res.data_len && evbuffer_add(f->input, res.data, res.data_len))
			return -1;
		f->eof = true;
		break;
	case X_BUILTIN_ACTION_DISCARD:
	case X_BUILTIN_ACTION_HANG:
		break;
	default:
		return -1;
	}
	f->connected = f->ready = true;
	rudp_enqueue(f);
	return 0;
}

static int connect_backend(struct rudp_flow *f, const unsigned char *p, size_t len)
{
	const struct route_options *o = &f->r->owner->config->opts;
	struct sockaddr_storage src, dst;
	if (o->accept_proxy_v2) {
		socklen_t slen, dlen;
		size_t used;
		bool addresses;
		if (proxy_v2_parse_tcp(p, len, &src, &slen, &dst, &dlen, &used, &addresses) ||
		    !addresses || used != len || len != (src.ss_family == AF_INET ? 28u : 52u))
			return -1;
	} else if (len) {
		return -1;
	}
	if (!f->tcp)
		return start_builtin(f, o->accept_proxy_v2 ? &src : &f->r->peer.address);
	if (o->proxy_v2 && bufferevent_write(f->tcp, p, len))
		return -1;
	return bufferevent_socket_connect(f->tcp, (struct sockaddr *)&f->r->owner->backend.address,
		f->r->owner->backend.len);
}

/* Sequence zero opens the stream (or confirms the backend connection).
 * Pack already-buffered application bytes in that same flight. */
int rudp_fill(struct rudp_flow *f, unsigned char *p)
{
	if (f->sent_fin || !f->connected)
		return 0;
	int n = SEG_HEADER;
	if (!f->next_tx && !f->r->owner->backend_side) {
		int prefix = open_header(f, p + n);
		if (prefix <= 0)
			return prefix;
		n += prefix;
	}
	struct evbuffer *in = f->input;
	int bytes = evbuffer_remove(in, p + n, RUDP_BODY - n);
	if (bytes < 0)
		return -1;
	if (f->eof && !evbuffer_get_length(in))
		f->sent_fin = true;
	if (f->next_tx && !bytes && !f->sent_fin)
		return 0;
	put_id(p, f->id);
	put64(p + 4, f->next_tx);
	p[12] = f->sent_fin ? SEG_FIN : 0;
	return n + bytes;
}

/* Builtins consume the stream locally and never buffer request bodies. */
int rudp_drain(struct rudp_flow *f)
{
	while (f->next_rx < f->rx_end && pending_output(f) < STREAM_READ_HIGH_WATER) {
		unsigned i = f->next_rx % f->rx.size;
		struct segment *s = f->rx.slots[i];
		if (!s)
			break;
		unsigned char *p = s->bytes + SEG_HEADER;
		size_t n = s->len - SEG_HEADER;
		if (f->received_fin || f->next_rx == UINT64_MAX)
			return -1;
		if (!f->next_rx) {
			if (f->r->owner->backend_side) {
				if (!n || *p >= n || connect_backend(f, p + 1, *p))
					return -1;
				n -= 1 + *p;
				p += 1 + *p;
			} else {
				f->ready = true;
			}
		}
		if (f->tcp && n && bufferevent_write(f->tcp, p, n))
			return -1;
		f->received_fin = (s->bytes[12] & SEG_FIN) != 0;
		free(s);
		f->rx.slots[i] = NULL;
		--f->r->owner->buffered;
		++f->next_rx;
		rudp_progress(f);
	}
	return 0;
}

static int accept_segment(struct rudp_flow *f, const unsigned char *p, size_t n)
{
	uint64_t seq = get64(p + 4);
	if (seq < f->next_rx || seq - f->next_rx >= RUDP_SLOTS)
		return 0;
	/* Always allow the missing head through to drain a full queue. */
	if (f->r->owner->buffered >= RUDP_RX_LIMIT && (seq != f->next_rx ||
	    pending_output(f) >= STREAM_READ_HIGH_WATER))
		return 0;
	if (seq == UINT64_MAX || f->received_fin || (p[12] & ~SEG_FIN) ||
	    rudp_reserve(&f->rx, f->next_rx, seq))
		return -1;
	unsigned i = seq % f->rx.size;
	if (f->rx.slots[i])
		return 0;
	struct segment *s = malloc(sizeof(*s) + n);
	if (!s)
		return -1;
	s->len = n;
	memcpy(s->bytes, p, n);
	f->rx.slots[i] = s;
	++f->r->owner->buffered;
	if (seq >= f->rx_end)
		f->rx_end = seq + 1;
	return rudp_drain(f);
}

void rudp_dispatch(struct rudp_session *r, enum packet_kind kind, const unsigned char *p, size_t n)
{
	if ((kind == PK_SEGMENT && n < SEG_HEADER) || (kind == PK_ACK &&
	    (n < 20 || n > 12 + RUDP_SLOTS / 8 || (n - 12) % 8)) ||
	    ((kind == PK_PROBE || kind == PK_RESET) && n != 4))
		return;
	uint32_t id;
	memcpy(&id, p, sizeof(id));
	id = ntohl(id);
	if (!id)
		return;
	struct rudp_flow *f = r->flows[id % RUDP_BUCKETS];
	while (f && f->id != id)
		f = f->next;
	if (kind == PK_RESET) {
		if (f)
			rudp_destroy(f, false);
		else if (r->owner->backend_side)
			rudp_first(&r->streams, id);
		return;
	}
	if (!f && kind == PK_ACK)
		return;
	if (!f && kind == PK_SEGMENT && r->owner->backend_side && get64(p + 4) < RUDP_SLOTS &&
	    rudp_first(&r->streams, id))
		f = create(r, id, EVUTIL_INVALID_SOCKET);
	if (!f) {
		unsigned int i = id % RUDP_HISTORY;
		if (r->closed[i].id == id) {
			unsigned char ack[20] = {0};
			put_id(ack, id);
			put64(ack + 4, r->closed[i].end);
			rudp_emit(r, PK_ACK, ack, sizeof(ack));
		} else {
			reset_stream(r, id);
		}
		return;
	}
	if (kind == PK_ACK) {
		if (rudp_ack(f, get64(p + 4), p + 12, n - 12))
			goto fail;
	} else {
		uint64_t old = f->next_rx;
		if (kind == PK_SEGMENT) {
			if (accept_segment(f, p, n))
				goto fail;
			/* Old TR1 peers ignore this type. Repeat the offer for loss
			 * tolerance, without introducing a handshake round trip. */
			if (r->path.offers < 3) {
				++r->path.offers;
				rudp_emit(r, PK_WINDOW, NULL, 0);
			}
		}
		/* ACK gaps, duplicates, probes, window updates and FIN immediately.
		 * For sustained in-order traffic, ACK every four packets or 2 ms. */
		if (old < 8 || f->next_rx - old != 1 || f->next_rx != f->rx_end ||
		    f->received_fin || ++f->ack_pending >= 4) {
			rudp_send_ack(f);
		} else if (f->ack_pending == 1) {
			struct timeval tv = { .tv_usec = 2000 };
			if (evtimer_add(f->ack_timer, &tv))
				rudp_send_ack(f);
		}
	}
	rudp_finish(f);
	return;
fail:
	rudp_destroy(f, true);
}

void rudp_activate(struct rudp_session *r)
{
	for (int i = 0; i < RUDP_BUCKETS; ++i)
		for (struct rudp_flow *f = r->flows[i]; f; f = f->next)
			rudp_enqueue(f);
}

void rudp_open_stream(struct rudp_session *r, evutil_socket_t fd)
{
	if (!r->count && r->last_id == UINT32_MAX)
		rudp_disconnect(r);
	if (!r->count && !r->ready)
		r->next_hello = 0;
	if (r->last_id == UINT32_MAX) {
		evutil_closesocket(fd);
		return;
	}
	struct rudp_flow *f = create(r, ++r->last_id, fd);
	if (!f)
		return;
	rudp_demand(r);
	rudp_enqueue(f);
}
