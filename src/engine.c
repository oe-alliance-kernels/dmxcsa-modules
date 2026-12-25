// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The descrambler of one slot on one playback path.
 *
 * Two key registers per parity: the one in force, and one a word that came
 * too early waits in. A word that arrives while the output is still inside a
 * period the register in force opens has to wait, and takes over when the
 * next period of its parity starts coming out - with a long delay that is
 * the usual way. So does one that arrives just after the output turned away
 * from its parity, while stragglers of that period still come out. The
 * first judgable payload of a period proves the register, and a register
 * that does not open it is either past the period (the waiting word takes
 * over) or has no word for it yet (the period runs on, marked, and the delay
 * it fell short by is measured when a word does open it).
 *
 * What the ca hook sets is taken in at the start of every call, under the
 * module lock - so a word can never change in the middle of a batch.
 *
 * Specific to the module: which csa-alt key table a service uses is not
 * signalled, so it is tried on the first pes start of the service.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/ktime.h>
#include <linux/sched.h>
#include <linux/jhash.h>
#include <linux/vmalloc.h>

#include "dmxcsa.h"

/* a service whose scrambled pids carry no pes must not probe every payload */
#define PROBE_LIMIT		8
/* packets of the new parity in a row before the period counts as changed */
#define PERIOD_MIN_PACKETS	8
/* a crypto period lasts seconds: one left sooner was the parity flapping */
#define PERIOD_MIN_MS		1000
/* pids that have opened with a pes start; only those can condemn a word */
#define PES_PIDS		8

struct parity_state {
	struct dvbcsa_bs_key_s *key;		/* in force */
	struct dvbcsa_bs_key_s *waiting;	/* a word that came too early */
	u8 cw[8];				/* word in the register in force */
	u8 cw_waiting[8];
	u8 cw_judged[8];			/* last word a probe accepted */
	u8 cw_prev[8];				/* the word the one in force replaced */
	u8 mode, mode_waiting, mode_prev;	/* the key table each was built with */
	bool has_prev;
	u64 cw_ns, cw_waiting_ns;		/* when each came in */
	u64 period_start_ns;			/* when this period began coming out */
	u64 word_late_ns;			/* a word came in while this period was out unopened */
	u64 arrived_ns;				/* when the softcam set the word in force */
	bool used;				/* a period of its parity came out with it */
	bool live;				/* the register in force holds a word */
	bool opened;				/* the word in force has opened this period */
	bool has_waiting;
	bool probe_armed;			/* the register has still to prove itself */
	bool probe_retry;			/* one probe has missed */
	bool run_dead;				/* no word here opens this period */
	bool reported;				/* verdict logged */
	bool miss_pending;			/* the period got no word of its own */
	unsigned int probe_tries;
};

struct engine {
	int slot;
	u32 epoch;			/* the service of the slot this state is for */
	u32 seen_gen[2];		/* words of the slot taken in */
	struct parity_state ps[2];
	int cur_parity;			/* parity of the period the output is in */
	int turning;			/* parity the packets may be turning to */
	unsigned int turn_count;
	u16 pes_pid[PES_PIDS];
	int pes_pid_count;
	int late_ms;			/* what a period ran short, for the path to take */
	int late_parity;		/* of the word it was measured on */
	int lead_ms;			/* how early the word of the last period came, < 0 late */
	bool has_lead;
	int lead_kept;			/* parity whose lateness the waiting path measured, -1 none */
	u64 born_ns;			/* set up for this service: words from before tell no lead */
	unsigned int periods;
	unsigned int bad_reports;
	bool after_dark;			/* the last period no word opened */
	u64 due_ns;			/* a path that waits: its place in time, see engine_gate() */
	u64 pass_ns;			/* packets due up to here do not wait */
	bool pass;			/* the next period does not wait */
	bool held;			/* it is waited for */
	u64 held_word_ns;		/* when the word it waited for came */
	bool skipped;			/* a part of the stream was left out */
	struct engine_count n;		/* since it was made */

	struct dvbcsa_bs_key_s *scratch;	/* for trying a key on one packet */
	u8 *orig;			/* debug: pes start payloads as they came, per batch place */
	bool dec;			/* debug: the decoder's path, not a reader's */
	struct dvbcsa_bs_batch_s batch[2][BATCH_MAX + 1];
	u8 *hdr[2][BATCH_MAX];
	u32 memo_ref[2][BATCH_MAX];	/* where its result goes, 0 = nowhere */
	int cnt[2];
};

static const u8 zero_cw[8];

/*
 * Two paths that descramble the same packets with the same word - the
 * picture and a recording, timeshift or stream of the same service - compute
 * each packet once: the first descrambles it and keeps the result, the other
 * takes it. Packet and word decide the result, so each gets the very bytes it
 * would have computed itself; one that comes too late for it, or alone, just
 * computes. Only while two engines run on one slot.
 */
#define MEMO_N		4096		/* packets kept, the oldest give way */
#define MEMO_SETS	(MEMO_N / 2)
#define MEMO_WAYS	4

struct memo {
	u32 seq;			/* when it was kept, 0 = never */
	u32 hash;
	bool ready;			/* not until its batch is descrambled */
	u8 len, mode;
	u8 cw[8];
	u8 in[184], out[184];
};

static struct memo *memo;		/* allocated the first time two paths share */
static u32 memo_set[MEMO_SETS][MEMO_WAYS];	/* seqs, 0 = none */
static u32 memo_seq;
static int memo_users[MAX_SLOTS];	/* engines on each slot */
u64 st_memo_hit, st_memo_miss;

