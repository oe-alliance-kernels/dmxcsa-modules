// SPDX-License-Identifier: GPL-2.0
/*
 * Feeding the playback pump of the et9x00 and its kin under both its locks.
 *
 * The older Nexus within their driver keeps the books of that pump from two
 * sides without a common lock: the dvr's write, under the driver's semaphore of
 * the adapter, and Nexus' scheduler, which counts off what the hardware has
 * played and looks after the pump every 30 ms, under the one of its module.
 * Adding to a chain that has run dry, the write even sleeps in the middle of
 * that. Where the two meet, a piece counts twice or old ones are queued again,
 * and some minutes later the pump takes itself for full with nothing left to
 * play, for good; the driver's write then waits without end.
 *
 * So what the write does is done here with both semaphores held, the adapter's
 * first: the driver's sound and picture calls take them in that order, the
 * scheduler never takes the adapter's. Nothing waits for room with them held.
 *
 * The driver names none of it, so it is read from its own write: where the
 * slots of its pumps are, and the two functions it calls, which are the pump's
 * GetBuffer and WriteComplete. The scheduler's semaphore is the one of the
 * module the pump's event handler is registered for. Where anything does not
 * look like that, the driver's write is used as before.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/string.h>
#include <linux/semaphore.h>
#include <linux/uaccess.h>
#include "dvbdev.h"
#include "dmxdev.h"
#include "dvb_demux.h"
#include "dmxcsa.h"

#define ADAPTER_MAX	16384		/* the adapter's part, at most */
#define SLOTS		5
#define SLOT_SHIFT	7
#define SLOT_DVR	100		/* a demux's slot is named by its number and this */
#define WRITE_WORDS	512		/* of the write looked at, at most */

enum {	/* words of a slot */
	S_PUMP = 1, S_WRITTEN = 6, S_NAME = 8, S_OFF = 14, S_N
};

enum {	/* words of the pump: the data, and the pieces not yet played */
	P_BASE = 1, P_END, P_RD, P_WR, P_LAPS,
	P_DBASE, P_DEND, P_DRD, P_DWR, P_DLAPS,
	P_EVENT = 55, P_RUNS = 64, P_MODE = 67, P_N = 74
};
#define PIECE		16		/* bytes of one of the pieces' entries */

enum {	/* words of an event handler */
	E_MODULE = 2, E_CALL, E_CTX, E_N
};

/* all of it under dmxcsa's lock, as the decoder is fed */
static unsigned long dvr_write;		/* what the rest was read from */
static unsigned long pump_slots;
static int (*getbuffer)(void *pump, void **buf, size_t *size);
static int (*writecomplete)(void *pump, size_t skip, size_t used);
static u32 known_pump;
static struct semaphore *scheduler;
static bool told;

static bool peek(void *to, unsigned long at, size_t n)
{
	return at && !(at & 3) && !probe_kernel_read(to, (void *)at, n);
}

static bool same_module(unsigned long a, unsigned long b)
{
	struct module *m;
	bool same;

	preempt_disable();
	m = dmxcsa_module_at(a);
	same = m && m == dmxcsa_module_at(b);
	preempt_enable();
	return same;
}

/* the addresses a function makes of a lui and an addiu each, read straight on */
struct scan {
	unsigned long at;
	u32 reg[32], known;
	u32 made;		/* by this instruction, 0 = none */
	u32 called;		/* by this instruction, 0 = none */
	bool shift;		/* it is the shift to a slot */
};

#define CALL_LOST	0x0300fffe	/* the registers a call leaves undefined */

static bool scan_next(struct scan *s)
{
	u32 x, op, rs, rt, rd;

	if (!peek(&x, s->at, 4))
		return false;
	s->at += 4;
	s->made = 0;
	s->called = 0;
	s->shift = (x & 0xffe007ff) == SLOT_SHIFT << 6;
	op = x >> 26;
	rs = (x >> 21) & 31;
	rt = (x >> 16) & 31;
	rd = (x >> 11) & 31;
	if (op == 15) {						/* lui */
		s->reg[rt] = x << 16;
		s->known |= 1u << rt;
	} else if (op == 9 && (s->known & (1u << rs))) {	/* addiu */
		s->reg[rt] = s->reg[rs] + (s16)x;
		s->known |= 1u << rt;
		s->made = s->reg[rt];
	} else if (!op && ((x & 63) == 8 || (x & 63) == 9)) {	/* jr, jalr */
		if (s->known & (1u << rs))
			s->called = s->reg[rs];
		s->known &= ~CALL_LOST;
	} else if (!op) {
		s->known &= ~(1u << rd);
	} else if ((op >= 8 && op < 16) || (op >= 32 && op < 40)) {
		s->known &= ~(1u << rt);
	}
	return true;
}

/* the dvr's write only hands on to the one that does it */
static bool read_write(unsigned long fn)
{
	struct scan s = { .at = fn };
	u32 at = 0, table = 0, get = 0, done = 0;
	int k;

	for (k = 0; k < 24 && !at; k++) {
		if (!scan_next(&s))
			return false;
		at = s.called;
	}
	if (!at || !same_module(at, fn))
		return false;
	memset(&s, 0, sizeof(s));
	s.at = at;
	for (k = 0, at = 0; k < WRITE_WORDS; k++) {
		if (!scan_next(&s))
			return false;
		if (!table) {
			if (s.made)
				at = s.made;
			if (s.shift)
				table = at;
			if (table && (table & 3 || !same_module(table, fn)))
				return false;
			continue;
		}
		if (!s.called || !same_module(s.called, fn))
			continue;
		if (!get) {
			get = s.called;
		} else if (!done && s.called != get) {
			done = s.called;
		} else if (s.called == done) {
			pump_slots = table;
			getbuffer = (void *)(unsigned long)get;
			writecomplete = (void *)(unsigned long)done;
			return true;
		} else {
			return false;
		}
	}
	return false;
}

