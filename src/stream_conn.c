#include <event2/buffer.h>
#include <event2/util.h>

#include <stdlib.h>
#include <string.h>

#include "klog.h"
#include "worker.h"
#include "route.h"
#include "stream_conn.h"
#include "stream_file.h"
#include "stream_builtin.h"
#include "stream_pipe.h"
#include "stream_sniff.h"
#include "proxy_proto_v2.h"

#include <event2/bufferevent.h>
#include <event2/buffer.h>

#define SOCKADDR_STRLEN 128

static void setup_timeout_cb(evutil_socket_t fd, short events, void *arg)
{
	(void)fd;
	(void)events;
	secure_pipe_abort(arg);
}

/* Absolute deadline, including peers sending one byte at a time. */
static int arm_setup_timer(conn_t *conn, int seconds)
{
	struct timeval tv = { .tv_sec = seconds };
	conn->setup_timer = evtimer_new(conn->owner->base, setup_timeout_cb, conn);
	if (!conn->setup_timer)
		return -1;
	return evtimer_add(conn->setup_timer, &tv);
}

static void cancel_setup_timer(conn_t *conn)
{
	if (conn->setup_timer) {
		event_free(conn->setup_timer);
		conn->setup_timer = NULL;
	}
}

void free_conn(conn_t *conn) {
	if (conn == NULL) {
		return;
	}

	if (conn->reply_file)
		fclose(conn->reply_file);
	secure_free(conn->client_secure);
	secure_free(conn->upstream_secure);
	cancel_setup_timer(conn);

	if (conn->idle_ev) {
		event_free(conn->idle_ev);
		conn->idle_ev = NULL;
	}

	if (conn->client != NULL) {
		bufferevent_free(conn->client);
	}

	if (conn->upstream != NULL) {
		bufferevent_free(conn->upstream);
	}

	free(conn);
}

static void set_connect_timeout(conn_t *conn, const struct route *r)
{
	struct timeval connect_timeout = {
		.tv_sec = r->opts.connect_timeout_sec,
		.tv_usec = 0,
	};

	bufferevent_set_timeouts(conn->upstream, NULL, &connect_timeout);
}

static void clear_idle_timeout(conn_t *conn)
{
	bufferevent_set_timeouts(conn->client, NULL, NULL);
	bufferevent_set_timeouts(conn->upstream, NULL, NULL);
}

static void schedule_conn_idle_timer(conn_t *conn)
{
	if (!conn->idle_ev)
		return;

	if (conn->route->opts.idle_timeout_sec <= 0)
		return;

	struct timeval tv = {
		.tv_sec = conn->route->opts.idle_timeout_sec,
		.tv_usec = 0,
	};

	evtimer_add(conn->idle_ev, &tv);
}

static size_t bev_output_len(struct bufferevent *bev)
{
	if (bev == NULL) {
		return 0;
	}

	return evbuffer_get_length(bufferevent_get_output(bev));
}

static void conn_idle_timeout_cb(evutil_socket_t fd, short events, void *arg)
{
	(void)events;
	(void)fd;

	conn_t *conn = arg;

	if (!conn) {
		return;
	}

	if (conn->activity_seq != conn->idle_check_seq) {
		conn->idle_check_seq = conn->activity_seq;
		schedule_conn_idle_timer(conn);
		return;
	}

	const struct route *r = conn->route;

	if (conn->client_secure || conn->upstream_secure) {
		secure_pipe_abort(conn);
		return;
	}

	char peer_buf[SOCKADDR_STRLEN];

	size_t client_output = bev_output_len(conn->client);
	size_t upstream_output = bev_output_len(conn->upstream);

	if (client_output == 0 && upstream_output == 0) {
		LOG_DEBUG("stream idle timed out",
			"listen", _LOGV_ENDPOINT(&r->listen),
			"upstream", _LOGV_ENDPOINT(&r->upstream),
			"client_addr", _LOGV_SOCKADDR(&conn->peer_addr, conn->peer_addr_len,
				peer_buf, sizeof(peer_buf)),
			"client_sni", _LOGV(r->opts.sni_sniff ? stream_sniff_log_sni(&conn->sniff) : "")
		);

		free_conn(conn);
		return;
	}

	LOG_WARN("stream I/O stalled timed out",
		"client_output", _LOGV(client_output),
		"upstream_output", _LOGV(upstream_output),
		"listen", _LOGV_ENDPOINT(&r->listen),
		"upstream", _LOGV_ENDPOINT(&r->upstream),
		"client_addr", _LOGV_SOCKADDR(&conn->peer_addr, conn->peer_addr_len,
			peer_buf, sizeof(peer_buf)),
		"client_sni", _LOGV(r->opts.sni_sniff ? stream_sniff_log_sni(&conn->sniff) : "")
	);

	free_conn(conn);
}