static bool memo_on(const struct engine *e)
{
	return memo && memo_users[e->slot] > 1;
}

static u32 memo_hash(const u8 *in, int len, const struct parity_state *st)
{
	return jhash(st->cw, 8, jhash(in, min(len, 32), len | st->mode << 8));
}

static struct memo *memo_at(u32 seq)
{
	struct memo *m = &memo[seq % MEMO_N];

	return seq && m->seq == seq ? m : NULL;
}

/* the result another path computed for this payload with this word */
static bool memo_take(const struct parity_state *st, u8 *data, int len)
{
	u32 h = memo_hash(data, len, st);
	const u32 *set = memo_set[h % MEMO_SETS];
	int w;

	for (w = 0; w < MEMO_WAYS; w++) {
		const struct memo *m = memo_at(set[w]);

		if (m && m->ready && m->hash == h && m->len == len && m->mode == st->mode &&
		    !memcmp(m->cw, st->cw, 8) && !memcmp(m->in, data, len)) {
			memcpy(data, m->out, len);
			return true;
		}
	}
	return false;
}

/* a payload about to be descrambled, kept until its batch is done */
static u32 memo_keep(const struct parity_state *st, const u8 *data, int len)
{
	u32 h = memo_hash(data, len, st), seq, age = 0;
	u32 *set = memo_set[h % MEMO_SETS];
	struct memo *m;
	int w, pick = 0;

	seq = ++memo_seq;
	if (!seq)
		seq = ++memo_seq;
	/* a free way, one whose packet has given way, else the oldest */
	for (w = 0; w < MEMO_WAYS; w++) {
		if (!memo_at(set[w])) {
			pick = w;
			break;
		}
		if (seq - set[w] > age) {
			age = seq - set[w];
			pick = w;
		}
	}
	m = &memo[seq % MEMO_N];
	m->seq = seq;
	m->hash = h;
	m->ready = false;
	m->len = len;
	m->mode = st->mode;
	memcpy(m->cw, st->cw, 8);
	memcpy(m->in, data, len);
	set[pick] = seq;
	return seq;
}

void engine_exit(void)
{
	vfree(memo);
	memo = NULL;
}

static void parity_reset(struct parity_state *st)
{
	memset(st->cw, 0, 8);
	memset(st->cw_waiting, 0, 8);
	memset(st->cw_judged, 0, 8);
	st->mode = st->mode_waiting = 0;
	st->has_prev = false;
	st->cw_ns = st->cw_waiting_ns = 0;
	st->period_start_ns = 0;
	st->word_late_ns = 0;
	st->arrived_ns = 0;
	st->used = false;
	st->live = st->has_waiting = st->opened = false;
	st->probe_armed = st->probe_retry = false;
	st->run_dead = st->reported = st->miss_pending = false;
	st->probe_tries = 0;
}

static void engine_clear(struct engine *e)
{
	parity_reset(&e->ps[0]);
	parity_reset(&e->ps[1]);
	e->cur_parity = -1;
	e->turning = -1;
	e->turn_count = 0;
	e->periods = 0;
	/* another service brings other pids, and a stale one could condemn a word */
	e->pes_pid_count = 0;
	e->late_ms = 0;
	e->has_lead = false;
	e->lead_kept = -1;
	e->born_ns = ktime_get_ns();
	e->cnt[0] = e->cnt[1] = 0;
	e->pass = e->held = e->skipped = false;
	e->pass_ns = e->held_word_ns = 0;
}

/* where the output is in time */
static u64 out_now(const struct engine *e)
{
	return e->due_ns ? e->due_ns : ktime_get_ns();
}

struct engine *engine_new(int slot)
{
	struct engine *e = kzalloc(sizeof(*e), GFP_KERNEL);
	int p;

	if (!e)
		return NULL;
	e->slot = slot;
	/* a second path on the slot: from now on they share */
	if (++memo_users[slot] > 1 && !memo)
		memo = vzalloc(sizeof(*memo) * MEMO_N);
	e->scratch = dvbcsa_bs_key_alloc();
	for (p = 0; p < 2; p++) {
		e->ps[p].key = dvbcsa_bs_key_alloc();
		e->ps[p].waiting = dvbcsa_bs_key_alloc();
	}
	if (!e->scratch || !e->ps[0].key || !e->ps[0].waiting ||
	    !e->ps[1].key || !e->ps[1].waiting) {
		engine_free(e);
		return NULL;
	}
	engine_clear(e);
	/* not taken in yet: whatever the slot holds is new to us */
	e->epoch = slots[slot].epoch - 1;
	return e;
}

void engine_count_add(const struct engine *e, struct engine_count *sum)
{
	if (!e)
		return;
	sum->scrambled += e->n.scrambled;
	sum->descrambled += e->n.descrambled;
	sum->nokey += e->n.nokey;
	sum->pes_ok += e->n.pes_ok;
	sum->pes_bad += e->n.pes_bad;
	sum->cw[0] += e->n.cw[0];
	sum->cw[1] += e->n.cw[1];
}

void engine_free(struct engine *e)
{
	int p;

	if (!e)
		return;
	memo_users[e->slot]--;
	for (p = 0; p < 2; p++) {
		if (e->ps[p].key)
			dvbcsa_bs_key_free(e->ps[p].key);
		if (e->ps[p].waiting)
			dvbcsa_bs_key_free(e->ps[p].waiting);
	}
	if (e->scratch)
		dvbcsa_bs_key_free(e->scratch);
	kfree(e->orig);
	kfree(e);
}

