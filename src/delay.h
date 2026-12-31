/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DMXCSA_DELAY_H
#define DMXCSA_DELAY_H

#include <linux/types.h>
#include "dmxcsa.h"

/* delay.c: the rules of the playback delay, the same for every backend */
#define AUTO_START_MS		100	/* small, so zapping stays quick */
#define RAISE_MARGIN_MS		100
#define LOOK_AHEAD_MS		1000	/* the parity has to have changed by then */
#define WAIT_TELL_MS		20	/* shorter: only looked ahead, not waited */
#define SKIP_MIN_MS		100	/* not worth a jump in the stream */
#define SOUND_GAP_MS		500	/* a player's sound, after a wait */
#define OUT_BUDGET_MS		20	/* what goes out in one round at most, in ms of its time */
#define RBUFSZ			(TS_LEN * 1024)	/* a reader's piece */
/*
 * Small pieces at an even pace and full batches for the descrambler at once:
 * what waits out the delay is opened while it waits, a batch at a time, and goes
 * out piece by piece as it comes due. Only as long as the word in force opens
 * the stream. A word that is not there yet has until then to come, and only then
 * is it late.
 */
#define EARLY_BATCH		(128 * TS_LEN)
#define EARLY_LAST_MS		20	/* opened this long before it is due, full or not */
#define OUT_PIECE		(16 * TS_LEN)

/* the delay of one demux node */
struct delay_node {
	int ms;				/* in force */
	bool automatic;			/* grows by late words: not off */
	u64 raises;
	int last_late;
	u8 raised_cw[8];		/* the word the last raise was for */
	unsigned int limits;		/* log rate limit */
};

/* what came of a late word, for /sys/module/dmxcsa/latecw */
enum { LATE_RAISED, LATE_LIMIT, LATE_MAX };

/* a way's wait for a word that is late, see wait_gate() */
struct dmxcsa_wait {
	bool file;			/* for a file or the network: the line's hold stays */
	u8 *buf;			/* taken off the line, not to go out yet */
	size_t off, len;		/* what is left of it */
	u64 ns, end_ns;			/* when it had arrived, its end */
	int slot;			/* whose word it waits for, when on */
	bool on;
	u64 since;
	bool looked;			/* begun to look ahead, up to cur */
	struct line_cur cur;
	struct look look;
};

/*
 * The decoder's side of a way: the prebuffer laid in before the first packets
 * go out, and with steady what is opened ahead of its time, waiting on a line
 * of its own; see feed_take().
 */
struct delay_feed {
	int prebuffer_ms;		/* still to hold at the start, see prebuffer */
	int prebuffer_set;		/* as asked for at the start, laid in again by a raise */
	bool prebuffer_again;		/* raised, the prebuffer not yet laid in again */
	bool steady;			/* what goes out goes through out */
	struct line out;		/* opened ahead of its time */
	u64 took_ns, took_end_ns;	/* when what feed_take() gave had arrived */
};

/* a way descrambled data goes, the decoder's or a reader's, as the delay's
 * rules see it; the backend keeps it in its own path */
struct delay_way;
struct delay_ops {
	/* engine i of the way may gate it; NULL = all eng[] there are */
	bool (*usable)(struct delay_way *v, int i);
	/* the word waited for came late by late ms: the backend raises the
	 * node's delay, see delay_late() */
	void (*late)(struct delay_way *v, int late, int parity, const u8 *cw);
	/* the wait is over; or NULL */
	void (*over)(struct delay_way *v);
	/* it waits on after looking through all in hand; or NULL */
	void (*waits)(struct delay_way *v);
	/* a reader's: descrambles what it is handed, see way_read() */
	void (*run)(struct delay_way *v, u8 *data, size_t len);
	/* the decoder's: a pace of the backend's own times it; or NULL */
	bool (*paced)(struct delay_way *v);
	/* the decoder's: the least worth taking off the line and how long to
	 * wait for it; NULL = a packet, no wait */
	size_t (*least)(struct delay_way *v, int *wait_ms);
};
struct delay_way {
	struct line *line;
	struct dmxcsa_wait *w;
	struct delay_node *d;
	struct engine **eng;		/* its descramblers, engines of them */
	int engines;
	int node;			/* for the log */
	bool decoder;			/* the decoder's feed, not a reader */
	size_t keep;			/* the most taken off the line at once and kept back */
	struct delay_feed *feed;	/* the decoder's, else NULL */
	const struct delay_ops *ops;
};

/* the waits for a word, readers [0] and decoders [1], and the longest in ms */
extern u64 delay_waits[2];
extern int delay_wait_ms[2];

/* a new service: the delay as the parameters have it now */
void delay_begin(struct delay_node *d);
/* a word late by late ms on node: the raise it takes in ms, 0 none; noted in
 * /sys/module/dmxcsa/latecw */
int delay_late(struct delay_node *d, int node, int late, int parity, const u8 *cw);
/* how much of what is due may go out, see delay.c */
size_t wait_gate(struct delay_way *v, const u8 *data, size_t len, u64 arrived_ns, bool kept);
/* the rest from ok on is kept back in a buffer of size; false without memory */
bool wait_keep(struct delay_way *v, const u8 *data, size_t ok, size_t len);

/* a new service: the prebuffer as the parameters have it now */
void feed_begin(struct delay_feed *f);
/* a late word raised the delay: the prebuffer the gap used up is laid in again */
void feed_raised(struct delay_feed *f);
/* lays the prebuffer in again after a raise, true if it did */
bool feed_again(struct delay_way *v);
/* what goes on to the decoder next, into buf; under the lock */
size_t feed_take(struct delay_way *v, u8 *buf);
/* what was taken and opened waits on out for its time; under the lock */
void feed_push(struct delay_way *v, const u8 *b, size_t len);

/* what a reader read goes onto its line; under the lock */
void way_push(struct delay_way *v, const u8 *data, size_t len);
/* what has come due of a reader's line, opened, into ubuf; under the lock */
size_t way_read(struct delay_way *v, u8 *buf, u8 __user *ubuf, size_t len);

#endif
