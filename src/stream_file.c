#include <event2/buffer.h>

#include <stdlib.h>
#include <string.h>

#include "klog.h"
#include "route.h"
#include "stream_file.h"
#include "stream_conn.h"

#define FILE_CHUNK_SIZE 4096

static void file_write_cb(struct bufferevent *bev, void *arg)
{
	conn_t *conn = arg;
	struct evbuffer *out = bufferevent_get_output(bev);
	unsigned char buf[FILE_CHUNK_SIZE];

	while (conn->reply_file && evbuffer_get_length(out) < STREAM_READ_HIGH_WATER) {
		size_t n = fread(buf, 1, sizeof(buf), conn->reply_file);
		if (n > 0) {
			if (secure_write(conn->client_secure, out, buf, n) < 0) {
				free_conn(conn);
				return;
			}
			continue;
		}
		if (ferror(conn->reply_file) || secure_finish(conn->client_secure, out)) {
			free_conn(conn);
			return;
		}
		fclose(conn->reply_file);
		conn->reply_file = NULL;
	}

	if (!conn->reply_file && !evbuffer_get_length(out)) {
		if (conn->client_secure)
			finish_local_response(conn);
		else
			free_conn(conn);
	}
}

int start_stream_file(conn_t *conn)
{
	const struct route *r;
	FILE *fp;

	if (conn == NULL || conn->route == NULL) {
		return -EINVAL;
	}

	r = conn->route;

	fp = fopen(r->upstream.path, "rb");
	if (fp == NULL) {
		int err = errno;

		LOG_ERROR("failed to open file upstream",
			"path", _LOGV(r->upstream.path),
			"err", _LOGV(strerror(err))
		);

		free_conn(conn);
		return -err;
	}

	if (conn->upstream != NULL) {
		bufferevent_free(conn->upstream);
		conn->upstream = NULL;
	}

	conn->reply_file = fp;
	conn->close_client_after_drain = conn->client_secure != NULL;
	bufferevent_setwatermark(conn->client, EV_WRITE, 0, STREAM_READ_HIGH_WATER);
	bufferevent_setcb(conn->client, conn->client_secure ? discard_client_read_cb : NULL,
		file_write_cb, stream_client_event_cb, conn);
	bufferevent_enable(conn->client, conn->client_secure ? EV_READ | EV_WRITE : EV_WRITE);
	set_client_idle_timeout(conn, r);
	file_write_cb(conn->client, conn);
	return 0;
}