int engine_slot(const struct engine *e)
{
	return e->slot;
}

/* a path that waited for the word measured how late it came: that stands
 * for the period, its probe comes only once the output went on */
void engine_lead_late(struct engine *e, int parity, int ms)
{
	WRITE_ONCE(e->lead_ms, -ms);
	WRITE_ONCE(e->has_lead, true);
	e->lead_kept = parity;
}

bool engine_lead(const struct engine *e, int *ms)
{
	if (!e || !READ_ONCE(e->has_lead))
		return false;
	*ms = READ_ONCE(e->lead_ms);
	return true;
}

int engine_parity(const struct engine *e)
{
	return e && e->n.descrambled ? READ_ONCE(e->cur_parity) : -1;
}

int engine_late_parity(const struct engine *e)
{
	return e->late_parity;
}

void engine_cw(const struct engine *e, int parity, u8 *cw)
{
	memcpy(cw, e->ps[parity & 1].cw, 8);
}

int engine_take_late(struct engine *e)
{
	int late = e->late_ms;

	e->late_ms = 0;
	return late;
}

void engine_credit(struct engine *e, int ms)
{
	if (ms <= 0)
		return;
	e->ps[0].period_start_ns += (u64)ms * NSEC_PER_MSEC;
	e->ps[1].period_start_ns += (u64)ms * NSEC_PER_MSEC;
	/* what was measured before is what the raise just covered - another
	 * path on the same node saw the same late word */
	e->late_ms = 0;
}

/* ------------------------------------------------------------ the words */

static void set_key(struct engine *e, int par, u8 mode, const u8 *cw, u64 arrived)
{
	struct parity_state *st = &e->ps[par];
	struct parity_state *now_out = &e->ps[par ^ 1];
	bool missing = false, had_word = st->live, just_left;

	/* an all-zero half is no word for this parity */
	if (!memcmp(cw, zero_cw, 8))
		return;

	/* every ecm repeats the word in force; the table is part of the key */
	if (st->has_waiting) {
		if (st->mode_waiting == mode && !memcmp(st->cw_waiting, cw, 8))
			return;
	} else if (st->live && st->mode == mode && !memcmp(st->cw, cw, 8)) {
		return;
	}

	/* the output has only just turned away from this parity: stragglers of
	 * the period left still come out and need the word that opened it */
	just_left = e->cur_parity == (par ^ 1) && now_out->period_start_ns &&
		    (s64)(out_now(e) - now_out->period_start_ns) < (s64)PERIOD_MIN_MS * NSEC_PER_MSEC;

	/* once the word in force has opened the period coming out, it is still
	 * needed there and a new one waits; before that, the new one is the
	 * late word of this very period */
	if ((e->cur_parity == par || just_left) && st->live && st->opened) {
		dmxcsa_key_set_ecm(mode, cw, st->waiting);
		memcpy(st->cw_waiting, cw, 8);
		st->mode_waiting = mode;
		st->has_waiting = true;
		st->cw_waiting_ns = ktime_get_ns();
		if (just_left) {
			missing = now_out->miss_pending;
			now_out->miss_pending = false;
		}
		if (debug)
			say("%s: %s cw waits for its period, %s",
			    e->dec ? "decoder" : "reader", par ? "odd" : "even",
			    just_left ? "stragglers of the one just left still come out" :
			    "the output is still in the one before");
	} else {
		if (st->live) {
			memcpy(st->cw_prev, st->cw, 8);
			st->mode_prev = st->mode;
			st->has_prev = true;
		}
		st->cw_ns = ktime_get_ns();
		dmxcsa_key_set_ecm(mode, cw, st->key);
		memcpy(st->cw, cw, 8);
		st->mode = mode;
		st->has_waiting = false;
		st->live = true;
		st->arrived_ns = arrived ? arrived : st->cw_ns;
		st->used = e->cur_parity == par;

		/* a word of the other parity marks where the missing one belonged */
		missing = e->ps[par ^ 1].miss_pending;
		e->ps[par ^ 1].miss_pending = false;

		/* late for the period coming out: what it ran short counts once
		 * the word opens it - not the first word of a service, that one
		 * no delay brings forward */
		if (e->cur_parity == par && had_word && !st->word_late_ns)
			st->word_late_ns = arrived ? arrived : ktime_get_ns();
		if (debug)
			say("%s: %s cw in force, %s", e->dec ? "decoder" : "reader", par ? "odd" : "even",
			    e->cur_parity != par ? "the output is in the other parity" :
			    had_word ? "late for the period coming out" : "the first");

		/* leave the run standing: only a word that opens the packets
		 * coming out ends it, and the probe is what decides that */
		if (e->cur_parity == par) {
			st->probe_armed = true;
			st->probe_retry = false;
			st->reported = false;
			st->probe_tries = 0;
		}
	}

	if (missing && debug)
		say("no %s cw arrived for this period", (par ^ 1) ? "odd" : "even");
}

/* both registers of both parities built again with the table the slot now
 * believes in */
static void retable(struct engine *e, u8 mode)
{
	int p;

	for (p = 0; p < 2; p++) {
		struct parity_state *st = &e->ps[p];

		if (st->live && st->mode != mode) {
			dmxcsa_key_set_ecm(mode, st->cw, st->key);
			st->mode = mode;
		}
		if (st->has_waiting && st->mode_waiting != mode) {
			dmxcsa_key_set_ecm(mode, st->cw_waiting, st->waiting);
			st->mode_waiting = mode;
		}
	}
}

