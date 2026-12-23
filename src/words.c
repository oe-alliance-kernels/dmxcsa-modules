// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The control words as the ca client writes them, the same for every
 * backend: taking a new one in, counting those that carry the csa checksum,
 * and the test_cw parameter that holds a word back or forges it. The backend
 * finds the slot and keeps out the words that change nothing; from there on
 * a word goes through cw_new().
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/string.h>

#include "dmxcsa.h"
#include "params.h"
#include "status.h"
#include "words.h"

u64 st_cw[2], st_cw_halves, st_cw_sum;

/*
 * A softcam that checks the csa checksum of a word rewrites byte 3 and 7 to
 * it when they differ. Csa-alt words carry none, so a word bent that way no
 * longer opens anything - and most halves passing the check shows it.
 */
void cw_sum_count(const u8 *cw)
{
	int h;

	for (h = 0; h < 8; h += 4) {
		if (!(cw[h] | cw[h + 1] | cw[h + 2] | cw[h + 3]))
			continue;
		st_cw_halves++;
		if (((cw[h] + cw[h + 1] + cw[h + 2]) & 0xff) == cw[h + 3])
			st_cw_sum++;
	}
}

/* by chance about one half in 256 passes; a quarter is the softcam */
bool cw_bent(void)
{
	return st_cw_halves >= 8 && st_cw_sum * 4 >= st_cw_halves;
}

/* under slotlock */
static void cw_store(struct slot *s, int p, const u8 *cw)
{
	memcpy(s->cw[p], cw, 8);
	s->have_cw[p] = true;
	s->cw_gen[p]++;
	s->cw_jif[p] = jiffies;
	s->cw_ns[p] = ktime_get_ns();
	st_cw[p]++;
}

/* ------------------------------------------------------------- test_cw */

/*
 * For trying out what late and wrong words do, with the next new csa-alt
 * word: a number holds it back that many ms, as a slow card or server
 * delivers it, at most as long as the delay can grow - the delay grows,
 * and where it cannot any more (fixed, or at its ceiling) that is told;
 * "bad" forges it (BA D0 ...), and it stands until the next word of its
 * parity. echo 3000 > /sys/module/dmxcsa/parameters/test_cw
 * "@demuxN" after either takes only a word of the service on that node, as
 * outputs names it: echo bad@demux2 > ...
 *
 * Which word the next period needs is not known when one comes: some ca
 * clients write both anew with every ecm, the one not due next again before
 * its period, and some ecms bring the word for the period after next. So
 * every new word of the slot is held or forged until one has come late or
 * been turned down, else the test may hit a word that is never used.
 */
static int test_hold_ms;	/* armed: hold the next word this long */
static bool test_bad;		/* armed: forge the next word */
static int test_node = -1;	/* armed for the service on this node, -1 any */
#define HOLD_MAX	4	/* words, should none of them come late */
static struct {
	int left;		/* words still to hold, 0 = off */
	int ms;
	bool par[2];		/* which words are held */
	int node, index;
	u32 epoch;
	u8 cw[2][8];
	unsigned long due[2];
} held;
#define FORGE_MAX	4	/* words, should none of them be judged */
static struct {
	int left;		/* words still to forge, 0 = off */
	int node, index;
	u32 epoch;
} forging;

static int test_cw_set(const char *val, const struct kernel_param *kp)
{
	char buf[24], *s, *at;
	int ms = 0, node = -1;
	bool bad;

	strlcpy(buf, val, sizeof(buf));
	s = strim(buf);
	at = strchr(s, '@');
	if (at) {
		*at++ = '\0';
		if (strncmp(at, "demux", 5) || kstrtoint(at + 5, 10, &node) ||
		    !dmxcsa_test_node(node))
			return -EINVAL;
	}
	bad = !strcmp(s, "bad");
	if (!bad && (kstrtoint(s, 10, &ms) || ms < 100 || ms > MAX_DELAY_MS))
		return -EINVAL;
	WRITE_ONCE(test_node, node);
	if (bad)
		WRITE_ONCE(test_bad, true);
	else
		WRITE_ONCE(test_hold_ms, ms);
	return 0;
}

static int test_cw_get(char *buf, const struct kernel_param *kp)
{
	int len = 0, node = READ_ONCE(test_node);

	if (READ_ONCE(test_bad))
		len = sprintf(buf, "bad");
	else if (READ_ONCE(test_hold_ms))
		len = sprintf(buf, "%d", test_hold_ms);
	if (len && node >= 0)
		len += sprintf(buf + len, "@demux%d", node);
	return len + sprintf(buf + len, "\n");
}

static const struct kernel_param_ops test_cw_ops = {
	.set = test_cw_set,
	.get = test_cw_get,
};
module_param_cb(test_cw, &test_cw_ops, NULL, 0644);
MODULE_PARM_DESC(test_cw, "testing only");

