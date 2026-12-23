// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The PTI of the STMicroelectronics SH4 boxes.
 *
 * Its transport controller runs plain csa over every pid its driver has
 * linked to a descrambler, and the driver links a pid again whenever a feed
 * starts on it, whatever the ca device was told. A csa-alt pid would reach us
 * wrecked. So the pids of a csa-alt service are taken off their descrambler in
 * the controller's own slot table, and a check each tick takes them off again
 * once the driver has linked them back.
 *
 * Only the descrambler pointer of a slot is ever written: the other fields
 * are the controller's, and wrong bits there halt it. Its memory only takes
 * whole words, so the pointer goes in with the word it shares.
 *
 * Two families of controller code are known, told apart by the driver's
 * pti_slot_get_state(), which loads the address of tc_params and indexes the
 * slot table at tc_params[6]:
 *
 * - a18 (ufs910, stx7100): slots of 20 bytes. Taken off, a pid comes through
 *   as it was sent, scrambling bits and all.
 *
 * - secure lite 2 (spark, ufs912, ufs913, atevio7500, hs7810a, hs7110 and the
 *   other stx7105/7111): slots of 24 bytes. The controller clears the
 *   scrambling bits of every packet, taken off or not, so the parity is lost
 *   on the way. Its code can also copy a slot's packets into a record buffer,
 *   as they came in and with the bits still set, and the driver never uses
 *   that: each csa-alt slot is given a buffer of ours, on a dma entry the
 *   driver left free. A look at it every tick finds each turn to the packet,
 *   and the bytes of the turn's first packet are what the stream is searched
 *   for: from that packet on the pid is marked with the new parity.
 *
 * A driver without either code is left alone, and it descrambles csa-alt pids
 * as before.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/irqflags.h>
#include <linux/math64.h>
#include <linux/spinlock.h>
#include <linux/dma-mapping.h>
#include <asm/io.h>

#include "dmxcsa.h"

#define PTI_SYM		"pti_hal_descrambler_unlink"
#define MAX_PTI_SLOTS	256
#define NO_DESCRAMBLER	0xf000
#define TC_SIGNAL_DISABLE 0x1
#define DMA_ENTRY	32		/* a dma's config, secure lite 2 */
#define TURNS		16		/* turns kept for the stream to reach */
#define NOW_PIDS	16
#define REC_RINGS	16		/* a pid each, two services with all their pids */
#define REC_PKTS	348		/* 64 kb, about 30 ms of a busy pid */
#define REC_SIZE	(REC_PKTS * TS_LEN)
#define REC_ORDER	4
#define REC_ENABLE	0x0100		/* the slot's record buffer mode */
#define NO_REC		0xff
#define FP_LEN		20		/* bytes 1..20 of a packet */
#define RECENT		(4 * HZ)	/* how far the stream may run behind */
#define OVERDUE		(HZ / 2)	/* a turn not found by then is taken as passed */

enum { FAM_NONE, FAM_A18, FAM_SL2 };
static const char *const fam_name[] = { "", "a18", "secure lite 2" };

static void *pti_ref;		/* holds the driver loaded */
static int family;
static u32 *tcp;		/* tc_params */
static u8 *table;		/* the slot table, in the controller's memory */
static int entry;		/* bytes per slot */
static int nslots;
static struct timer_list tick;
static bool stopping;

/* where each slot pointed before it was taken off, 0 = untouched */
static u16 saved_ptr[MAX_PTI_SLOTS];
static u16 saved_pid[MAX_PTI_SLOTS];
static int nsaved;

static u64 st_off, st_back, st_ticks, st_ns;

/* ---------------------------------------------- following the parity (sl2) */

/* the slots of csa-alt pids, as the last scan saw them */
static bool watched[MAX_PTI_SLOTS];
static u16 watched_pid[MAX_PTI_SLOTS];
static s8 last_par[MAX_PTI_SLOTS];	/* -1: none seen yet */
static s8 slot_rec[MAX_PTI_SLOTS];	/* its record ring, -1 none */

/* the record buffers, each on a dma entry of its own */
struct rec_ring {
	u8 *buf;
	u32 phys;
	int dma;
	int slot;		/* -1: free */
	u32 rd;
};
static struct rec_ring rings[REC_RINGS];
static int nrings, ndma;