/* take in what the ca hook has set since the last call */
static void take_words(struct engine *e, struct slot *s)
{
	unsigned long flags;
	u8 cw[2][8];
	u32 gen[2];
	u64 arrived[2];
	bool have[2];
	u32 epoch;
	int p;

	spin_lock_irqsave(&slotlock, flags);
	epoch = s->epoch;
	for (p = 0; p < 2; p++) {
		gen[p] = s->cw_gen[p];
		arrived[p] = s->cw_ns[p];
		have[p] = s->have_cw[p];
		memcpy(cw[p], s->cw[p], 8);
	}
	spin_unlock_irqrestore(&slotlock, flags);

	if (e->epoch != epoch) {
		/* another service in this slot: start over, but take the word it
		 * already holds */
		engine_clear(e);
		e->epoch = epoch;
		for (p = 0; p < 2; p++)
			e->seen_gen[p] = have[p] ? gen[p] - 1 : gen[p];
	}

	for (p = 0; p < 2; p++) {
		if (e->seen_gen[p] == gen[p])
			continue;
		e->seen_gen[p] = gen[p];
		if (have[p]) {
			set_key(e, p, s->ecm_mode, cw[p], arrived[p]);
			e->n.cw[p]++;
		}
	}
	retable(e, s->ecm_mode);
}

/* ------------------------------------------------------------ the stream */

static u16 ts_pid(const u8 *pkt)
{
	return ((pkt[1] & 0x1f) << 8) | pkt[2];
}

static bool slot_has_pid(const struct slot *s, u16 pid)
{
	int i;

	for (i = 0; i < s->npid; i++)
		if (s->pid[i] == pid)
			return true;
	return false;
}

static bool known_pes_pid(const struct engine *e, u16 pid)
{
	int i;

	for (i = 0; i < e->pes_pid_count; i++)
		if (e->pes_pid[i] == pid)
			return true;
	return false;
}

static void note_pes_pid(struct engine *e, u16 pid)
{
	if (e->pes_pid_count < PES_PIDS && !known_pes_pid(e, pid))
		e->pes_pid[e->pes_pid_count++] = pid;
}

static void clear_tsc(u8 *pkt)
{
	pkt[3] &= 0x3f;
}

/* drop the payload, keep the adaptation field: it is never scrambled */
static void discard_payload(u8 *pkt)
{
	u8 aflen = (pkt[3] & 0x20) ? pkt[4] : 0;

	clear_tsc(pkt);
	/* a pcr is six bytes behind the flags, so a shorter field carries none */
	if (aflen >= 7 && aflen <= 183 && (pkt[5] & 0x10)) {
		memset(pkt + 5 + aflen, 0xff, TS_LEN - 5 - aflen);	/* stuffing */
		pkt[4] = 183;
		pkt[3] = (pkt[3] & ~0x30) | 0x20;	/* adaptation field only */
		pkt[1] &= ~0x40;			/* no payload start */
	} else {
		pkt[1] = 0x1f;				/* null packet */
		pkt[2] = 0xff;
	}
}

static int payload_offset(const u8 *pkt)
{
	return (pkt[3] & 0x20) ? 5 + pkt[4] : 4;
}

/* try a key on a scrambled payload: does a pes start code come out? */
static bool probe_payload(const struct dvbcsa_bs_key_s *key, const u8 *in, int len)
{
	struct dvbcsa_bs_batch_s one[2];
	u8 scratch[TS_LEN];

	if (len < 4 || len > TS_LEN - 4)
		return false;
	memcpy(scratch, in, len);
	one[0].data = scratch;
	one[0].len = len;
	one[1].data = NULL;
	one[1].len = 0;
	dmxcsa_decrypt(key, one, 184, pbuf);
	return scratch[0] == 0x00 && scratch[1] == 0x00 && scratch[2] == 0x01;
}

/* try a key on one packet's payload */
static bool probe_key(const struct dvbcsa_bs_key_s *key, const u8 *pkt, int off)
{
	if (off >= TS_LEN)
		return false;
	return probe_payload(key, pkt + off, TS_LEN - off);
}

/*
 * The pts of the pes that starts in a scrambled packet, opened on a copy with
 * the slot's words as they are; the key table may not be known yet. Under the
 * lock.
 */
bool dmxcsa_peek_pts(const struct slot *s, const u8 *pkt, u64 *pts)
{
	int off = payload_offset(pkt), len = TS_LEN - off, i, par = (pkt[3] >> 6) & 1;
	struct dvbcsa_bs_key_s *key;
	struct dvbcsa_bs_batch_s one[2];
	u8 q[TS_LEN], cw[8];
	bool found = false;

	if (!(pkt[1] & 0x40) || !(pkt[3] & 0x10) || off < 4 || len < 14 || !(pkt[3] & 0x80))
		return false;
	if (!s->have_cw[par])
		return false;
	memcpy(cw, s->cw[par], 8);
	key = dvbcsa_bs_key_alloc();
	if (!key)
		return false;
	for (i = -1; i < N_ECM_MODES && !found; i++) {
		dmxcsa_key_set_ecm(i < 0 ? s->ecm_mode : ecm_modes[i], cw, key);
		memcpy(q, pkt + off, len);
		one[0].data = q;
		one[0].len = len;
		one[1].data = NULL;
		one[1].len = 0;
		dmxcsa_decrypt(key, one, 184, pbuf);
		found = !q[0] && !q[1] && q[2] == 1 && (q[3] & 0xf0) == 0xe0 && (q[7] & 0x80);
	}
	dvbcsa_bs_key_free(key);
	if (found)
		*pts = ((u64)(q[9] & 0x0e) << 29) | (q[10] << 22) | ((q[11] >> 1) << 15) |
		       (q[12] << 7) | (q[13] >> 1);
	return found;
}