static int start_conn_idle_timer(conn_t *conn)
{
	if (conn->route->opts.idle_timeout_sec <= 0)
		return 0;

	conn->activity_seq = 1;
	conn->idle_check_seq = conn->activity_seq;

	conn->idle_ev = evtimer_new(conn->owner->base, conn_idle_timeout_cb, conn);
	if (!conn->idle_ev)
		return -1;

	schedule_conn_idle_timer(conn);
	return 0;
}

void set_client_idle_timeout(conn_t *conn, const struct route *r)
{
	struct timeval idle_timeout = {
		.tv_sec = r->opts.idle_timeout_sec,
		.tv_usec = 0,
	};

	bufferevent_set_timeouts(conn->client, &idle_timeout, &idle_timeout);
}

static int set_socket_keepalive(evutil_socket_t fd, const struct route *r)
{
	int v = r->opts.keep_alive ? 1 : 0;

	if (setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, (const char *)&v, sizeof(v)) < 0) {
		return -errno;
	}

	return 0;
}

static bool client_has_pending_output(conn_t *conn)
{
	return conn->client != NULL && bev_output_len(conn->client) > 0;
}

static void drain_client_then_close(conn_t *conn)
{
	conn->close_client_after_drain = true;

	if (conn->upstream != NULL) {
		bufferevent_disable(conn->upstream, EV_READ | EV_WRITE);
	}

	if (!client_has_pending_output(conn)) {
		finish_client_write(conn);
		conn->close_client_after_drain = false;
		conn->close_after_client_eof = true;
	}
}

/*
 * Finish the server/client response side without aborting the TCP connection.
 *
 * An empty libevent output buffer only means libevent handed the bytes to the
 * kernel. It does not prove the peer application has read the response yet.
 * Under high connection churn, immediately freeing/closing the socket after
 * output drain can still be observed by strict clients as a TCP reset.
 *
 * Half-close the write side to signal that no more bytes will be sent, then
 * keep EV_READ enabled so the peer can close, reset, or hit the idle timeout.
 *
 * This is TCP shutdown robustness, not an HTTP protocol requirement.
 */
void finish_client_write(conn_t *conn)
{
	evutil_socket_t fd = bufferevent_getfd(conn->client);

	if (fd >= 0) {
#ifndef _WIN32
		shutdown(fd, SHUT_WR);
#else
		shutdown(fd, SD_SEND);
#endif
	}

	bufferevent_disable(conn->client, EV_WRITE);

	/*
	 * Keep reading briefly after half-closing the write side so the peer can
	 * close cleanly. Do not wait for the full idle timeout here; otherwise a
	 * client that never sends EOF/RST can pin this connection too long.
	 */
	bufferevent_enable(conn->client, EV_READ);

	struct timeval close_wait_timeout = {
		.tv_sec = CLOSE_WAIT_TIMEOUT_SEC,
		.tv_usec = 0,
	};

	bufferevent_set_timeouts(conn->client, &close_wait_timeout, NULL);
}

void discard_client_read_cb(struct bufferevent *bev, void *arg)
{
	struct evbuffer *input = bufferevent_get_input(bev);

	conn_t *conn = arg;
	if (conn->client_secure) {
		if (secure_receive(conn->client_secure, input, bufferevent_get_output(bev))) {
			secure_pipe_abort(conn);
			return;
		}
		input = secure_plaintext(conn->client_secure);
	}
	evbuffer_drain(input, evbuffer_get_length(input));
}

