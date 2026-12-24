#include <string.h>

#include "klog.h"
#include "route.h"
#include "route_runtime.h"

int validate_route(const struct route *r)
{
	if (r == NULL) {
		return -EINVAL;
	}

	const struct route_options *o = &r->opts;
	bool builtin = r->upstream.proto == PROTO_BUILTIN;
	bool edge = builtin && r->upstream.builtin == X_BUILTIN_ORIGIN;
	if (edge != (o->origin.port != 0) || (edge && r->listen.proto != PROTO_TCP)) {
		LOG_ERROR("origin=rudp:PORT requires a TCP listener and builtin origin",
			"line", _LOGV(r->line_no));
		return -EINVAL;
	}
	if (o->edge.port && (r->listen.proto != PROTO_RUDP || o->edge.kind != r->listen.kind)) {
		LOG_ERROR("edge requires a RUDP listener of the same address family",
			"line", _LOGV(r->line_no));
		return -EINVAL;
	}

	if (edge || r->listen.proto == PROTO_RUDP || r->upstream.proto == PROTO_RUDP) {
		bool server = r->listen.proto == PROTO_RUDP;
		bool valid = server ? (r->upstream.proto == PROTO_TCP || builtin) : r->listen.proto == PROTO_TCP;
		if (!valid ||
		    o->sni_sniff || o->broadcast_reply ||
		    (server && o->proxy_v2 && !o->accept_proxy_v2)) {
			LOG_ERROR("unsupported RUDP route or options", "line", _LOGV(r->line_no));
			return -EINVAL;
		}
		const struct secure_config *key = server ? &o->accept_secure : &o->secure;
		if ((edge || o->edge.port) && !key->cipher) {
			LOG_ERROR("reverse RUDP requires authentication", "line", _LOGV(r->line_no),
				"option", _LOGV(server ? "accept_secure" : "secure"));
			return -EINVAL;
		}
		if ((key->cipher && key->cipher->id != 1) ||
		    (server ? o->secure.cipher : o->accept_secure.cipher)) {
			LOG_ERROR("RUDP only permits an optional ChaCha20-Poly1305 key on the UDP leg",
				"option", _LOGV(server ? "accept_secure" : "secure"));
			return -EINVAL;
		}
		return 0;
	}

	if (!endpoint_is_listenable(&r->listen)) {
		LOG_ERROR("route listen endpoint is not listenable",
			"line", _LOGV(r->line_no),
			"listen", _LOGV_ENDPOINT(&r->listen)
		);
		return -EINVAL;
	}
	if ((r->opts.accept_secure.cipher && r->listen.proto != PROTO_TCP) ||
	    (r->opts.secure.cipher && r->upstream.proto != PROTO_TCP)) {
		LOG_ERROR("secure options require a TCP endpoint", "line", _LOGV(r->line_no));
		return -EINVAL;
	}
	if (r->opts.accept_proxy_v2 && r->listen.proto != PROTO_TCP) {
		LOG_ERROR("accept_proxy_v2 requires a TCP listener", "line", _LOGV(r->line_no));
		return -EINVAL;
	}

	if (endpoint_is_stream(&r->listen)) {
		if (endpoint_is_stream(&r->upstream) ||
		    r->upstream.proto == PROTO_FILE ||
		    r->upstream.proto == PROTO_BUILTIN) {
			return 0;
		}

		LOG_ERROR("unsupported stream route upstream",
			"line", _LOGV(r->line_no),
			"listen", _LOGV_ENDPOINT(&r->listen),
			"upstream", _LOGV_ENDPOINT(&r->upstream)
		);
		return -EINVAL;
	}

	if (endpoint_is_datagram(&r->listen)) {
		if (endpoint_is_datagram(&r->upstream) ||
		    r->upstream.proto == PROTO_BUILTIN) {
			return 0;
		}

		LOG_ERROR("unsupported datagram route upstream",
			"line", _LOGV(r->line_no),
			"listen", _LOGV_ENDPOINT(&r->listen),
			"upstream", _LOGV_ENDPOINT(&r->upstream)
		);
		return -EINVAL;
	}

	return -EINVAL;
}

int start_route(
		struct event_base *accept_base,
		struct worker_pool *wp,
		const struct route *r,
		struct route_ctx *ctx)
{
	int rc;

	memset(ctx, 0, sizeof(*ctx));
	ctx->route = r;
	ctx->kind = ROUTE_CTX_NONE;

	if (endpoint_is_stream(&r->listen)) {
		ctx->kind = ROUTE_CTX_STREAM;

		rc = start_stream_route(accept_base, wp, r, &ctx->u.stream);
		if (rc != 0) {
			ctx->kind = ROUTE_CTX_NONE;
			memset(&ctx->u.stream, 0, sizeof(ctx->u.stream));
		}

		return rc;
	}

	if (endpoint_is_datagram(&r->listen)) {
		ctx->kind = ROUTE_CTX_DATAGRAM;

		rc = start_datagram_route(accept_base, wp, r, &ctx->u.datagram);
		if (rc != 0) {
			ctx->kind = ROUTE_CTX_NONE;
			memset(&ctx->u.datagram, 0, sizeof(ctx->u.datagram));
		}

		return rc;
	}

	LOG_ERROR("route listen endpoint is not listenable",
		"line", _LOGV(r->line_no),
		"listen", _LOGV_ENDPOINT(&r->listen)
	);

	return -EINVAL;
}

void stop_route_listeners(struct route_ctx *ctx)
{
	if (ctx == NULL) {
		return;
	}

	switch (ctx->kind) {
	case ROUTE_CTX_STREAM:
		stop_stream_route_listener(&ctx->u.stream);
		break;

	case ROUTE_CTX_DATAGRAM:
		stop_datagram_route_listener(&ctx->u.datagram);
		break;

	case ROUTE_CTX_NONE:
	default:
		break;
	}
}

void free_route(struct route_ctx *ctx)
{
	if (ctx == NULL) {
		return;
	}

	switch (ctx->kind) {
	case ROUTE_CTX_STREAM:
		free_stream_route(&ctx->u.stream);
		break;

	case ROUTE_CTX_DATAGRAM:
		free_datagram_route(&ctx->u.datagram);
		break;

	case ROUTE_CTX_NONE:
	default:
		break;
	}

	memset(ctx, 0, sizeof(*ctx));
}
