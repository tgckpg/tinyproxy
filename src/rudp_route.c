#include "rudp_internal.h"
#include "bind.h"

#include <sodium.h>
#include <stdlib.h>
#include <string.h>

#define IDLE_MS 60000

struct rudp_session *rudp_new_session(struct rudp_route *owner)
{
	struct rudp_session *r = calloc(1, sizeof(*r));
	if (!r)
		return NULL;
	r->owner = owner;
	r->pump = evtimer_new(owner->base, rudp_pump, r);
	if (!r->pump) {
		free(r);
		return NULL;
	}
	return r;
}

static void free_session(struct rudp_session *r)
{
	if (r->ready)
		rudp_emit(r, PK_CLOSE, NULL, 0);
	rudp_disconnect(r);
	event_free(r->pump);
	sodium_memzero(r, sizeof(*r));
	free(r);
}

void rudp_accept_tcp(struct rudp_route *owner, evutil_socket_t fd)
{
	if (!owner->reverse) {
		rudp_open_stream(owner->slots[0].session, fd);
		return;
	}

	/* A stream belongs to one authenticated session for its entire life.
	 * Never retry a request on another origin, even before the first ACK. */
	uint64_t now = rudp_time(owner);
	for (unsigned i = 0; i < owner->capacity; ++i) {
		struct rudp_session *r = owner->slots[owner->cursor].session;
		owner->cursor = (owner->cursor + 1) % owner->capacity;
		if (r && r->ready && now - r->last_rx < RUDP_EXPIRE_MS && r->last_id != UINT32_MAX) {
			rudp_open_stream(r, fd);
			return;
		}
	}
	evutil_closesocket(fd);
}

static void tick_cb(evutil_socket_t fd, short events, void *arg)
{
	(void)fd;
	(void)events;
	struct rudp_route *owner = arg;
	uint64_t now = rudp_time(owner);
	for (unsigned i = 0; i < owner->capacity; ++i) {
		struct rudp_slot *slot = &owner->slots[i];
		if (slot->challenge_until && now >= slot->challenge_until) {
			sodium_memzero(&slot->pending, sizeof(slot->pending));
			slot->challenge_until = 0;
		}
		struct rudp_session *r = slot->session;
		if (!r)
			continue;
		if (!owner->reverse) {
			/* Direct listeners retain a grace period for warm openers. */
			if (r->ready && !r->count &&
			    now - r->idle_since >= IDLE_MS + (owner->backend_side ? 30000 : 0))
				rudp_disconnect(r);
			rudp_demand(r);
			continue;
		}

		/* Confirm often until the first protected reply. Thereafter the
		 * same exchange maintains the NAT mapping, even without clients. */
		uint64_t ttl = r->packets.high ? RUDP_EXPIRE_MS : RUDP_CHALLENGE_MS;
		if (r->ready && now - r->last_rx >= ttl) {
			char addr[TINYPROXY_SOCKADDR_FORMAT_BUFSIZE];
			LOG_WARN("RUDP registration expired", "line", _LOGV(owner->config->line_no),
				"peer", _LOGV_SOCKADDR(&r->peer.address, r->peer.len, addr, sizeof(addr)));
			rudp_disconnect(r);
		}
		if (!owner->backend_side) {
			if (!r->ready || (!r->count && r->last_id == UINT32_MAX)) {
				free_session(r);
				slot->session = NULL;
			}
		} else if (!r->ready) {
			rudp_demand(r);
		} else if (now >= r->next_probe) {
			rudp_emit(r, PK_CONFIRM, NULL, 0);
			r->next_probe = now + (r->packets.high ? RUDP_HEARTBEAT_MS : 500);
		}
	}
}

static int set_peer(struct rudp_peer *peer, const struct endpoint *ep)
{
	return endpoint_to_sockaddr(ep, &peer->address, &peer->len);
}