void finish_local_response(conn_t *conn)
{
	if (conn->client_eof) {
		free_conn(conn);
		return;
	}
	conn->close_client_after_drain = false;
	conn->close_after_client_eof = true;
	finish_client_write(conn);
}

void stream_client_event_cb(struct bufferevent *bev, short events, void *arg)
{
	conn_t *conn = arg;
	const struct route *r = conn->route;

	if (events & BEV_EVENT_TIMEOUT) {
		LOG_DEBUG("client connection timed out",
			"listen", _LOGV_ENDPOINT(&r->listen),
			"upstream", _LOGV_ENDPOINT(&r->upstream)
		);
		goto out_free;
	}

	if (events & BEV_EVENT_ERROR) {
		int err = EVUTIL_SOCKET_ERROR();

		if (conn->close_after_client_eof && err == ECONNRESET) {
			LOG_DEBUG("client reset after response drain",
				"listen", _LOGV_ENDPOINT(&r->listen),
				"upstream", _LOGV_ENDPOINT(&r->upstream)
			);
			goto out_free;
		}

		if (err == ECONNRESET) {
			LOG_DEBUG("client reset connection",
				"listen", _LOGV_ENDPOINT(&r->listen),
				"upstream", _LOGV_ENDPOINT(&r->upstream)
			);
			goto out_free;
		}

#ifdef EPIPE
		if (err == EPIPE) {
			LOG_DEBUG("client pipe closed",
				"listen", _LOGV_ENDPOINT(&r->listen),
				"upstream", _LOGV_ENDPOINT(&r->upstream)
			);
			goto out_free;
		}
#endif

#ifdef ETIMEDOUT
		if (err == ETIMEDOUT) {
			LOG_DEBUG("client connection timed out",
				"listen", _LOGV_ENDPOINT(&r->listen),
				"upstream", _LOGV_ENDPOINT(&r->upstream)
			);
			goto out_free;
		}
#endif

		LOG_WARN("client connection error",
			"err", _LOGV(evutil_socket_error_to_string(err)),
			"listen", _LOGV_ENDPOINT(&r->listen),
			"upstream", _LOGV_ENDPOINT(&r->upstream)
		);
		goto out_free;
	}

	if (events & BEV_EVENT_EOF) {
		/* A protected file or builtin response can outlive the request. */
		if (conn->client_secure && conn->close_client_after_drain) {
			if (!secure_finished(conn->client_secure)) {
				secure_pipe_abort(conn);
				return;
			}
			conn->client_eof = true;
			bufferevent_disable(bev, EV_READ);
			return;
		}
		goto out_free;
	}

	return;

out_free:
	free_conn(conn);
}

static int queue_proxy_header(conn_t *conn)
{
	const struct route *r = conn->route;
	evutil_socket_t client_fd = bufferevent_getfd(conn->client);
	if (r->opts.proxy_v2) {
		struct sockaddr_storage local_addr;
		socklen_t local_len = sizeof(local_addr);

		memset(&local_addr, 0, sizeof(local_addr));

		if (!conn->original_dst_len &&
		    getsockname(client_fd, (struct sockaddr *)&local_addr, &local_len) < 0) {
			perror("getsockname");
			return -1;
		}

		if (conn->original_dst_len) {
			local_addr = conn->original_dst;
			local_len = conn->original_dst_len;
		}

		if (conn->peer_addr_len <= 0) {
			LOG_ERROR("invalid client address");
			return -1;
		}

		if (conn->peer_addr.ss_family != local_addr.ss_family ||
		    (local_addr.ss_family != AF_INET && local_addr.ss_family != AF_INET6)) {
			LOG_ERROR("PROXY v2 requires matching IPv4 or IPv6 endpoints");
			return -1;
		}

		unsigned char hdr[256];
		size_t hdr_len = 0;

		int rc = proxy_v2_build(
			hdr,
			sizeof(hdr),
			(const struct sockaddr *)&conn->peer_addr,
			conn->peer_addr_len,
			(const struct sockaddr *)&local_addr,
			local_len,
			SOCK_STREAM,
			&hdr_len
		);

		if (rc == 0) {
			rc = secure_write(conn->upstream_secure,
				bufferevent_get_output(conn->upstream), hdr, hdr_len);
			if (rc < 0) {
				rc = -EIO;
			}
		}

		if (rc < 0) {
			LOG_ERROR("failed to write PROXY v2 header", "err", _LOGV(strerror(-rc)));
			return -1;
		}
	}
	return 0;
}