static s64 ms_ago(u64 then, u64 now)
{
	return then ? div_s64((s64)(now - then), NSEC_PER_MSEC) : -1;
}

/* debug: a pes start came out bad - which word would have opened it */
static void bad_tell(struct engine *e, const struct slot *s, int p, const u8 *hdr,
		     const u8 *q, const u8 *orig, int len)
{
	const struct parity_state *st = &e->ps[p], *ot = &e->ps[p ^ 1];
	u64 now = ktime_get_ns();
	char opens[64] = "";
	unsigned long flags;
	u8 newest[8], mode;
	unsigned long jif;

	spin_lock_irqsave(&slotlock, flags);
	memcpy(newest, s->cw[p], 8);
	mode = s->ecm_mode;
	jif = s->cw_jif[p];
	spin_unlock_irqrestore(&slotlock, flags);

	if (!orig) {
		snprintf(opens, sizeof(opens), " (not kept)");
	} else {
		if (probe_payload(st->key, orig, len))
			strlcat(opens, " own", sizeof(opens));
		if (st->has_waiting && probe_payload(st->waiting, orig, len))
			strlcat(opens, " waiting", sizeof(opens));
		if (ot->live && probe_payload(ot->key, orig, len))
			strlcat(opens, " other-parity", sizeof(opens));
		if (st->has_prev) {
			dmxcsa_key_set_ecm(st->mode_prev, st->cw_prev, e->scratch);
			if (probe_payload(e->scratch, orig, len))
				strlcat(opens, " previous", sizeof(opens));
		}
		if (memcmp(newest, st->cw, 8) && memcmp(newest, zero_cw, 8)) {
			dmxcsa_key_set_ecm(mode, newest, e->scratch);
			if (probe_payload(e->scratch, orig, len))
				strlcat(opens, " slot-newest", sizeof(opens));
		}
		if (!opens[0])
			snprintf(opens, sizeof(opens), " none");
	}
	pr_info("dmxcsa: %s: bad pes start: pid %04X %s, word in force %lld ms old%s, slot's newest %u ms old%s; output in %s period for %lld ms (this parity's began %lld ms ago), turning %d/%u, opened %d, waiting %d; opens with:%s; bytes %02X %02X %02X %02X\n",
		e->dec ? "decoder" : "reader", ts_pid(hdr), p ? "odd" : "even",
		ms_ago(st->cw_ns, now), st->live ? "" : " (none)",
		jiffies_to_msecs(jiffies - jif),
		memcmp(newest, st->cw, 8) ? " (another)" : " (the same)",
		e->cur_parity < 0 ? "no" : e->cur_parity ? "odd" : "even",
		e->cur_parity < 0 ? -1 : ms_ago(e->ps[e->cur_parity].period_start_ns, now),
		ms_ago(st->period_start_ns, now),
		e->turning, e->turn_count, st->opened, st->has_waiting,
		opens, q[0], q[1], q[2], q[3]);
}

/* a unit start must now carry a pes start code - the running proof that word
 * and table are right */
static void pes_judge(struct engine *e, const struct slot *s, int p, const u8 *hdr,
		      const u8 *q, const u8 *orig, int len)
{
	if (!(hdr[1] & 0x40))
		return;
	if (q[0] == 0 && q[1] == 0 && q[2] == 1) {
		st_pes_ok++;
		e->n.pes_ok++;
	} else {
		st_pes_bad++;
		e->n.pes_bad++;
		if (debug)
			bad_tell(e, s, p, hdr, q, orig, len);
	}
}

/* decrypt what has gathered for one parity, with the register in force */
static void flush(struct engine *e, struct slot *s, int p)
{
	int i, n = e->cnt[p];
	u64 t;

	e->cnt[p] = 0;
	if (!n)
		return;
	e->batch[p][n].data = NULL;
	e->batch[p][n].len = 0;
	/* debug: keep the pes starts as they came, to try other words on a bad one */
	if (debug && !e->orig)
		e->orig = kmalloc(BATCH_MAX * 184, GFP_KERNEL);
	if (debug && e->orig)
		for (i = 0; i < n; i++)
			if (e->hdr[p][i][1] & 0x40)
				memcpy(e->orig + i * 184, e->batch[p][i].data, e->batch[p][i].len);
	t = ktime_get_ns();
	dmxcsa_decrypt(e->ps[p].key, e->batch[p], 184, pbuf);
	cost_ns[COST_CSA] += ktime_get_ns() - t;
	cost_batches++;
	cost_lanes += n;
	s->pkts_done += n;
	st_descrambled += n;
	e->n.descrambled += n;

	for (i = 0; i < n; i++) {
		struct memo *m = memo ? memo_at(e->memo_ref[p][i]) : NULL;

		if (m) {
			memcpy(m->out, e->batch[p][i].data, m->len);
			m->ready = true;
		}
		pes_judge(e, s, p, e->hdr[p][i], e->batch[p][i].data,
			  debug && e->orig ? e->orig + i * 184 : NULL, e->batch[p][i].len);
	}
}

static void take_waiting(struct engine *e, int parity);