static int setup_socket(struct rudp_route *owner)
{
	const struct route *route = owner->config;
	const struct route_options *opts = &route->opts;
	const struct endpoint *bind_ep = opts->origin.port ? &opts->origin : &route->listen;
	struct rudp_peer local = {0};
	if (set_peer(&local, bind_ep))
		return -EINVAL;

	int family = local.address.ss_family;
	if (!opts->origin.port) {
		struct rudp_session *r = rudp_new_session(owner);
		if (!r)
			return -ENOMEM;
		owner->slots[0].session = r;
		if (owner->backend_side) {
			if (route->upstream.proto == PROTO_TCP && set_peer(&owner->backend, &route->upstream))
				return -EINVAL;
			if (opts->edge.port && set_peer(&r->peer, &opts->edge))
				return -EINVAL;
		} else {
			if (set_peer(&r->peer, &route->upstream))
				return -EINVAL;
			family = r->peer.address.ss_family;
		}
	}

	owner->fd = socket(family, SOCK_DGRAM, 0);
	evutil_socket_t fd = owner->fd;
	if (fd == EVUTIL_INVALID_SOCKET || evutil_make_socket_nonblocking(fd))
		return -compat_socket_errno();
	/* The OS may clamp these requests or leave its defaults in place. */
	int size = 2 * 1024 * 1024;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, compat_setsockopt_optval(&size), sizeof(size));
	setsockopt(fd, SOL_SOCKET, SO_SNDBUF, compat_setsockopt_optval(&size), sizeof(size));
	if (owner->reverse && family == AF_INET6) {
		int on = 1;
		if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, compat_setsockopt_optval(&on), sizeof(on)))
			return -compat_socket_errno();
	}
	if (opts->origin.port) {
		/* A wildcard edge must reply from the IP the origin contacted. */
		int rc = compat_udp_init(fd, &local.address, &owner->pktinfo);
		if (rc)
			return rc;
	}
	if (!owner->backend_side && !opts->origin.port)
		return 0;
	int rc = bind_with_wait(fd, (struct sockaddr *)&local.address, local.len,
		bind_ep, opts->bind_wait_sec);
	if (rc)
		LOG_ERROR("RUDP bind failed", "listen", _LOGV_ENDPOINT(bind_ep),
			"err", _LOGV(evutil_socket_error_to_string(-rc)));
	return rc;
}

int rudp_start(struct stream_route_ctx *ctx)
{
	const struct route *route = ctx->route;
	unsigned capacity = route->opts.origin.port ? RUDP_ORIGIN_LIMIT : 1;
	struct rudp_route *owner = calloc(1, sizeof(*owner) + capacity * sizeof(*owner->slots));
	if (!owner)
		return -ENOMEM;
	ctx->rudp = owner;
	owner->fd = EVUTIL_INVALID_SOCKET;
	owner->config = route;
	owner->base = ctx->accept_base;
	owner->capacity = capacity;
	owner->backend_side = route->listen.proto == PROTO_RUDP;
	owner->reverse = route->opts.origin.port || route->opts.edge.port;
	const struct secure_config *config = owner->backend_side ? &route->opts.accept_secure : &route->opts.secure;
	owner->psk = config->cipher ? config->key : NULL;
	if (!owner->psk) {
		/* Plain dialers still use libsodium's RNG for session IDs. */
		if (owner->reverse) {
			rudp_stop(ctx);
			return -EINVAL;
		}
		if (!owner->backend_side && sodium_init() < 0) {
			rudp_stop(ctx);
			return -EIO;
		}
		LOG_WARN("RUDP plaintext, no authentication", "line", _LOGV(route->line_no));
	}

	int rc = setup_socket(owner);
	if (rc) {
		rudp_stop(ctx);
		return rc;
	}
	struct timeval tv = { .tv_usec = 250000 };
	owner->read = event_new(owner->base, owner->fd, EV_READ | EV_PERSIST, rudp_read, owner);
	owner->tick = event_new(owner->base, -1, EV_PERSIST, tick_cb, owner);
	if (!owner->read || !owner->tick || event_add(owner->read, NULL) || event_add(owner->tick, &tv)) {
		rudp_stop(ctx);
		return -ENOMEM;
	}
	tick_cb(-1, 0, owner);
	return 0;
}

void rudp_stop(struct stream_route_ctx *ctx)
{
	struct rudp_route *owner = ctx->rudp;
	if (!owner)
		return;
	if (owner->read)
		event_free(owner->read);
	if (owner->tick)
		event_free(owner->tick);
	for (unsigned i = 0; i < owner->capacity; ++i) {
		if (owner->slots[i].session)
			free_session(owner->slots[i].session);
		sodium_memzero(&owner->slots[i].pending, sizeof(owner->slots[i].pending));
	}
	if (owner->fd != EVUTIL_INVALID_SOCKET)
		evutil_closesocket(owner->fd);
	free(owner);
	ctx->rudp = NULL;
}