static void start_pipe(conn_t *conn)
{
	cancel_setup_timer(conn);
	clear_idle_timeout(conn);
	if (queue_proxy_header(conn) != 0 || start_conn_idle_timer(conn) != 0) {
		free_conn(conn);
		return;
	}
	if (conn->client_secure || conn->upstream_secure) {
		secure_pipe_start(conn);
		return;
	}
	bufferevent_setcb(conn->client, pipe_client_read_cb, pipe_client_write_cb,
		stream_client_event_cb, conn);
	bufferevent_setcb(conn->upstream, pipe_upstream_read_cb, pipe_upstream_write_cb,
		stream_upstream_event_cb, conn);
	bufferevent_enable(conn->client, EV_READ | EV_WRITE);
	if (evbuffer_get_length(bufferevent_get_input(conn->client)) > 0)
		pipe_client_read_cb(conn->client, conn);
}

static void secure_upstream_read_cb(struct bufferevent *bev, void *arg)
{
	conn_t *conn = arg;
	if (secure_receive(conn->upstream_secure, bufferevent_get_input(bev),
	    bufferevent_get_output(bev)) != 0) {
		secure_pipe_abort(conn);
		return;
	}
	if (secure_ready(conn->upstream_secure))
		start_pipe(conn);
}

void stream_upstream_event_cb(struct bufferevent *bev, short events, void *arg)
{
	conn_t *conn = arg;
	const struct route *r = conn->route;

	char peer_buf[SOCKADDR_STRLEN];

	if (events & BEV_EVENT_CONNECTED) {
		conn->upstream_connected = true;
		if (!r->opts.secure.cipher) {
			start_pipe(conn);
			return;
		}
		clear_idle_timeout(conn);
		conn->upstream_secure = secure_start(&r->opts.secure, false,
			r->opts.proxy_v2, bufferevent_get_output(bev));
		if (!conn->upstream_secure || arm_setup_timer(conn, r->opts.connect_timeout_sec)) {
			secure_pipe_abort(conn);
			return;
		}
		bufferevent_setcb(bev, secure_upstream_read_cb, NULL, stream_upstream_event_cb, conn);
		return;
	}

	if (conn->upstream_secure || conn->client_secure || r->opts.secure.cipher) {
		secure_pipe_abort(conn);
		return;
	}

	if (events & BEV_EVENT_TIMEOUT) {

		if (!conn->upstream_connected) {
			LOG_WARN("upstream connect timed out",
				"listen", _LOGV_ENDPOINT(&r->listen),
				"upstream", _LOGV_ENDPOINT(&r->upstream),
				"client_addr", _LOGV_SOCKADDR(&conn->peer_addr, conn->peer_addr_len,
					peer_buf, sizeof(peer_buf)),
				"client_sni", _LOGV(r->opts.sni_sniff ? stream_sniff_log_sni(&conn->sniff) : "")
			);
			goto out_free;
		}

		LOG_ERROR("unreachable code reached at BEV_EVENT_TIMEOUT",
			"listen", _LOGV_ENDPOINT(&r->listen),
			"upstream", _LOGV_ENDPOINT(&r->upstream),
			"client_addr", _LOGV_SOCKADDR(&conn->peer_addr, conn->peer_addr_len,
				peer_buf, sizeof(peer_buf)),
			"client_sni", _LOGV(r->opts.sni_sniff ? stream_sniff_log_sni(&conn->sniff) : "")
		);

		goto out_free;
	}

	if (events & BEV_EVENT_ERROR) {
		int err = EVUTIL_SOCKET_ERROR();

		if (client_has_pending_output(conn)) {
			LOG_WARN("upstream error after response queued; draining client",
				"err", _LOGV(evutil_socket_error_to_string(err)),
				"client_output", _LOGV(bev_output_len(conn->client)),
				"upstream_output", _LOGV(bev_output_len(conn->upstream)),
				"listen", _LOGV_ENDPOINT(&r->listen),
				"upstream", _LOGV_ENDPOINT(&r->upstream),
				"client_addr", _LOGV_SOCKADDR(&conn->peer_addr, conn->peer_addr_len,
					peer_buf, sizeof(peer_buf)),
				"client_sni", _LOGV(r->opts.sni_sniff ? stream_sniff_log_sni(&conn->sniff) : "")
			);
			goto out_drain_client;
		}

		if (err == ECONNRESET) {
			LOG_DEBUG("upstream reset connection",
				"listen", _LOGV_ENDPOINT(&r->listen),
				"upstream", _LOGV_ENDPOINT(&r->upstream),
				"client_addr", _LOGV_SOCKADDR(&conn->peer_addr, conn->peer_addr_len,
					peer_buf, sizeof(peer_buf)),
				"client_sni", _LOGV(r->opts.sni_sniff ? stream_sniff_log_sni(&conn->sniff) : "")
			);
			goto out_free;
		}

		LOG_WARN("upstream connection error",
			"err", _LOGV(evutil_socket_error_to_string(err)),
			"listen", _LOGV_ENDPOINT(&r->listen),
			"upstream", _LOGV_ENDPOINT(&r->upstream),
			"client_addr", _LOGV_SOCKADDR(&conn->peer_addr, conn->peer_addr_len,
				peer_buf, sizeof(peer_buf)),
			"client_sni", _LOGV(r->opts.sni_sniff ? stream_sniff_log_sni(&conn->sniff) : "")
		);
		goto out_free;
	}

	if (events & BEV_EVENT_EOF) {
		goto out_drain_client;
	}

	LOG_DEBUG("unhandled upstream event",
		"events", _LOGV(events),
		"listen", _LOGV_ENDPOINT(&r->listen),
		"upstream", _LOGV_ENDPOINT(&r->upstream)
	);

out_free:
	free_conn(conn);
	return;

out_drain_client:
	drain_client_then_close(conn);
}

