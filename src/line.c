// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The playback delay line.
 *
 * Chunks go in with the time they arrived and come out once they are older
 * than the delay - by then even a control word that came late is there to
 * descramble them.
 *
 * The line is a chain of blocks of one size. It grows by a block at the tail
 * and hands one back once the head has emptied it, so nothing held is ever
 * copied over and the memory follows what the line really holds. A chunk that
 * does not fit the rest of a block goes on in the next, as pieces with the
 * same stamp.
 *
 * Nothing in here locks: every line is only touched under the module lock.
 */
#include <linux/kernel.h>
#include <linux/vmalloc.h>
#include <linux/string.h>

#include "dmxcsa.h"

/* One block: two reads of the tap on most boxes. */
#define LINE_BLOCK		(128 * 1024)
/* The ceiling per second of delay, never below the floor: a worker that falls
 * behind for a moment on a slow cpu works the backlog off instead of dropping
 * it. */
#define LINE_BYTES_PER_SEC_MAX	(8 * 1024 * 1024)
#define LINE_MIN_CAP		(4 * 1024 * 1024)
#define LINE_HARD_MAX		(64 * 1024 * 1024)
/* Emptied blocks kept for the tail rather than handed back. */
#define LINE_SPARES		2
/* Fallen this far behind the delay, the line skips ahead to it. */
#define LINE_RUNAWAY_MS		5000

struct line_block {
	struct line_block *next;
	size_t len;			/* bytes written */
	u8 data[];
};

struct chunk_hdr {
	u64 stamp_ns;
	u32 len;
	u32 pad;
};

#define HDR	sizeof(struct chunk_hdr)
#define ROOM	(LINE_BLOCK - sizeof(struct line_block))

static size_t cap_for(int delay_ms)
{
	size_t cap = (size_t)delay_ms * (LINE_BYTES_PER_SEC_MAX / 1000);

	if (cap < LINE_MIN_CAP)
		cap = LINE_MIN_CAP;
	if (cap > LINE_HARD_MAX)
		cap = LINE_HARD_MAX;
	return cap - cap % LINE_BLOCK;
}

static struct line_block *block_alloc(struct line *l)
{
	struct line_block *b = vmalloc(LINE_BLOCK);

	if (!b)
		return NULL;
	l->size += LINE_BLOCK;
	if (debug && l->size >= l->logged + 1024 * 1024) {
		l->logged = l->size;
		say("delay line holds %zu KB (%zu KB in use)", l->size >> 10, l->used >> 10);
	}
	return b;
}

/* at least n blocks on the spare list */
static bool reserve(struct line *l, unsigned int n)
{
	while (l->spares < n) {
		struct line_block *b = block_alloc(l);

		if (!b)
			return false;
		b->next = l->spare;
		l->spare = b;
		l->spares++;
	}
	return true;
}

/* a spare block onto the tail; there is one, reserve() saw to it */
static struct line_block *block_add(struct line *l)
{
	struct line_block *b = l->spare;

	l->spare = b->next;
	l->spares--;
	b->next = NULL;
	b->len = 0;
	l->tail->next = b;
	l->tail = b;
	l->blocks++;
	return b;
}

/* the emptied head block goes, onto the spare list while that is short */
static void block_drop(struct line *l)
{
	struct line_block *b = l->head;

	l->head = b->next;
	l->rd = 0;
	l->blocks--;
	if (l->spares < LINE_SPARES) {
		b->next = l->spare;
		l->spare = b;
		l->spares++;
		return;
	}
	vfree(b);
	l->size -= LINE_BLOCK;
}

/* whether a chunk is left, the head moved on past emptied blocks */
static bool settle(struct line *l)
{
	while (l->rd >= l->head->len) {
		if (l->head == l->tail) {
			/* all out: the one block starts over */
			l->head->len = 0;
			l->rd = 0;
			return false;
		}
		block_drop(l);
	}
	return true;
}

static void piece_done(struct line *l, const struct chunk_hdr *h)
{
	l->rd += HDR + h->len;
	l->used -= HDR + h->len;
	l->head_off = 0;
}

int line_init(struct line *l, int delay_ms)
{
	struct line_block *b;

	memset(l, 0, sizeof(*l));
	b = block_alloc(l);
	if (!b)
		return -ENOMEM;
	b->next = NULL;
	b->len = 0;
	l->head = l->tail = b;
	l->blocks = 1;
	l->max_size = cap_for(delay_ms);
	return 0;
}

void line_free(struct line *l)
{
	while (l->head) {
		struct line_block *b = l->head;

		l->head = b->next;
		vfree(b);
	}
	while (l->spare) {
		struct line_block *b = l->spare;

		l->spare = b->next;
		vfree(b);
	}
	memset(l, 0, sizeof(*l));
}

bool line_empty(const struct line *l)
{
	return !l->used;
}

size_t line_used(const struct line *l)
{
	return l->used;
}

