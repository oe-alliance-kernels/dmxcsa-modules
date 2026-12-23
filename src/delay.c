// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The rules of the playback delay, the same for every backend: where it
 * starts, how a late word raises it, and how a way waits for a word that is
 * late. The backend keeps the line, the wait and the delay of each node and
 * hands them over as a delay_way; what a raise does to its decoders it does
 * itself, see delay_ops.late.
 *
 * Nothing in here locks: all of it runs under the backend's module lock.
 */
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/math64.h>

#include "dmxcsa.h"
#include "status.h"
#include "params.h"
#include "delay.h"

u64 delay_waits[2];
int delay_wait_ms[2];

void delay_begin(struct delay_node *d)
{
	int want = READ_ONCE(delay);

	d->automatic = want != 0;
	d->ms = want < 0 ? AUTO_START_MS : min(want, MAX_DELAY_MS);
	d->raises = 0;
	d->last_late = 0;
	memset(d->raised_cw, 0, sizeof(d->raised_cw));
	d->limits = 0;
}

/*
 * What a late word measured is what the delay fell short by. Automatic covers
 * it in one step, up to the ceiling - stepping would stall the picture once
 * per step. A shortfall even the ceiling would not cover is a word that went
 * missing rather than late, and it leaves the delay as it is. A value the
 * user set is where it starts: it stood still at a late word, the picture
 * broke at every one again.
 */
int delay_late(struct delay_node *d, int node, int late, int parity, const u8 *cw,
	       void (*note)(int node, int parity, const u8 *cw, int late, int from, int to,
			    int result))
{
	int was = d->ms, want;

	/* the raise is taken at once, so another path that finds the same
	 * word late afterwards is covered already: one late word, one raise */
	if (d->automatic && !memcmp(cw, d->raised_cw, 8))
		return 0;
	d->last_late = late;
	/* with no delay at all a late word is what was asked for */
	if (!d->automatic)
		return 0;

	if (was + late > MAX_DELAY_MS) {
		dmxcsa_event(DMXCSA_EV_LIMIT, node);
		note(node, parity, cw, late, was, was, LATE_LIMIT);
		if (++d->limits <= 5 || !(d->limits % 50))
			say("demux%d: control word was %d ms late, more than the delay can take up; it stays at %d ms",
			    node, late, was);
		return 0;
	}

	want = was + late + max(late / 5, RAISE_MARGIN_MS);
	if (want > MAX_DELAY_MS)
		want = MAX_DELAY_MS;
	if (want <= was) {
		dmxcsa_event(DMXCSA_EV_LIMIT, node);
		note(node, parity, cw, late, was, was, LATE_MAX);
		if (++d->limits <= 5 || !(d->limits % 50))
			say("demux%d: control word was %d ms late, the delay cannot grow past %d ms",
			    node, late, was);
		return 0;
	}

	d->ms = want;
	d->raises++;
	memcpy(d->raised_cw, cw, 8);
	dmxcsa_event(DMXCSA_EV_RAISED, node);
	note(node, parity, cw, late, was, want, LATE_RAISED);
	say("demux%d: control word was %d ms late for a %d ms delay, raised to %d ms",
	    node, late, was, want);
	return want - was;
}

/* ------------------------------------------------ waiting for a late word */

/*
 * Where a period starts whose word has not come yet, the stream of a path
 * stops right there and goes on with the same packet once the word is there.
 * Nothing is lost for a late word then, whatever the delay is set to, and
 * nothing changes places. What came meanwhile follows as far as it is due.
 *
 * It waits for as long as the delay can grow. Nor does it wait on when the
 * packets ahead show that the word in force opens them, the service keeping
 * its word, or that the parity changed in stray packets only.
 *
 * A decoder runs dry meanwhile and the picture stands, as it does for the
 * raise of the delay that follows anyway: so the raise is made as the word
 * comes, before anything goes out, and the two are one pause. When nothing is
 * worth waiting for any more, a file takes what was held back as it is, while
 * a decoder would stay behind by it for good: there it is left out and the
 * stream goes on at the delay it had.
 *
 * A picture or a sound userspace plays itself is read like a recording but has
 * to stay with the rest of the service: it waits by the rules of the decoder.
 * Those take their own pid only, what goes into a file or over the network has
 * the pat or several pids.
 */

static u64 now_ns(void)
{
	return ktime_get_ns();
}

static void wait_over(struct delay_way *v, const char *why)
{
	struct dmxcsa_wait *w = v->w;
	int ms = (int)div_u64(now_ns() - w->since, NSEC_PER_MSEC);

	w->on = false;
	if (v->ops->over)
		v->ops->over(v);
	if (!w->file)
		v->line->held_ms = 0;
	if (ms < WAIT_TELL_MS)
		return;
	delay_waits[v->decoder]++;
	delay_wait_ms[v->decoder] = max(delay_wait_ms[v->decoder], ms);
	if (debug)
		say("demux%d: %s waited %d ms for its cw: %s", v->node,
		    v->decoder ? "decoder" : "reader", ms, why);
}

/* what was held back too long to be played is left out */
static void wait_skip(struct delay_way *v)
{
	size_t n = v->w->len + line_skip(v->line, now_ns(), v->d->ms);

	v->w->len = 0;
	if (debug)
		say("demux%d: %s goes on %zu KB further ahead", v->node,
		    v->decoder ? "decoder" : "reader", n >> 10);
}

/* look through what is held back and what follows it: true where the word in
 * force opens it */