static int connect_upstream(struct bufferevent *bev, const struct endpoint *ep)
{
	if (bev == NULL || ep == NULL) {
		return -EINVAL;
	}

	switch (ep->kind) {
	case ENDPOINT_INET:
	case ENDPOINT_INET6:
	{
		struct sockaddr_storage addr;
		socklen_t addr_len;
		int rc;

		rc = endpoint_to_sockaddr(ep, &addr, &addr_len);
		if (rc != 0) {
			return rc;
		}

		if (bufferevent_socket_connect(
				bev,
				(struct sockaddr *)&addr,
				addr_len) < 0) {
			return -errno;
		}

		return 0;
	}

	case ENDPOINT_UNIX:
	{
		struct sockaddr_un addr;

		memset(&addr, 0, sizeof(addr));
		addr.sun_family = AF_UNIX;

		if (ep->path[0] == '\0') {
			return -EINVAL;
		}

		if (strlen(ep->path) >= sizeof(addr.sun_path)) {
			return -ENAMETOOLONG;
		}

		strcpy(addr.sun_path, ep->path);

		if (bufferevent_socket_connect(
				bev,
				(struct sockaddr *)&addr,
				sizeof(addr)) < 0) {
			return -errno;
		}

		return 0;
	}

	default:
		return -ENOTSUP;
	}
}

static void tune_stream_bev(struct bufferevent *bev)
{
	if (bev == NULL) {
		return;
	}

	bufferevent_set_max_single_read(bev, STREAM_IO_CHUNK_SIZE);
	bufferevent_set_max_single_write(bev, STREAM_IO_CHUNK_SIZE);
}

