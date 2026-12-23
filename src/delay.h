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
};
struct delay_way {
	struct line *line;
	struct dmxcsa_wait *w;
	struct delay_node *d;
	struct engine **eng;		/* its descramblers, engines of them */
	int engines;
	int node;			/* for the log */
	bool decoder;			/* the decoder's feed, not a reader */
	const struct delay_ops *ops;
};

/* the waits for a word, readers [0] and decoders [1], and the longest in ms */
extern u64 delay_waits[2];
extern int delay_wait_ms[2];

/* a new service: the delay as the parameters have it now */
void delay_begin(struct delay_node *d);
/* a word late by late ms on node: the raise it takes in ms, 0 none; note tells
 * /sys/module/dmxcsa/latecw */
int delay_late(struct delay_node *d, int node, int late, int parity, const u8 *cw,
	       void (*note)(int node, int parity, const u8 *cw, int late, int from, int to,
			    int result));
/* how much of what is due may go out, see delay.c */
size_t wait_gate(struct delay_way *v, const u8 *data, size_t len, u64 arrived_ns, bool kept,
		 bool plays);
/* the rest from ok on is kept back in a buffer of size; false without memory */
bool wait_keep(struct delay_way *v, const u8 *data, size_t ok, size_t len, size_t size);

#endif
