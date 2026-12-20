#include "rudp_flow.h"
#include <stdlib.h>

int rudp_reserve(struct rudp_ring *ring, uint64_t base, uint64_t seq)
{
	uint64_t offset = seq - base;
	if (offset < ring->size)
		return 0;
	if (offset >= RUDP_SLOTS)
		return -1;
	unsigned size = RUDP_LEGACY_SLOTS;
	while (size <= offset)
		size *= 2;
	struct segment **slots = calloc(size, sizeof(*slots));
	if (!slots)
		return -1;
	for (unsigned i = 0; i < ring->size; ++i)
		slots[(base + i) % size] = rudp_at(ring, base + i);
	free(ring->slots);
	ring->slots = slots;
	ring->size = size;
	return 0;
}

/* In order, this is the original 20-byte ACK. Extra bitmap words are
 * needed only when the sender has already used the larger window. */
void rudp_send_ack(struct rudp_flow *f)
{
	unsigned char ack[12 + RUDP_SLOTS / 8];
	if (f->ack_pending) {
		f->ack_pending = 0;
		evtimer_del(f->ack_timer);
	}
	put_id(ack, f->id);
	put64(ack + 4, f->next_rx);
	unsigned span = (unsigned)(f->rx_end - f->next_rx);
	unsigned words = span ? (span + 63) / 64 : 1;
	for (unsigned w = 0; w < words; ++w) {
		uint64_t mask = 0;
		for (unsigned bit = 0; bit < 64 && 64 * w + bit < span; ++bit)
			if (rudp_at(&f->rx, f->next_rx + 64 * w + bit))
				mask |= UINT64_C(1) << bit;
		put64(ack + 12 + w * 8, mask);
	}
	rudp_emit(f->r, PK_ACK, ack, 12 + words * 8);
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
	    f->next_tx - f->base >= (r->path.wide ? RUDP_SLOTS : RUDP_LEGACY_SLOTS))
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
	for (unsigned i = 0; i < f->tx.size; ++i) {
		if (f->tx.slots[i])
			--f->r->path.flight;
		free(f->tx.slots[i]);
	}
	for (unsigned i = 0; i < f->rx.size; ++i) {
		if (f->rx.slots[i])
			--f->r->buffered;
		free(f->rx.slots[i]);
	}
	free(f->tx.slots);
	free(f->rx.slots);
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
		/* Avoid spurious timeouts from modest queueing or ACK jitter. */
		unsigned int margin = 4 * path->variation;
		path->rto = path->srtt + (margin < 50 ? 50 : margin);
		if (path->rto < 100)
			path->rto = 100;
		if (path->rto > 60000)
			path->rto = 60000;
	}
	unsigned limit = path->wide ? RUDP_MAX_CWND : 256;
	if (now >= path->recovery_until && path->cwnd < limit &&
	    (path->cwnd < path->threshold || ++path->credit >= path->cwnd)) {
		++path->cwnd;
		path->credit = 0;
	}
}

static void loss(struct rudp_path *path, uint64_t now, bool timeout)
{
	if (now < path->recovery_until)
		return;
	/* A gap with continuing ACKs is milder than an RTO. Reduce once
	 * per recovery interval, retaining slow start after a timeout. */
	path->threshold = timeout ? path->cwnd / 2 : path->cwnd * 7 / 10;
	if (path->threshold < 2)
		path->threshold = 2;
	path->cwnd = timeout ? 2 : path->threshold;
	path->credit = 0;
	path->recovery_until = now + (path->srtt ? path->srtt : path->rto);
}

/* An ACK may leave an earlier wakeup behind. Recompute the minimum
 * when it fires, instead of scanning thousands of slots on every send. */
static int arm_timer(struct rudp_flow *f, uint64_t now, uint64_t due)
{
	if (f->base == f->next_tx) {
		evtimer_del(f->timer);
		f->timer_due = 0;
		return 0;
	}
	if (f->timer_due && f->timer_due <= due)
		return 0;
	if (due == UINT64_MAX) {
		for (uint64_t seq = f->base; seq < f->next_tx; ++seq) {
			struct segment *s = rudp_at(&f->tx, seq);
			if (s && s->due < due)
				due = s->due;
		}
		/* All selectively ACKed. Probe for a lost window update. */
		if (due == UINT64_MAX)
			due = now + (f->r->path.rto < 500 ? 500 : f->r->path.rto);
	}
	f->timer_due = due;
	unsigned int delay = due > now ? (unsigned int)(due - now) : 0;
	struct timeval tv = { .tv_sec = delay / 1000, .tv_usec = (delay % 1000) * 1000 };
	return evtimer_add(f->timer, &tv);
}

int rudp_ack(struct rudp_flow *f, uint64_t base, const unsigned char *bits, size_t len)
{
	if (base > f->next_tx)
		return -1;
	if (base < f->base)
		return 0;
	uint64_t now = rudp_now(f->r);
	uint64_t due = UINT64_MAX;
	unsigned int newer = 0;
	/* Validate all words before releasing segments. In order, the
	 * bitmap is zero and only the cumulative prefix needs visiting. */
	uint64_t masks[RUDP_SLOTS / 64];
	uint64_t span = f->next_tx - base;
	uint64_t end = base;
	for (size_t i = 0; i < len / 8; ++i) {
		masks[i] = get64(bits + 8 * i);
		if (!masks[i])
			continue;
		uint64_t offset = 64 * i;
		if (offset >= span || (span - offset < 64 && masks[i] >> (span - offset)))
			return -1;
		end = span - offset < 64 ? f->next_tx : base + offset + 64;
	}
	/* Count distinct newly acknowledged segments above each hole.
	 * After the first retry, only the backoff timer can trigger another. */
	for (uint64_t seq = end; seq > f->base;) {
		--seq;
		unsigned int i = seq % f->tx.size;
		struct segment *s = f->tx.slots[i];
		if (!s)
			continue;
		if (seq < base || ((masks[(seq - base) / 64] >> ((seq - base) % 64)) & 1)) {
			delivered(&f->r->path, s, now);
			free(s);
			f->tx.slots[i] = NULL;
			++newer;
		} else if (!s->retries && newer && (s->gaps += newer) >= 3) {
			s->due = due = now;
		}
	}
	if (newer || base != f->base)
		rudp_progress(f);
	f->base = base;
	rudp_enqueue(f);
	return arm_timer(f, now, due);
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
	unsigned cap = p->wide ? 128 : 64;
	if (budget > cap)
		budget = cap;
	return p->burst < budget;
}

void rudp_retry(evutil_socket_t fd, short events, void *arg)
{
	(void)fd;
	(void)events;
	struct rudp_flow *f = arg;
	struct rudp_path *path = &f->r->path;
	uint64_t now = rudp_now(f->r);
	f->timer_due = 0;
	bool outstanding = false;
	unsigned int budget = 4;
	for (uint64_t seq = f->base; seq < f->next_tx; ++seq) {
		struct segment *s = rudp_at(&f->tx, seq);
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
	if (!arm_timer(f, now, UINT64_MAX))
		return;
fail:
	rudp_destroy(f, true);
}

static int send_one(struct rudp_flow *f, uint64_t now)
{
	unsigned char buf[RUDP_BODY];
	if (f->next_tx == UINT64_MAX || rudp_reserve(&f->tx, f->base, f->next_tx))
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
	f->tx.slots[f->next_tx++ % f->tx.size] = s;
	++f->r->path.flight;
	if (rudp_emit(f->r, PK_SEGMENT, buf, n) || arm_timer(f, now, s->due))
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