static void start_conn_after_proxy(conn_t *conn) {
	const struct route *r = conn->route;
	evutil_socket_t client_fd = bufferevent_getfd(conn->client);

	cancel_setup_timer(conn);
	if (r->upstream.kind == ENDPOINT_BUILTIN) {
		start_stream_builtin(conn);
		return;
	}

	if (r->upstream.kind == ENDPOINT_FILE) {
		start_stream_file(conn);
		return;
	}

	conn->upstream = bufferevent_socket_new(conn->owner->base, -1, BEV_OPT_CLOSE_ON_FREE);
	if (conn->upstream == NULL) {
		free_conn(conn);
		return;
	}

	int rc = set_socket_keepalive(client_fd, r);
	if (rc < 0) {
		LOG_WARN("failed to enable client TCP keepalive",
			"err", _LOGV(strerror(-rc))
		);
	}

	tune_stream_bev(conn->client);
	tune_stream_bev(conn->upstream);

	bufferevent_setwatermark(conn->client, EV_READ, 0, STREAM_READ_HIGH_WATER);
	bufferevent_setwatermark(conn->upstream, EV_READ, 0, STREAM_READ_HIGH_WATER);

	bufferevent_setcb(conn->client, NULL, NULL, stream_client_event_cb, conn);
	bufferevent_setcb(conn->upstream, NULL, NULL, stream_upstream_event_cb, conn);

	/*
	 * Do not read from the client yet.
	 *
	 * Otherwise client bytes may be copied into the upstream output buffer
	 * before the PROXY v2 header is queued.
	 */
	bufferevent_disable(conn->client, EV_READ);

	set_connect_timeout(conn, r);

	rc = connect_upstream(conn->upstream, &r->upstream);
	if (rc < 0) {
		LOG_ERROR("upstream connect failed",
			"upstream", _LOGV_ENDPOINT(&r->upstream),
			"err", _LOGV(strerror(-rc))
		);
		free_conn(conn);
		return;
	}

	if (r->opts.keep_alive && r->upstream.kind == ENDPOINT_INET) {
		evutil_socket_t upstream_fd = bufferevent_getfd(conn->upstream);

		if (upstream_fd >= 0) {
			int rc = set_socket_keepalive(upstream_fd, r);
			if (rc < 0) {
				LOG_WARN("failed to enable upstream TCP keepalive",
					"upstream", _LOGV_ENDPOINT(&r->upstream),
					"err", _LOGV(strerror(-rc))
				);
			}
		}
	}

	/*
	 * Enable upstream writes so the async connect can complete.
	 * Client reads are enabled only after BEV_EVENT_CONNECTED.
	 */
	bufferevent_enable(conn->upstream, EV_READ | EV_WRITE);
}

static void setup_client_read_cb(struct bufferevent *bev, void *arg)
{
	conn_t *conn = arg;
	struct evbuffer *input = bufferevent_get_input(bev);
	if (conn->client_secure) {
		if (secure_receive(conn->client_secure, input, bufferevent_get_output(bev)) != 0) {
			secure_pipe_abort(conn);
			return;
		}
		if (!secure_ready(conn->client_secure))
			return;
		if (!conn->route->opts.accept_proxy_v2) {
			bufferevent_disable(bev, EV_READ);
			start_conn_after_proxy(conn);
			return;
		}
		input = secure_plaintext(conn->client_secure);
		if (!evbuffer_get_length(input)) {
			if (secure_finished(conn->client_secure))
				secure_pipe_abort(conn);
			return;
		}
	}
	size_t available = evbuffer_get_length(input);
	const unsigned char *data = evbuffer_pullup(input, available);
	struct sockaddr_storage src, dst;
	socklen_t src_len = 0, dst_len = 0;
	size_t header_len = 0;
	bool has_addresses = false;
	int rc = proxy_v2_parse_tcp(data, available, &src, &src_len,
		&dst, &dst_len, &header_len, &has_addresses);
	if (rc == -EAGAIN) {
		if (conn->client_secure && secure_finished(conn->client_secure))
			secure_pipe_abort(conn);
		return;
	}
	if (rc != 0) {
		LOG_WARN("invalid incoming PROXY v2 header", "listen", _LOGV_ENDPOINT(&conn->route->listen));
		if (conn->client_secure)
			secure_pipe_abort(conn);
		else
			free_conn(conn);
		return;
	}
	if (has_addresses) {
		conn->peer_addr = src;
		conn->peer_addr_len = src_len;
		conn->original_dst = dst;
		conn->original_dst_len = dst_len;
	}
	evbuffer_drain(input, header_len);
	bufferevent_disable(bev, EV_READ);
	bufferevent_set_timeouts(bev, NULL, NULL);
	start_conn_after_proxy(conn);
}