static bool wait_look(struct delay_way *v, struct engine *e, int ahead_ms, bool *stray)
{
	struct dmxcsa_wait *w = v->w;
	u8 pkt[TS_LEN];
	size_t n;
	u64 at;

	if (!w->looked) {
		w->looked = true;
		memset(&w->look, 0, sizeof(w->look));
		line_look_start(v->line, &w->cur);
		for (n = w->off; n + TS_LEN <= w->off + w->len; n += TS_LEN)
			if (engine_look(e, &w->look, w->buf + n))
				return true;
	}
	while (!w->look.done && line_look(&w->cur, pkt, &at)) {
		if (engine_look(e, &w->look, pkt))
			return true;
		if (!w->look.turned && at > w->ns + (u64)ahead_ms * NSEC_PER_MSEC) {
			*stray = true;
			break;
		}
	}
	return false;
}

/* The word a way that plays waited for came: true when nothing goes out yet. */
static bool wait_came(struct delay_way *v, u64 due)
{
	struct dmxcsa_wait *w = v->w;
	struct engine *e = v->eng[w->slot];
	bool behind = now_ns() - due > (u64)SKIP_MIN_MS * NSEC_PER_MSEC, stray = false;
	int parity;
	u64 word = e ? engine_waited(e, &parity) : 0;
	u8 cw[8];

	if (!word) {
		/* another service, or none */
		if (behind)
			wait_skip(v);
		return behind;
	}
	w->looked = false;
	if (wait_look(v, e, LOOK_AHEAD_MS, &stray)) {
		if (word > due) {
			int late = (int)div_u64(word - due, NSEC_PER_MSEC);

			engine_cw(e, parity, cw);
			engine_lead_late(e, parity, late);
			v->ops->late(v, late, parity, cw);
		}
		if (!v->decoder && now_ns() - w->since > (u64)SKIP_MIN_MS * NSEC_PER_MSEC) {
			/* userspace went on playing until it ran dry: only a gap in
			 * the sound makes it take up the clock again */
			w->len = 0;
			line_skip(v->line, w->ns + (u64)SOUND_GAP_MS * NSEC_PER_MSEC, 0);
			return true;
		}
		return now_ns() - w->ns < (u64)v->d->ms * NSEC_PER_MSEC;
	}
	/* it does not open the period, or nothing in hand can tell */
	if (w->look.misses < 2 || !behind)
		return false;
	engine_skip(e, due);
	wait_skip(v);
	return true;
}

/*
 * How much of what is due may go out. kept: it lies in the way's wait buffer,
 * what may not go out is kept back there first and then waited for. plays:
 * the decoder or userspace plays it right away, see above.
 */
size_t wait_gate(struct delay_way *v, const u8 *data, size_t len, u64 arrived_ns, bool kept,
		 bool plays)
{
	u64 due = arrived_ns + (u64)v->d->ms * NSEC_PER_MSEC;
	struct dmxcsa_wait *w = v->w;
	int i, who = -1, ahead = LOOK_AHEAD_MS;
	bool stray = false;
	size_t ok = len, n;

	/* with the delay switched off a late word costs its period */
	if (!v->d->automatic)
		return len;
	for (i = 0; i < v->engines; i++) {
		if (!v->eng[i] || (v->ops->usable && !v->ops->usable(v, i)))
			continue;
		n = engine_gate(v->eng[i], data, len, due);
		if (n < ok) {
			ok = n;
			who = i;
		}
	}
	if (ok) {
		if (w->on) {
			wait_over(v, "it came");
			if (plays && wait_came(v, due))
				return 0;
		}
		return ok;
	}
	/* kept back first, then waited for */
	if (!kept)
		return 0;

	if (!w->on || w->slot != who) {
		if (!w->on)
			w->since = now_ns();
		w->on = true;
		w->slot = who;
		w->looked = false;
		v->line->held_ms = MAX_DELAY_MS;
	}
	/* what plays is not held up to tell stray packets: what the delay has in
	 * hand has to do */
	if (plays)
		ahead = clamp(v->d->ms, AUTO_START_MS, LOOK_AHEAD_MS);
	if (wait_look(v, v->eng[who], ahead, &stray)) {
		engine_pass(v->eng[who], 0);
		wait_over(v, "the one in force goes on");
		return len;
	}
	if (stray) {
		engine_pass(v->eng[who], due);
		wait_over(v, "stray packets, not a new period");
		return len;
	}
	if (w->look.done && v->ops->waits)
		v->ops->waits(v);
	if (now_ns() - arrived_ns < (u64)MAX_DELAY_MS * NSEC_PER_MSEC)
		return 0;
	wait_over(v, "it did not come");
	if (plays && now_ns() - due > (u64)SKIP_MIN_MS * NSEC_PER_MSEC) {
		engine_skip(v->eng[who], due);
		wait_skip(v);
		return 0;
	}
	engine_pass(v->eng[who], 0);
	return len;
}

/* the rest of what was taken off the line, from ok on, is kept back; false
 * without the memory for it */
bool wait_keep(struct delay_way *v, const u8 *data, size_t ok, size_t len, size_t size)
{
	struct dmxcsa_wait *w = v->w;

	if (!w->buf)
		w->buf = vmalloc(size);
	if (!w->buf)
		return false;
	memcpy(w->buf, data + ok, len - ok);
	w->off = 0;
	w->ns = v->line->out_ns;
	w->end_ns = v->line->out_end_ns;
	WRITE_ONCE(w->len, len - ok);
	return true;
}
