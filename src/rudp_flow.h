#ifndef TINYPROXY_RUDP_FLOW_H
#define TINYPROXY_RUDP_FLOW_H

#include "rudp_internal.h"
#include <event2/buffer.h>
#include <string.h>

#define SEG_HEADER 13 /* stream id, sequence, flags */
#define SEG_FIN 1

struct segment {
	uint64_t sent, due;
	unsigned int retries, gaps;
	size_t len;
	unsigned char bytes[];
};

struct rudp_flow {
	struct rudp_route *r;
	struct rudp_flow *next;                 /* id hash chain */
	struct rudp_flow *before, *after;       /* round-robin send queue */
	struct bufferevent *tcp;
	struct event *timer, *deadline;
	uint32_t id;
	bool connected, ready, eof, sent_fin, received_fin, shutdown, queued;
	uint64_t base, next_tx, next_rx, mask;
	struct segment *tx[RUDP_SLOTS], *rx[RUDP_SLOTS];
};

static inline void put_id(unsigned char *p, uint32_t id)
{
	uint32_t net = htonl(id);
	memcpy(p, &net, sizeof(net));
}

void rudp_destroy(struct rudp_flow *f, bool notify);
void rudp_progress(struct rudp_flow *f);
void rudp_enqueue(struct rudp_flow *f);
void rudp_unlink(struct rudp_flow *f);
void rudp_retry(evutil_socket_t fd, short events, void *arg);
void rudp_send_ack(struct rudp_flow *f);
int rudp_ack(struct rudp_flow *f, uint64_t base, uint64_t mask);
int rudp_fill(struct rudp_flow *f, unsigned char *p);
int rudp_drain(struct rudp_flow *f);
void rudp_finish(struct rudp_flow *f);
#endif