void worker_adopt_client_fd(struct worker *w, struct worker_stream_client_msg *ac) {
	conn_t *conn = calloc(1, sizeof(*conn));
	if (conn == NULL) {
		evutil_closesocket(ac->fd);
		return;
	}
	conn->activity_seq = 1;
	conn->idle_check_seq = 1;
	conn->owner = w;
	conn->route = ac->route;
	conn->peer_addr = ac->peer_addr;
	conn->peer_addr_len = ac->peer_addr_len;
	conn->client = bufferevent_socket_new(w->base, ac->fd, BEV_OPT_CLOSE_ON_FREE);
	if (!conn->client) {
		free(conn);
		evutil_closesocket(ac->fd);
		return;
	}
	const struct route_options *opts = &ac->route->opts;
	if (opts->accept_secure.cipher) {
		conn->client_secure = secure_start(&opts->accept_secure, true,
			opts->accept_proxy_v2, bufferevent_get_output(conn->client));
		if (!conn->client_secure || arm_setup_timer(conn, opts->connect_timeout_sec)) {
			free_conn(conn);
			return;
		}
		bufferevent_setwatermark(conn->client, EV_READ, 0, PROXY_V2_MAX_HEADER);
		bufferevent_setcb(conn->client, setup_client_read_cb, NULL, stream_client_event_cb, conn);
		bufferevent_enable(conn->client, EV_READ | EV_WRITE);
		return;
	}
	if (opts->accept_proxy_v2) {
		struct timeval timeout = { .tv_sec = 5, .tv_usec = 0 };
		bufferevent_setwatermark(conn->client, EV_READ, 0, PROXY_V2_MAX_HEADER);
		bufferevent_setcb(conn->client, setup_client_read_cb, NULL,
			stream_client_event_cb, conn);
		bufferevent_set_timeouts(conn->client, &timeout, NULL);
		bufferevent_enable(conn->client, EV_READ);
		return;
	}
	start_conn_after_proxy(conn);
}

int dispatch_client_fd(struct worker *w,
	const struct route *route,
	evutil_socket_t fd,
	const struct sockaddr *addr,
	socklen_t addr_len)
{
	return worker_enqueue_stream_client(w, route, fd, addr, addr_len);
}

#ifdef FUZZ
int stream_route_adopt_client_for_fuzz(
	struct event_base *base,
	const struct route *r,
	evutil_socket_t client_fd,
	const struct sockaddr_storage *peer_addr,
	socklen_t peer_addr_len
) {
	if (base == NULL || r == NULL || client_fd < 0) {
		return -1;
	}

	struct worker w;
	memset(&w, 0, sizeof(w));

	w.base = base;
	w.id = 0;

	struct worker_stream_client_msg ac;
	memset(&ac, 0, sizeof(ac));

	ac.fd = client_fd;
	ac.route = r;

	if (peer_addr != NULL &&
		peer_addr_len > 0 &&
		peer_addr_len <= sizeof(ac.peer_addr)) {
		memcpy(&ac.peer_addr, peer_addr, peer_addr_len);
		ac.peer_addr_len = peer_addr_len;
	}

	worker_adopt_client_fd(&w, &ac);

	return 0;
}
#endif
