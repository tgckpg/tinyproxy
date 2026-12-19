#include "rudp_flow.h"
#include <stdlib.h>

/* Each direction of each stream has a 64-segment sliding window. ACKs
 * carry the next segment the peer can deliver and a bitmap of buffered
 * segments starting there. A set bit frees the sender's copy, but only
 * advancing the cumulative ACK grants more receive space. */
void rudp_send_ack(struct rudp_flow *f)
{
	unsigned char ack[20];
	put_id(ack, f->id);
	put64(ack + 4, f->next_rx);
	put64(ack + 12, f->mask);
	rudp_emit(f->r, PK_ACK, ack, sizeof(ack));
}

static void wake_pump(struct rudp_route *r)
{
	if (r->ready && r->head && r->path.flight < r->path.cwnd &&
	    !evtimer_pending(r->pump, NULL)) {
		struct timeval tv = {0};
		evtimer_add(r->pump, &tv);
	}
}

static void push(struct rudp_flow *f)
{
	struct rudp_route *r = f->r;
	if (f->queued || !r->ready || !f->connected || f->sent_fin ||
	    f->next_tx - f->base >= RUDP_SLOTS)
		return;
	if (f->next_tx && !f->eof && !evbuffer_get_length(bufferevent_get_input(f->tcp)))
		return;
	f->queued = true;
	f->before = r->tail;
	if (r->tail)
		r->tail->after = f;
	else
		r->head = f;
	r->tail = f;
}

void rudp_enqueue(struct rudp_flow *f)
{
	push(f);
	wake_pump(f->r);
}

static void remove_queued(struct rudp_flow *f)
{
	if (!f->queued)
		return;
	if (f->before)
		f->before->after = f->after;
	else
		f->r->head = f->after;
	if (f->after)
		f->after->before = f->before;
	else
		f->r->tail = f->before;
	f->before = f->after = NULL;
	f->queued = false;
}

void rudp_unlink(struct rudp_flow *f)
{
	remove_queued(f);
	for (unsigned i = 0; i < RUDP_SLOTS; ++i) {
		if (f->tx[i])
			--f->r->path.flight;
		free(f->tx[i]);
		free(f->rx[i]);
	}
	wake_pump(f->r);
}

/* RTT and congestion state belong to the A-B path. Ignore ambiguous
 * samples after retransmission. Use integer milliseconds throughout. */
static void delivered(struct rudp_path *path, struct segment *s, uint64_t now)
{
	--path->flight;
	if (!s->retries && now >= s->sent && now - s->sent < 60000) {
		unsigned int sample = (unsigned int)(now - s->sent);
		if (!sample)
			sample = 1;
		if (!path->srtt) {
			path->srtt = sample;
			path->variation = sample / 2;
		} else {
			unsigned int diff = sample > path->srtt ? sample - path->srtt : path->srtt - sample;
			path->variation = (3 * path->variation + diff + 2) / 4;
			path->srtt = (7 * path->srtt + sample + 4) / 8;
		}
		path->rto = path->srtt + 4 * path->variation;
		if (path->rto < 50)
			path->rto = 50;
		if (path->rto > 60000)
			path->rto = 60000;
	}
	if (now >= path->recovery_until && path->cwnd < 256 &&
	    (path->cwnd < path->threshold || ++path->credit >= path->cwnd)) {
		++path->cwnd;
		path->credit = 0;
	}
}

static void loss(struct rudp_path *path, uint64_t now, bool timeout)
{
	if (now < path->recovery_until)
		return;
	path->threshold = path->cwnd > 4 ? path->cwnd / 2 : 2;
	path->cwnd = timeout ? 2 : path->threshold;
	path->credit = 0;
	path->recovery_until = now + (path->srtt ? path->srtt : path->rto);
}

static int arm_timer(struct rudp_flow *f, uint64_t now)
{
	if (f->base == f->next_tx) {
		evtimer_del(f->timer);
		return 0;
	}
	uint64_t due = UINT64_MAX;
	for (uint64_t seq = f->base; seq < f->next_tx; ++seq) {
		struct segment *s = f->tx[seq % RUDP_SLOTS];
		if (s && s->due < due)
			due = s->due;
	}
	/* All packets selectively ACKed with a blocked TCP receiver. Probe
	 * for a lost window update without retransmitting delivered bytes. */
	if (due == UINT64_MAX)
		due = now + (f->r->path.rto < 500 ? 500 : f->r->path.rto);
	unsigned int delay = due > now ? (unsigned int)(due - now) : 0;
	struct timeval tv = { .tv_sec = delay / 1000, .tv_usec = (delay % 1000) * 1000 };
	return evtimer_add(f->timer, &tv);
}