struct turn {
	u32 seq;		/* 0 = none */
	u16 pid;
	u8 parity;		/* from the packet in fp on */
	unsigned long at;	/* jiffies */
	u8 fp[FP_LEN];		/* the scrambling bits clear */
};

static DEFINE_SPINLOCK(turnlock);
static struct turn turns[TURNS];
static u32 turn_seq = 1;
/* per pid, the parity in force at the controller */
static u16 now_pid[NOW_PIDS];
static s8 now_par[NOW_PIDS];
static int n_now;

static u64 st_rec, st_no_ring, st_found, st_skipped, st_overdue, st_rec_bad, st_rec_full;

/* the slot count, when the table looks as it should */
static int table_slots(const u32 *tc, int ent)
{
	unsigned long base = tc[2], start = tc[6], next = tc[7];
	int n;

	if (start <= base || next <= start || start - base >= 0x10000 ||
	    (next - start) % ent)
		return 0;
	n = (next - start) / ent;
	/* the driver keeps as many index entries as slots */
	if (n > MAX_PTI_SLOTS || n != ((const u16 *)tc)[47])
		return 0;
	return n;
}

/*
 * tc_params from the driver's code: of the addresses its pc relative loads
 * take (mov.l @(disp,pc),rn), the one with a slot table behind it. The
 * entry size tells the family. NULL when the driver is not one we know.
 */
static u32 *find_tc_params(struct module *mod, int *fam)
{
	u8 *core = mod->module_core;
	u8 *text_end = core + mod->core_text_size;
	u8 *p;

	for (p = core; p + 2 <= text_end; p += 2) {
		u8 *lit;
		u32 *tc;

		if ((p[1] & 0xf0) != 0xd0)
			continue;
		lit = (u8 *)(((unsigned long)p & ~3UL) + 4 + p[0] * 4);
		if (lit + 4 > text_end)
			continue;
		tc = *(u32 **)lit;
		if ((u8 *)tc < core || (u8 *)(tc + 26) > core + mod->core_size ||
		    ((unsigned long)tc & 3))
			continue;
		if (table_slots(tc, 24)) {
			*fam = FAM_SL2;
			return tc;
		}
		if (table_slots(tc, 20)) {
			*fam = FAM_A18;
			return tc;
		}
	}
	return NULL;
}

static bool listed(u16 pid, const u16 *pids, int n)
{
	int i;

	for (i = 0; i < n; i++)
		if (pids[i] == pid)
			return true;
	return false;
}

static volatile u32 *dma_entry(int dma)
{
	return (volatile u32 *)((u8 *)tcp[7] + dma * DMA_ENTRY);
}

/* a record ring for slot i, and the slot set to copy into it; again when the
 * driver has set the slot up anew */
static void rec_on(int i)
{
	volatile u32 *e = (volatile u32 *)(table + i * entry);
	volatile u32 *d;
	struct rec_ring *r;
	unsigned long flags;
	int k = slot_rec[i];

	if (k < 0) {
		if ((e[2] & 0xff) >= ndma)
			return;		/* no dma of its own yet */
		for (k = 0; k < nrings && rings[k].slot >= 0; k++)
			;
		if (k == nrings) {
			st_no_ring++;	/* all taken: the pid goes unmarked */
			return;
		}
		r = &rings[k];
		d = dma_entry(r->dma);
		d[0] = r->phys;
		d[1] = r->phys + REC_SIZE - 16;
		d[2] = r->phys;
		d[3] = r->phys;
		d[4] = r->phys;
		d[5] = 0;
		/* as the slot's own dma, but never a signal to the driver */
		d[6] = dma_entry(e[2] & 0xff)[6] | TC_SIGNAL_DISABLE;
		r->rd = r->phys;
		r->slot = i;
		slot_rec[i] = k;
	}
	r = &rings[k];
	local_irq_save(flags);
	if (((e[2] >> 8) & 0xff) != r->dma || !(e[4] & (u32)REC_ENABLE << 16)) {
		e[2] = (e[2] & ~0xff00) | r->dma << 8;
		e[4] |= (u32)REC_ENABLE << 16;
	}
	local_irq_restore(flags);
}

