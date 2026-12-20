#ifndef TINYPROXY_RUDP_INTERNAL_H
#define TINYPROXY_RUDP_INTERNAL_H

#include "rudp.h"
#include "route.h"
#include "klog.h"
#include <event2/event.h>

/* One UDP socket and one authenticated peer per route. All callbacks run
 * on its accept base. No locks or worker-to-worker packet copies. */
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

struct rudp_route {
	const struct route *route;
	struct event_base *base;
	evutil_socket_t fd;
	struct event *read, *tick, *pump;
	bool server, ready;
	const unsigned char *psk;
	struct rudp_peer peer, candidate, backend;
	unsigned char hello[68], response[100];
	struct rudp_keys keys, pending;
	/* Recently closed plaintext IDs, to suppress delayed opens. */
	uint64_t retired[RUDP_RETIRED];
	unsigned int retire_at;
	uint64_t tx, hello_sent, last_rx, challenge_until, next_hello, idle_since;
	unsigned int retry_ms;
	struct rudp_window packets, streams;
	struct { uint32_t id; uint64_t end; } closed[RUDP_HISTORY];
	struct rudp_path path;
	struct rudp_flow *flows[RUDP_BUCKETS], *head, *tail;
	unsigned int count, buffered;
	uint32_t last_id;
};

static inline uint64_t rudp_now(struct rudp_route *r)
{
	struct timeval tv;
	event_gettime_monotonic(r->base, &tv);
	return (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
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

bool rudp_first(struct rudp_window *window, uint64_t n);
int rudp_emit(struct rudp_route *r, enum packet_kind kind, const void *body, size_t len);
void rudp_dispatch(struct rudp_route *r, enum packet_kind kind, const unsigned char *p, size_t n);
void rudp_pump(evutil_socket_t fd, short events, void *arg);
void rudp_activate(struct rudp_route *r);
void rudp_drop_flows(struct rudp_route *r);
void rudp_disconnect(struct rudp_route *r);
void rudp_demand(struct rudp_route *r);
#endif