bool line_push(struct line *l, const u8 *data, size_t len, u64 now_ns, int delay_ms)
{
	struct chunk_hdr h = { .stamp_ns = now_ns };
	size_t room, rest = len;
	unsigned int more;

	if (!l->tail || !len)
		return !len;

	if (cap_for(delay_ms) > l->max_size)
		l->max_size = cap_for(delay_ms);

	/* what goes past the tail block needs that many more */
	room = ROOM - l->tail->len;
	if (room > HDR)
		rest -= min(rest, room - HDR);
	more = DIV_ROUND_UP(rest, ROOM - HDR);

	if ((size_t)(l->blocks + more) * LINE_BLOCK > l->max_size || !reserve(l, more)) {
		/* past the ceiling or out of memory: dropping here is a real gap */
		l->dropped++;
		if ((l->dropped % 128) == 1)
			pr_warn("dmxcsa: delay line full at %zu KB, dropped %llu chunks\n",
				l->size >> 10, l->dropped);
		return false;
	}

	l->bytes_in += len;
	l->chunks++;
	while (len) {
		struct line_block *b = l->tail;
		size_t n;

		if (ROOM - b->len <= HDR)
			b = block_add(l);
		n = min(len, ROOM - b->len - HDR);
		h.len = n;
		memcpy(b->data + b->len, &h, HDR);
		memcpy(b->data + b->len + HDR, data, n);
		b->len += HDR + n;
		l->used += HDR + n;
		data += n;
		len -= n;
	}
	return true;
}

void line_look_start(const struct line *l, struct line_cur *c)
{
	c->b = l->head;
	c->pos = l->rd;
	c->off = l->head_off;
}

bool line_look(struct line_cur *c, u8 *pkt, u64 *stamp_ns)
{
	struct line_cur k = *c;
	struct chunk_hdr h;
	size_t got = 0, n;
	u64 stamp = 0;

	/* a packet may go on in the next piece */
	while (got < TS_LEN) {
		if (!k.b)
			return false;
		if (k.pos >= k.b->len) {
			if (!k.b->next)
				return false;
			k.b = k.b->next;
			k.pos = k.off = 0;
			continue;
		}
		memcpy(&h, k.b->data + k.pos, HDR);
		if (!got)
			stamp = h.stamp_ns;
		n = min_t(size_t, h.len - k.off, TS_LEN - got);
		memcpy(pkt + got, k.b->data + k.pos + HDR + k.off, n);
		got += n;
		k.off += n;
		if (k.off == h.len) {
			k.pos += HDR + h.len;
			k.off = 0;
		}
	}
	*c = k;
	*stamp_ns = stamp;
	return true;
}

bool line_ready(const struct line *l, u64 now_ns, int delay_ms, size_t min, int wait_ms)
{
	u64 delay_ns = (u64)delay_ms * NSEC_PER_MSEC;
	const struct line_block *b = l->head;
	size_t pos = l->rd, off = l->head_off, due = 0;
	struct chunk_hdr h;

	if (line_empty(l))
		return false;
	while (b && pos >= b->len) {
		b = b->next;
		pos = 0;
	}
	if (!b)
		return false;
	memcpy(&h, b->data + pos, HDR);
	if (now_ns > h.stamp_ns &&
	    now_ns - h.stamp_ns >= delay_ns + (u64)wait_ms * NSEC_PER_MSEC)
		return true;
	for (;;) {
		if (now_ns < h.stamp_ns + delay_ns)
			return false;
		due += h.len - off;
		off = 0;
		if (due >= min)
			return true;
		pos += HDR + h.len;
		while (b && pos >= b->len) {
			b = b->next;
			pos = 0;
		}
		if (!b)
			return false;
		memcpy(&h, b->data + pos, HDR);
	}
}

size_t line_take(struct line *l, u8 *out, size_t max, u64 now_ns, int delay_ms)
{
	u64 delay_ns = (u64)delay_ms * NSEC_PER_MSEC;
	size_t got = 0;

	if (!l->head)
		return 0;
	max -= max % TS_LEN;
	while (got < max && settle(l)) {
		const u8 *p = l->head->data + l->rd;
		struct chunk_hdr h;
		size_t n;
		u64 age;

		memcpy(&h, p, HDR);
		age = now_ns > h.stamp_ns ? now_ns - h.stamp_ns : 0;

		/* fallen behind for good: skip to the delay */
		if (age > delay_ns + (u64)(LINE_RUNAWAY_MS + l->held_ms) * NSEC_PER_MSEC) {
			piece_done(l, &h);
			l->dropped++;
			if (++l->skips <= 20 || !(l->skips % 500))
				pr_warn("dmxcsa: delay line head was %llu ms old for a %d ms delay, skipped\n",
					div_u64(age, NSEC_PER_MSEC), delay_ms);
			continue;
		}
		if (age < delay_ns)
			break;

		if (!got)
			l->out_ns = h.stamp_ns;
		l->out_end_ns = h.stamp_ns;
		n = min_t(size_t, h.len - l->head_off, max - got);
		memcpy(out + got, p + HDR + l->head_off, n);
		got += n;
		l->head_off += n;
		if (l->head_off == h.len)
			piece_done(l, &h);
	}
	return got;
}

size_t line_skip(struct line *l, u64 now_ns, int delay_ms)
{
	u64 delay_ns = (u64)delay_ms * NSEC_PER_MSEC;
	size_t gone = 0;

	while (l->head && settle(l)) {
		struct chunk_hdr h;

		memcpy(&h, l->head->data + l->rd, HDR);
		/* the pieces of one chunk carry one stamp, they go together */
		if (now_ns < h.stamp_ns + delay_ns)
			break;
		gone += h.len - l->head_off;
		piece_done(l, &h);
	}
	return gone;
}