static void rec_off(int i)
{
	volatile u32 *e = (volatile u32 *)(table + i * entry);
	struct rec_ring *r = &rings[slot_rec[i]];
	unsigned long flags;

	local_irq_save(flags);
	/* the driver may have set the slot up for another pid since */
	if (((e[2] >> 8) & 0xff) == r->dma) {
		e[2] |= NO_REC << 8;
		e[4] &= ~((u32)REC_ENABLE << 16);
	}
	local_irq_restore(flags);
	r->slot = -1;
	slot_rec[i] = -1;
}

/* takes the listed pids off their descrambler and gives back the others */
static void scan(const u16 *pids, int n)
{
	unsigned long flags;
	int i;

	for (i = 0; i < nslots; i++) {
		volatile u32 *e = (volatile u32 *)(table + i * entry);
		bool want;
		u32 w1;
		u16 pid;

		/* the driver runs on this cpu as well: nothing in between */
		local_irq_save(flags);
		w1 = e[1];
		pid = e[3] >> 16;
		if (saved_ptr[i] && (!(w1 & 0xffff) || saved_pid[i] != pid)) {
			/* freed or given to another pid since */
			saved_ptr[i] = 0;
			nsaved--;
		}
		want = (w1 & 0xffff) && listed(pid, pids, n);
		if (want) {
			if ((w1 >> 16) != NO_DESCRAMBLER) {
				if (!saved_ptr[i])
					nsaved++;
				saved_ptr[i] = w1 >> 16;
				saved_pid[i] = pid;
				e[1] = (w1 & 0xffff) | (u32)NO_DESCRAMBLER << 16;
				st_off++;
			}
		} else if (saved_ptr[i]) {
			if ((w1 >> 16) == NO_DESCRAMBLER) {
				e[1] = (w1 & 0xffff) | (u32)saved_ptr[i] << 16;
				st_back++;
			}
			saved_ptr[i] = 0;
			nsaved--;
		}
		local_irq_restore(flags);

		if (slot_rec[i] >= 0 && (!want || watched_pid[i] != pid))
			rec_off(i);
		if (want && (!watched[i] || watched_pid[i] != pid)) {
			watched_pid[i] = pid;
			last_par[i] = -1;
		}
		watched[i] = want;
		if (want && family == FAM_SL2)
			rec_on(i);
	}
}

static void set_now(u16 pid, int parity)
{
	unsigned long flags;
	int k;

	spin_lock_irqsave(&turnlock, flags);
	for (k = 0; k < n_now && now_pid[k] != pid; k++)
		;
	if (k == n_now) {
		if (n_now == NOW_PIDS)
			k = n_now = 0;	/* stale pids of earlier services */
		now_pid[k] = pid;
		n_now++;
	}
	now_par[k] = parity;
	spin_unlock_irqrestore(&turnlock, flags);
}

static void add_turn(int i, int parity, const u8 *fp)
{
	unsigned long flags;
	struct turn *t;

	spin_lock_irqsave(&turnlock, flags);
	t = &turns[turn_seq % TURNS];
	t->seq = turn_seq++;
	t->pid = watched_pid[i];
	t->parity = parity;
	t->at = jiffies;
	memcpy(t->fp, fp, FP_LEN);
	spin_unlock_irqrestore(&turnlock, flags);
	set_now(watched_pid[i], parity);
}

/*
 * The packets copied since the last look, scrambling bits and all. The copy
 * keeps every byte but the low one of the pid, which the controller writes
 * over; the pid is the slot's anyway.
 */
static void read_rec(struct rec_ring *r)
{
	volatile u32 *d = dma_entry(r->dma);
	int i = r->slot;
	u32 wr = d[2], top = r->phys + REC_SIZE - TS_LEN;
	u8 fp[FP_LEN];
	int par;

	if (wr < r->phys || wr > top + TS_LEN || (wr - r->phys) % TS_LEN)
		return;
	if (wr > top)
		wr = r->phys;	/* just past the end, about to wrap */
	if ((wr >= r->rd ? wr - r->rd : wr + REC_SIZE - r->rd) > REC_SIZE * 3 / 4)
		st_rec_full++;
	while (r->rd != wr) {
		u8 *p = r->buf + (r->rd - r->phys);

		/* the controller wrote it, not this cpu */
		dma_cache_sync(NULL, p, FP_LEN + 1, DMA_FROM_DEVICE);
		r->rd = r->rd >= top ? r->phys : r->rd + TS_LEN;
		if (p[0] != 0x47) {
			st_rec_bad++;
			continue;
		}
		if (!(p[3] & 0x80))
			continue;	/* clear */
		par = (p[3] >> 6) & 1;
		if (par == last_par[i])
			continue;
		if (last_par[i] < 0) {
			set_now(watched_pid[i], par);
		} else {
			memcpy(fp, p + 1, FP_LEN);
			fp[1] = watched_pid[i] & 0xff;
			fp[2] &= 0x3f;
			add_turn(i, par, fp);
			st_rec++;
		}
		last_par[i] = par;
	}
	d[3] = r->rd;
}