static void enter_period(struct engine *e, int parity)
{
	struct parity_state *st = &e->ps[parity];
	u64 now = out_now(e);
	int left = e->cur_parity;

	/* the period ending went out without a word that opens it */
	e->after_dark = e->periods && e->ps[e->cur_parity].run_dead;
	e->cur_parity = parity;
	if (e->lead_kept != parity)
		e->lead_kept = -1;
	/* a word that came while the last period of this parity was still coming
	 * out waited for this one: it takes over now, before the period's first
	 * packet is descrambled, not once the probe has found the old word dead.
	 * Not when the period left had only just begun: that is the parity
	 * flapping back at a boundary, stragglers of the old period, and the
	 * probe decides as before */
	if (left < 0 || !e->ps[left].period_start_ns ||
	    (s64)(now - e->ps[left].period_start_ns) >= (s64)PERIOD_MIN_MS * NSEC_PER_MSEC) {
		if (debug && st->has_waiting)
			say("%s: %s cw that waited takes over as its period starts",
			    e->dec ? "decoder" : "reader", parity ? "odd" : "even");
		take_waiting(e, parity);
	} else if (debug && st->has_waiting) {
		say("%s: parity flapped back to %s, the waiting word is left",
		    e->dec ? "decoder" : "reader", parity ? "odd" : "even");
	}
	st->period_start_ns = now;
	st->used = st->live;
	/* waited for: the delay fell short by as much as if it had not been */
	st->word_late_ns = e->held_word_ns;
	e->held_word_ns = 0;
	e->pass = e->held = false;
	st->opened = false;
	st->probe_armed = true;
	st->probe_retry = false;
	st->run_dead = false;
	st->reported = false;
	st->probe_tries = 0;
	e->periods++;
}

static void take_waiting(struct engine *e, int parity)
{
	struct parity_state *st = &e->ps[parity];
	struct dvbcsa_bs_key_s *spare;

	if (!st->has_waiting)
		return;
	/* the schedules are swapped, not recomputed */
	spare = st->key;
	st->key = st->waiting;
	st->waiting = spare;
	memcpy(st->cw_prev, st->cw, 8);
	st->mode_prev = st->mode;
	st->has_prev = st->live;
	st->cw_ns = st->arrived_ns = st->cw_waiting_ns;
	st->used = e->cur_parity == parity;
	memcpy(st->cw, st->cw_waiting, 8);
	st->mode = st->mode_waiting;
	st->has_waiting = false;
	st->live = true;
}

/*
 * The table is not signalled, so a service's first pes start tries both. The
 * right one turns it into a pes start code, the wrong one into noise.
 */
static void find_table(struct engine *e, struct slot *s, const u8 *pkt, int off, int parity)
{
	unsigned long flags;
	unsigned int i;

	for (i = 0; i < N_ECM_MODES; i++) {
		u8 mode = ecm_modes[(s->probe_next + i) % N_ECM_MODES];

		dmxcsa_key_set_ecm(mode, e->ps[parity].cw, e->scratch);
		st_probes++;
		if (!probe_key(e->scratch, pkt, off))
			continue;

		spin_lock_irqsave(&slotlock, flags);
		s->ecm_mode = mode;
		s->mode_known = true;
		s->probe_next = (s->probe_next + i) % N_ECM_MODES;
		spin_unlock_irqrestore(&slotlock, flags);
		retable(e, mode);
		say("key table found: ecm_mode=0x%02X (after %u attempt%s)",
		    mode, i + 1, i ? "s" : "");
		return;
	}
	if (debug)
		say("no key table opens pid %04X yet", ts_pid(pkt));
}

/* the register in force has to prove itself on the first judgable payload of
 * a period: a word that does not open it is on its way or unusable */
