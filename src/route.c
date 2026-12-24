#include <stdio.h>
#include <stdlib.h>
#include <errno.h>

#include "worker.h"
#include "route.h"

void route_options_str(const struct route_options *opts, char *buf, size_t buflen)
{
	size_t n = 0;

	if (buflen == 0) {
		return;
	}

	buf[0] = '\0';

#define ADD_FMT(fmt, ...) do { \
		int written; \
		if (n >= buflen) { \
			buf[buflen - 1] = '\0'; \
			return; \
		} \
		written = snprintf( \
			buf + n, \
			buflen - n, \
			"%s" fmt, \
			n == 0 ? "" : ", ", \
			__VA_ARGS__ \
		); \
		if (written < 0) { \
			buf[buflen - 1] = '\0'; \
			return; \
		} \
		if ((size_t)written >= buflen - n) { \
			n = buflen - 1; \
			buf[n] = '\0'; \
			return; \
		} \
		n += (size_t)written; \
	} while (0)

#define ADD_BOOL(name, enabled) \
	ADD_FMT("%s=%s", name, (enabled) ? "true" : "false")

#define ADD_INT(name, value) \
	ADD_FMT("%s=%d", name, value)

	if (opts->origin.port)
		ADD_FMT("origin=rudp:%u", (unsigned)opts->origin.port);
	if (opts->edge.port) {
		if (opts->edge.kind == ENDPOINT_INET6)
			ADD_FMT("edge=[%s]:%u", opts->edge.host, (unsigned)opts->edge.port);
		else
			ADD_FMT("edge=%s:%u", opts->edge.host, (unsigned)opts->edge.port);
	}
	if (opts->secure.cipher)
		ADD_FMT("secure=%s", opts->secure.cipher->name);
	if (opts->accept_secure.cipher)
		ADD_FMT("accept_secure=%s", opts->accept_secure.cipher->name);
	if(opts->proxy_v2) {
		ADD_BOOL("proxy_v2", opts->proxy_v2);
	}
	if(opts->accept_proxy_v2) {
		ADD_BOOL("accept_proxy_v2", opts->accept_proxy_v2);
	}
	if(opts->idle_timeout_sec != ROUTE_DEFAULT_IDLE_TIMEOUT_SEC) {
		ADD_INT("idle_timeout", opts->idle_timeout_sec);
	}
	if(opts->connect_timeout_sec != ROUTE_DEFAULT_CONNECT_TIMEOUT_SEC) {
		ADD_INT("connect_timeout", opts->connect_timeout_sec);
	}
	if(opts->bind_wait_sec != 0) {
		ADD_INT("bind_wait", opts->bind_wait_sec);
	}
	if(opts->keep_alive) {
		ADD_BOOL("keep_alive", opts->keep_alive);
	}
	if(opts->sni_sniff) {
		ADD_BOOL("sni_sniff", opts->sni_sniff);
	}

	switch (opts->broadcast_reply) {
		case BROADCAST_REPLY_OFF:
			break;
		case BROADCAST_REPLY_LISTEN:
			ADD_FMT("%s=%s", "broadcast_reply", "listen");
			break;
		case BROADCAST_REPLY_UPSTREAM:
			ADD_FMT("%s=%s", "broadcast_reply", "upstream");
			break;
	}

#undef ADD_INT
#undef ADD_BOOL
#undef ADD_FMT
}