static void pti_tick(unsigned long data)
{
	ktime_t t0 = ktime_get();
	u16 pids[MAX_SLOTS * MAX_PIDS];
	unsigned long flags;
	int i, j, n = 0;

	spin_lock_irqsave(&slotlock, flags);
	for (i = 0; i < MAX_SLOTS; i++)
		if (slots[i].used && slots[i].hw_off)
			for (j = 0; j < slots[i].npid; j++)
				pids[n++] = slots[i].pid[j];
	spin_unlock_irqrestore(&slotlock, flags);

	if (n || nsaved) {
		scan(pids, n);
		if (family == FAM_SL2 && n) {
			for (i = 0; i < nrings; i++)
				if (rings[i].slot >= 0)
					read_rec(&rings[i]);
		}
		st_ticks++;
		st_ns += ktime_to_ns(ktime_sub(ktime_get(), t0));
	}
	if (!stopping)
		mod_timer(&tick, jiffies + 1);
}

/* ------------------------------------------------- marking the stream */

static bool fp_match(const u8 *pkt, const u8 *fp)
{
	return pkt[1] == fp[0] && pkt[2] == fp[1] && (pkt[3] & 0x3f) == fp[2] &&
	       !memcmp(pkt + 4, fp + 3, FP_LEN - 3);
}

void stm_pti_mark(struct stm_mark *m, u8 *data, size_t len)
{
	struct turn t[TURNS];
	u16 npid[NOW_PIDS];
	s8 npar[NOW_PIDS];
	unsigned long flags, lag = msecs_to_jiffies(m->lag_ms);
	int nt = 0, nn, k, x;
	u32 seq_now;
	size_t i;

	if (family != FAM_SL2)
		return;
	spin_lock_irqsave(&turnlock, flags);
	nn = n_now;
	seq_now = turn_seq;
	memcpy(npid, now_pid, sizeof(npid));
	memcpy(npar, now_par, sizeof(npar));
	for (k = 0; k < TURNS; k++)
		if (turns[k].seq)
			t[nt++] = turns[k];
	spin_unlock_irqrestore(&turnlock, flags);

	for (i = 0; nn && i + TS_LEN <= len; i += TS_LEN) {
		u8 *pkt = data + i;
		u32 best = 0;
		int found = -1;
		u16 pid;

		if (pkt[0] != 0x47 || (pkt[3] & 0xc0) || !(pkt[3] & 0x10))
			continue;
		pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
		for (x = 0; x < m->n && m->pid[x] != pid; x++)
			;
		if (x == m->n) {
			for (k = 0; k < nn && npid[k] != pid; k++)
				;
			if (k == nn)
				continue;	/* not a pid the controller strips */
			if (x == STM_MARK_PIDS)
				m->n = x = 0;	/* a new service, most likely */
			m->n++;
			m->pid[x] = pid;
			m->par[x] = npar[k];
			/* the stream runs behind the controller: a turn of the
			 * last seconds may still be ahead in it */
			m->next[x] = seq_now;
			for (k = 0; k < nt; k++)
				if (t[k].pid == pid && time_before(jiffies, t[k].at + RECENT) &&
				    t[k].seq < m->next[x])
					m->next[x] = t[k].seq;
		}

		/* a later turn found first means the ones before were missed */
		for (k = 0; k < nt; k++)
			if (t[k].pid == pid && t[k].seq >= m->next[x] &&
			    (!best || t[k].seq < best) && fp_match(pkt, t[k].fp)) {
				best = t[k].seq;
				found = k;
			}
		if (found >= 0) {
			for (k = 0; k < nt; k++)
				if (t[k].pid == pid && t[k].seq >= m->next[x] && t[k].seq < best)
					st_skipped++;
			st_found++;
		} else {
			/* its first packet never came by, lost in a gap: rather
			 * the new parity from about then than the old one for a
			 * whole period */
			for (k = 0; k < nt; k++)
				if (t[k].pid == pid && t[k].seq >= m->next[x] &&
				    (found < 0 || t[k].seq < t[found].seq) &&
				    time_after(jiffies, t[k].at + lag + OVERDUE))
					found = k;
			if (found >= 0)
				st_overdue++;
		}
		if (found >= 0) {
			m->par[x] = t[found].parity;
			m->next[x] = t[found].seq + 1;
		}
		pkt[3] |= (2 + m->par[x]) << 6;
	}
}