static void probe_period_key(struct engine *e, struct slot *s, int parity,
			     const u8 *pkt, int off)
{
	struct parity_state *st = &e->ps[parity];
	u16 pid = ts_pid(pkt);
	const char *name = parity ? "odd" : "even";
	int late = 0;
	bool bad = false, catching_up = e->after_dark;

	if (!st->probe_armed || !st->live)
		return;

	if (st->probe_tries >= PROBE_LIMIT) {
		/* nothing here can judge the word, so let the period run on it */
		st->probe_armed = false;
		st->probe_retry = false;
		return;
	}
	st->probe_tries++;

	if (probe_key(st->key, pkt, off)) {
		note_pes_pid(e, pid);

		/* it had gone without a word that opens it, and that is what
		 * the delay is short of: up to when the word came in. The first
		 * word after a dark period ends an outage of its source, so how
		 * late it came says nothing about the delay */
		if (st->run_dead || st->word_late_ns) {
			u64 at = st->word_late_ns ? st->word_late_ns : ktime_get_ns();

			late = at > st->period_start_ns
				? (int)div_u64(at - st->period_start_ns, NSEC_PER_MSEC) : 0;
			/* the path raises at once, not at the next period: the
			 * late word has broken the picture already, so the gap of
			 * the raise falls into that outage instead of a second one */
			if (late > e->late_ms && !catching_up) {
				e->late_ms = late;
				e->late_parity = parity;
			}
			st->run_dead = false;
			st->word_late_ns = 0;
			/* a word that was waited for but came before the period
			 * began was in time after all: its lead counts */
			if (e->lead_kept != parity && at > st->period_start_ns) {
				WRITE_ONCE(e->lead_ms, -late);
				WRITE_ONCE(e->has_lead, true);
			} else if (e->lead_kept != parity && at >= e->born_ns) {
				WRITE_ONCE(e->lead_ms, (int)div_u64(st->period_start_ns - at,
								    NSEC_PER_MSEC));
				WRITE_ONCE(e->has_lead, true);
			}
		} else if (e->lead_kept != parity && st->arrived_ns >= e->born_ns) {
			/* in time: what it had to spare, by the same clock; a word
			 * from before the path was set up tells nothing */
			WRITE_ONCE(e->lead_ms, (int)div_s64((s64)(st->period_start_ns - st->arrived_ns),
							    NSEC_PER_MSEC));
			WRITE_ONCE(e->has_lead, true);
		}
		e->lead_kept = -1;
		st->opened = true;
		st->miss_pending = false;
		memcpy(st->cw_judged, st->cw, 8);
		st->probe_armed = false;
		st->probe_retry = false;
		/* after a dark period the decoder has lost its time line */
		if (e->after_dark || e->skipped) {
			e->after_dark = e->skipped = false;
			dmxcsa_resync(slot_dmx(s));
		}
	} else if (!known_pes_pid(e, pid)) {
		/* no payload of this pid ever opened, so the miss says nothing */
	} else if (!st->probe_retry) {
		/* one miss can be the payload, judge on the second */
		st->probe_retry = true;
	} else if (st->has_waiting) {
		/* the register is past this period; what was collected belongs
		 * to the one before and goes out with it */
		flush(e, s, parity);
		take_waiting(e, parity);
		st->probe_retry = false;
	} else {
		/* no word opens this period; its packets still go out */
		st->run_dead = true;
		st->probe_retry = false;
		if (!st->reported) {
			st->reported = true;
			/* another word than the last means unusable, the same
			 * means none came */
			if (memcmp(st->cw_judged, st->cw, 8))
				bad = true;
			else
				st->miss_pending = true;
			if (bad)
				dmxcsa_badcw(e, st->cw);
		}
	}

	if (late > 0 && catching_up)
		say("%s: %s cw arrived %d ms into its period, the first after a dark one: not counted",
		    e->dec ? "decoder" : "reader", name, late);
	else if (late > 0)
		say("%s: %s cw arrived %d ms into its period", e->dec ? "decoder" : "reader", name, late);
	if (bad && dmxcsa_main_slot(s))
		dmxcsa_event(DMXCSA_EV_BADCW, slot_dmx(s));
	if (bad && (++e->bad_reports <= 20 || !(e->bad_reports % 100)))
		say("%s cw does not open this period, pid %04X", name, pid);
}

/* the parity of a packet that is the slot's to descramble, -1 for any other */
static int pkt_parity(const struct slot *s, const u8 *pkt)
{
	int sc = pkt[3] >> 6;

	if (pkt[0] != 0x47 || sc < 2 || (pkt[1] & 0x80) || !slot_has_pid(s, ts_pid(pkt)))
		return -1;
	return sc == 2 ? 0 : 1;
}

/*
 * The pids do not turn at the same instant, so packets of both periods come
 * mixed around a boundary, and each needs the word of its own. The first one
 * of the new period is told from a straggler of the one before last by how
 * long the period coming out has lasted. Waiting holds everything from there
 * on in its order: the stragglers of the old period come after it and are
 * opened by the old word, which stays in force as long as that period counts
 * as the running one.
 *
 * Only a period no word of its own came for is waited for, and only after one
 * that did open: a word that came and does not open it is as good as it gets,
 * and a source that is out is not waited for period after period.
 */
size_t engine_gate(struct engine *e, const u8 *data, size_t len, u64 due_ns)
{
	struct slot *s = &slots[e->slot];
	struct parity_state *left, *st;
	bool older;
	size_t i;

	if (!s->used || s->algo != ALGO_CSA_ALT)
		return len;
	e->due_ns = due_ns;
	take_words(e, s);
	if (e->cur_parity < 0 || e->pass || due_ns <= e->pass_ns)
		return len;
	left = &e->ps[e->cur_parity];
	st = &e->ps[e->cur_parity ^ 1];
	if (!left->opened)
		return len;
	/* the first period began before this path did, nobody knows when: it is
	 * not told by its length, the packets ahead tell stragglers there */
	if (e->periods > 1 &&
	    (s64)(due_ns - left->period_start_ns) < (s64)PERIOD_MIN_MS * NSEC_PER_MSEC)
		return len;
	/* a path that starts takes both words over: one set a good while before
	 * the word in force was for the period before that */
	older = (s64)(left->arrived_ns - st->arrived_ns) > (s64)PERIOD_MIN_MS * NSEC_PER_MSEC;

	for (i = 0; i + TS_LEN <= len; i += TS_LEN) {
		if (pkt_parity(s, data + i) != (e->cur_parity ^ 1))
			continue;
		if (st->has_waiting)
			take_waiting(e, e->cur_parity ^ 1);
		if (!st->live || st->used || older) {
			e->held = true;
			return i;
		}
		if (e->held)
			e->held_word_ns = st->arrived_ns;
		e->held = false;
		return len;
	}
	return len;
}

bool engine_open(const struct engine *e)
{
	return e->cur_parity >= 0 && e->ps[e->cur_parity].opened;
}

bool engine_look(struct engine *e, struct look *k, const u8 *pkt)
{
	const struct slot *s = &slots[e->slot];
	const struct parity_state *st;
	int parity = pkt_parity(s, pkt), off;

	if (parity < 0 || e->cur_parity < 0)
		return false;
	if (parity == e->cur_parity) {
		k->run = 0;
		return false;
	}
	if (++k->run >= PERIOD_MIN_PACKETS)
		k->turned = true;
	st = &e->ps[parity];
	off = payload_offset(pkt);
	if (st->live && k->misses < 2 && (pkt[1] & 0x40) && (pkt[3] & 0x10) && off < TS_LEN &&
	    known_pes_pid(e, ts_pid(pkt))) {
		if (probe_key(st->key, pkt, off))
			return true;
		k->misses++;
	}
	k->done = k->turned && (!st->live || k->misses >= 2);
	return false;
}

