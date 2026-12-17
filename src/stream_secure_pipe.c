#include <event2/buffer.h>

#include "klog.h"
#include "route.h"
#include "stream_conn.h"
#include "stream_pipe.h"

/* Preserve the plain proxy's fast path. On a protected route, a raw FIN
 * without an authenticated close must never turn into a clean local EOF. */
void secure_pipe_abort(conn_t *conn)
{
	LOG_DEBUG("protected connection aborted", "line", _LOGV(conn->route->line_no));
	struct linger reset = { 1, 0 };
	struct bufferevent *sides[] = { conn->client, conn->upstream };
	for (size_t i = 0; i < 2; ++i) {
		if (!sides[i])
			continue;
		evutil_socket_t fd = bufferevent_getfd(sides[i]);
		if (fd >= 0)
			setsockopt(fd, SOL_SOCKET, SO_LINGER, compat_setsockopt_optval(&reset), sizeof(reset));
	}
	free_conn(conn);
}

static int forward(conn_t *c, bool from_client)
{
	struct bufferevent *src = from_client ? c->client : c->upstream;
	struct bufferevent *dst = from_client ? c->upstream : c->client;
	struct secure_stream *rx = from_client ? c->client_secure : c->upstream_secure;
	struct secure_stream *tx = from_client ? c->upstream_secure : c->client_secure;
	struct evbuffer *input = bufferevent_get_input(src);
	struct evbuffer *output = bufferevent_get_output(dst);

	if (rx) {
		if (secure_receive(rx, input, bufferevent_get_output(src)) != 0)
			return -1;
		input = secure_plaintext(rx);
	}

	if (evbuffer_get_length(input)) {
		if (from_client && c->route->opts.sni_sniff)
			stream_sniff_peek_client_input(&c->sniff, input);
		conn_touch(c);
		if (secure_transfer(tx, output, input) != 0)
			return -1;
		if (evbuffer_get_length(output) >= STREAM_READ_HIGH_WATER)
			bufferevent_disable(src, EV_READ);
	}
	return 0;
}

static void read_cb(struct bufferevent *bev, void *arg)
{
	conn_t *c = arg;
	if (forward(c, bev == c->client) != 0)
		secure_pipe_abort(c);
}

/* A half-close terminates just one direction. Drain the data and its
 * authenticated close before shutdown, keeping replies alive. */
static void write_cb(struct bufferevent *bev, void *arg)
{
	conn_t *c = arg;
	bool to_client = bev == c->client;
	bool eof = to_client ? c->upstream_eof : c->client_eof;
	size_t left = evbuffer_get_length(bufferevent_get_output(bev));
	if (!eof) {
		if (left < STREAM_WRITE_RESUME_WATER)
			bufferevent_enable(to_client ? c->upstream : c->client, EV_READ);
		return;
	}
	if (left)
		return;
	bufferevent_disable(bev, EV_WRITE);
#ifdef _WIN32
	shutdown(bufferevent_getfd(bev), SD_SEND);
#else
	shutdown(bufferevent_getfd(bev), SHUT_WR);
#endif
	if (c->client_eof && c->upstream_eof &&
	    !evbuffer_get_length(bufferevent_get_output(c->client)) &&
	    !evbuffer_get_length(bufferevent_get_output(c->upstream)))
		free_conn(c);
}

static void event_cb(struct bufferevent *bev, short events, void *arg)
{
	conn_t *c = arg;
	bool from_client = bev == c->client;
	struct bufferevent *dst = from_client ? c->upstream : c->client;
	struct secure_stream *rx = from_client ? c->client_secure : c->upstream_secure;
	struct secure_stream *tx = from_client ? c->upstream_secure : c->client_secure;

	if (!(events & BEV_EVENT_EOF) || (events & (BEV_EVENT_ERROR | BEV_EVENT_TIMEOUT)) ||
	    forward(c, from_client) != 0 || (rx && !secure_finished(rx)) ||
	    secure_finish(tx, bufferevent_get_output(dst)) != 0) {
		secure_pipe_abort(c);
		return;
	}
	bufferevent_disable(bev, EV_READ);
	if (from_client)
		c->client_eof = true;
	else
		c->upstream_eof = true;
	write_cb(dst, c);
}

void secure_pipe_start(conn_t *c)
{
	bufferevent_setcb(c->client, read_cb, write_cb, event_cb, c);
	bufferevent_setcb(c->upstream, read_cb, write_cb, event_cb, c);
	bufferevent_enable(c->client, EV_READ | EV_WRITE);
	bufferevent_enable(c->upstream, EV_READ | EV_WRITE);
	/* Either proof can arrive in the same read as application records. */
	if (forward(c, true) != 0 || forward(c, false) != 0)
		secure_pipe_abort(c);
}