/* ------------------------------------------------- set up */

/* the rings, on dma entries the driver never set up, from the top down */
static void rec_init(void)
{
	int dma, k;

	ndma = ((const u16 *)tcp)[44];

	for (dma = ndma - 1; dma >= 0 && nrings < REC_RINGS; dma--) {
		volatile u32 *d = dma_entry(dma);
		struct rec_ring *r = &rings[nrings];
		unsigned long pages;

		for (k = 0; k < DMA_ENTRY / 4 && !d[k]; k++)
			;
		if (k < DMA_ENTRY / 4)
			continue;	/* the driver's */
		pages = __get_free_pages(GFP_KERNEL, REC_ORDER);
		if (!pages)
			break;
		r->buf = (u8 *)pages;
		memset(r->buf, 0, REC_SIZE);
		dma_cache_sync(NULL, r->buf, REC_SIZE, DMA_TO_DEVICE);
		r->phys = virt_to_phys(r->buf);
		r->dma = dma;
		r->slot = -1;
		nrings++;
	}
}

static void rec_free(void)
{
	int k, w;

	for (k = 0; k < nrings; k++) {
		for (w = 0; w < DMA_ENTRY / 4; w++)
			dma_entry(rings[k].dma)[w] = 0;
		free_pages((unsigned long)rings[k].buf, REC_ORDER);
	}
	nrings = 0;
}

int stm_pti_init(void)
{
	struct module *mod;
	u32 *tc = NULL;

	pti_ref = __symbol_get(PTI_SYM);
	if (!pti_ref)
		return -ENOENT;		/* no pti driver of that family */
	preempt_disable();
	mod = __module_text_address((unsigned long)pti_ref);
	if (mod)
		tc = find_tc_params(mod, &family);
	preempt_enable();
	if (tc) {
		entry = family == FAM_SL2 ? 24 : 20;
		nslots = table_slots(tc, entry);
	}
	if (!nslots) {
		pr_warn("dmxcsa: pti driver not known, it descrambles csa-alt pids as well\n");
		__symbol_put(PTI_SYM);
		pti_ref = NULL;
		family = FAM_NONE;
		return -ENODEV;
	}
	tcp = tc;
	table = (u8 *)tc[6];
	memset(slot_rec, -1, sizeof(slot_rec));
	if (family == FAM_SL2)
		rec_init();
	setup_timer(&tick, pti_tick, 0);
	mod_timer(&tick, jiffies + 1);
	pr_info("dmxcsa: pti slot table found (%s), %d slots\n", fam_name[family], nslots);
	return 0;
}

void stm_pti_exit(void)
{
	if (!pti_ref)
		return;
	stopping = true;
	del_timer_sync(&tick);
	scan(NULL, 0);			/* every slot back as the driver set it */
	rec_free();
	__symbol_put(PTI_SYM);
	pti_ref = NULL;
}

bool stm_pti_active(void)
{
	return pti_ref;
}

void stm_pti_show(struct seq_file *m)
{
	seq_printf(m, "%s, %d slots, %llu taken off a descrambler, %llu given back,\n"
		   "              %d off now, %llu ns a check\n",
		   fam_name[family], nslots, st_off, st_back, nsaved,
		   st_ticks ? div64_u64(st_ns, st_ticks) : 0);
	if (family != FAM_SL2)
		return;
	seq_printf(m, "              parity turns: %llu read from a record copy, %llu found in the stream,\n"
		   "              %llu passed unseen, %llu taken by time,\n"
		   "              %d record rings, %llu times none free, %llu packets out of sync there,\n"
		   "              %llu looks at a ring 3/4 full\n",
		   st_rec, st_found, st_skipped, st_overdue,
		   nrings, st_no_ring, st_rec_bad, st_rec_full);
}