void engine_pass(struct engine *e, u64 until_ns)
{
	if (until_ns)
		e->pass_ns = until_ns;
	else
		e->pass = true;
	e->held = false;
}

u64 engine_waited(const struct engine *e, int *parity)
{
	*parity = e->cur_parity ^ 1;
	return e->cur_parity < 0 ? 0 : e->held_word_ns;
}

void engine_skip(struct engine *e, u64 due_ns)
{
	bool dark = !e->held_word_ns;

	if (e->cur_parity < 0)
		return;
	/* entered by hand, so that a word still to come is measured against
	 * where the period began, not against where the stream goes on */
	e->due_ns = due_ns;
	enter_period(e, e->cur_parity ^ 1);
	e->ps[e->cur_parity].run_dead = dark;
	e->skipped = true;
}

/* ns spent descrambling in a reader's own context, outside our threads */
u64 st_foreign_ns;

static void engine_run(struct engine *e, u8 *data, size_t len, bool keep_unopened);

/* A reader such as enigma2's own tap of the picture descrambles in its read,
 * on its own time: that is counted here, for the load line. */
void engine_descramble(struct engine *e, u8 *data, size_t len, bool keep_unopened)
{
	u64 t;

	if (current->flags & PF_KTHREAD) {
		engine_run(e, data, len, keep_unopened);
		return;
	}
	t = ktime_get_ns();
	engine_run(e, data, len, keep_unopened);
	st_foreign_ns += ktime_get_ns() - t;
}

static void engine_run(struct engine *e, u8 *data, size_t len, bool keep_unopened)
{
	struct slot *s = &slots[e->slot];
	size_t i;

	if (!s->used || s->algo != ALGO_CSA_ALT)
		return;
	e->dec = keep_unopened;
	take_words(e, s);

	for (i = 0; i + TS_LEN <= len; i += TS_LEN) {
		u8 *pkt = data + i;
		struct parity_state *st;
		int sc, parity, off;
		bool full;

		if (pkt[0] != 0x47)
			continue;
		sc = pkt[3] >> 6;
		if (sc < 2)			/* clear or reserved */
			continue;
		if (!slot_has_pid(s, ts_pid(pkt)))
			continue;		/* another service's */
		parity = sc == 2 ? 0 : 1;
		st = &e->ps[parity];
		off = payload_offset(pkt);
		/* some carry the marking and no payload: nothing to descramble,
		 * counted they would pass for packets that did not open */
		full = (pkt[3] & 0x10) && off < TS_LEN;
		if (full) {
			st_scrambled++;
			e->n.scrambled++;
			s->pkts_in++;
		}

		/* the pids do not turn at the same instant, so the parity flaps at
		 * a boundary; a real period fills the stream with its parity at
		 * once, the stragglers arrive singly */
		if (parity != e->cur_parity) {
			if (parity != e->turning) {
				e->turning = parity;
				e->turn_count = 0;
			}
			/* the packets of the new parity gathered while it turned are
			 * the new period's own: they go out with its word */
			if (++e->turn_count >= PERIOD_MIN_PACKETS)
				enter_period(e, parity);
		} else {
			e->turn_count = 0;
		}

		/* payload start, payload present, not damaged in transit, and of
		 * the period that counts as running */
		if (parity == e->cur_parity && (pkt[1] & 0x40) && (pkt[3] & 0x10) &&
		    !(pkt[1] & 0x80) && off < TS_LEN && st->live) {
			if (!s->mode_known)
				find_table(e, s, pkt, off, parity);
			if (st->probe_armed)
				probe_period_key(e, s, parity, pkt, off);
		}

		if (!(pkt[3] & 0x10)) {
			/* adaptation field only, nothing to descramble */
			clear_tsc(pkt);
		} else if (!st->live || st->run_dead) {
			/* nothing opens this period; the marking is what lets the
			 * decoder skip it, blanking is for a file */
			if (full) {
				st_nokey++;
				e->n.nokey++;
			}
			if (!keep_unopened)
				discard_payload(pkt);
		} else if (off >= TS_LEN) {
			discard_payload(pkt);
		} else {
			clear_tsc(pkt);
			if (memo_on(e) && memo_take(st, pkt + off, TS_LEN - off)) {
				st_memo_hit++;
				s->pkts_done++;
				st_descrambled++;
				e->n.descrambled++;
				pes_judge(e, s, parity, pkt, pkt + off, NULL, 0);
				continue;
			}
			e->memo_ref[parity][e->cnt[parity]] = 0;
			if (memo_on(e)) {
				st_memo_miss++;
				e->memo_ref[parity][e->cnt[parity]] =
					memo_keep(st, pkt + off, TS_LEN - off);
			}
			e->hdr[parity][e->cnt[parity]] = pkt;
			e->batch[parity][e->cnt[parity]].data = pkt + off;
			e->batch[parity][e->cnt[parity]].len = TS_LEN - off;
			/* no more than the bitslice word has lanes: the packet
			 * buffer is sized by it */
			if (++e->cnt[parity] == min_t(unsigned int, BATCH_MAX,
						      dvbcsa_bs_batch_size())) {
				flush(e, s, parity);
				/* a kernel without preemption runs nothing else
				 * on this cpu until we yield, not the driver
				 * either: a batch at a time */
				cond_resched();
			}
		}
	}

	flush(e, s, 0);
	flush(e, s, 1);
}
