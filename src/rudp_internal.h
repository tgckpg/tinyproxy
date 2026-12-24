#ifndef TINYPROXY_RUDP_INTERNAL_H
#define TINYPROXY_RUDP_INTERNAL_H

#include "rudp.h"
#include "compat_udp.h"
#include "route.h"
#include "klog.h"
#include <event2/event.h>

/* The accept base owns all sessions and the shared UDP socket. */
#define RUDP_ORIGIN_LIMIT 64
#define RUDP_HEARTBEAT_MS 3000
#define RUDP_EXPIRE_MS (3 * RUDP_HEARTBEAT_MS)
#define RUDP_CHALLENGE_MS 5000
#define RUDP_HELLO_BYTES 68
#define RUDP_BODY 1163  /* 1200 minus header, AEAD tag and type */
#define RUDP_BUCKETS 256
#define RUDP_HISTORY 4096
#define RUDP_FLOW_LIMIT 4096
#define RUDP_LEGACY_SLOTS 64
#define RUDP_SLOTS 2048
#define RUDP_MAX_CWND 4096
#define RUDP_RX_LIMIT 16384 /* queued out-of-order or TCP-blocked segments per route */
#define RUDP_RETIRED 64

enum packet_kind { PK_SEGMENT = 1, PK_ACK, PK_PROBE, PK_RESET, PK_CLOSE, PK_CONFIRM, PK_WINDOW };

struct rudp_keys {
	unsigned char tx[32], rx[32], id[8];
};

struct rudp_peer {
	struct sockaddr_storage address;
	struct udp_reply_addr reply;
	socklen_t len;
};

struct rudp_window {
	uint64_t high;
	uint64_t seen[RUDP_HISTORY];
};

struct rudp_path {
	unsigned int cwnd, threshold, credit, flight;
	unsigned int srtt, variation, rto;
	uint64_t recovery_until, paced_at;
	unsigned int burst, offers;
	bool wide;
};

/* A pending challenge cannot evict a live session. Only allocate the
 * per-session replay windows and flow table after a valid proof. */
struct rudp_slot {
	struct rudp_session *session;
	struct rudp_peer candidate;
	struct rudp_keys pending;
	unsigned char response[100];
	uint64_t challenge_until;
};

struct rudp_route {
	const struct route *config;
	struct event_base *base;
	evutil_socket_t fd;
	struct event *read, *tick;
	struct udp_pktinfo pktinfo;
	const unsigned char *psk;
	bool backend_side; /* serves streams via TCP or a builtin, regardless of handshake direction */
	bool reverse;
	struct rudp_peer backend;
	unsigned int count, buffered; /* aggregate limits across all sessions */
	unsigned int capacity, cursor;
	struct rudp_slot slots[];
};

struct rudp_session {
	struct rudp_route *owner;
	struct event *pump;
	bool ready;
	struct rudp_peer peer;
	struct rudp_keys keys;
	unsigned char hello[RUDP_HELLO_BYTES];
	/* Recently closed plaintext IDs, to suppress delayed opens. */
	uint64_t retired[RUDP_RETIRED];
	unsigned int retire_at;
	uint64_t tx, hello_sent, last_rx, next_hello, next_probe, idle_since;
	unsigned int retry_ms;
	struct rudp_window packets, streams;
	struct { uint32_t id; uint64_t end; } closed[RUDP_HISTORY];
	struct rudp_path path;
	struct rudp_flow *flows[RUDP_BUCKETS], *head, *tail;
	unsigned int count;
	uint32_t last_id;
};

static inline bool rudp_initiates(const struct rudp_route *owner)
{
	return owner->reverse ? owner->backend_side : !owner->backend_side;
}

static inline uint64_t rudp_time(struct rudp_route *owner)
{
	struct timeval tv;
	event_gettime_monotonic(owner->base, &tv);
	return (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static inline uint64_t rudp_now(struct rudp_session *r)
{
	return rudp_time(r->owner);
}

static inline uint64_t get64(const unsigned char *p)
{
	uint64_t v = 0;
	for (int i = 0; i < 8; ++i)
		v = (v << 8) | p[i];
	return v;
}

static inline void put64(unsigned char *p, uint64_t v)
{
	for (int i = 7; i >= 0; --i) {
		p[i] = (unsigned char)v;
		v >>= 8;
	}
}

struct rudp_session *rudp_new_session(struct rudp_route *owner);
void rudp_open_stream(struct rudp_session *r, evutil_socket_t fd);
void rudp_read(evutil_socket_t fd, short events, void *arg);
bool rudp_first(struct rudp_window *window, uint64_t n);
int rudp_emit(struct rudp_session *r, enum packet_kind kind, const void *body, size_t len);
void rudp_dispatch(struct rudp_session *r, enum packet_kind kind, const unsigned char *p, size_t n);
void rudp_pump(evutil_socket_t fd, short events, void *arg);
void rudp_activate(struct rudp_session *r);
void rudp_drop_flows(struct rudp_session *r);
void rudp_disconnect(struct rudp_session *r);
void rudp_demand(struct rudp_session *r);
#endif