int rudp_ack(struct rudp_flow *f, uint64_t base, uint64_t mask)
{
	if (base > f->next_tx || (f->next_tx - base < 64 && mask >> (f->next_tx - base)))
		return -1;
	if (base < f->base)
		return 0;
	uint64_t now = rudp_now(f->r);
	unsigned int newer = 0;
	/* Descending order counts distinct, newly acknowledged segments
	 * above each gap. Later ACKs can still describe the original loss
	 * while a retry is in flight. Once retried, leave the segment's
	 * deadline to the backoff timer so ACKs cannot exhaust its retries. */
	for (uint64_t seq = f->next_tx; seq > f->base;) {
		--seq;
		unsigned int i = seq % RUDP_SLOTS;
		struct segment *s = f->tx[i];
		if (!s)
			continue;
		if (seq < base || ((mask >> (seq - base)) & 1)) {
			delivered(&f->r->path, s, now);
			free(s);
			f->tx[i] = NULL;
			++newer;
		} else if (!s->retries && newer && (s->gaps += newer) >= 3) {
			s->due = now;
		}
	}
	if (newer || base != f->base)
		rudp_progress(f);
	f->base = base;
	rudp_enqueue(f);
	return arm_timer(f, now);
}

/* New data and retries share a burst cap across all streams. */
static bool can_send(struct rudp_path *p, uint64_t now)
{
	if (now != p->paced_at) {
		p->burst = 0;
		p->paced_at = now;
	}
	unsigned int budget = p->srtt ? (p->cwnd + p->srtt - 1) / p->srtt : 10;
	if (budget < 4)
		budget = 4;
	if (budget > 64)
		budget = 64;
	return p->burst < budget;
}

void rudp_retry(evutil_socket_t fd, short events, void *arg)
{
	(void)fd;
	(void)events;
	struct rudp_flow *f = arg;
	struct rudp_path *path = &f->r->path;
	uint64_t now = rudp_now(f->r);
	bool outstanding = false;
	unsigned int budget = 4;
	for (uint64_t seq = f->base; seq < f->next_tx; ++seq) {
		struct segment *s = f->tx[seq % RUDP_SLOTS];
		if (!s)
			continue;
		outstanding = true;
		if (s->due > now)
			continue;
		if (!budget || !can_send(path, now)) {
			s->due = now + 2;
			continue;
		}
		--budget;
		++path->burst;
		loss(path, now, s->gaps < 3);
		if (++s->retries > 12 || rudp_emit(f->r, PK_SEGMENT, s->bytes, s->len))
			goto fail;
		s->gaps = 0;
		unsigned int wait = path->rto << (s->retries > 6 ? 6 : s->retries);
		s->due = now + (wait > 60000 ? 60000 : wait);
	}
	if (!outstanding && f->base != f->next_tx) {
		unsigned char id[4];
		put_id(id, f->id);
		rudp_emit(f->r, PK_PROBE, id, sizeof(id));
	}
	if (!arm_timer(f, now))
		return;
fail:
	rudp_destroy(f, true);
}

static int send_one(struct rudp_flow *f, uint64_t now)
{
	unsigned char buf[RUDP_BODY];
	if (f->next_tx == UINT64_MAX)
		return -1;
	int n = rudp_fill(f, buf);
	if (n <= 0)
		return n;
	struct segment *s = calloc(1, sizeof(*s) + n);
	if (!s)
		return -1;
	s->sent = now;
	s->due = now + f->r->path.rto;
	s->len = (size_t)n;
	memcpy(s->bytes, buf, n);
	f->tx[f->next_tx++ % RUDP_SLOTS] = s;
	++f->r->path.flight;
	if (rudp_emit(f->r, PK_SEGMENT, buf, n) || arm_timer(f, now))
		return -1;
	rudp_progress(f);
	return 1;
}

/* Give each runnable stream one turn. Short requests leave immediately.
 * Cap the path's burst per millisecond and yield to libevent between batches. */
void rudp_pump(evutil_socket_t fd, short events, void *arg)
{
	(void)fd;
	(void)events;
	struct rudp_route *r = arg;
	struct rudp_path *p = &r->path;
	uint64_t now = rudp_now(r);
	while (r->ready && r->head && p->flight < p->cwnd) {
		if (!can_send(p, now)) {
			struct timeval tv = { .tv_usec = 1000 };
			evtimer_add(r->pump, &tv);
			break;
		}
		struct rudp_flow *f = r->head;
		remove_queued(f);
		int sent = send_one(f, now);
		if (sent < 0)
			rudp_destroy(f, true);
		else if (sent) {
			++p->burst;
			push(f);
		}
	}
}