/* under slotlock: the armed test is for this slot's service */
static bool test_for(const struct slot *s)
{
	int node = READ_ONCE(test_node);

	return s->algo == ALGO_CSA_ALT && s->pkts_in && (node < 0 || slot_dmx(s) == node);
}

/* the same service in the same slot as when the test began */
static bool test_same(const struct slot *s, int node, int index, u32 epoch)
{
	return node == s->node && index == s->index && epoch == s->epoch;
}

/* under slotlock; the word is new */
static void fake_word(const struct slot *s, int p, u8 *cw)
{
	if (forging.left && !test_same(s, forging.node, forging.index, forging.epoch))
		WRITE_ONCE(forging.left, 0);
	if (!forging.left) {
		if (!READ_ONCE(test_bad) || !test_for(s))
			return;
		WRITE_ONCE(test_bad, false);
		forging.node = s->node;
		forging.index = s->index;
		forging.epoch = s->epoch;
		WRITE_ONCE(forging.left, FORGE_MAX);
	}
	WRITE_ONCE(forging.left, forging.left - 1);
	cw[0] = 0xba;
	cw[1] = 0xd0;
	say("%s cw forged for testing", p ? "odd" : "even");
}

/* under slotlock; the word is new. True when it is kept back for now. */
static bool hold_word(const struct slot *s, int p, const u8 *cw)
{
	bool same = test_same(s, held.node, held.index, held.epoch);

	if (held.par[p] && same) {
		if (!memcmp(held.cw[p], cw, 8))
			return true;
		/* the one held never goes out */
		held.par[p] = false;
		say("%s cw held back for testing was overtaken by the next one",
		    p ? "odd" : "even");
	}
	if (held.left && !same)
		WRITE_ONCE(held.left, 0);
	if (!held.left) {
		int ms = READ_ONCE(test_hold_ms);

		/* only a slot that descrambles: the ca client writes the same
		 * word to every slot of a service, idle ones included */
		if (!ms || !test_for(s))
			return false;
		WRITE_ONCE(test_hold_ms, 0);
		held.node = s->node;
		held.index = s->index;
		held.epoch = s->epoch;
		held.ms = ms;
		WRITE_ONCE(held.left, HOLD_MAX);
	}
	WRITE_ONCE(held.left, held.left - 1);
	memcpy(held.cw[p], cw, 8);
	held.due[p] = jiffies + msecs_to_jiffies(held.ms);
	WRITE_ONCE(held.par[p], true);
	say("%s cw held back %d ms for testing", p ? "odd" : "even", held.ms);
	return true;
}

void cw_new(struct slot *s, int p, u8 *cw)
{
	fake_word(s, p, cw);
	if (!hold_word(s, p, cw))
		cw_store(s, p, cw);
}

void test_cw_tell(void)
{
	unsigned long flags;
	int p, i;

	if (!READ_ONCE(held.par[0]) && !READ_ONCE(held.par[1]))
		return;
	spin_lock_irqsave(&slotlock, flags);
	for (p = 0; p < 2; p++) {
		if (!held.par[p] || time_before(jiffies, held.due[p]))
			continue;
		held.par[p] = false;
		for (i = 0; i < MAX_SLOTS; i++)
			if (slots[i].used && test_same(&slots[i], held.node, held.index,
						       held.epoch))
				cw_store(&slots[i], p, held.cw[p]);
	}
	spin_unlock_irqrestore(&slotlock, flags);
}

void test_cw_late(int node)
{
	if (READ_ONCE(held.left) && held.node - ca_off == node)
		WRITE_ONCE(held.left, 0);
}

/* a new word that does not open its period. From the engine, under the lock. */
void dmxcsa_badcw(const struct engine *e, const u8 *cw)
{
	struct dmxcsa_who w;

	/* a forged word was judged: the test has done its work */
	if (cw[0] == 0xba && cw[1] == 0xd0)
		WRITE_ONCE(forging.left, 0);
	dmxcsa_who(&w, dmxcsa_eng_node(e));
	dmxcsa_note_bad(&w, cw);
}

/* ---------------------------------------------------------------- pmt */

void pmt_ca(const u8 *d, int len, u32 *ca, int *n)
{
	int pos = 0, i;

	while (pos + 2 <= len && pos + 2 + d[pos + 1] <= len) {
		if (d[pos] == 0x09 && d[pos + 1] >= 4) {
			u32 v = (u32)d[pos + 2] << 24 | (u32)d[pos + 3] << 16 |
				(d[pos + 4] & 0x1f) << 8 | d[pos + 5];

			for (i = 0; i < *n && ca[i] != v; i++)
				;
			if (i == *n && *n < PMT_CAS)
				ca[(*n)++] = v;
		}
		pos += 2 + d[pos + 1];
	}
}