/* the semaphore of the module whose scheduler looks after the pump */
static struct semaphore *scheduler_of(u32 pump, const u32 *p, u32 adapter)
{
	u32 ev[E_N], sem, word;

	if (p[P_BASE] >= p[P_END] || p[P_DBASE] >= p[P_DEND] ||
	    p[P_RD] < p[P_BASE] || p[P_RD] > p[P_END] ||
	    p[P_WR] < p[P_BASE] || p[P_WR] > p[P_END] ||
	    !peek(ev, p[P_EVENT], sizeof(ev)) || ev[E_CTX] != pump ||
	    !same_module(ev[E_CALL], dvr_write) ||
	    !peek(&sem, ev[E_MODULE], 4) || sem == adapter || !peek(&word, sem, 4) ||
	    ((struct semaphore *)(unsigned long)sem)->count > 1)
		return NULL;
	return (struct semaphore *)(unsigned long)sem;
}

static u32 room(const u32 *ring)	/* base, end, read, write, laps */
{
	if (ring[2] == ring[3])
		return ring[4] ? 0 : ring[1] - ring[0];
	return ring[2] > ring[3] ? ring[2] - ring[3] :
				   ring[1] - ring[0] - (ring[3] - ring[2]);
}

static ssize_t pump_write(u32 pump, const char *b, size_t n)
{
	u32 p[P_DLAPS + 1];
	size_t size = 0;
	void *buf = NULL;

	if (!peek(p, pump, sizeof(p)))
		return -EINVAL;
	n = min_t(size_t, n, (p[P_END] - p[P_BASE]) / 2);
	/* two pieces at most, and one more where the data wraps */
	if (room(p + P_BASE) <= n || room(p + P_DBASE) <= 4 * PIECE)
		return -EAGAIN;
	if (getbuffer((void *)(unsigned long)pump, &buf, &size))
		return -EINVAL;
	if (!buf || !size)
		return -EAGAIN;
	n = min(n, size);
	memcpy(buf, b, n);
	return writecomplete((void *)(unsigned long)pump, 0, n) ? -EIO : n;
}

/* as the dvr's write, but -EAGAIN at once without room; -ENODEV: not known,
 * the driver's write has to do it */
ssize_t playpump_write(struct file *f, const char *b, size_t n)
{
	struct dvb_device *d = f->private_data;
	struct dmxdev *dd = d ? d->priv : NULL;
	struct dvb_demux *dmx = dd ? (struct dvb_demux *)dd->demux : NULL;
	unsigned long at = (unsigned long)dmx, slot_at;
	struct semaphore *adapter;
	u32 node[4], slot[S_N], p[P_N], i;
	ssize_t w = -ENODEV;

	if (dvr_write != (unsigned long)f->f_op->write) {
		dvr_write = (unsigned long)f->f_op->write;
		told = false;
		scheduler = NULL;
		if (!read_write(dvr_write))
			pump_slots = 0;
	}
	/* what a demux keeps for itself: its number, the adapter's part, which
	 * begins with the semaphore and holds the demux too, and its slot's */
	if (!pump_slots || !dmx || !peek(node, (unsigned long)dmx->priv, sizeof(node)) ||
	    (node[1] & 3) || at <= node[1] || at - node[1] >= ADAPTER_MAX ||
	    !peek(&i, node[3], 4) || i >= SLOTS)
		goto out;
	adapter = (struct semaphore *)(unsigned long)node[1];
	if (adapter->count > 1)
		goto out;
	slot_at = pump_slots + (i << SLOT_SHIFT);
	down(adapter);
	if (!peek(slot, slot_at, sizeof(slot)) || slot[S_NAME] != node[0] + SLOT_DVR)
		goto unlock;
	if (!slot[S_PUMP] || slot[S_OFF]) {
		w = -EINVAL;		/* as the driver's */
		goto unlock;
	}
	if (slot[S_PUMP] != known_pump || !scheduler) {
		if (!peek(p, slot[S_PUMP], sizeof(p)))
			goto unlock;
		if (!(p[P_RUNS] & 0xff) || p[P_MODE]) {
			w = -EINVAL;
			goto unlock;
		}
		scheduler = scheduler_of(slot[S_PUMP], p, node[1]);
		if (!scheduler)
			goto unlock;
		known_pump = slot[S_PUMP];
	}
	down(scheduler);
	w = pump_write(slot[S_PUMP], b, n);
	if (w > 0)
		((u32 *)slot_at)[S_WRITTEN] += w;
	up(scheduler);
unlock:
	up(adapter);
out:
	if (!told && (w > 0 || w == -ENODEV)) {
		told = true;
		if (w > 0)
			pr_info("dmxcsa: the driver's playback pump is fed under its scheduler's lock\n");
		else
			pr_info("dmxcsa: the driver's playback pump is not known, it is fed without its scheduler's lock\n");
	}
	return w;
}
