/*
 * dmxcsa for the Coolstream HD2 boxes (kronos), which have no Linux DVB demux:
 * the cnxt driver's own demux, decoders and buffers are driven directly.
 *
 * A session follows neutrino's live video channel. Once the softcam's words
 * come, the scrambled stream is tapped on demux unit 1, descrambled here and
 * fed into a DMA demux; the decoder's buffer is then moved onto that demux's
 * channel, the live clock chain stays as it is. On neutrino's stop of the
 * channel (a zap) the buffer goes back before the driver acts on it.
 *
 * /proc/dmxcsa, the parameters and the files under /sys/module/dmxcsa are
 * those of the other boxes (main.c), so one reading of them fits all; what
 * has no counterpart here is still there, in the same place and form.
 * Control words are never printed.
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/kallsyms.h>
#include <linux/uaccess.h>
#include <linux/fs.h>
#include <linux/sched.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include <linux/kprobes.h>
#include <asm/unaligned.h>
#include <linux/cpufreq.h>
#pragma push_macro("free")
#undef free
#include <linux/dma-mapping.h>
#pragma pop_macro("free")
#include "dvbcsa/dvbcsa.h"
#include "dmxcsa.h"

/* csa_kernel.c */
struct dvbcsa_bs_pkt_buf *dmxcsa_buf_alloc(void);
void dmxcsa_buf_free(struct dvbcsa_bs_pkt_buf *b);

#ifndef DMXCSA_BUILD
#define DMXCSA_BUILD	""
#endif

/* Neutrino takes demux units 0-2 on this box (live, then one per tuner for
 * recordings, streams and the small picture): the tap wants one it never
 * gives out, and falls back to 2 where the driver has no more */
#define TAP_UNIT_FREE	3
#define TAP_UNIT_LAST	2
static int tap_unit = TAP_UNIT_LAST;
#define DMA_UNIT	0	/* the playback demux it goes back in on */
#define DMA_QUEUE	4	/* requests our playback demux can queue */

/* ---------------------------------------------------------- parameters */

/* The names, defaults and meanings of the other boxes. Read when a service
 * starts, unless said otherwise. */
static int adapter;
module_param(adapter, int, 0444);

static int enabled = 1;
module_param(enabled, int, 0644);
MODULE_PARM_DESC(enabled, "0 = off");

int debug;
module_param(debug, int, 0644);
MODULE_PARM_DESC(debug, "0-3");

#define MAX_DELAY_MS		6000
static int delay = -1;
module_param(delay, int, 0644);
MODULE_PARM_DESC(delay, "ms: -1 auto, 0 off, 1-6000");

/* the cnxt driver frees a pid with its channel: nothing to relink */
#ifndef DMXCSA_RELINK
#define DMXCSA_RELINK	0
#endif
static int relink = DMXCSA_RELINK;
module_param(relink, int, 0644);
MODULE_PARM_DESC(relink, "0/1");

/* the tap here hands over continuously, there is nothing to pace */
#ifndef DMXCSA_PACE
#define DMXCSA_PACE	1
#endif
static int pace_on = DMXCSA_PACE;
module_param_named(pace, pace_on, int, 0644);
MODULE_PARM_DESC(pace, "0/1");

#define PREBUFFER_MAX_MS	2000
static int prebuffer;
module_param(prebuffer, int, 0644);
MODULE_PARM_DESC(prebuffer, "ms: 0 off, 1-2000");

static int feed_steady = -1;
module_param(feed_steady, int, 0644);
MODULE_PARM_DESC(feed_steady, "-1 auto, 0/1");

/* neutrino's own recordings use 9.6 MB; read when our units open */
#ifndef DMXCSA_TAP_KB
#define DMXCSA_TAP_KB	3008
#endif
static int tap_kb = DMXCSA_TAP_KB;
module_param(tap_kb, int, 0644);
MODULE_PARM_DESC(tap_kb, "KB, 64-8192");

/* the decoder is always stopped and started again on our channel */
static int rebind = -1;
module_param(rebind, int, 0644);
MODULE_PARM_DESC(rebind, "bitmask; -1 = per target");

/* only the playback demux leads to the decoder, it is the last as well */
#define SHADOW_LAST	(-2)
static int shadow = -1;

static int shadow_set(const char *val, const struct kernel_param *kp)
{
	int v, ret = 0;

	if (sysfs_streq(val, "last"))
		v = SHADOW_LAST;
	else
		ret = kstrtoint(val, 0, &v);
	if (ret)
		return ret;
	if (v != -1 && v != SHADOW_LAST && v != DMA_UNIT)
		return -EINVAL;
	shadow = v;
	return 0;
}

static const struct kernel_param_ops shadow_ops = {
	.set = shadow_set,
	.get = param_get_int,
};
module_param_cb(shadow, &shadow_ops, &shadow, 0644);
MODULE_PARM_DESC(shadow, "node; -1 auto, last = last");

static int test_node = -1, test_hold_ms;
static bool test_bad;
static bool active_now(void);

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
		    node != tap_unit || !active_now())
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

/* the cnxt driver taps a pid only on a record channel */
static int tap_recording_set(const char *val, const struct kernel_param *kp)
{
	int n;

	if (kstrtoint(val, 0, &n) || n != 1)
		return -EINVAL;
	return 0;
}

static int tap_recording_get(char *buf, const struct kernel_param *kp)
{
	return sprintf(buf, "1\n");
}

static const struct kernel_param_ops tap_recording_ops = {
	.set = tap_recording_set,
	.get = tap_recording_get,
};
module_param_cb(tap_recording, &tap_recording_ops, NULL, 0644);
MODULE_PARM_DESC(tap_recording, "0/1");

/* there is no fast channel change on these boxes */
static int ahead_on = 1;
module_param_named(fcc_ahead, ahead_on, int, 0644);
MODULE_PARM_DESC(fcc_ahead, "0/1");

/* ------------------------------------------------------- the cnxt driver */

typedef struct { u32 number; s32 u1, u2, u3, u4, u5, u6; s32 rest[6]; } dev_arg_t;
typedef struct { s32 type; u32 size, ptsbufsize; s32 u1; s16 u2; s32 hwm, lwm, u5, u6, poolid; u32 unit; } buf_arg_t;
typedef struct { s32 type; s32 u[3]; } ch_arg_t;

static int32_t (*p_open)(void **dev, dev_arg_t *a, void *, void *);
static int32_t (*p_close)(void *dev);
static int32_t (*p_chan_open)(void *dev, void **ch, ch_arg_t *a, void *cb, void *d);
static int32_t (*p_chan_close)(void *ch);
static int32_t (*p_chan_attach)(void *ch, int32_t a, int32_t b, void *buf);
static int32_t (*p_chan_detach)(void *ch, int32_t a, int32_t b, void *buf);
static int32_t (*p_set_pid)(void *ch, u32 pid);
static int32_t (*p_dmx_attach)(void *dev, int32_t type, void *route);
static int32_t (*p_dmx_detach)(void *dev, int32_t type, void *route);
static int32_t (*p_ts_attach)(void *route, int32_t type, void *dev);
static int32_t (*p_ts_detach)(void *route, int32_t type, void *dev);
static int32_t (*p_chan_ctrl)(void *ch, int32_t a, int32_t b);
static int32_t (*p_decode_path)(void *ch, int32_t a, int32_t b, int32_t c);
static int32_t (*p_vsync)(void *dec);
static int32_t (*p_rec_ctrl)(void *dev, int32_t e);
static int32_t (*p_cbuf_open)(void **h, buf_arg_t *a, void *, void *);
static int32_t (*p_cbuf_close)(void *h);
static int32_t (*p_cbuf_attach)(void *h, int32_t t, void *ch, int32_t d);
static int32_t (*p_cbuf_detach)(void *h, int32_t t, void *ch, int32_t d);
static int32_t (*p_cbuf_attach3)(void *h, int32_t t, void *ch);	/* tap */
static int32_t (*p_cbuf_detach3)(void *h, int32_t t, void *ch);
static int32_t (*p_cbuf_flush)(void *h, int);
static int32_t (*p_cbuf_used)(void *h, u32 *u);
static int32_t (*p_cbuf_read)(void *h, void *b, u32 s, u32 *r);
static int32_t (*p_cbuf_ptrs)(void *h, u32 *o);
static int32_t (*p_cbuf_who)(void *cbuf, u32 dir, u32 *out);
static int32_t (*p_dma_start)(void *dev);
static int32_t (*p_dma_stop)(void *dev, int32_t a, int32_t b);
static int32_t (*p_dma_add)(void *dev, int32_t idx, void *kva, u32 len);
static int32_t (*p_dma_left)(void *dev, u32 *left);
static int32_t (*p_vunit)(void *dec, int32_t id, u32 *val, int32_t d);
static int32_t (*p_vstart)(void *dec, int32_t a, int32_t b, int32_t c);
/* how much later than the clock says a decoder plays, in us */
static int32_t (*p_voff_set)(void *dec, int32_t us);

static int32_t (*p_voff_get)(void *dec, int32_t *us);
static int32_t (*p_aoff_set)(void *dec, int32_t us);
static int32_t (*p_aoff_get)(void *dec, int32_t *us);
static int32_t (*p_vstop)(void *dec, int32_t a, int32_t b, int32_t c);
static int32_t (*p_vflush)(void *dec, int32_t a, int32_t b, int32_t c);

/* the decoder's unit parameters around the take-over: playback sync as
 * neutrino's timeshift sets it, and its start set */
static const u32 sync_play[8] = { 1, 0, 1, 1, 0x1c, 1, 0, 0 };
static const u32 sync_live[8] = { 0, 0, 1, 1, 0x1c, 1, 0, 0 };
static const u32 unit_start[8] = { 0, 0x18, 1, 1, 0x1c, 0x18, 0, 0 };

/* --------------------------------------------------------------- state */

/* the sound: the live audio decoder keeps running, only its buffer moves
 * from the live audio channel to one on our demux */
static void *live_adec, *live_ach, *live_abuf, *aud_ch;
static u32 live_apid, apid_now;
static bool aswapped, afail;
#define NFL 16
static struct { void *buf; pid_t task; unsigned long at; } flr[NFL];	/* recent buffer flushes */
static unsigned int fln;
static void *acand[NFL];		/* flushed by the thread that started the sound, newest first */
static int nacand;
static struct { void *ch; u32 pid; bool on; } pidmap[24];	/* last pid neutrino set, per channel */
static int pidmap_n;

static u32 rq[16], rqn;			/* sizes of the last dma requests */
static bool dma_on;

/* live video decoder handle and channels, from neutrino's zap */
static void *live_dec;
static void *live_vch, *live_vbuf, *last_flush;
static u32 nt9[8];			/* neutrino's own live sync mode */
static bool nt9_have;

/* a session runs from neutrino's start of the live video channel to its
 * stop; the stop is seen in the driver's ioctl table, before the driver acts
 * on it, so everything is back in place by then */
static DEFINE_MUTEX(lk);		/* worker against neutrino's stop */
static struct task_struct *own;		/* our own driver calls, not neutrino's */
static bool sess, vrun, taps_on, tap_once;
static u64 sess_scr;
/* the engine's counters where the tap of this service went on */
static u64 pes_ok_base;
static unsigned long retry_at;
static u32 n_sess, n_take, n_back, n_atake, n_aback;
static u32 vpid = 0x1fff;
static unsigned long *cslot;
static long (*orig_ctrl)(void *priv, unsigned long arg);

static void *tap_dev, *tap_ch, *tap_buf;	/* unit 1: scrambled TS in, video */
static void *tap_ch2, *tap_buf2;		/* the sound: one pid per record channel */
static void *dma_dev, *vid_ch;			/* unit 0: DMA demux and the video channel */
static bool swapped;

/* what /proc/dmxcsa counts: totals since load, and where this service began */
struct totals {
	u64 scr, desc, nokey, pes_ok, pes_bad, cw[2], cpu_ns;
	u64 reads, bytes, writes, werrs, tap_ovf, tap_cc, tap_split, tap_again;
};
static struct totals tot, tot_base;
static u64 load_ns, sess_ns;
static int last_fe = -1, sess_fe = -1;	/* see cap_fe() */
static u64 st_ioctl, st_ioctl_known, st_tap_readd;
static u64 st_cw_halves, st_cw_sum;
static long st_werr_last;
static int last_ca_id = -1;
u64 cost_ns[COST_N], cost_batches, cost_lanes;	/* as dmxcsa.h names them */
/* this service: the longest gaps in the stream and in what goes out */
static int st_tap_gap = -1;
static u32 st_read_pause_ms, st_read_slow_ms, st_out_pause_ms;
static size_t st_read_waiting;
static u64 last_data_ns, last_cycle_ns, last_out_ns;
/* the last second's load, per mille of all cores */
static u32 load_worker;
static u64 load_tick_ns, load_cpu_ns;

static char lastmsg[160];
static u64 lastmsg_ns;

void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(lastmsg, sizeof(lastmsg), fmt, ap);
	va_end(ap);
	lastmsg_ns = ktime_get_ns();
	pr_info("dmxcsa: %s\n", lastmsg);
}

/* the tap runs or the decoder is ours */
static bool active_now(void)
{
	return READ_ONCE(taps_on) || READ_ONCE(swapped);
}

/* ------------------------------------------------------- control words */

#define KEY_IDX 24
static unsigned long *slot;
static long (*orig_set_key)(void *priv, unsigned long arg);
static atomic_t inflight = ATOMIC_INIT(0);
/* the process the words come from: when it ends, its words go with it */
static pid_t cw_tgid;
static atomic_t cw_gone = ATOMIC_INIT(0);

/*
 * The one descrambler: the live service on tap_unit. Its words are kept as
 * main.c keeps them, for the engine and the delay line the other boxes use as
 * well; the hardware has everything that is not csa-alt.
 */
#define SLOT	0
struct slot slots[MAX_SLOTS];
DEFINE_SPINLOCK(slotlock);
int ca_off;
struct dvbcsa_bs_pkt_buf *pbuf;
u64 st_scrambled, st_descrambled, st_nokey, st_probes, st_pes_ok, st_pes_bad;
const u8 ecm_modes[N_ECM_MODES] = { 0x04, 0x0a };
static u64 st_cw[2], st_cw_same, st_cw_zero, st_cw_other;
static struct engine *eng;

/* a new service in the slot, under slotlock */
/* the slot waits for the next picture to show whether the service changed */
static bool slot_pending;	/* under slotlock */
static u16 svc_sid(void);

static void slot_reset(void)
{
	struct slot *s = &slots[SLOT];

	s->used = true;
	s->epoch++;
	/* plain csa until the softcam names it csa-alt, as main.c's slot */
	s->algo = ALGO_CSA;
	s->node = tap_unit;
	s->index = 0;
	s->npid = 0;
	s->hw_off = true;
	s->mode_known = false;
	s->probe_next = 0;
	s->ecm_mode = ecm_modes[0];
	s->have_cw[0] = s->have_cw[1] = false;
	s->pkts_in = s->pkts_done = 0;
}

static int svc_es(u16 *out, int max);
static bool rec_more;		/* a recording is behind: the cycle comes again at once */
static u32 pmt_gen;		/* counts the changes of the pmts read */

/* the pids the slot descrambles: the video, the sound once it is ours, and
 * the rest of the service's pids its pmt names, for the readers - main.c's
 * slot has the ones the softcam names */
static void slot_pids(void)
{
	struct slot *s = &slots[SLOT];
	unsigned long fl;
	u16 es[MAX_PIDS];
	int n = sess ? svc_es(es, MAX_PIDS) : 0, i, j;

	spin_lock_irqsave(&slotlock, fl);
	s->npid = 0;
	if (vpid != 0x1fff)
		s->pid[s->npid++] = vpid;
	if (apid_now)
		s->pid[s->npid++] = apid_now;
	for (i = 0; i < n && s->npid < MAX_PIDS; i++) {
		for (j = 0; j < s->npid && s->pid[j] != es[i]; j++)
			;
		if (j == s->npid)
			s->pid[s->npid++] = es[i];
	}
	spin_unlock_irqrestore(&slotlock, fl);
}

static bool slot_words(void)
{
	return READ_ONCE(slots[SLOT].have_cw[0]) || READ_ONCE(slots[SLOT].have_cw[1]);
}

/*
 * A softcam that checks the csa checksum of a word rewrites byte 3 and 7 to
 * it when they differ. Csa-alt words carry none, so a word bent that way no
 * longer opens anything - and most halves passing the check shows it.
 */
static void cw_sum_count(const u8 *cw)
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
static bool cw_bent(void)
{
	return st_cw_halves >= 8 && st_cw_sum * 4 >= st_cw_halves;
}

/*
 * For trying out what late and wrong words do, as main.c has it: a number
 * holds the next new word that many ms, "bad" forges it (BA D0 ...).
 */
#define HOLD_MAX	4	/* words, should none of them come late */
static struct {
	int left;		/* words still to hold, 0 = off */
	int ms;
	bool par[2];		/* which words are held */
	u32 epoch;
	u8 cw[2][8];
	unsigned long due[2];
} held;
#define FORGE_MAX	4	/* words, should none of them be judged */
static struct {
	int left;		/* words still to forge, 0 = off */
	u32 epoch;
} forging;

/* under slotlock: the armed test is for this slot's service */
static bool test_for(const struct slot *s)
{
	int node = READ_ONCE(test_node);

	return s->algo == ALGO_CSA_ALT && s->pkts_in && (node < 0 || slot_dmx(s) == node);
}

/* under slotlock; the word is new */
static void fake_word(const struct slot *s, int p, u8 *cw)
{
	if (forging.left && forging.epoch != s->epoch)
		WRITE_ONCE(forging.left, 0);
	if (!forging.left) {
		if (!READ_ONCE(test_bad) || !test_for(s))
			return;
		WRITE_ONCE(test_bad, false);
		forging.epoch = s->epoch;
		WRITE_ONCE(forging.left, FORGE_MAX);
	}
	WRITE_ONCE(forging.left, forging.left - 1);
	cw[0] = 0xba;
	cw[1] = 0xd0;
	say("%s cw forged for testing", p ? "odd" : "even");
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

/* under slotlock; the word is new. True when it is kept back for now. */
static bool hold_word(const struct slot *s, int p, const u8 *cw)
{
	bool same = held.epoch == s->epoch;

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

		if (!ms || !test_for(s))
			return false;
		WRITE_ONCE(test_hold_ms, 0);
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

/* from the worker: a held word whose time has come */
static void hold_tell(void)
{
	struct slot *s = &slots[SLOT];
	unsigned long flags;
	int p;

	if (!READ_ONCE(held.par[0]) && !READ_ONCE(held.par[1]))
		return;
	spin_lock_irqsave(&slotlock, flags);
	for (p = 0; p < 2; p++) {
		if (!held.par[p] || time_before(jiffies, held.due[p]))
			continue;
		held.par[p] = false;
		if (s->used && s->epoch == held.epoch)
			cw_store(s, p, held.cw[p]);
	}
	spin_unlock_irqrestore(&slotlock, flags);
}

static u64 st_key_kept;			/* words kept from the hardware */
/*
 * There is no ca device here for CA_SET_DESCR_MODE: the softcam puts the
 * call's struct (index, algorithm, cipher mode) behind the word instead,
 * 20 bytes in all, with the values of the ca api. Without us the driver
 * takes the first 8 as before.
 */
struct key_mode { u32 index; u32 algo; u32 cipher_mode; };

static long wrap_set_key(void *priv, unsigned long arg)
{
	u8 b[36];
	bool ours = false, alt = false;
	long ret;

	atomic_inc(&inflight);
	st_ioctl++;
	if (!copy_from_user(b, (void __user *)arg, sizeof(b))) {
		void *ch = (void *)(unsigned long)(*(u32 *)(b + 16));
		u32 parity = *(u32 *)(b + 24) & 1;
		void __user *cwp = (void __user *)(*(u32 *)(b + 28));
		u16 len = *(u16 *)(b + 32);
		u8 cw[8] = {0};
		struct key_mode m;

		if (cwp && len == 8 + sizeof(m) && !copy_from_user(&m, cwp + 8, sizeof(m)) &&
		    m.algo == ALGO_CSA_ALT)
			alt = true;
		if (cwp)
			cw_tgid = current->tgid;
		/* any other word is the hardware's alone, as on the other
		 * boxes a slot whose mode is not csa-alt */
		if (alt && !copy_from_user(cw, cwp, 8)) {
			struct slot *s = &slots[SLOT];
			unsigned long fl;
			int i;

			ours = true;
			last_ca_id = tap_unit;
			/* the half the softcam did not renew is all zeroes */
			for (i = 0; i < 8 && !cw[i]; i++)
				;
			spin_lock_irqsave(&slotlock, fl);
			if (slot_pending && !READ_ONCE(sess)) {
				/* no picture yet: a word now is the next service's */
				slot_reset();
				slot_pending = false;
			}
			if (s->algo != ALGO_CSA_ALT) {
				/* the service's first: forget what we thought we knew */
				s->algo = ALGO_CSA_ALT;
				s->index = m.index;
				s->epoch++;
				s->mode_known = false;
				s->probe_next = 0;
				s->ecm_mode = ecm_modes[0];
			}
			/* the softcam gives each ecm pid a descrambler of its own:
			 * on a switch of the ecm pid (a timeout, a zap back) the
			 * live service's words come with another index. They go to
			 * the live channels, so the slot follows them there, as the
			 * pids follow the new index on the other boxes */
			if (s->index != m.index && ch &&
			    (ch == READ_ONCE(live_vch) || ch == READ_ONCE(live_ach))) {
				if (debug)
					say("demux%d: the softcam moved the service from descrambler %u to %u",
					    tap_unit, s->index, m.index);
				s->index = m.index;
			}
			if (s->index != m.index) {
				/* another service's (a recording elsewhere): there is
				 * one slot, the live service's */
				st_cw_other++;
			} else if (i == 8) {
				st_cw_zero++;
			} else if (s->have_cw[parity] && !memcmp(s->cw[parity], cw, 8)) {
				/* the word in force once more changes nothing */
				st_cw_same++;
			} else {
				cw_sum_count(cw);
				fake_word(s, parity, cw);
				if (!hold_word(s, parity, cw))
					cw_store(s, parity, cw);
				st_ioctl_known++;
			}
			spin_unlock_irqrestore(&slotlock, fl);
		}
	}
	/* a csa-alt word: given it, the hardware runs plain csa over the
	 * service's packets and wrecks them for every reader before we see
	 * them, so it is told nothing - the readers' path descrambles what
	 * they read, as main.c does for a slot kept from the hardware */
	if (alt) {
		st_key_kept++;
		ret = 0;
	} else {
		ret = orig_set_key(priv, arg);
	}
	/* the hardware cannot take a csa-alt word and says so in the status
	 * field (+12); the word is descrambled here, so the softcam is told
	 * it went in, as the ca hook does on the other boxes */
	if (ours && ret == 0) {
		u32 st = 0;

		if (!get_user(st, (u32 __user *)(arg + 12)) && st)
			put_user(0u, (u32 __user *)(arg + 12));
	}
	atomic_dec(&inflight);
	return ret;
}

/* ---------------------------------------------------------- descrambler */

/* descrambled FIFO (contiguous, for DMA feed) */
#define FIFO_PKTS 8192
static u8 *fifo;
static int fifo_head, fifo_tail;		/* packet indices, mod FIFO_PKTS */
/* DMA chunk pool: reused in rotation so a chunk is not overwritten until the
 * DMA engine has had several cycles to consume it */
#define NCH 16
#define CH_PKTS 256				/* 48 KB per dma request; the request queue is short */
#define FEED_WAIT_MS 40
static u8 *chunk[NCH];
static int chunk_rr;
static unsigned long last_feed;
static u64 t_fed;
static int cc_in = -1, cc_out = -1;
static u64 t_ccout;

/* continuity check on the video pid: payload packets count up by one */
static void cc_check(const u8 *pkt, int *last, u64 *err)
{
	int cc = pkt[3] & 0x0f;

	if (!(pkt[3] & 0x10))		/* no payload: counter does not move */
		return;
	if (*last >= 0 && cc != ((*last + 1) & 0x0f) && cc != *last)
		(*err)++;
	*last = cc;
}

static int fifo_count(void)
{
	int c = fifo_head - fifo_tail;

	return c < 0 ? c + FIFO_PKTS : c;
}

static void drop_note(int kind, u64 count, u64 bytes, int a, int b);
enum { DROP_TAP_OVF, DROP_TAP_GAP, DROP_LINE_FULL, DROP_LINE_SKIP, DROP_PACE_FULL,
       DROP_PACE_LATE, DROP_WRITE, DROP_FURTHER, DROP_UNFED, DROP_N };

static void fifo_put(const u8 *pkt)
{
	int nh = (fifo_head + 1) % FIFO_PKTS;

	if (nh == fifo_tail) {			/* full - drop oldest */
		fifo_tail = (fifo_tail + 1) % FIFO_PKTS;
		/* before the take-over only the newest is kept, by design */
		if (swapped) {
			tot.tap_ovf++;
			drop_note(DROP_LINE_FULL, 1, TS_LEN, FIFO_PKTS * TS_LEN >> 10,
				  FIFO_PKTS * TS_LEN >> 10);
		}
	}
	memcpy(fifo + fifo_head * TS_LEN, pkt, TS_LEN);
	smp_wmb();
	fifo_head = nh;
}

/* ---------------------------------------------------------- delay line */

/*
 * The playback delay as main.c has it, for the one node here: what comes from
 * the tap waits on the line until it is due, a period whose word has not come
 * yet waits for it, and a late word raises an automatic delay. See main.c for
 * the reasons; what it does around its own clock and pace has no counterpart
 * here, the decoder keeps the live clock.
 */
#define AUTO_START_MS		100	/* small, so zapping stays quick */
#define RAISE_MARGIN_MS		100
#define LOOK_AHEAD_MS		1000	/* the parity has to have changed by then */
#define WAIT_TELL_MS		20	/* shorter: only looked ahead, not waited */
#define SKIP_MIN_MS		100	/* not worth a jump in the stream */
#define OUT_PKTS		1024	/* taken off the line at once */
/* full batches for the descrambler: what waits out the delay is opened while
 * it waits, a batch at a time, and goes out as it comes due, see live_early() */
#define EARLY_BATCH		(128 * TS_LEN)
#define EARLY_LAST_MS		20	/* opened this long before it is due, full or not */
#define OUT_PIECE		(16 * TS_LEN)

static struct {
	int ms;
	bool automatic;
	u64 raises;
	int last_late;
	u8 raised_cw[8];
	u64 limits;
} nd;
/* the service came back: it keeps the delay it learned, as main.c's path does */
static bool svc_same;
static struct line line, out;		/* waiting for its time, opened ahead of it */
static bool line_on;
static u64 took_ns, took_end_ns;	/* when what live_take() gave had arrived */
static int prebuffer_ms, prebuffer_set;	/* still to hold at the start, as asked */
static bool prebuffer_again;		/* raised, the prebuffer not yet laid in again */
static u8 *stage, *obuf;		/* a read's packets for the line, what comes off it */
static size_t stage_n;
static u64 stage_ns;
#define RBUFSZ		(TS_LEN * 1024)	/* a reader's piece */

struct cwait {
	u8 *buf;			/* taken off the line, not to go out yet */
	size_t off, len;
	u64 ns, end_ns;			/* when it had arrived, its end */
	bool on;
	u64 since;
	bool looked;			/* begun to look ahead, up to cur */
	struct line_cur cur;
	struct look look;
};
static struct cwait w;

/* a way descrambled data goes: the decoder's, or a reader's */
struct cpath {
	struct engine **eng;
	struct line *line;
	struct cwait *w;
	bool decoder;
};
static struct cpath tapp = { &eng, &line, &w, true };
static u64 st_waits[2];			/* for a word: readers, decoders */
static int st_wait_ms[2];

static u64 now_ns(void)
{
	return ktime_get_ns();
}

static void rdr_credit(int ms);

/* what came of a late word, for /sys/module/dmxcsa/latecw */
enum { LATE_RAISED, LATE_LIMIT, LATE_MAX };
static void late_note(int parity, const u8 *cw, int late, int from, int to, int result);

/* a new service: the delay as the parameters have it now; the same one again
 * keeps what it learned */
static void delay_start(void)
{
	int want = READ_ONCE(delay);

	if (!svc_same) {
		nd.automatic = want != 0;
		nd.ms = want < 0 ? AUTO_START_MS : min(want, MAX_DELAY_MS);
		nd.raises = 0;
		nd.last_late = 0;
		memset(nd.raised_cw, 0, sizeof(nd.raised_cw));
		nd.limits = 0;
	}
	svc_same = false;
	prebuffer_set = prebuffer_ms = clamp(READ_ONCE(prebuffer), 0, PREBUFFER_MAX_MS);
	prebuffer_again = false;
	if (line_on) {
		line_free(&line);
		line_free(&out);
	}
	/* also with no delay at all: what the tap hands over leaves the line in
	 * one piece */
	line_on = !line_init(&line, max(nd.ms, AUTO_START_MS) + prebuffer_ms);
	if (line_on && line_init(&out, AUTO_START_MS)) {
		line_free(&line);
		line_on = false;
	}
	if (!line_on)
		pr_warn("dmxcsa: no memory for a delay line, running without\n");
	w.len = 0;
	w.on = false;
	stage_n = 0;
}

static void delay_end(void)
{
	if (line_on) {
		line_free(&line);
		line_free(&out);
	}
	line_on = false;
	w.len = 0;
	w.on = false;
	stage_n = 0;
}

/*
 * What a late word measured is what the delay fell short by. Automatic covers
 * it in one step, up to the ceiling; a shortfall even the ceiling would not
 * cover is a word that went missing rather than late. Under the lock.
 */
static void node_late(int late, int parity, const u8 *cw)
{
	int was = nd.ms, want;

	/* a held word came late: the test has done its work */
	if (READ_ONCE(held.left))
		WRITE_ONCE(held.left, 0);
	/* one late word, one raise */
	if (nd.automatic && !memcmp(cw, nd.raised_cw, 8))
		return;
	nd.last_late = late;
	/* with no delay at all a late word is what was asked for */
	if (!nd.automatic)
		return;

	if (was + late > MAX_DELAY_MS) {
		dmxcsa_event(DMXCSA_EV_LIMIT, tap_unit);
		late_note(parity, cw, late, was, was, LATE_LIMIT);
		if (++nd.limits <= 5 || !(nd.limits % 50))
			say("demux%d: control word was %d ms late, more than the delay can take up; it stays at %d ms",
			    tap_unit, late, was);
		return;
	}
	want = was + late + max(late / 5, RAISE_MARGIN_MS);
	if (want > MAX_DELAY_MS)
		want = MAX_DELAY_MS;
	if (want <= was) {
		dmxcsa_event(DMXCSA_EV_LIMIT, tap_unit);
		late_note(parity, cw, late, was, was, LATE_MAX);
		if (++nd.limits <= 5 || !(nd.limits % 50))
			say("demux%d: control word was %d ms late, the delay cannot grow past %d ms",
			    tap_unit, late, was);
		return;
	}
	nd.ms = want;
	nd.raises++;
	memcpy(nd.raised_cw, cw, 8);
	dmxcsa_event(DMXCSA_EV_RAISED, tap_unit);
	late_note(parity, cw, late, was, want, LATE_RAISED);
	/* the late word broke the picture and the sound anyway: the prebuffer
	 * the gap used up is laid in again in the same go */
	if (prebuffer_set)
		prebuffer_again = true;
	say("demux%d: control word was %d ms late for a %d ms delay, raised to %d ms",
	    tap_unit, late, was, want);
	/* the gap moves the periods in flight along with it, the readers' too */
	engine_credit(eng, want - was);
	rdr_credit(want - was);
}

static void wait_over(struct cpath *p, const char *why)
{
	struct cwait *w = p->w;
	int ms = (int)div_u64(now_ns() - w->since, NSEC_PER_MSEC);

	w->on = false;
	p->line->held_ms = 0;
	if (ms < WAIT_TELL_MS)
		return;
	st_waits[p->decoder]++;
	st_wait_ms[p->decoder] = max(st_wait_ms[p->decoder], ms);
	if (debug)
		say("demux%d: %s waited %d ms for its cw: %s", tap_unit,
		    p->decoder ? "decoder" : "reader", ms, why);
}

/* what was held back too long to be played is left out */
static void wait_skip(struct cpath *p)
{
	size_t n = p->w->len + line_skip(p->line, now_ns(), nd.ms);

	p->w->len = 0;
	if (debug)
		say("demux%d: %s goes on %zu KB further ahead", tap_unit,
		    p->decoder ? "decoder" : "reader", n >> 10);
}

/* look through what is held back and what follows it: true where the word in
 * force opens it */
static bool wait_look(struct cpath *p, int ahead_ms, bool *stray)
{
	struct cwait *w = p->w;
	struct engine *e = *p->eng;
	u8 pkt[TS_LEN];
	size_t n;
	u64 at;

	if (!w->looked) {
		w->looked = true;
		memset(&w->look, 0, sizeof(w->look));
		line_look_start(p->line, &w->cur);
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

/* The word waited for came: true when nothing goes out yet. The decoder's. */
static bool wait_came(u64 due)
{
	struct cpath *p = &tapp;

	bool behind = now_ns() - due > (u64)SKIP_MIN_MS * NSEC_PER_MSEC, stray = false;
	int parity;
	u64 word = engine_waited(eng, &parity);
	u8 cw[8];

	if (!word) {
		/* another service, or none */
		if (behind)
			wait_skip(p);
		return behind;
	}
	w.looked = false;
	if (wait_look(p, LOOK_AHEAD_MS, &stray)) {
		if (word > due) {
			int late = (int)div_u64(word - due, NSEC_PER_MSEC);

			engine_cw(eng, parity, cw);
			engine_lead_late(eng, parity, late);
			node_late(late, parity, cw);
		}
		return now_ns() - w.ns < (u64)nd.ms * NSEC_PER_MSEC;
	}
	/* it does not open the period, or nothing in hand can tell */
	if (w.look.misses < 2 || !behind)
		return false;
	engine_skip(eng, due);
	wait_skip(p);
	return true;
}

/* How much of what is due may go out. kept: it lies in w->buf, what may not go
 * out is kept back there first and then waited for. A reader does not play:
 * it is not held up for stray packets nor left to skip. Under the lock. */
static size_t path_gate(struct cpath *p, const u8 *data, size_t len, u64 arrived_ns, bool kept)
{
	u64 due = arrived_ns + (u64)nd.ms * NSEC_PER_MSEC;
	struct cwait *w = p->w;
	struct engine *e = *p->eng;
	int ahead = LOOK_AHEAD_MS;
	bool stray = false;
	size_t ok;

	/* with the delay switched off a late word costs its period */
	if (!nd.automatic)
		return len;
	ok = engine_gate(e, data, len, due);
	if (ok) {
		if (w->on) {
			wait_over(p, "it came");
			if (p->decoder && wait_came(due))
				return 0;
		}
		return ok;
	}
	/* kept back first, then waited for */
	if (!kept)
		return 0;
	if (!w->on) {
		w->since = now_ns();
		w->on = true;
		w->looked = false;
		p->line->held_ms = MAX_DELAY_MS;
	}
	/* what plays is not held up to tell stray packets: what the delay has in
	 * hand has to do */
	if (p->decoder)
		ahead = clamp(nd.ms, AUTO_START_MS, LOOK_AHEAD_MS);
	if (wait_look(p, ahead, &stray)) {
		engine_pass(e, 0);
		wait_over(p, "the one in force goes on");
		return len;
	}
	if (stray) {
		engine_pass(e, due);
		wait_over(p, "stray packets, not a new period");
		return len;
	}
	if (now_ns() - arrived_ns < (u64)MAX_DELAY_MS * NSEC_PER_MSEC)
		return 0;
	wait_over(p, "it did not come");
	if (p->decoder && now_ns() - due > (u64)SKIP_MIN_MS * NSEC_PER_MSEC) {
		engine_skip(e, due);
		wait_skip(p);
		return 0;
	}
	engine_pass(e, 0);
	return len;
}

/* the rest of what was taken off the line, from ok on, is kept back; false
 * without the memory for it */
static bool path_keep(struct cpath *p, const u8 *data, size_t ok, size_t len)
{
	struct cwait *w = p->w;

	if (!w->buf)
		w->buf = vmalloc(p->decoder ? OUT_PKTS * TS_LEN : RBUFSZ);
	if (!w->buf)
		return false;
	memcpy(w->buf, data + ok, len - ok);
	w->off = 0;
	w->ns = p->line->out_ns;
	w->end_ns = p->line->out_end_ns;
	w->len = len - ok;
	return true;
}

/* how far ahead of its time, 0 = not: only while the word in force opens the
 * stream, a word not there yet has until then to come */
static int live_early(void)
{
	int ms = min(nd.ms, AUTO_START_MS);

	if (prebuffer_ms || w.on || ms <= EARLY_LAST_MS || !engine_open(eng))
		return 0;
	return ms;
}

/* when the part up to n of len bytes had arrived */
static u64 part_ns(u64 from, u64 to, size_t n, size_t len)
{
	return to > from && len ? from + div_u64((to - from) * n, len) : from;
}

/* What goes on to the decoder next, into buf. Under the lock. */
static size_t live_take(u8 *buf)
{
	int early = live_early(), ms = nd.ms;
	size_t m, ok;

	if (w.len) {
		bool due = now_ns() - w.ns >= (u64)ms * NSEC_PER_MSEC;

		if (!due && !early)
			return 0;
		m = path_gate(&tapp, w.buf + w.off, w.len, w.ns, due);
		if (m) {
			memcpy(buf, w.buf + w.off, m);
			took_ns = w.ns;
			took_end_ns = part_ns(w.ns, w.end_ns, m, w.len);
			w.ns = took_end_ns;
			w.off += m;
			w.len -= m;
			return m;
		}
		/* still held, unless it was left out */
		if (w.len)
			return 0;
		early = live_early();
	}
	/* the prebuffer: nothing goes before the first packets are that much
	 * older than the delay, then all that is due */
	if (prebuffer_ms && line_ready(&line, now_ns(), ms + prebuffer_ms, 1, 0))
		prebuffer_ms = 0;
	if (prebuffer_ms)
		return 0;
	if (early ? !line_ready(&line, now_ns(), ms - early, EARLY_BATCH, early - EARLY_LAST_MS) :
		    !line_ready(&line, now_ns(), ms, 1, 0))
		return 0;
	m = line_take(&line, buf, early ? EARLY_BATCH : OUT_PKTS * TS_LEN, now_ns(), ms - early);
	took_ns = line.out_ns;
	took_end_ns = line.out_end_ns;
	ok = m ? path_gate(&tapp, buf, m, line.out_ns, false) : 0;
	if (ok == m || !path_keep(&tapp, buf, ok, m))
		return m;
	took_end_ns = part_ns(took_ns, took_end_ns, ok, m);
	w.ns = took_end_ns;
	/* all of it kept: looked into at once, it may go out after all */
	return ok ? ok : live_take(buf);
}

/* descramble a run of whole packets on its way to the decoder */
static void out_run(u8 *data, size_t len)
{
	u64 t = ktime_get_ns();
	size_t i;
	int late;

	engine_descramble(eng, data, len, true);
	cost_ns[COST_RUN] += ktime_get_ns() - t;
	late = engine_take_late(eng);
	if (late > 0 && line_on) {
		int parity = engine_late_parity(eng);
		u8 cw[8];

		engine_cw(eng, parity, cw);
		node_late(late, parity, cw);
	}
	if (!line_on)
		for (i = 0; i + TS_LEN <= len; i += TS_LEN)
			fifo_put(data + i);
}

/* opened, it waits on for its time, in pieces stamped as they had arrived */
static void out_push(const u8 *b, size_t len)
{
	size_t n, m;

	for (n = 0; n < len; n += m) {
		m = min_t(size_t, len - n, OUT_PIECE);
		if (!line_push(&out, b + n, m, part_ns(took_ns, took_end_ns, n, len), nd.ms))
			drop_note(DROP_LINE_FULL, 1, m, line_used(&out) >> 10, out.size >> 10);
	}
}

/* into the fifo with what has come due */
static void out_due(void)
{
	size_t m, i;

	while ((m = line_take(&out, obuf, OUT_PKTS * TS_LEN, now_ns(), nd.ms)))
		for (i = 0; i + TS_LEN <= m; i += TS_LEN)
			fifo_put(obuf + i);
}

/* what is due off the line, through the descrambler, into the fifo */
static void line_out(void)
{
	size_t m;

	if (!line_on)
		return;
	out_due();
	while ((m = live_take(obuf))) {
		/* the prebuffer again, held as at the start */
		if (prebuffer_again) {
			prebuffer_again = false;
			prebuffer_ms = prebuffer_set;
			if (debug)
				say("demux%d: prebuffer of %d ms laid in again with the raise",
				    tap_unit, prebuffer_set);
		}
		out_run(obuf, m);
		out_push(obuf, m);
		out_due();
	}
}

/* what one read of the tap brought goes onto the line, stamped now */
static void stage_flush(void)
{
	if (!stage_n)
		return;
	if (!line_on) {
		out_run(stage, stage_n);
	} else if (!line_push(&line, stage, stage_n, stage_ns, nd.ms + prebuffer_ms)) {
		drop_note(DROP_LINE_FULL, 1, stage_n, line_used(&line) >> 10, line.size >> 10);
	}
	stage_n = 0;
}

static void proc_pkt(u8 *pkt)
{
	u16 pid;
	int sc;

	if (pkt[0] != 0x47)
		return;
	pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
	if (pid != (u16)vpid && !(apid_now && pid == (u16)apid_now))
		return;
	if (pid == (u16)vpid) {
		u64 cc = tot.tap_cc;

		cc_check(pkt, &cc_in, &tot.tap_cc);
		if (tot.tap_cc != cc)
			drop_note(DROP_TAP_GAP, 1, 0, 0, 0);
	}
	sc = pkt[3] >> 6;
	if (sc < 2 && !sess_scr)
		return;				/* nothing scrambled seen yet */
	if (sc >= 2)
		sess_scr++;
	memcpy(stage + stage_n, pkt, TS_LEN);
	stage_n += TS_LEN;
}

/* reassembly from the tap buffers, one per channel so video and sound do not
 * corrupt each other's partial packet */
struct reasm { u8 carry[TS_LEN]; int carrylen; };
static struct reasm reasm_v, reasm_a;

static void feed_bytes(struct reasm *r, u8 *d, int n)
{
	int i = 0;

	if (r->carrylen) {
		int take = TS_LEN - r->carrylen;

		if (take > n) {
			memcpy(r->carry + r->carrylen, d, n);
			r->carrylen += n;
			return;
		}
		memcpy(r->carry + r->carrylen, d, take);
		r->carrylen = 0;
		tot.tap_split++;
		proc_pkt(r->carry);
		i = take;
	}
	while (i + TS_LEN <= n) {
		if (d[i] != 0x47) {
			i++;
			continue;
		}
		proc_pkt(d + i);
		i += TS_LEN;
	}
	if (i < n) {
		r->carrylen = n - i;
		memcpy(r->carry, d + i, r->carrylen);
	}
}

static u8 rbuf[32 * 1024];
static struct delayed_work work;

static void clear_queues(void)
{
	fifo_tail = fifo_head;
	stage_n = 0;
	reasm_v.carrylen = reasm_a.carrylen = 0;
	cc_in = cc_out = -1;
	sess_scr = 0;
}

/*
 * A tap is emptied only when it is tuned again, long after it went off: the
 * tuner keeps sending, and a buffer emptied just as its channel went off,
 * with the transport processor still writing into it, stopped that for good
 * ("TSP0 Internal error 80000007"). What is left in it is read off the next
 * cycle and goes nowhere, the service being over.
 */
/*
 * The tap has a unit of its own, fed from the live service's tuner: on the
 * tuner's own unit 1 neutrino's streams, recordings and picture in picture
 * open channels on the same pids, and a pid goes to one channel of a unit
 * only, so the tap went dry with the first stream. The unit hangs on the
 * live unit's tuner route as libcoolstream's SetSource hangs a unit on one.
 */
static void *tap_route;

/* a channel's or a demux's unit at 32, the unit's tuner route at 64; read
 * with care: a buffer's writer need not be a demux channel (a playback) */
/* the tuner route the live picture last came from: while a pause or a
 * playback (timeshift) has the picture, its channel hangs on none */
static void *live_route_seen;

static void *route_of(void *h)
{
	unsigned long u, r;

	if ((unsigned long)h < PAGE_OFFSET ||
	    probe_kernel_read(&u, (u8 *)h + 32, sizeof(u)) || u < PAGE_OFFSET ||
	    probe_kernel_read(&r, (u8 *)u + 64, sizeof(r)))
		return NULL;
	return (void *)r;
}

/*
 * The tap's unit is neutrino's picture in picture unit too (its first one no
 * tuner uses): a unit takes input from one tuner route, and whoever hangs it
 * on first holds it. Both sides' channels then read the same transponder off
 * that one route, so the tap only has to keep the unit hung on the live
 * picture's route. Neutrino tears the route down again when a picture in
 * picture ends; the worker sees the unit come off and hangs it back on. The
 * unit itself is never closed while a session runs: the softcam keeps filters
 * on it, and closing it under them broke the driver's tables.
 */
#define TS_IN_USE 32
static bool tap_ts_own, tap_dmx_own;
/* a route the attach failed on, not retried until the live route changes:
 * a stale slot from neutrino's own teardown clears only on a box restart */
static void *tap_route_bad;

static int tap_attach(void *r)
{
	int a, b;

	a = p_ts_attach(r, 1, tap_dev);
	if (a == TS_IN_USE) {
		/* the route's slot for our unit is left occupied but the demux
		 * side is off it (neutrino's teardown): clear it and take it */
		p_ts_detach(r, 1, tap_dev);
		a = p_ts_attach(r, 1, tap_dev);
	}
	if (a)
		return a;
	b = p_dmx_attach(tap_dev, 1, r);
	if (b) {
		p_ts_detach(r, 1, tap_dev);
		return b;
	}
	tap_ts_own = tap_dmx_own = true;
	return 0;
}

static void tap_detach(void)
{
	if (!tap_route)
		return;
	if (tap_dmx_own)
		p_dmx_detach(tap_dev, 1, tap_route);
	if (tap_ts_own)
		p_ts_detach(tap_route, 1, tap_dev);
	tap_route = NULL;
	tap_ts_own = tap_dmx_own = false;
}

static void tap_route_set(void *r)
{
	int rc;

	if (!tap_dev || r == tap_route)
		return;
	tap_detach();
	if (!r)
		return;
	rc = tap_attach(r);
	if (rc) {
		if (tap_route_bad != r)
			pr_err("dmxcsa: demux%d: tuner route rc=%d (a restart clears it)\n",
			       tap_unit, rc);
		tap_route_bad = r;
		return;
	}
	tap_route_bad = NULL;
	tap_route = r;
	if (debug)
		pr_info("dmxcsa: demux%d: on tuner route %p\n", tap_unit, r);
}

/*
 * Each poll: the unit must be on the live picture's route. A pause or a
 * playback (timeshift) holds the picture off a tuner, so the live channel
 * hangs on none and there is nothing to follow. When neutrino's picture in
 * picture teardown has taken the unit off the route, hang it back on.
 */
static void tap_route_check(void)
{
	void *want;

	if (!sess || !tap_dev)
		return;
	want = route_of(live_vch);
	if (!want || want == tap_route_bad)
		return;
	if (tap_route == want && route_of(tap_dev) == want)
		return;
	if (debug && tap_route == want)
		pr_info("dmxcsa: demux%d: came off its tuner route, hung back on\n", tap_unit);
	tap_detach();
	tap_route_set(want);
}

static void tap_tune(void *ch, void *buf, u32 pid)
{
	p_chan_ctrl(ch, 0, 0);
	p_set_pid(ch, pid);
	if (pid != 0x1fff) {
		tap_route_set(route_of(live_vch));
		p_cbuf_flush(buf, 0);
		p_chan_ctrl(ch, 0, 2);
		st_tap_readd++;
	}
}

/*
 * The dma input stops before a buffer leaves our channels: a buffer moved
 * while the transport processor still parsed what was queued for it ended in
 * "TSP0 Internal error 80000007". Each service gets a playback unit of its
 * own (close_dma): stopped and started again on the same unit, a stop still
 * waiting for its transfers made every later request fail ("VSMDMA: STOP did
 * not work").
 */
static void dma_pause(void)
{
	if (!dma_on)
		return;
	p_dma_stop(dma_dev, 2, 1);
	dma_on = false;
	fifo_tail = fifo_head;
}

/* the sound's buffer back to neutrino's channel, which stays stopped */
static void offsets(void);
static void dbg_step(const char *what);

/* the decoders' offsets, see offsets() */
static struct ptsoff {
	bool on;
	int32_t was, now;
	bool left;		/* given back on a zap with ours still set */
} voff, aoff;

static void off_leave(struct ptsoff *o);

static void audio_back(bool restart)
{
	int a1, a2, a3, a4;

	if (!aswapped)
		return;
	if (restart) {
		aswapped = false;
		offsets();
		aswapped = true;
	} else {
		off_leave(&aoff);
	}
	dbg_step("sound back begins");
	dma_pause();
	dbg_step("dma stopped");
	p_chan_ctrl(aud_ch, 0, 0);
	dbg_step("sound channel off");
	p_set_pid(aud_ch, 0x1fff);
	a1 = p_cbuf_detach(live_abuf, 1, aud_ch, 1);
	dbg_step("buffer detached");
	a2 = p_chan_detach(aud_ch, 11, 0, live_abuf);
	a3 = p_cbuf_attach(live_abuf, 1, live_ach, 1);
	a4 = p_chan_attach(live_ach, 11, 0, live_abuf);
	dbg_step("buffer attached");
	p_cbuf_flush(live_abuf, 0);
	p_set_pid(live_ach, live_apid);
	tap_tune(tap_ch2, tap_buf2, 0x1fff);
	aswapped = false;
	apid_now = 0;
	slot_pids();
	n_aback++;
	/* the sound alone changes: the picture goes on */
	if (swapped && !dma_on)
		dma_on = !p_dma_start(dma_dev);
	if (debug)
		pr_info("dmxcsa: sound back %d %d %d %d\n", a1, a2, a3, a4);
}

/*
 * The decoders keep the live clock, the stream reaches them the delay later:
 * each is told to play that much later than the clock says, while it is ours,
 * and is given back what it had before.
 */
static void off_apply(void *dec, bool ours, struct ptsoff *o,
		      int32_t (*set)(void *, int32_t), int32_t (*get)(void *, int32_t *),
		      const char *what)
{
	int32_t want;
	int rc;

	if (!ours || !dec) {
		if (o->on && dec) {
			rc = set(dec, o->was);
			if (debug)
				pr_info("dmxcsa: %s offset back to %d us (%d)\n", what, o->was, rc);
		}
		o->on = false;
		return;
	}
	want = line_on ? nd.ms * 1000 : 0;
	if (!o->on) {
		int32_t cur = 0;

		get(dec, &cur);
		/* still the one we left on a zap: neutrino set none since */
		if (!(o->left && cur == o->now))
			o->was = cur;
		o->left = false;
		o->now = cur;
		o->on = true;
	}
	if (o->now == o->was + want)
		return;
	rc = set(dec, o->was + want);
	o->now = o->was + want;
	if (debug)
		pr_info("dmxcsa: %s offset %d us (%d)\n", what, o->now, rc);
}

/*
 * On a zap neutrino stops the decoders itself and sets both offsets again
 * when the next sound starts (its lipsync): an offset set while it stops them
 * was refused ("discard app command", Error 103). Ours stays until then, the
 * same on both, and is known again if the next take-over still finds it.
 */
static void off_leave(struct ptsoff *o)
{
	if (o->on)
		o->left = true;
	o->on = false;
}

/* with debug: each step of a hand-back, in us since its first */
static u64 step_ns, take_ns;

static void dbg_step(const char *what)
{
	u64 now;

	if (!debug)
		return;
	now = local_clock();
	if (strstr(what, "begins")) {
		step_ns = now;
		pr_info("dmxcsa: step %s, %llu ms after the take\n", what,
			div_u64(now - take_ns, 1000000));
		return;
	}
	pr_info("dmxcsa: step %s +%llu us\n", what, div_u64(now - step_ns, 1000));
}

/* from the worker */
static void offsets(void)
{
	off_apply(live_dec, swapped, &voff, p_voff_set, p_voff_get, "video");
	off_apply(live_adec, aswapped, &aoff, p_aoff_set, p_aoff_get, "sound");
}

/* the decoder's buffer back to neutrino's channel, which stays stopped. The
 * decoder stops first, as at the take-over: its buffer flushed under it while
 * it ran, its next stop timed out and it took no command any more. Started
 * again only without a zap - on a zap neutrino starts it itself. */
static void video_back(bool restart)
{
	u32 live9[8], zero[8];
	int a1, a2, a3, a4, a5, a6, f, st, go = 0;

	if (!swapped)
		return;
	if (restart) {
		swapped = false;
		offsets();
		swapped = true;
	} else {
		off_leave(&voff);
	}
	dbg_step("video back begins");
	memcpy(live9, nt9_have ? nt9 : sync_live, sizeof(live9));
	dma_pause();
	dbg_step("dma stopped");
	p_chan_ctrl(vid_ch, 0, 0);
	p_set_pid(vid_ch, 0x1fff);
	dbg_step("video channel off");
	f = p_vflush(live_dec, 0, 0, 1);
	st = p_vstop(live_dec, 0, 0, 0);
	dbg_step("decoder stopped");
	p_cbuf_flush(live_vbuf, 0);
	a1 = p_cbuf_detach(live_vbuf, 1, vid_ch, 1);
	a2 = p_chan_detach(vid_ch, 11, 0, live_vbuf);
	a3 = p_cbuf_attach(live_vbuf, 1, live_vch, 1);
	a4 = p_chan_attach(live_vch, 11, 0, live_vbuf);
	p_set_pid(live_vch, vpid);
	a5 = p_decode_path(live_vch, 0, 1, 1);
	a6 = p_vunit(live_dec, 9, live9, 0);
	dbg_step("buffer moved");
	if (restart) {
		memcpy(zero, unit_start, sizeof(zero));
		p_vunit(live_dec, 1, zero, 0);
		go = p_vstart(live_dec, 3, 1, 0);
	}
	swapped = false;
	n_back++;
	if (debug)
		pr_info("dmxcsa: video back flush=%d stop=%d %d %d %d %d path=%d u9=%d start=%d\n",
			f, st, a1, a2, a3, a4, a5, a6, go);
}

/* neutrino stops its video channel: called before the driver does it */
/* the playback demux failed to open for this service */
static bool dma_fail;

/*
 * The live picture stopping is not always a zap: a pause (timeshift) or a
 * playback stops it too, and the service and its words go on. So the slot
 * is kept until the next picture shows which: the same service keeps it,
 * as main.c's slot stays with its ca index; another service, or a csa-alt
 * word coming first, starts it afresh.
 */
static u16 kept_vpid, kept_sid;

static void session_end(bool restart)
{
	unsigned long fl;
	u16 sid = svc_sid();

	audio_back(restart);
	video_back(restart);
	if (taps_on)
		tap_tune(tap_ch, tap_buf, 0x1fff);
	taps_on = false;
	sess = false;
	dma_fail = false;
	clear_queues();
	delay_end();
	spin_lock_irqsave(&slotlock, fl);
	kept_vpid = vpid;
	kept_sid = sid;
	slot_pending = true;
	spin_unlock_irqrestore(&slotlock, fl);
}

/*
 * Our units stay open only while a service is ours: left open over a channel
 * change the transport processor stalled now and then, and no channel got data
 * any more until they were closed. The tap opens with the service's first
 * words, the playback demux only at the take-over: opening it resets unit 0,
 * which in the middle of neutrino's zap left its video decoder dead.
 */
static bool units_open;
static int open_units(void);
static void units_rest(void);
static void close_dma(void);
static int open_dma_video(void);
static void close_units(void);

/* struct from libcoolstream: channel at 16, then the two states */
static long wrap_ctrl(void *priv, unsigned long arg)
{
	u32 b[7];
	long ret;
	int i;
	bool ok;

	atomic_inc(&inflight);
	ok = !copy_from_user(b, (void __user *)arg, sizeof(b));
	if (ok) {
		void *ch = (void *)(unsigned long)b[4];
		bool on = b[5] || b[6];

		mutex_lock(&lk);
		own = current;
		if (!on && sess && ch == live_vch) {
			bool v = swapped;

			session_end(false);
			units_rest();
			if (v)
				say("demux%d: decoder back on its own node", tap_unit);
		} else if (!on && aswapped && ch == live_ach)
			audio_back(false);
		own = NULL;
		for (i = 0; i < pidmap_n; i++)
			if (pidmap[i].ch == ch)
				break;
		if (i < pidmap_n && !on)
			pidmap[i].on = false;
		ret = orig_ctrl(priv, arg);
		if (i < pidmap_n && on)
			pidmap[i].on = true;
		mutex_unlock(&lk);
	} else {
		ret = orig_ctrl(priv, arg);
	}
	atomic_dec(&inflight);
	return ret;
}

/* the decoder and the sound back to neutrino without a zap: as on a zap, then
 * its channels, stopped by us, run again. Under the lock. */
static void hand_back(const char *why)
{
	bool v = swapped, a = aswapped;
	int rv = 0, ra = 0;

	if (sess)
		session_end(true);
	if (v)
		rv = p_chan_ctrl(live_vch, 2, 0);
	if (a)
		ra = p_chan_ctrl(live_ach, 2, 0);
	units_rest();
	if (v || a)
		say("%s: decoder handed back%s", why, a ? " with its sound" : "");
	if (debug)
		pr_info("dmxcsa: %s: live video on rc=%d, sound on rc=%d\n", why, rv, ra);
}


/* a new service: what this service's numbers count from */
static void service_start(void)
{
	tot_base = tot;
	sess_ns = local_clock();
	sess_fe = READ_ONCE(last_fe);
	st_tap_gap = -1;
	st_read_pause_ms = st_read_slow_ms = st_out_pause_ms = 0;
	st_read_waiting = 0;
	last_data_ns = last_cycle_ns = last_out_ns = 0;
	tap_once = false;
}

/* find out what neutrino plays; the tap runs only once control words come */
static void session_poll(void)
{
	u32 who = 0;
	int i;

	tap_route_check();
	if (!sess) {
		if (!vrun || !live_vbuf || !live_dec)
			return;
		if (p_cbuf_who(live_vbuf, 1, &who) || !who || who == (u32)(unsigned long)vid_ch)
			return;
		for (i = 0; i < pidmap_n; i++)
			if (pidmap[i].ch == (void *)(unsigned long)who && pidmap[i].on)
				break;
		if (i == pidmap_n)
			return;
		live_vch = pidmap[i].ch;
		vpid = pidmap[i].pid;
		if (route_of(live_vch))
			WRITE_ONCE(live_route_seen, route_of(live_vch));
		sess = true;
		taps_on = false;
		retry_at = jiffies;
		t_fed = 0;
		/* the slot first, then the service's pids into it: a fresh slot
		 * has none */
		{
			u16 sid = svc_sid();
			unsigned long fl;
			bool same;

			spin_lock_irqsave(&slotlock, fl);
			same = slot_pending && vpid == kept_vpid && sid && sid == kept_sid;
			svc_same = same;
			if (slot_pending && !same)
				slot_reset();
			slot_pending = false;
			spin_unlock_irqrestore(&slotlock, fl);
			if (debug && same)
				pr_info("dmxcsa: same service %04X again, its words kept\n", sid);
		}
		clear_queues();
		slot_pids();
		n_sess++;
		service_start();
		if (debug)
			pr_info("dmxcsa: service %u, video pid %04X\n", n_sess, vpid);
	}
	if (!taps_on && slot_words() && !time_before(jiffies, retry_at)) {
		if (!units_open) {
			if (open_units()) {
				retry_at = jiffies + HZ;
				return;
			}
			units_open = true;
		}
		clear_queues();
		delay_start();
		pes_ok_base = st_pes_ok;
		tap_tune(tap_ch, tap_buf, vpid);
		taps_on = true;
		if (tap_once)
			tot.tap_again++;
		tap_once = true;
		if (debug)
			pr_info("dmxcsa: demux%d: tap on video pid %04X\n", tap_unit, vpid);
	}
}

/* move the decoder's buffer onto our channel: stop the live channel and the
 * decoder, move the buffer, start again - neutrino's own playback switch */
static void take_video(void)
{
	u32 one[8], zero[8];
	int r1, r2, r3, r4, r5, r6, r7, rc, a2, a5, a6, a_dma, stop_rc;

	memcpy(one, sync_play, sizeof(one));
	memcpy(zero, unit_start, sizeof(zero));
	p_chan_ctrl(live_vch, 0, 0);
	p_set_pid(live_vch, 0x1fff);
	a2 = p_vflush(live_dec, 0, 0, 1);
	stop_rc = p_vstop(live_dec, 0, 0, 0);
	p_cbuf_flush(live_vbuf, 0);
	r1 = p_cbuf_detach(live_vbuf, 1, live_vch, 1);
	r2 = p_chan_detach(live_vch, 11, 0, live_vbuf);
	r3 = p_cbuf_attach(live_vbuf, 1, vid_ch, 1);
	r4 = p_chan_attach(vid_ch, 11, 0, live_vbuf);
	p_set_pid(vid_ch, vpid);
	rc = p_decode_path(vid_ch, 0, 1, 1);
	r6 = p_chan_ctrl(vid_ch, 2, 0);
	r5 = p_vunit(live_dec, 9, one, 0);
	r7 = p_vunit(live_dec, 1, zero, 0);
	a5 = p_vstart(live_dec, 3, 1, 0);
	a6 = p_vsync(live_dec);
	a_dma = dma_on ? 0 : p_dma_start(dma_dev);
	dma_on = true;
	swapped = true;
	n_take++;
	take_ns = local_clock();
	say("demux%d descrambled -> demux%d -> decoder, video pid %04X", tap_unit, DMA_UNIT, vpid);
	if (debug)
		pr_info("dmxcsa: take vflush=%d stop=%d cdet=%d chdet=%d catt=%d chatt=%d path=%d u9=%d ctrl=%d u1=%d start=%d sync=%d dma=%d\n",
			a2, stop_rc, r1, r2, r3, r4, rc, r5, r6, r7, a5, a6, a_dma);
}

/* the sound the same way, from the buffers its start flushed */
static void take_sound(void)
{
	u32 who = 0, p = 0;
	int i, j, a1, a2, a3, a4, a5, a6, a7, a8;

	for (j = 0; j < nacand; j++) {
		who = p = 0;
		live_abuf = acand[j];
		a1 = p_cbuf_who(live_abuf, 1, &who);
		for (i = 0; i < pidmap_n; i++)
			if (pidmap[i].ch == (void *)(unsigned long)who && pidmap[i].on)
				p = pidmap[i].pid;
		if (!a1 && who && p && p != vpid)
			break;
	}
	if (j == nacand) {
		afail = true;
		say("demux%d: no live sound found to take over", tap_unit);
		return;
	}
	live_ach = (void *)(unsigned long)who;
	live_apid = p;
	p_chan_ctrl(tap_ch2, 0, 0);
	p_set_pid(tap_ch2, p);
	p_cbuf_flush(tap_buf2, 0);
	a8 = p_chan_ctrl(tap_ch2, 0, 2);
	st_tap_readd++;
	reasm_a.carrylen = 0;
	p_chan_ctrl(live_ach, 0, 0);
	p_set_pid(live_ach, 0x1fff);
	p_cbuf_flush(live_abuf, 0);
	a1 = p_cbuf_detach(live_abuf, 1, live_ach, 1);
	a2 = p_chan_detach(live_ach, 11, 0, live_abuf);
	a3 = p_cbuf_attach(live_abuf, 1, aud_ch, 1);
	a4 = p_chan_attach(aud_ch, 11, 0, live_abuf);
	a5 = p_set_pid(aud_ch, p);
	a6 = p_chan_ctrl(aud_ch, 2, 0);
	a7 = p_cbuf_flush(live_abuf, 0);
	aswapped = true;
	apid_now = p;
	slot_pids();
	n_atake++;
	if (debug)
		pr_info("dmxcsa: sound pid %04X cdet=%d chdet=%d catt=%d chatt=%d pid=%d ctrl=%d flush=%d tap=%d\n",
			p, a1, a2, a3, a4, a5, a6, a7, a8);
}

/* drain a tap buffer into the descrambler */
static void drain(void *buf, struct reasm *r)
{
	u32 used = 0, got;
	u64 t0, t1, now;

	if (p_cbuf_used(buf, &used) || !used)
		return;
	now = local_clock();
	if (r == &reasm_v) {
		if (last_data_ns) {
			int gap = (int)div_u64(now - last_data_ns, NSEC_PER_MSEC);

			if (gap > st_tap_gap)
				st_tap_gap = gap;
		}
		last_data_ns = now;
		if (used > st_read_waiting)
			st_read_waiting = used;
	}
	t0 = now;
	while (used) {
		u32 c = used > sizeof(rbuf) ? sizeof(rbuf) : used;

		got = 0;
		t1 = local_clock();
		if (p_cbuf_read(buf, rbuf, c, &got) || !got)
			break;
		cost_ns[COST_READ] += local_clock() - t1;
		tot.reads++;
		tot.bytes += got;
		t1 = local_clock();
		stage_ns = now_ns();
		feed_bytes(r, rbuf, got);
		stage_flush();
		cost_ns[COST_CHECK] += local_clock() - t1;
		used -= got;
	}
	t1 = div_u64(local_clock() - t0, NSEC_PER_MSEC);
	if (t1 > st_read_slow_ms)
		st_read_slow_ms = t1;
}

/*
 * Readers: neutrino's recordings, timeshift and streams read the service's
 * tuner on a unit of their own and would get it scrambled - the hardware
 * cannot help. So what such a reader is handed gets descrambled on its way
 * out: in the reader's thread, after its read went through the driver.
 *
 * With a delay, what the read brought goes into the reader's line and what
 * has come due comes out instead - the same delay as the picture, so a late
 * word is in time for a recording as well. Once a reader has a path, all it
 * reads goes through it, so nothing overtakes anything.
 */
#define MAX_RDR		16

static void *sec_buffer_ch(void *cbuf);
static void *cbuf_writer(void *cbuf);
#define OUT_BUDGET_MS	20

struct crdr {
	void *cbuf;			/* the driver buffer it reads */
	bool gone;			/* closed: freed by the next cycle */
	pid_t tgid;
	char comm[TASK_COMM_LEN];
	struct engine *eng;
	struct line line;
	struct cwait w;
	struct cpath p;
	u64 reads, bytes;
	int unit;			/* the demux unit it reads, -1 = not known */
	u64 start_ns;			/* when it came up, as main.c's path */
	bool inplace;			/* a recording: descrambled in its buffer */
	bool cached;			/* its buffer is in the cached kernel map */
	u32 done;			/* in place: descrambled up to here (kernel) */
	u32 kstart, kend;		/* in place: its buffer in the kernel */
	struct { u32 pos; u64 ns; } mk[64];	/* in place: up to pos it had come by ns */
	int mk_n;
};
static struct crdr rdr[MAX_RDR];
static u8 *rdbuf;			/* a read, under the lock */
static u64 st_rd_reads, st_rd_bytes;
static long (*orig_read)(void *priv, unsigned long arg);
static unsigned long *rslot;
static long (*orig_ptrs)(void *priv, unsigned long arg);
static unsigned long *pslot;

static void rdr_inplace_all(void);

static void rdr_free(struct crdr *r)
{
	if (r->eng)
		engine_free(r->eng);
	line_free(&r->line);
	vfree(r->w.buf);
	memset(r, 0, sizeof(*r));
}

static void rdr_credit(int ms)
{
	int i;

	for (i = 0; i < MAX_RDR; i++)
		if (rdr[i].eng)
			engine_credit(rdr[i].eng, ms);
}

/* a buffer closed, in the probe: its reader goes with the next cycle */
static void rdr_gone(void *cbuf)
{
	int i;

	for (i = 0; i < MAX_RDR; i++)
		if (rdr[i].eng && rdr[i].cbuf == cbuf)
			WRITE_ONCE(rdr[i].gone, true);
}

/* under the lock */
static void rdr_reap(bool all)
{
	int i;

	for (i = 0; i < MAX_RDR; i++)
		if (rdr[i].eng && (all || READ_ONCE(rdr[i].gone)))
			rdr_free(&rdr[i]);
}

static struct crdr *rdr_find(void *cbuf)
{
	int i;

	for (i = 0; i < MAX_RDR; i++)
		if (rdr[i].eng && !READ_ONCE(rdr[i].gone) && rdr[i].cbuf == cbuf)
			return &rdr[i];
	return NULL;
}

/* whether n bytes a buffer handed over are the transport stream of the
 * service's tuner: its channel hangs on the live unit's route, or, where the
 * channel was set up before we loaded, its packets carry the service's pids.
 * strict: only a channel on the route, for a buffer written into */
static bool svc_pids_in(const u8 *b, size_t n)
{
	size_t k;

	for (k = 0; k + TS_LEN <= n; k += TS_LEN) {
		u16 pid = ((b[k + 1] & 0x1f) << 8) | b[k + 2];

		if (b[k] == 0x47 && (pid == (u16)vpid || (apid_now && pid == (u16)apid_now)))
			return true;
	}
	return false;
}

static bool rdr_ours(void *cbuf, const u8 *b, size_t n, bool strict)
{
	void *ch = sec_buffer_ch(cbuf), *lr = route_of(live_vch), *cr;

	if (b[0] != 0x47 || (n >= 2 * TS_LEN && b[TS_LEN] != 0x47))
		return false;
	if (!ch)
		ch = cbuf_writer(cbuf);
	cr = ch ? route_of(ch) : NULL;
	if (lr)
		WRITE_ONCE(live_route_seen, lr);
	if (strict) {
		/* only buffers a demux writes from a tuner: on the live picture's
		 * route, or, while a playback has the decoder (timeshift), on the
		 * route our tap was put on, with the service's pids */
		if (!cr)
			return false;
		if (lr && cr == lr)
			return true;
		lr = READ_ONCE(live_route_seen);
		return lr && cr == lr && svc_pids_in(b, n);
	}
	if (cr && lr)
		return cr == lr;
	return svc_pids_in(b, n);
}

static struct crdr *rdr_new(void *cbuf)
{
	void *ch;
	int i;

	for (i = 0; i < MAX_RDR; i++)
		if (!rdr[i].eng)
			break;
	if (i == MAX_RDR)
		return NULL;
	rdr[i].eng = engine_new(SLOT);
	if (!rdr[i].eng)
		return NULL;
	if (line_init(&rdr[i].line, max(nd.ms, AUTO_START_MS))) {
		engine_free(rdr[i].eng);
		rdr[i].eng = NULL;
		return NULL;
	}
	rdr[i].cbuf = cbuf;
	ch = sec_buffer_ch(cbuf);
	if (!ch)
		ch = cbuf_writer(cbuf);
	rdr[i].unit = ch ? *((u8 *)ch + 12) : -1;
	rdr[i].start_ns = ktime_get_ns();
	rdr[i].reads = rdr[i].bytes = 0;
	rdr[i].tgid = current->tgid;
	get_task_comm(rdr[i].comm, current);
	rdr[i].p.eng = &rdr[i].eng;
	rdr[i].p.line = &rdr[i].line;
	rdr[i].p.w = &rdr[i].w;
	rdr[i].p.decoder = false;
	if (debug)
		say("demux%d: reader %s/%d gets the clear stream", rdr[i].unit, rdr[i].comm,
		    rdr[i].tgid);
	return &rdr[i];
}

/* descramble a run of whole packets on its way to a reader; a late word
 * raises the delay as the decoder's does */
static void rdr_run(struct crdr *r, u8 *data, size_t len)
{
	u64 t = ktime_get_ns();
	int late;

	engine_descramble(r->eng, data, len, false);
	cost_ns[COST_RUN] += ktime_get_ns() - t;
	late = engine_take_late(r->eng);
	if (late > 0 && nd.ms) {
		int parity = engine_late_parity(r->eng);
		u8 cw[8];

		engine_cw(r->eng, parity, cw);
		node_late(late, parity, cw);
	}
}

/* What a read handed the reader, done bytes at ubuf of len, goes through its
 * path; what comes out of it takes their place. */
static void rdr_through(void *cbuf, u8 __user *ubuf, size_t len, size_t done,
			u32 __user *donep)
{
	struct crdr *r;
	size_t off = 0, out = 0, chunk;
	u64 start;

	if (!rdbuf)
		return;
	/* sections and the like stay off the lock: not a transport stream and
	 * not a reader's buffer */
	if (!rdr_find(cbuf)) {
		u8 b0;

		if (get_user(b0, ubuf) || b0 != 0x47)
			return;
	}
	mutex_lock(&lk);
	r = rdr_find(cbuf);
	if (r && !enabled) {
		/* switched off: the reader gets what the driver hands it */
		rdr_free(r);
		r = NULL;
	} else if (!r && enabled && sess && active_now() && done >= TS_LEN) {
		chunk = min_t(size_t, done, RBUFSZ);
		if (!copy_from_user(rdbuf, ubuf, chunk) && rdr_ours(cbuf, rdbuf, chunk, false))
			r = rdr_new(cbuf);
	}
	if (!r) {
		mutex_unlock(&lk);
		return;
	}

	while (off < done) {
		chunk = min_t(size_t, done - off, RBUFSZ);
		if (copy_from_user(rdbuf, ubuf + off, chunk))
			break;
		if (!line_push(&r->line, rdbuf, chunk, now_ns(),
			       nd.ms + (r->w.len ? MAX_DELAY_MS : 0)))
			drop_note(DROP_LINE_FULL, 1, chunk, line_used(&r->line) >> 10,
				  r->line.size >> 10);
		off += chunk;
	}

	/* the lock is held throughout: a catching-up reader must not drain
	 * its whole backlog under it, or the decoder's worker is starved.
	 * What is left goes out on the next read. */
	start = now_ns();
	while (out + TS_LEN <= len) {
		struct cwait *w = &r->w;
		u8 *b = rdbuf;
		size_t m, ok;

		if (now_ns() - start > (u64)OUT_BUDGET_MS * NSEC_PER_MSEC)
			break;
		if (w->len) {
			/* kept back before: it goes first */
			if (now_ns() - w->ns < (u64)nd.ms * NSEC_PER_MSEC)
				break;
			b = w->buf + w->off;
			m = min(w->len, len - out);
			m -= m % TS_LEN;
			m = path_gate(&r->p, b, m, w->ns, true);
			w->off += m;
			w->len -= m;
		} else {
			m = line_take(&r->line, rdbuf, min_t(size_t, len - out, RBUFSZ),
				      now_ns(), nd.ms);
			ok = m ? path_gate(&r->p, rdbuf, m, r->line.out_ns, false) : 0;
			if (ok < m && path_keep(&r->p, rdbuf, ok, m)) {
				m = ok;
				if (!m)
					continue;
			}
		}
		if (!m)
			break;
		rdr_run(r, b, m);
		if (copy_to_user(ubuf + out, b, m))
			break;
		out += m;
	}
	put_user((u32)out, donep);
	r->reads++;
	r->bytes += out;
	st_rd_reads++;
	st_rd_bytes += out;
	mutex_unlock(&lk);
}

/* the data manager takes whole blocks of 512 packets, from where it got to
 * itself and not from the read pointer: the read pointer only follows once a
 * block is on the disc */
#define REC_BUDGET_NS	(5 * NSEC_PER_MSEC)	/* a cycle's share for the recordings */
#define REC_SPAN_MS	100		/* what one stamp may cover */
#define REC_CHUNK	(TS_LEN * 128)	/* a piece: a few ms on the slowest cpu */
/* a cycle's share for the recordings, the live picture's comes first */

/* the buffer's bytes from or to memory, where its kernel map is cached: the
 * transport processor writes it, the data manager reads it through its own */
static void rec_sync(struct crdr *r, u32 a, u32 n, enum dma_data_direction dir)
{
	dma_addr_t h;

	if (!r->cached || !n)
		return;
	h = dma_map_single(NULL, (void *)(unsigned long)a, n, dir);
	dma_unmap_single(NULL, h, n, dir);
}

/*
 * A recording on this box does not read: the data manager takes the buffer's
 * pointers and writes the buffer straight to the file. The cycle descrambles
 * its buffer where it lies, as it comes; the write pointer the data manager
 * is handed stops where that ends - what waits for its word stays in the
 * buffer until it comes. Under the lock.
 */
static void rdr_inplace_run(struct crdr *r)
{
	u32 k[5], start, end, wr, rd, size, avail, held, done;
	u64 t0 = now_ns();
	size_t got = 0;

	if (READ_ONCE(r->gone))
		return;
	if (p_cbuf_ptrs(r->cbuf, k))
		return;
	start = k[0];
	end = k[1];
	wr = k[2];
	rd = k[3];
	if (start >= end || wr < start || wr >= end || rd < start || rd >= end)
		return;
	size = end - start;
	done = r->done;
	if (done < start || done >= end)
		done = rd;
	held = (done - rd + size) % size;
	avail = (wr - rd + size) % size;
	/* emptied or turned round under us: start where the reader is */
	if (held > avail) {
		done = rd;
		held = 0;
		r->mk_n = 0;
	}
	avail -= held;
	/* what is in the buffer up to its write pointer has come by now */
	if (!r->mk_n || r->mk[r->mk_n - 1].pos != wr) {
		/* full: the last one stretches, the oldest stays for the wait */
		if (r->mk_n == ARRAY_SIZE(r->mk)) {
			r->mk[r->mk_n - 1].pos = wr;
		} else {
			r->mk[r->mk_n].pos = wr;
			r->mk[r->mk_n++].ns = t0;
		}
	}
	while (avail >= TS_LEN) {
		u32 lin = end - done, m, ok, lim;
		bool split = lin < TS_LEN;
		int j;

		if (now_ns() - t0 >= REC_BUDGET_NS) {
			/* the rest in the cycles right after, the live picture
			 * between them */
			rec_more = true;
			break;
		}

		/* the marks it has passed */
		while (r->mk_n) {
			u32 d = (r->mk[0].pos - done + size) % size;

			if (d && d <= avail)
				break;
			memmove(r->mk, r->mk + 1, sizeof(r->mk[0]) * --r->mk_n);
		}
		if (!r->mk_n)
			break;
		if (split) {
			/* a packet across the end of the buffer */
			rec_sync(r, done, lin, DMA_FROM_DEVICE);
			rec_sync(r, start, TS_LEN - lin, DMA_FROM_DEVICE);
			memcpy(rdbuf, (void *)(unsigned long)done, lin);
			memcpy(rdbuf + lin, (void *)(unsigned long)start, TS_LEN - lin);
			m = TS_LEN;
		} else {
			/* up to the marks that came close after the first: one
			 * stamp holds for all of it */
			for (j = 1; j < r->mk_n &&
			     r->mk[j].ns - r->mk[0].ns < (u64)REC_SPAN_MS * NSEC_PER_MSEC; j++)
				;
			lim = (r->mk[j - 1].pos - done + size) % size;
			m = min_t(u32, min(avail, lin), REC_CHUNK);
			m = min_t(u32, m, max_t(u32, lim, TS_LEN));
			m -= m % TS_LEN;
			rec_sync(r, done, m, DMA_FROM_DEVICE);
			memcpy(rdbuf, (void *)(unsigned long)done, m);
		}
		/* kept: it stays in the buffer while its word is waited for */
		ok = path_gate(&r->p, rdbuf, m, r->mk[0].ns, true);
		ok -= ok % TS_LEN;
		if (!ok)
			break;
		rdr_run(r, rdbuf, ok);
		if (split) {
			memcpy((void *)(unsigned long)done, rdbuf, lin);
			memcpy((void *)(unsigned long)start, rdbuf + lin, TS_LEN - lin);
			rec_sync(r, done, lin, DMA_TO_DEVICE);
			rec_sync(r, start, TS_LEN - lin, DMA_TO_DEVICE);
			done = start + TS_LEN - lin;
		} else {
			memcpy((void *)(unsigned long)done, rdbuf, ok);
			rec_sync(r, done, ok, DMA_TO_DEVICE);
			done += ok;
			if (done == end)
				done = start;
		}
		avail -= ok;
		got += ok;
	}
	r->done = done;
	if (got) {
		r->reads++;
		r->bytes += got;
		st_rd_reads++;
		st_rd_bytes += got;
	}
}

/* the cycle: every recording's buffer, as far as it has come */
static void rdr_inplace_all(void)
{
	int i;

	for (i = 0; i < MAX_RDR; i++)
		if (rdr[i].eng && rdr[i].inplace)
			rdr_inplace_run(&rdr[i]);
}

/* buffers whose pointers were asked for before a reader was there: the data
 * manager may have taken from them already */
static void *rec_seen[8];
static int rec_seen_at;

static bool rec_seen_has(void *cbuf)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(rec_seen); i++)
		if (READ_ONCE(rec_seen[i]) == cbuf)
			return true;
	return false;
}

/* in the probe: a buffer closed */
static void rec_seen_drop(void *cbuf)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(rec_seen); i++)
		if (READ_ONCE(rec_seen[i]) == cbuf)
			WRITE_ONCE(rec_seen[i], NULL);
}

/* the data manager asks for the pointers: a recording is found, and its write
 * pointer stops where the descrambling has got to. o: start, end, write,
 * read, as the process sees them */
static void rdr_inplace(void *cbuf, u32 __user *outp)
{
	struct crdr *r;
	u32 o[5], k[5];

	if (!rdbuf || copy_from_user(o, outp, sizeof(o)) || o[0] >= o[1] ||
	    o[2] < o[0] || o[2] >= o[1] || o[3] < o[0] || o[3] >= o[1])
		return;
	mutex_lock(&lk);
	r = rdr_find(cbuf);
	if (r && (!r->inplace || !enabled)) {
		if (r->inplace)
			rdr_free(r);
		mutex_unlock(&lk);
		return;
	}
	/* the service's own words are what counts: between a playback taking
	 * the decoder (timeshift) and our tap coming back nothing is active */
	if (!r && enabled && (sess || READ_ONCE(slot_pending)) &&
	    READ_ONCE(slots[SLOT].algo) == ALGO_CSA_ALT &&
	    slot_words() && o[1] - o[2] >= 2 * TS_LEN &&
	    (o[2] - o[3] + o[1] - o[0]) % (o[1] - o[0]) >= 2 * TS_LEN &&
	    o[1] - o[3] >= 2 * TS_LEN &&
	    !copy_from_user(rdbuf, (u8 __user *)(unsigned long)o[3], 2 * TS_LEN) &&
	    rdr_ours(cbuf, rdbuf, 2 * TS_LEN, true) &&
	    !p_cbuf_ptrs(cbuf, k) && k[1] - k[0] == o[1] - o[0]) {
		r = rdr_new(cbuf);
		if (r) {
			u32 size = o[1] - o[0];

			r->inplace = true;
			r->cached = virt_addr_valid((void *)(unsigned long)k[0]) &&
				    virt_addr_valid((void *)(unsigned long)(k[1] - 1));
			/* its first call: the data manager starts where the read
			 * pointer is, all of it is ours; asked for before, it may
			 * have taken some: only what comes from here on */
			r->done = k[0] + (rec_seen_has(cbuf) ? o[2] : o[3]) - o[0];
			r->kstart = k[0];
			r->kend = k[1];
			r->mk_n = 0;
			rdr_inplace_run(r);
			if (debug)
				say("reader %s/%d: a recording, descrambled in its buffer of %u KB%s",
				    current->comm, task_pid_nr(current), size >> 10,
				    r->cached ? ", cached" : "");
		}
	}
	if (!r && !rec_seen_has(cbuf)) {
		if (debug) {
			void *w = cbuf_writer(cbuf);

			say("buffer %p of %s/%d: not a recording of the service (writer %p, route %p)",
			    cbuf, current->comm, task_pid_nr(current), w, route_of(w));
		}
		WRITE_ONCE(rec_seen[rec_seen_at], cbuf);
		rec_seen_at = (rec_seen_at + 1) % ARRAY_SIZE(rec_seen);
	}
	if (r && r->inplace && r->kend - r->kstart == o[1] - o[0] &&
	    r->done >= r->kstart && r->done < r->kend) {
		u32 at = o[0] + (r->done - r->kstart);

		put_user(at, outp + 2);
	}
	mutex_unlock(&lk);
}

/* cnxt_lnx_cbuf_get_pointers: (28 bytes) status at 12, buffer 16, where the
 * pointers go 24 */
static long wrap_ptrs(void *priv, unsigned long arg)
{
	u32 a[7];
	long ret;

	atomic_inc(&inflight);
	ret = orig_ptrs(priv, arg);
	/* a pause stops the picture but the recording goes on: the slot kept
	 * for the same service still counts */
	if (!ret && own != current && (READ_ONCE(sess) || READ_ONCE(slot_pending)) &&
	    !copy_from_user(a, (void __user *)arg, sizeof(a)) && a[3] == 0 && a[4] && a[6])
		rdr_inplace((void *)(unsigned long)a[4], (u32 __user *)(unsigned long)a[6]);
	atomic_dec(&inflight);
	return ret;
}

/* cnxt_lnx_cbuf_read_data: (36 bytes) status at 12, buffer 16, user buffer
 * 20, its length 24, where the count read goes 28 */
static long wrap_read(void *priv, unsigned long arg)
{
	u32 a[9], done;
	long ret;

	atomic_inc(&inflight);
	ret = orig_read(priv, arg);
	if (!ret && own != current && READ_ONCE(sess) &&
	    !copy_from_user(a, (void __user *)arg, sizeof(a)) &&
	    (a[3] == 0 || a[3] == 94) && a[5] && a[7] &&
	    !get_user(done, (u32 __user *)(unsigned long)a[7]) && done <= a[6])
		rdr_through((void *)(unsigned long)a[4], (u8 __user *)(unsigned long)a[5],
			    a[6], done, (u32 __user *)(unsigned long)a[7]);
	atomic_dec(&inflight);
	return ret;
}

static u32 slot_pmt_gen;

static void cycle(void)
{
	int fed_pkts = 0;
	u64 now = local_clock(), t0, run0;

	if (taps_on) {
		if (last_cycle_ns) {
			u32 ms = div_u64(now - last_cycle_ns, NSEC_PER_MSEC);

			if (ms > st_read_pause_ms)
				st_read_pause_ms = ms;
		}
		last_cycle_ns = now;
	} else {
		last_cycle_ns = 0;
	}
	rdr_reap(false);
	/* a pmt read or changed: the slot takes the service's pids */
	if (sess && READ_ONCE(pmt_gen) != slot_pmt_gen) {
		slot_pmt_gen = READ_ONCE(pmt_gen);
		slot_pids();
	}
	if (tap_buf)
		drain(tap_buf, &reasm_v);
	if (tap_buf2)
		drain(tap_buf2, &reasm_a);
	/* what is due off the line, descrambled, into the fifo */
	t0 = local_clock();
	run0 = cost_ns[COST_RUN];
	line_out();
	cost_ns[COST_TAKE] += local_clock() - t0 - (cost_ns[COST_RUN] - run0);

	/* the driver wedged once its decoder buffer held 5 MB: two tiers, so a
	 * buffer pre-filled at the take-over does not stop the start */
	if (swapped && live_vbuf) {
		u32 vu = 0;

		if (p_cbuf_used(live_vbuf, &vu) == 0) {
			if (vu > 3u * 1024 * 1024 + 512u * 1024)
				goto fed;
			if (t_fed > 40000 && vu > 2u * 1024 * 1024)
				goto fed;
		}
	}

	/* few big requests: the dma queue refuses many small ones */
	if (fifo_count() < CH_PKTS && time_before(jiffies, last_feed + msecs_to_jiffies(FEED_WAIT_MS)))
		goto fed;
	last_feed = jiffies;
	now = local_clock();
	while (fifo_count() > 0 && swapped && dma_on) {
		int n = fifo_count();
		u8 *cb = chunk[chunk_rr];
		int k, rc;
		u32 left = 0;
		dma_addr_t ha;

		if (n > CH_PKTS)
			n = CH_PKTS;
		/* add_buffer does not copy: a chunk may only be reused once the
		 * dma has read it, so the queue is kept well below the pool */
		if (p_dma_left(dma_dev, &left) == 0) {
			u32 sum = 0;
			int q;

			if (left + n * TS_LEN > (NCH - 4) * CH_PKTS * TS_LEN)
				break;
			for (q = 0; q < DMA_QUEUE - 1 && sum < left; q++)
				sum += rq[(rqn - 1 - q) & 15];
			if (q >= DMA_QUEUE - 1)
				break;
		}
		for (k = 0; k < n; k++) {
			memcpy(cb + k * TS_LEN, fifo + fifo_tail * TS_LEN, TS_LEN);
			if ((((cb[k * TS_LEN + 1] & 0x1f) << 8) | cb[k * TS_LEN + 2]) == vpid)
				cc_check(cb + k * TS_LEN, &cc_out, &t_ccout);
			fifo_tail = (fifo_tail + 1) % FIFO_PKTS;
		}
		/* write the chunk back to memory: the driver's dma does not */
		ha = dma_map_single(NULL, cb, n * TS_LEN, DMA_TO_DEVICE);
		dma_unmap_single(NULL, ha, n * TS_LEN, DMA_TO_DEVICE);
		rc = p_dma_add(dma_dev, 0, cb, n * TS_LEN);
		if (rc) {
			/* refused - put nothing back, just stop this cycle */
			tot.werrs++;
			st_werr_last = rc;
			drop_note(DROP_WRITE, n, n * TS_LEN, rc, 0);
			break;
		}
		tot.writes++;
		rq[rqn++ & 15] = n * TS_LEN;
		chunk_rr = (chunk_rr + 1) % NCH;
		t_fed += n;
		fed_pkts += n;
		if (last_out_ns) {
			u32 ms = div_u64(now - last_out_ns, NSEC_PER_MSEC);

			if (ms > st_out_pause_ms)
				st_out_pause_ms = ms;
		}
		last_out_ns = now;
		if (fed_pkts >= (NCH - 4) * CH_PKTS)
			break;
	}
	cost_ns[COST_FEED] += local_clock() - now;

fed:
	/* once data is flowing, the video decoder onto our channel */
	if (!swapped && live_dec && live_vch && live_vbuf && sess && engine_open(eng) &&
	    st_pes_ok - pes_ok_base >= 2 &&
	    fifo_count() > 200 && (vid_ch || (!dma_fail && !(dma_fail = open_dma_video() != 0))))
		take_video();
	if (swapped && !aswapped && !afail && live_adec && nacand && aud_ch && tap_ch2)
		take_sound();	/* the recordings after the live picture */
	rdr_inplace_all();
}

/* ------------------------------------------------- sysfs: active, shadows */

/* module attributes are handed the module's kobject from 3.2 on */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
#define MODATTR_CONST	const
#else
#define MODATTR_CONST
#endif
#define MODATTR_OWNER	struct module_kobject

static bool active_told, shadows_told;

static ssize_t active_show(MODATTR_CONST struct module_attribute *a, MODATTR_OWNER *k,
			   char *buf)
{
	if (enabled && active_now())
		return scnprintf(buf, PAGE_SIZE, "%d\n", tap_unit);
	return scnprintf(buf, PAGE_SIZE, "\n");
}

static struct module_attribute active_attr = __ATTR_RO(active);

static ssize_t shadows_show(MODATTR_CONST struct module_attribute *a, MODATTR_OWNER *k,
			    char *buf)
{
	if (READ_ONCE(swapped))
		return scnprintf(buf, PAGE_SIZE, "%d:%d\n", tap_unit, DMA_UNIT);
	return scnprintf(buf, PAGE_SIZE, "\n");
}

static struct module_attribute shadows_attr = __ATTR_RO(shadows);

/* from the worker, with no lock held */
static void active_tell(void)
{
	bool a = enabled && active_now(), s = READ_ONCE(swapped);

	if (a != active_told) {
		active_told = a;
		sysfs_notify(&THIS_MODULE->mkobj.kobj, NULL, "active");
	}
	if (s != shadows_told) {
		shadows_told = s;
		sysfs_notify(&THIS_MODULE->mkobj.kobj, NULL, "shadows");
	}
}

/* ------------------------------------------------------ word history */

/*
 * The words that came late and the periods no word opened, the last ones of
 * each, for /sys/module/dmxcsa/latecw and badcw, and the places the stream
 * lost data, for drops: a line per event, oldest first; whoever waits on a
 * file (POLLPRI) is woken by a new one.
 */
#define CWLOG_N	16

struct cwlog {
	u64 real_ns;
	u8 cw[8];			/* as the softcam's log shows it */
	int vpid, apid;
	int node;
	u16 sid;
	/* late */
	int late, from, to, result;
	int buf_kb, buf_size_kb;
};

static struct cwlog late_log[CWLOG_N], bad_log[CWLOG_N];
static unsigned int late_n, bad_n;
static unsigned long cwlog_new;		/* bit 0 latecw, bit 1 badcw, bit 2 drops */
static DEFINE_SPINLOCK(cwlock);

/*
 * The local time, as the softcam's log shows it: from /etc/localtime, the
 * zone userspace keeps its clock in. Its transitions where they reach this
 * far, else the rule at its end ("CET-1CEST,M3.5.0,M10.5.0/3"). Read again
 * at most every ten minutes, so a zone set anew shows soon.
 */
#define TZ_FILE		"/etc/localtime"
#define TZ_MAX		16384
#define TZ_RECHECK	600

static ssize_t kread(struct file *f, char *b, size_t n)
{
	mm_segment_t old = get_fs();
	loff_t pos = 0;
	ssize_t r;

	set_fs(KERNEL_DS);
	r = vfs_read(f, (char __user *)b, n, &pos);
	set_fs(old);
	return r;
}

static long days_from_civil(long y, long m, long d)
{
	long era, yoe, doy, doe;

	y -= m <= 2;
	era = (y >= 0 ? y : y - 399) / 400;
	yoe = y - era * 400;
	doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

static void civil_from_days(long z, long *y, long *m, long *d)
{
	long era, doe, yoe, doy, mp;

	z += 719468;
	era = (z >= 0 ? z : z - 146096) / 146097;
	doe = z - era * 146097;
	yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	mp = (5 * doy + 2) / 153;
	*d = doy - (153 * mp + 2) / 5 + 1;
	*m = mp < 10 ? mp + 3 : mp - 9;
	*y = yoe + era * 400 + (*m <= 2);
}

static long floor_div(s64 a, long b)
{
	s64 q = div_s64(a, b);

	return (long)(q * b > a ? q - 1 : q);
}

/* the rule at the end of a zone file */
struct tzrule {
	int std, dst;			/* seconds east of UTC */
	bool has_dst;
	int mon[2], week[2], wday[2], at[2];	/* start, end; at in seconds */
};

static const char *tz_name(const char *p)
{
	if (*p == '<') {
		while (*p && *p != '>')
			p++;
		return *p ? p + 1 : p;
	}
	while ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))
		p++;
	return p;
}

/* [+-]hh[:mm[:ss]] */
static const char *tz_hms(const char *p, int *secs)
{
	int sign = 1, h = 0, m = 0, s = 0;

	if (*p == '+' || *p == '-')
		sign = *p++ == '-' ? -1 : 1;
	while (*p >= '0' && *p <= '9')
		h = h * 10 + *p++ - '0';
	if (*p == ':') {
		for (p++; *p >= '0' && *p <= '9'; p++)
			m = m * 10 + *p - '0';
		if (*p == ':')
			for (p++; *p >= '0' && *p <= '9'; p++)
				s = s * 10 + *p - '0';
	}
	*secs = sign * (h * 3600 + m * 60 + s);
	return p;
}

/* ,Mm.w.d[/time] */
static const char *tz_when(const char *p, struct tzrule *r, int i)
{
	int v[3] = { 0, 0, 0 }, k;

	if (*p++ != ',' || *p++ != 'M')
		return NULL;
	for (k = 0; k < 3; k++) {
		while (*p >= '0' && *p <= '9')
			v[k] = v[k] * 10 + *p++ - '0';
		if (k < 2 && *p++ != '.')
			return NULL;
	}
	r->mon[i] = v[0];
	r->week[i] = v[1];
	r->wday[i] = v[2];
	r->at[i] = 7200;
	if (*p == '/')
		p = tz_hms(p + 1, &r->at[i]);
	return p;
}

static bool tz_rule(const char *p, struct tzrule *r)
{
	int off;

	memset(r, 0, sizeof(*r));
	p = tz_name(p);
	if (!*p)
		return false;
	p = tz_hms(p, &off);
	r->std = -off;			/* POSIX counts west of UTC */
	if (!*p || *p == '\n')
		return true;
	p = tz_name(p);
	r->dst = r->std + 3600;
	if (*p && *p != ',' && *p != '\n') {
		p = tz_hms(p, &off);
		r->dst = -off;
	}
	p = tz_when(p, r, 0);
	if (p)
		p = tz_when(p, r, 1);
	r->has_dst = p != NULL;
	return true;
}

/* the moment, in UTC seconds, a rule's day comes in a year */
static s64 tz_turn(const struct tzrule *r, int i, long y, int offset)
{
	static const int mdays[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	long first = days_from_civil(y, r->mon[i], 1);
	int wd1 = (int)((first % 7 + 7 + 4) % 7);	/* 1970-01-01 was a Thursday */
	int len = mdays[r->mon[i] - 1] + (r->mon[i] == 2 && !(y % 4) && (y % 100 || !(y % 400)));
	int day = 1 + (r->wday[i] - wd1 + 7) % 7 + (r->week[i] - 1) * 7;

	while (day > len)
		day -= 7;
	return (s64)(first + day - 1) * 86400 + r->at[i] - offset;
}

static int tz_rule_offset(const struct tzrule *r, s64 t)
{
	long y, m, d;
	s64 start, end;

	if (!r->has_dst)
		return r->std;
	civil_from_days(floor_div(t + r->std, 86400), &y, &m, &d);
	start = tz_turn(r, 0, y, r->std);	/* given in standard time */
	end = tz_turn(r, 1, y, r->dst);		/* given in summer time */
	if (start < end)
		return t >= start && t < end ? r->dst : r->std;
	return t >= start || t < end ? r->dst : r->std;
}

static u32 be32(const u8 *p)
{
	return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

static s64 be64(const u8 *p)
{
	return (s64)((u64)be32(p) << 32 | be32(p + 4));
}

/* the offset east of UTC for a moment, from a zone file; 0 where unreadable */
static int tzif_offset(const u8 *b, size_t n, s64 t)
{
	u32 c[6];
	size_t o, v1, need;
	const u8 *tr, *idx, *types;
	struct tzrule r;
	char rule[64];
	int i, k, last = -1, ttype = 0;

	if (n < 44 || memcmp(b, "TZif", 4))
		return 0;
	for (k = 0; k < 6; k++)
		c[k] = be32(b + 20 + 4 * k);
	/* isut, isstd, leap, time, type, char */
	v1 = c[3] * 5 + c[4] * 6 + c[5] + c[2] * 8 + c[1] + c[0];
	if (b[4] < '2') {
		o = 44;
		if (o + v1 > n || !c[4])
			return 0;
		for (i = 0; i < (int)c[3]; i++)
			if ((s32)be32(b + o + 4 * i) <= t)
				last = i;
		idx = b + o + c[3] * 4;
		types = idx + c[3];
		ttype = last >= 0 ? idx[last] : 0;
		return ttype < (int)c[4] ? (s32)be32(types + 6 * ttype) : 0;
	}
	o = 44 + v1;
	if (o + 44 > n || memcmp(b + o, "TZif", 4))
		return 0;
	for (k = 0; k < 6; k++)
		c[k] = be32(b + o + 20 + 4 * k);
	o += 44;
	need = c[3] * 9 + c[4] * 6 + c[5] + c[2] * 12 + c[1] + c[0];
	if (o + need > n || !c[4])
		return 0;
	tr = b + o;
	idx = tr + c[3] * 8;
	types = idx + c[3];
	for (i = 0; i < (int)c[3]; i++)
		if (be64(tr + 8 * i) <= t)
			last = i;
	/* past the last transition the rule at the end holds */
	if (last == (int)c[3] - 1 && o + need + 1 < n && b[o + need] == '\n') {
		size_t len = min_t(size_t, n - o - need - 1, sizeof(rule) - 1);

		memcpy(rule, b + o + need + 1, len);
		rule[len] = 0;
		if (rule[0] && rule[0] != '\n' && tz_rule(rule, &r))
			return tz_rule_offset(&r, t);
	}
	ttype = last >= 0 ? idx[last] : 0;
	return ttype < (int)c[4] ? (s32)be32(types + 6 * ttype) : 0;
}

static DEFINE_MUTEX(tz_mtx);
static u8 *tz_buf;
static size_t tz_len;
static unsigned long tz_read_jif;

/* seconds east of UTC at a moment; reads the zone file from process context */
static int local_offset(s64 t)
{
	struct file *f;
	ssize_t n;
	int off;

	mutex_lock(&tz_mtx);
	if (!tz_buf || time_after(jiffies, tz_read_jif + TZ_RECHECK * HZ)) {
		tz_read_jif = jiffies;
		if (!tz_buf)
			tz_buf = kmalloc(TZ_MAX, GFP_KERNEL);
		f = tz_buf ? filp_open(TZ_FILE, O_RDONLY, 0) : ERR_PTR(-ENOMEM);
		if (!IS_ERR(f)) {
			n = kread(f, (char *)tz_buf, TZ_MAX);
			filp_close(f, NULL);
			tz_len = n > 0 ? n : 0;
		} else {
			tz_len = 0;
		}
	}
	off = tz_buf ? tzif_offset(tz_buf, tz_len, t) : 0;
	mutex_unlock(&tz_mtx);
	return off;
}

/* the local time the softcam's log has, the date as ISO: 2026-12-01 21:55:49 */
static int fmt_local(char *b, size_t n, u64 real_ns)
{
	s64 t = (s64)div_u64(real_ns, NSEC_PER_SEC);
	long y, m, d, sod;
	s64 lt;

	lt = t + local_offset(t);
	civil_from_days(floor_div(lt, 86400), &y, &m, &d);
	sod = (long)(lt - (s64)floor_div(lt, 86400) * 86400);
	return scnprintf(b, n, "%04ld-%02ld-%02ld %02ld:%02ld:%02ld", y, m, d,
			 sod / 3600, (sod / 60) % 60, sod % 60);
}

static int cwlog_service(char *b, size_t n, const struct cwlog *c)
{
	int len = 0;

	len += c->vpid >= 0 ? scnprintf(b + len, n - len, " video=%04X", c->vpid) :
			      scnprintf(b + len, n - len, " video=-");
	len += c->apid >= 0 ? scnprintf(b + len, n - len, " audio=%04X", c->apid) :
			      scnprintf(b + len, n - len, " audio=-");
	/* which line of /sys/module/dmxcsa/outputs it belongs to */
	len += scnprintf(b + len, n - len, " demux=%d sid=0x%04X", c->node, c->sid);
	return len;
}

static int cwlog_head(char *b, size_t n, const struct cwlog *c)
{
	int len = fmt_local(b, n, c->real_ns);

	/* upper case, as the softcam's log has it */
	len += scnprintf(b + len, n - len, "  cw=%02X%02X%02X%02X%02X%02X%02X%02X",
			 c->cw[0], c->cw[1], c->cw[2], c->cw[3], c->cw[4], c->cw[5], c->cw[6],
			 c->cw[7]);
	return len;
}

static ssize_t latecw_show(MODATTR_CONST struct module_attribute *a, MODATTR_OWNER *k,
			   char *buf)
{
	static const char *const result[] = { "raised", "limit", "max" };
	struct cwlog c;
	unsigned long flags;
	unsigned int i, n0;
	int len = 0;

	spin_lock_irqsave(&cwlock, flags);
	n0 = late_n;
	spin_unlock_irqrestore(&cwlock, flags);
	for (i = n0 > CWLOG_N ? n0 - CWLOG_N : 0; i < n0; i++) {
		spin_lock_irqsave(&cwlock, flags);
		c = late_log[i % CWLOG_N];
		spin_unlock_irqrestore(&cwlock, flags);
		len += cwlog_head(buf + len, PAGE_SIZE - len, &c);
		len += scnprintf(buf + len, PAGE_SIZE - len, " late=%dms", c.late);
		if (c.to != c.from)
			len += scnprintf(buf + len, PAGE_SIZE - len, " delay=%d>%dms", c.from, c.to);
		else
			len += scnprintf(buf + len, PAGE_SIZE - len, " delay=%dms", c.from);
		len += scnprintf(buf + len, PAGE_SIZE - len, " result=%s buffer=%d/%dKB",
				 result[c.result], c.buf_kb, c.buf_size_kb);
		len += cwlog_service(buf + len, PAGE_SIZE - len, &c);
		len += scnprintf(buf + len, PAGE_SIZE - len, "\n");
	}
	return len;
}

static ssize_t badcw_show(MODATTR_CONST struct module_attribute *a, MODATTR_OWNER *k,
			  char *buf)
{
	struct cwlog c;
	unsigned long flags;
	unsigned int i, n0;
	int len = 0;

	spin_lock_irqsave(&cwlock, flags);
	n0 = bad_n;
	spin_unlock_irqrestore(&cwlock, flags);
	for (i = n0 > CWLOG_N ? n0 - CWLOG_N : 0; i < n0; i++) {
		spin_lock_irqsave(&cwlock, flags);
		c = bad_log[i % CWLOG_N];
		spin_unlock_irqrestore(&cwlock, flags);
		len += cwlog_head(buf + len, PAGE_SIZE - len, &c);
		len += cwlog_service(buf + len, PAGE_SIZE - len, &c);
		len += scnprintf(buf + len, PAGE_SIZE - len, "\n");
	}
	return len;
}

static struct module_attribute latecw_attr = __ATTR_RO(latecw);
static struct module_attribute badcw_attr = __ATTR_RO(badcw);

/* from the worker, with no lock held */
static void cwlog_tell(void)
{
	if (test_and_clear_bit(0, &cwlog_new))
		sysfs_notify(&THIS_MODULE->mkobj.kobj, NULL, "latecw");
	if (test_and_clear_bit(1, &cwlog_new))
		sysfs_notify(&THIS_MODULE->mkobj.kobj, NULL, "badcw");
	if (test_and_clear_bit(2, &cwlog_new))
		sysfs_notify(&THIS_MODULE->mkobj.kobj, NULL, "drops");
}

/*
 * Where the stream to the decoder lost data or ran late, for
 * /sys/module/dmxcsa/drops: the last 16, one line per kind and second, so a
 * burst of drops in one second does not push out what came before.
 */
struct droplog {
	u64 real_ns, sec, count, bytes;
	int kind, a, b, vpid, apid;
	int node;
	u16 sid;
};

static struct droplog drop_log[CWLOG_N];
static unsigned int drop_n;

/* from the worker */
static void drop_note(int kind, u64 count, u64 bytes, int a, int b)
{
	u64 real = ktime_to_ns(ktime_get_real());
	u64 sec = div_u64(real, NSEC_PER_SEC);
	struct droplog *l = NULL;
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&cwlock, flags);
	/* this second's line of the kind, among the last ones */
	for (i = drop_n; i > 0 && i + CWLOG_N > drop_n && i + 8 > drop_n; i--) {
		struct droplog *c = &drop_log[(i - 1) % CWLOG_N];

		if (c->sec != sec)
			break;
		if (c->kind == kind && c->vpid == (int)vpid) {
			l = c;
			break;
		}
	}
	if (!l) {
		l = &drop_log[drop_n++ % CWLOG_N];
		memset(l, 0, sizeof(*l));
		l->real_ns = real;
		l->sec = sec;
		l->kind = kind;
		l->vpid = vpid;
		l->apid = apid_now ? (int)apid_now : -1;
		l->node = tap_unit;
	}
	l->count += count;
	l->bytes += bytes;
	/* the worst lateness, the latest state of the rest */
	if ((kind != DROP_PACE_LATE && kind != DROP_UNFED) || a > l->a)
		l->a = a;
	l->b = b;
	spin_unlock_irqrestore(&cwlock, flags);
	set_bit(2, &cwlog_new);
}

/* ------------------------------------------------- tables others read */

/*
 * What Neutrino and the softcam read anyway, as main.c has it from read():
 * the pmt names a service's pids and ca systems, the pat the transport
 * stream, the sdt and the eit of the stream itself also its network. The
 * softcam reads the ecms of the one ca system it descrambles with, so of a
 * service's ecm pids the one with a filter is the one in use. Seen at the
 * driver: the filters set on channels, the pid of each channel and what is
 * read from their buffers, see the probes.
 */
#define MAX_SECF	48
#define PMT_PIDS	24
#define PMT_CAS		8
#define MAX_PMTC	16
#define TID_NONE	0x100

static DEFINE_SPINLOCK(seclock);
/* a filter's table and its channel */
static struct { void *flt, *ch; u16 tid; u8 mask; } secflt[MAX_SECF];
/* a channel's pid and the table its filter takes */
static struct { void *ch; u16 pid, tid; u8 mask; } secch[MAX_SECF];
/* the channel a buffer is attached to, the head of a section it gave in two steps */
static struct { void *cbuf, *ch; u8 hdr[3]; bool hdr_in; } seccb[MAX_SECF];
static struct pmtc {
	u16 sid;
	u16 es[PMT_PIDS];
	int nes;
	u32 ca[PMT_CAS];		/* ca system << 16 | ecm pid */
	int nca;
	u64 ns;
} pmtc[MAX_PMTC];
static u32 ts_tsid, ts_onid;		/* 0x10000 | its id, 0 = not seen */
static u8 secbuf[1024];

/* an entry of one of the tables by its key, a free one if add; under seclock */
#define SEC_FIND(tab, key, val, add) ({ \
	int _i, _free = -1; \
	for (_i = 0; _i < MAX_SECF; _i++) { \
		if (tab[_i].key == (val)) \
			break; \
		if (!tab[_i].key && _free < 0) \
			_free = _i; \
	} \
	if (_i == MAX_SECF && (add) && _free >= 0) { \
		memset(&tab[_free], 0, sizeof(tab[_free])); \
		tab[_free].key = (val); \
		_i = _free; \
	} \
	_i < MAX_SECF ? &tab[_i] : NULL; })

static void sec_pid(void *ch, u32 pid)
{
	unsigned long flags;
	typeof(&secch[0]) c;

	spin_lock_irqsave(&seclock, flags);
	c = SEC_FIND(secch, ch, ch, true);
	if (c) {
		if (!c->pid && !c->mask)
			c->tid = TID_NONE;
		c->pid = pid;
	}
	spin_unlock_irqrestore(&seclock, flags);
}

/* the table of a filter that is set, onto its channel if it has one */
static void sec_filter(void *flt, const u8 *fs)
{
	unsigned long flags;
	typeof(&secflt[0]) f;
	typeof(&secch[0]) c;

	spin_lock_irqsave(&seclock, flags);
	f = SEC_FIND(secflt, flt, flt, true);
	if (f) {
		f->mask = fs[22];
		f->tid = fs[4] & f->mask;
		c = f->ch ? SEC_FIND(secch, ch, f->ch, false) : NULL;
		if (c) {
			c->tid = f->tid;
			c->mask = f->mask;
		}
	}
	spin_unlock_irqrestore(&seclock, flags);
}

static void sec_attach(void *ch, void *flt, bool on)
{
	unsigned long flags;
	typeof(&secflt[0]) f;
	typeof(&secch[0]) c;

	spin_lock_irqsave(&seclock, flags);
	f = SEC_FIND(secflt, flt, flt, false);
	c = SEC_FIND(secch, ch, ch, on);
	if (f)
		f->ch = on ? ch : NULL;
	if (c) {
		c->tid = on && f ? f->tid : TID_NONE;
		c->mask = on && f ? f->mask : 0;
	}
	spin_unlock_irqrestore(&seclock, flags);
}

static void sec_filter_gone(void *flt)
{
	unsigned long flags;
	typeof(&secflt[0]) f;

	spin_lock_irqsave(&seclock, flags);
	f = SEC_FIND(secflt, flt, flt, false);
	if (f)
		f->flt = NULL;
	spin_unlock_irqrestore(&seclock, flags);
}

static void sec_buffer(void *cbuf, void *ch)
{
	unsigned long flags;
	typeof(&seccb[0]) b;

	spin_lock_irqsave(&seclock, flags);
	b = SEC_FIND(seccb, cbuf, cbuf, true);
	if (b) {
		b->ch = ch;
		b->hdr_in = false;
	}
	spin_unlock_irqrestore(&seclock, flags);
}

/* the channel a buffer was attached to, NULL = not seen */
static void *sec_buffer_ch(void *cbuf)
{
	unsigned long flags;
	typeof(&seccb[0]) b;
	void *ch = NULL;

	spin_lock_irqsave(&seclock, flags);
	b = SEC_FIND(seccb, cbuf, cbuf, false);
	if (b)
		ch = b->ch;
	spin_unlock_irqrestore(&seclock, flags);
	return ch;
}

static void sec_buffer_gone(void *cbuf)
{
	unsigned long flags;
	typeof(&seccb[0]) b;

	spin_lock_irqsave(&seclock, flags);
	b = SEC_FIND(seccb, cbuf, cbuf, false);
	if (b)
		b->cbuf = NULL;
	spin_unlock_irqrestore(&seclock, flags);
}

static void sec_channel_gone(void *ch)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&seclock, flags);
	for (i = 0; i < MAX_SECF; i++) {
		if (secch[i].ch == ch)
			secch[i].ch = NULL;
		if (secflt[i].ch == ch)
			secflt[i].ch = NULL;
		if (seccb[i].ch == ch)
			seccb[i].cbuf = NULL;
	}
	spin_unlock_irqrestore(&seclock, flags);
}

/* the ca descriptors in a pmt's descriptor loop, each pair once */
static void pmt_ca(const u8 *d, int len, u32 *ca, int *n)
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

/* a pmt read: its service's entry, else the oldest; under seclock */
static void pmt_take(const u8 *b, int len)
{
	struct pmtc p = { .nes = 0 }, *c = NULL;
	int i, pos, end, l;

	end = min_t(int, 3 + (((b[1] & 0x0f) << 8) | b[2]) - 4, len);
	if (end < 12)
		return;
	p.sid = (b[3] << 8) | b[4];
	p.es[p.nes++] = ((b[8] & 0x1f) << 8) | b[9];		/* the pcr */
	l = ((b[10] & 0x0f) << 8) | b[11];
	if (12 + l <= end)
		pmt_ca(b + 12, l, p.ca, &p.nca);
	pos = 12 + l;
	while (pos + 5 <= end && p.nes < PMT_PIDS) {
		l = ((b[pos + 3] & 0x0f) << 8) | b[pos + 4];
		p.es[p.nes++] = ((b[pos + 1] & 0x1f) << 8) | b[pos + 2];
		if (pos + 5 + l <= end)
			pmt_ca(b + pos + 5, l, p.ca, &p.nca);
		pos += 5 + l;
	}
	p.ns = ktime_get_ns();
	for (i = 0; i < MAX_PMTC; i++)
		if (pmtc[i].nes && pmtc[i].sid == p.sid) {
			c = &pmtc[i];
			break;
		} else if (!c || pmtc[i].ns < c->ns) {
			c = &pmtc[i];
		}
	if (c->sid != p.sid || c->nes != p.nes || memcmp(c->es, p.es, sizeof(p.es)))
		pmt_gen++;
	*c = p;
}

/* a whole section read from a channel's buffer; under seclock */
static void sec_take(const u8 *b, int len, u16 pid, u16 tid)
{
	int sl = ((b[1] & 0x0f) << 8) | b[2], tsid, onid = -1;

	/* a long section, the one in force */
	if (!(b[1] & 0x80) || sl < 9 || 3 + sl > len || !(b[5] & 1))
		return;
	if (b[0] == 0x02 && tid == 0x02) {
		pmt_take(b, len);
		return;
	}
	if ((b[0] == 0x00 && pid == 0x00) || (b[0] == 0x42 && pid == 0x11)) {	/* pat, sdt actual */
		tsid = (b[3] << 8) | b[4];
		if (b[0] == 0x42)
			onid = (b[8] << 8) | b[9];
	} else if (pid == 0x12 && (b[0] == 0x4e || (b[0] >= 0x50 && b[0] <= 0x5f))) {	/* eit actual */
		if (sl < 11)
			return;
		tsid = (b[8] << 8) | b[9];
		onid = (b[10] << 8) | b[11];
	} else {
		return;
	}
	if (ts_tsid != (0x10000 | tsid)) {
		ts_tsid = 0x10000 | tsid;
		ts_onid = 0;
	}
	if (onid >= 0)
		ts_onid = 0x10000 | onid;
}

/* the channel that writes into a buffer, as cnxt_cbuf_get_attachment(buffer,
 * 1) has it, read without its lock: a probe must not wait */
static void *cbuf_writer(void *cbuf)
{
	unsigned long a, b, c = 0, d = 0;

	if (probe_kernel_read(&a, cbuf + 24, sizeof(a)) || a < PAGE_OFFSET ||
	    probe_kernel_read(&b, (void *)a + 112, sizeof(b)))
		return NULL;
	if (b >= PAGE_OFFSET && probe_kernel_read(&c, (void *)b + 4, sizeof(c)))
		c = 0;
	if (probe_kernel_read(&d, (void *)a + 120, sizeof(d)))
		d = 0;
	return (void *)(c ? c : d);
}

/* is a channel one with a table filter on a pid of interest */
static bool sec_wanted(void *ch)
{
	unsigned long flags;
	typeof(&secch[0]) c;
	bool want;

	if (!ch)
		return false;
	spin_lock_irqsave(&seclock, flags);
	c = SEC_FIND(secch, ch, ch, false);
	want = c && (c->tid == 0x02 || c->pid == 0x00 || c->pid == 0x11 || c->pid == 0x12);
	spin_unlock_irqrestore(&seclock, flags);
	return want;
}

/* what a read of a buffer gave: a section's head, the rest of it, or a whole one */
/* the mpeg crc over a whole section, 0 when it holds */
static bool sec_crc_ok(const u8 *d, u32 len)
{
	u32 crc = 0xffffffff, sl = ((d[1] & 0x0f) << 8) | d[2], i;
	int k;

	if (3 + sl > len || sl < 4)
		return false;
	for (i = 0; i < 3 + sl; i++) {
		crc ^= (u32)d[i] << 24;
		for (k = 0; k < 8; k++)
			crc = crc & 0x80000000 ? (crc << 1) ^ 0x04c11db7 : crc << 1;
	}
	return !crc;
}

static void sec_data(void *cbuf, void *ch, const u8 *d, u32 n)
{
	unsigned long flags;
	typeof(&seccb[0]) b;
	typeof(&secch[0]) c;
	u16 pid, tid;

	spin_lock_irqsave(&seclock, flags);
	b = SEC_FIND(seccb, cbuf, cbuf, true);
	c = ch ? SEC_FIND(secch, ch, ch, false) : NULL;
	if (!b || (ch && !c) || !n)
		goto out;
	if (c) {
		pid = c->pid;
		tid = c->tid;
	} else {
		/* pat and pmt go by their table id alone, checked by crc */
		tid = n != 3 && b->hdr_in ? b->hdr[0] : d[0];
		if (tid == 0x00)
			pid = 0x00;
		else if (tid == 0x02)
			pid = 0x1fff;
		else
			goto out;
	}
	if (n == 3) {
		memcpy(b->hdr, d, 3);
		b->hdr_in = true;
	} else if (b->hdr_in && n == (((b->hdr[1] & 0x0f) << 8) | b->hdr[2])) {
		b->hdr_in = false;
		memcpy(secbuf, b->hdr, 3);
		memcpy(secbuf + 3, d, min_t(u32, n, sizeof(secbuf) - 3));
		if (c || sec_crc_ok(secbuf, min_t(u32, n + 3, sizeof(secbuf))))
			sec_take(secbuf, min_t(u32, n + 3, sizeof(secbuf)), pid, tid);
	} else {
		b->hdr_in = false;
		if (n >= 12 && 3 + (((d[1] & 0x0f) << 8) | d[2]) <= n &&
		    (c || sec_crc_ok(d, min_t(u32, n, sizeof(secbuf)))))
			sec_take(d, min_t(u32, n, sizeof(secbuf)), pid, tid);
	}
out:
	spin_unlock_irqrestore(&seclock, flags);
}

/* the service the decoder plays: the one whose pmt names its picture's pid */
static u16 svc_sid(void)
{
	unsigned long flags;
	u64 best = 0;
	u16 sid = 0;
	int i, j;

	if (!sess)
		return 0;
	spin_lock_irqsave(&seclock, flags);
	for (i = 0; i < MAX_PMTC; i++)
		for (j = 0; j < pmtc[i].nes; j++)
			if (pmtc[i].es[j] == vpid && pmtc[i].ns > best) {
				best = pmtc[i].ns;
				sid = pmtc[i].sid;
			}
	spin_unlock_irqrestore(&seclock, flags);
	return sid;
}

/* the pids the pmt of the service the decoder plays names, its pcr first */
static int svc_es(u16 *out, int max)
{
	unsigned long flags;
	u64 best = 0;
	int i, j, n = 0, at = -1;

	spin_lock_irqsave(&seclock, flags);
	for (i = 0; i < MAX_PMTC; i++)
		for (j = 0; j < pmtc[i].nes; j++)
			if (pmtc[i].es[j] == vpid && pmtc[i].ns > best) {
				best = pmtc[i].ns;
				at = i;
			}
	for (j = 0; at >= 0 && j < pmtc[at].nes && n < max; j++)
		out[n++] = pmtc[at].es[j];
	spin_unlock_irqrestore(&seclock, flags);
	return n;
}

/* the ca system and ecm pid pairs the service's pmt names and whose ecms
 * are read, "" = none known */
static int svc_ecm(char *b, size_t size, u16 sid, const char *sep)
{
	unsigned long flags;
	int i, j, k, len = 0;

	if (size)
		b[0] = 0;
	if (!sid)
		return 0;
	spin_lock_irqsave(&seclock, flags);
	for (i = 0; i < MAX_PMTC && !(pmtc[i].nes && pmtc[i].sid == sid); i++)
		;
	for (j = 0; i < MAX_PMTC && j < pmtc[i].nca; j++)
		for (k = 0; k < MAX_SECF; k++)
			if (secch[k].ch && secch[k].mask >= 0xf0 && (secch[k].tid & 0xf0) == 0x80 &&
			    secch[k].pid == (pmtc[i].ca[j] & 0x1fff)) {
				len += scnprintf(b + len, size - len, "%s%04X:%04X", len ? sep : "",
						 pmtc[i].ca[j] >> 16, pmtc[i].ca[j] & 0x1fff);
				break;
			}
	spin_unlock_irqrestore(&seclock, flags);
	return len;
}

static int pl_id(char *b, size_t n, u32 id)
{
	return id ? scnprintf(b, n, "0x%04X", id & 0xffff) : scnprintf(b, n, "-");
}

static void cwlog_fill(struct cwlog *c, const u8 *cw)
{
	memset(c, 0, sizeof(*c));
	c->real_ns = ktime_to_ns(ktime_get_real());
	memcpy(c->cw, cw, 8);
	c->node = tap_unit;
	c->vpid = sess ? (int)vpid : -1;
	c->apid = apid_now ? (int)apid_now : -1;
	c->sid = svc_sid();
}

/* under the lock */
static void late_note(int parity, const u8 *cw, int late, int from, int to, int result)
{
	struct cwlog c;
	unsigned long flags;

	cwlog_fill(&c, cw);
	c.late = late;
	c.from = from;
	c.to = to;
	c.result = result;
	if (line_on) {
		c.buf_kb = line_used(&line) >> 10;
		c.buf_size_kb = line.size >> 10;
	}
	spin_lock_irqsave(&cwlock, flags);
	late_log[late_n++ % CWLOG_N] = c;
	spin_unlock_irqrestore(&cwlock, flags);
	set_bit(0, &cwlog_new);
}

/* the one slot is the main picture's once the softcam names it csa-alt */
bool dmxcsa_main_slot(const struct slot *s)
{
	return s == &slots[SLOT] && sess && s->algo == ALGO_CSA_ALT;
}

/* a new word that does not open its period. From the engine, under the lock. */
void dmxcsa_badcw(const struct engine *e, const u8 *cw)
{
	struct cwlog c;
	unsigned long flags;

	/* a forged word was judged: the test has done its work */
	if (cw[0] == 0xba && cw[1] == 0xd0)
		WRITE_ONCE(forging.left, 0);
	cwlog_fill(&c, cw);
	spin_lock_irqsave(&cwlock, flags);
	bad_log[bad_n++ % CWLOG_N] = c;
	spin_unlock_irqrestore(&cwlock, flags);
	set_bit(1, &cwlog_new);
}

/* the decoder here keeps its own time line over a dark period: nothing to
 * set up anew */
void dmxcsa_resync(int node)
{
	if (debug)
		say("demux%d: a word opens again after a dark period, the path stays", node);
}

/*
 * What happened to a service that its viewer should hear of goes out as a
 * change uevent of the module, DMXCSA_EVENT naming it and DMXCSA_DEMUX the
 * node. Noted wherever it happens, sent from the worker with no lock held.
 */
static unsigned long event_nodes[DMXCSA_EV_N];	/* a bit per node */

void dmxcsa_event(int what, int node)
{
	if (what >= 0 && what < DMXCSA_EV_N && node >= 0 && node < BITS_PER_LONG)
		set_bit(node, &event_nodes[what]);
}

static void event_tell(void)
{
	static const char *const name[DMXCSA_EV_N] = { "raised", "limit", "badcw" };
	int what, node;

	for (what = 0; what < DMXCSA_EV_N; what++) {
		unsigned long nodes = xchg(&event_nodes[what], 0);

		for (node = 0; nodes; node++, nodes >>= 1) {
			char ev[32], dmx[24];
			char *envp[] = { ev, dmx, NULL };

			if (!(nodes & 1))
				continue;
			snprintf(ev, sizeof(ev), "DMXCSA_EVENT=%s", name[what]);
			snprintf(dmx, sizeof(dmx), "DMXCSA_DEMUX=%d", node);
			kobject_uevent_env(&THIS_MODULE->mkobj.kobj, KOBJ_CHANGE, envp);
		}
	}
}

static ssize_t drops_show(MODATTR_CONST struct module_attribute *a, MODATTR_OWNER *k,
			 char *buf)
{
	static const char *const name[DROP_N] = {
		"tap-overflow", "tap-gap", "line-full", "line-skip", "pace-full",
		"pace-late", "write-fail", "further", "decoder-unfed",
	};
	struct droplog c;
	struct cwlog t;
	unsigned long flags;
	unsigned int i, n0;
	int len = 0;

	spin_lock_irqsave(&cwlock, flags);
	n0 = drop_n;
	spin_unlock_irqrestore(&cwlock, flags);
	for (i = n0 > CWLOG_N ? n0 - CWLOG_N : 0; i < n0; i++) {
		spin_lock_irqsave(&cwlock, flags);
		c = drop_log[i % CWLOG_N];
		spin_unlock_irqrestore(&cwlock, flags);
		len += fmt_local(buf + len, PAGE_SIZE - len, c.real_ns);
		len += scnprintf(buf + len, PAGE_SIZE - len, "  kind=%s count=%llu", name[c.kind],
				 c.count);
		if (c.bytes)
			len += scnprintf(buf + len, PAGE_SIZE - len, " kb=%llu", (c.bytes + 1023) >> 10);
		if (c.kind == DROP_LINE_FULL)
			len += scnprintf(buf + len, PAGE_SIZE - len, " buffer=%d/%dKB", c.a, c.b);
		else if (c.kind == DROP_PACE_FULL)
			len += scnprintf(buf + len, PAGE_SIZE - len, " lead=%dms", c.a);
		else if (c.kind == DROP_PACE_LATE)
			len += scnprintf(buf + len, PAGE_SIZE - len, " late=%dms lead=%dms", c.a, c.b);
		else if (c.kind == DROP_UNFED)
			len += scnprintf(buf + len, PAGE_SIZE - len, " longest=%dms", c.a);
		else if (c.kind == DROP_WRITE)
			len += scnprintf(buf + len, PAGE_SIZE - len, " error=%d", c.a);
		t.vpid = c.vpid;
		t.apid = c.apid;
		t.node = c.node;
		t.sid = c.sid;
		len += cwlog_service(buf + len, PAGE_SIZE - len, &t);
		len += scnprintf(buf + len, PAGE_SIZE - len, "\n");
	}
	return len;
}

static struct module_attribute drops_attr = __ATTR_RO(drops);

/* ---------------------------------------------------- the picture shown */

/*
 * The picture the decoder reports, as its event 19 carries it to neutrino:
 * coded size at 0, frame rate code at 8, interlaced at 12, and when the
 * byte at 20 is set the shown size at 22.
 */
static u8 vinfo[28];
static bool vinfo_ok;

/* size, interlaced and frame rate in mHz; false = none reported */
static bool video_info(unsigned int *x, unsigned int *y, bool *ilace, unsigned int *mhz)
{
	static const unsigned int rate[] = {
		23976, 24000, 25000, 29970, 30000, 50000, 59940, 60000
	};
	u8 v[28];

	if (!READ_ONCE(vinfo_ok))
		return false;
	memcpy(v, vinfo, sizeof(v));
	*x = v[20] ? get_unaligned_le16(v + 22) : get_unaligned_le16(v);
	*y = v[20] ? get_unaligned_le16(v + 24) : get_unaligned_le16(v + 2);
	*ilace = v[12];
	*mhz = v[8] < ARRAY_SIZE(rate) ? rate[v[8]] : 0;
	return *x && *y;
}

/* the picture the service sends; read before the lock */
static void video_text(char *out, size_t size)
{
	unsigned int x, y, fr;
	bool il;
	int len;

	if (!video_info(&x, &y, &il, &fr)) {
		snprintf(out, size, "none");
		return;
	}
	len = scnprintf(out, size, "%ux%u %s", x, y, il ? "interlaced" : "progressive");
	if (fr % 1000)
		len += scnprintf(out + len, size - len, ", %u.%03u fps", fr / 1000, fr % 1000);
	else if (fr)
		scnprintf(out + len, size - len, ", %u fps", fr / 1000);
}

static int path_video(char *b, size_t n, unsigned int *fps)
{
	unsigned int x, y, fr;
	bool il;

	*fps = 0;
	if (!video_info(&x, &y, &il, &fr))
		return scnprintf(b, n, "-");
	*fps = fr / 1000;
	return scnprintf(b, n, "%ux%u%c", x, y, il ? 'i' : 'p');
}

/* ------------------------------------------------------- sysfs: outputs */

/*
 * /sys/module/dmxcsa/outputs: a line for each place descrambled data goes
 * to, as on the other boxes; here only the decoder. Service and transport
 * stream come from the tables neutrino reads, the tuner from its last tune.
 */
/* the readers' lines of outputs, as main.c's for a reader: role dvr, no
 * decoder, counts of its own engine since it came up */
static int readers_lines(char *buf, size_t size, u16 sid, int ms, int aut, u64 raises)
{
	u64 now_ns = ktime_get_ns();
	int i, len = 0, lead;

	mutex_lock(&lk);
	for (i = 0; i < MAX_RDR; i++) {
		struct crdr *r = &rdr[i];
		struct engine_count c = {0};
		bool has_lead;
		int kp;

		if (!r->eng || r->gone)
			continue;
		engine_count_add(r->eng, &c);
		kp = engine_parity(r->eng);
		has_lead = engine_lead(r->eng, &lead);
		len += scnprintf(buf + len, size - len, "demux%d fe=", r->unit);
		if (READ_ONCE(sess_fe) >= 0)
			len += scnprintf(buf + len, size - len, "%d", READ_ONCE(sess_fe));
		else
			len += scnprintf(buf + len, size - len, "-");
		len += scnprintf(buf + len, size - len, " sid=");
		len += pl_id(buf + len, size - len, sid);
		len += scnprintf(buf + len, size - len, " tsid=");
		len += pl_id(buf + len, size - len, READ_ONCE(ts_tsid));
		len += scnprintf(buf + len, size - len, " onid=");
		len += pl_id(buf + len, size - len, READ_ONCE(ts_onid));
		len += scnprintf(buf + len, size - len, " role=dvr dec=- shadow=- decsid=- ecm=");
		if (!svc_ecm(buf + len, size - len, sid, "/"))
			len += scnprintf(buf + len, size - len, "-");
		else
			len += strlen(buf + len);
		len += scnprintf(buf + len, size - len, " even=%llu odd=%llu key=%s lead=",
				 c.cw[0], c.cw[1], kp < 0 ? "-" : kp ? "odd" : "even");
		if (has_lead)
			len += scnprintf(buf + len, size - len, "%d", lead);
		else
			len += scnprintf(buf + len, size - len, "-");
		len += scnprintf(buf + len, size - len,
				 " delay=%d auto=%d raised=%llu ahead=0 video=- fps=0 since=%llu",
				 ms, aut, raises, div_u64(now_ns - r->start_ns, NSEC_PER_MSEC));
		len += scnprintf(buf + len, size - len,
				 " scrambled=%llu descrambled=%llu nokey=%llu pesbad=%llu"
				 " dropped=%llu werrs=0 bytes=%llu\n",
				 c.scrambled, c.descrambled, c.nokey, c.pes_bad,
				 r->line.dropped, r->bytes);
	}
	mutex_unlock(&lk);
	return len;
}

static ssize_t outputs_show(MODATTR_CONST struct module_attribute *a, MODATTR_OWNER *k,
			  char *buf)
{
	struct totals now, base;
	char video[24];
	unsigned int fps;
	u64 since;
	int len = 0, kp, ms, aut, lead;
	u64 raises;
	bool sw, has_lead;
	u16 sid;

	if (!active_now())
		return 0;
	path_video(video, sizeof(video), &fps);
	sid = svc_sid();
	mutex_lock(&lk);
	now = tot;
	base = tot_base;
	since = div_u64(local_clock() - sess_ns, NSEC_PER_MSEC);
	sw = swapped;
	kp = engine_parity(eng);
	ms = line_on ? nd.ms : 0;
	aut = line_on && nd.automatic;
	raises = nd.raises;
	has_lead = engine_lead(eng, &lead);
	mutex_unlock(&lk);
	len += scnprintf(buf + len, PAGE_SIZE - len, "demux%d fe=", tap_unit);
	if (READ_ONCE(sess_fe) >= 0)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%d", READ_ONCE(sess_fe));
	else
		len += scnprintf(buf + len, PAGE_SIZE - len, "-");
	len += scnprintf(buf + len, PAGE_SIZE - len, " sid=");
	len += pl_id(buf + len, PAGE_SIZE - len, sid);
	len += scnprintf(buf + len, PAGE_SIZE - len, " tsid=");
	len += pl_id(buf + len, PAGE_SIZE - len, READ_ONCE(ts_tsid));
	len += scnprintf(buf + len, PAGE_SIZE - len, " onid=");
	len += pl_id(buf + len, PAGE_SIZE - len, READ_ONCE(ts_onid));
	len += scnprintf(buf + len, PAGE_SIZE - len, " role=main dec=0 shadow=");
	if (sw)
		len += scnprintf(buf + len, PAGE_SIZE - len, "demux%d", DMA_UNIT);
	else
		len += scnprintf(buf + len, PAGE_SIZE - len, "-");
	len += scnprintf(buf + len, PAGE_SIZE - len, " decsid=");
	len += pl_id(buf + len, PAGE_SIZE - len, sid);
	len += scnprintf(buf + len, PAGE_SIZE - len, " ecm=");
	if (!svc_ecm(buf + len, PAGE_SIZE - len, sid, ","))
		len += scnprintf(buf + len, PAGE_SIZE - len, "-");
	else
		len += strlen(buf + len);
	len += scnprintf(buf + len, PAGE_SIZE - len,
			 " even=%llu odd=%llu key=%s lead=",
			 now.cw[0] - base.cw[0], now.cw[1] - base.cw[1],
			 kp < 0 ? "-" : kp ? "odd" : "even");
	if (has_lead)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%d", lead);
	else
		len += scnprintf(buf + len, PAGE_SIZE - len, "-");
	len += scnprintf(buf + len, PAGE_SIZE - len,
			 " delay=%d auto=%d raised=%llu ahead=0 video=%s fps=%u since=%llu",
			 ms, aut, raises, video, fps, since);
	len += scnprintf(buf + len, PAGE_SIZE - len,
			 " scrambled=%llu descrambled=%llu nokey=%llu pesbad=%llu"
			 " dropped=%llu werrs=%llu bytes=%llu\n",
			 now.scr - base.scr, now.desc - base.desc, now.nokey - base.nokey,
			 now.pes_bad - base.pes_bad, now.tap_ovf - base.tap_ovf,
			 now.werrs - base.werrs, now.bytes - base.bytes);
	len += readers_lines(buf + len, PAGE_SIZE - len, sid, ms, aut, raises);
	return len;
}

static struct module_attribute outputs_attr = __ATTR_RO(outputs);

static struct module_attribute *attrs[] = {
	&active_attr, &shadows_attr, &latecw_attr, &badcw_attr, &drops_attr, &outputs_attr,
};

/* -------------------------------------------------------------- worker */

/* the last second's load */
static void load_tick(void)
{
	u64 now = local_clock();
	u64 span = now - load_tick_ns;

	if (!active_now()) {
		load_worker = 0;
		load_tick_ns = 0;
		return;
	}
	if (load_tick_ns && span < NSEC_PER_SEC)
		return;
	if (load_tick_ns)
		load_worker = (u32)div64_u64((tot.cpu_ns - load_cpu_ns) * 1000,
					     span * num_online_cpus());
	load_tick_ns = now;
	load_cpu_ns = tot.cpu_ns;
}

static void worker(struct work_struct *ws)
{
	bool more;
	u64 t0;

	hold_tell();
	mutex_lock(&lk);
	own = current;
	if (atomic_xchg(&cw_gone, 0)) {
		cw_tgid = 0;
		hand_back("softcam gone");
	}
	if (!enabled && sess)
		hand_back("disabled");
	if (enabled)
		session_poll();
	t0 = local_clock();
	cycle();
	offsets();
	tot.cpu_ns += local_clock() - t0;
	/* the engine counts for /proc/dmxcsa as the descrambler before it did */
	tot.scr = st_scrambled;
	tot.desc = st_descrambled;
	tot.nokey = st_nokey;
	tot.pes_ok = st_pes_ok;
	tot.pes_bad = st_pes_bad;
	tot.cw[0] = st_cw[0];
	tot.cw[1] = st_cw[1];
	load_tick();
	more = rec_more;
	rec_more = false;
	own = NULL;
	mutex_unlock(&lk);
	active_tell();
	cwlog_tell();
	event_tell();
	schedule_delayed_work(&work, more ? 0 : max(1, HZ / 100));
}

/* -------------------------------------------------------- the probes */

/* neutrino's live video decoder handle (r0 of the internal worker) */
static int cap_dec(struct kprobe *p, struct pt_regs *regs)
{
	if (own == current)
		return 0;
	if (regs->ARM_r1 == 9 && regs->ARM_r2 >= PAGE_OFFSET) {
		memcpy(nt9, (void *)regs->ARM_r2, sizeof(nt9));
		nt9_have = true;
	}
	live_dec = (void *)regs->ARM_r0;
	/* neutrino flushes the decoder's video buffer right before unit 1 */
	if (!swapped && regs->ARM_r1 == 1 && last_flush)
		live_vbuf = last_flush;
	return 0;
}

static int cap_flush(struct kprobe *p, struct pt_regs *regs)
{
	unsigned int n;

	if (own == current)
		return 0;
	n = fln++ % NFL;
	last_flush = (void *)regs->ARM_r0;
	flr[n].buf = last_flush;
	flr[n].task = current->pid;
	flr[n].at = jiffies;
	return 0;
}

static int cap_pid(struct kprobe *p, struct pt_regs *regs)
{
	void *ch = (void *)regs->ARM_r0;
	int i;

	if (own == current)
		return 0;
	if (ch && regs->ARM_r1 < 0x1fff)
		sec_pid(ch, regs->ARM_r1);
	if (!ch || ch == vid_ch || ch == aud_ch || ch == tap_ch || ch == tap_ch2 ||
	    regs->ARM_r1 >= 0x1fff)
		return 0;
	for (i = 0; i < pidmap_n && pidmap[i].ch != ch; i++)
		;
	if (i < 24) {
		pidmap[i].ch = ch;
		pidmap[i].pid = regs->ARM_r1;
		if (i == pidmap_n) {
			pidmap[i].on = false;
			pidmap_n++;
		}
	}
	if (aswapped && ch == live_ach)
		live_apid = regs->ARM_r1;
	return 0;
}

/* the tables others read, see sec_take(): who reads what on which channel */
static int cap_setflt(struct kprobe *p, struct pt_regs *regs)
{
	if (own != current && regs->ARM_r0 && regs->ARM_r1 >= PAGE_OFFSET)
		sec_filter((void *)regs->ARM_r0, (const u8 *)regs->ARM_r1);
	return 0;
}

static int cap_attflt(struct kprobe *p, struct pt_regs *regs)
{
	if (own != current && regs->ARM_r0 && regs->ARM_r1)
		sec_attach((void *)regs->ARM_r0, (void *)regs->ARM_r1, true);
	return 0;
}

static int cap_detflt(struct kprobe *p, struct pt_regs *regs)
{
	if (own != current && regs->ARM_r0 && regs->ARM_r1)
		sec_attach((void *)regs->ARM_r0, (void *)regs->ARM_r1, false);
	return 0;
}

static int cap_closeflt(struct kprobe *p, struct pt_regs *regs)
{
	if (own != current && regs->ARM_r0)
		sec_filter_gone((void *)regs->ARM_r0);
	return 0;
}

/* a channel's output buffer: (channel, type, index, buffer) */
static int cap_chatt(struct kprobe *p, struct pt_regs *regs)
{
	if (own != current && regs->ARM_r0 && regs->ARM_r3 >= PAGE_OFFSET)
		sec_buffer((void *)regs->ARM_r3, (void *)regs->ARM_r0);
	return 0;
}

static int cap_cbclose(struct kprobe *p, struct pt_regs *regs)
{
	if (own != current && regs->ARM_r0) {
		sec_buffer_gone((void *)regs->ARM_r0);
		rdr_gone((void *)regs->ARM_r0);
		rec_seen_drop((void *)regs->ARM_r0);
	}
	return 0;
}

static int cap_chclose(struct kprobe *p, struct pt_regs *regs)
{
	if (own != current && regs->ARM_r0)
		sec_channel_gone((void *)regs->ARM_r0);
	return 0;
}

/* cnxt_cbuf_read_data(buffer, kernel buffer, length, &done) */
struct rd_at {
	void *cbuf, *ch;
	const u8 *d;
	u32 *done;
};

static int rd_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct rd_at *a = (struct rd_at *)ri->data;

	if (own == current || regs->ARM_r0 < PAGE_OFFSET || regs->ARM_r1 < PAGE_OFFSET ||
	    regs->ARM_r3 < PAGE_OFFSET)
		return 1;
	/* our own record of the attach first: the driver's field names
	 * something else for neutrino's buffers */
	a->ch = sec_buffer_ch((void *)regs->ARM_r0);
	if (!a->ch)
		a->ch = cbuf_writer((void *)regs->ARM_r0);
	/* a buffer attached before we loaded has no channel known to us:
	 * sec_data then goes by the table id */
	if (a->ch && !sec_wanted(a->ch))
		return 1;
	a->cbuf = (void *)regs->ARM_r0;
	a->d = (const u8 *)regs->ARM_r1;
	a->done = (u32 *)regs->ARM_r3;
	return 0;
}

static int rd_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct rd_at *a = (struct rd_at *)ri->data;
	long rc = regs_return_value(regs);

	if (rc == 0 || rc == 94)
		sec_data(a->cbuf, a->ch, a->d, READ_ONCE(*a->done));
	return 0;
}

static struct kretprobe rdprobe = {
	.kp.symbol_name = "cnxt_cbuf_read_data",
	.entry_handler = rd_entry,
	.handler = rd_ret,
	.data_size = sizeof(struct rd_at),
	.maxactive = 8,
};

static int cap_astart(struct kprobe *p, struct pt_regs *regs)
{
	unsigned int i;

	if (aswapped || own == current)
		return 0;
	live_adec = (void *)regs->ARM_r0;
	/* cAudio::Start flushes its buffer first, then the pcm buffers */
	nacand = 0;
	for (i = 1; i <= NFL && i <= fln; i++) {
		unsigned int n = (fln - i) % NFL;

		if (flr[n].task == current->pid && time_before(jiffies, flr[n].at + 2 * HZ))
			acand[nacand++] = flr[n].buf;
	}
	live_abuf = NULL;
	afail = false;
	return 0;
}

static int cap_vstart(struct kprobe *p, struct pt_regs *regs)
{
	if (own == current)
		return 0;
	live_dec = (void *)regs->ARM_r0;
	vrun = true;
	return 0;
}

/* opening a playback demux takes 16 blocks of the 72 the driver has for all
 * buffers, one per request it can queue; then the softcam gets none for its
 * filters. ours never has more than a few under way */
static int cap_vsm(struct kprobe *p, struct pt_regs *regs)
{
	u32 *a = (u32 *)regs->ARM_r1;

	if (own != current || (unsigned long)a < PAGE_OFFSET)
		return 0;
	if (a[0] == 16)
		a[0] = DMA_QUEUE;
	return 0;
}

/*
 * The softcam lets go of the driver: it closes its file when it ends, by
 * itself when stopped or at its exit when killed. The words it gave are
 * stale from then on, so the worker hands the session back.
 */
static int cap_close(struct kprobe *p, struct pt_regs *regs)
{
	if (cw_tgid && current->tgid == cw_tgid)
		atomic_set(&cw_gone, 1);
	return 0;
}

static int cap_vnote(struct kprobe *p, struct pt_regs *regs)
{
	u8 v[28];

	if (regs->ARM_r1 != 19 || regs->ARM_r2 < PAGE_OFFSET ||
	    probe_kernel_read(v, (void *)regs->ARM_r2, sizeof(v)))
		return 0;
	memcpy(vinfo, v, sizeof(v));
	vinfo_ok = true;
	return 0;
}

/*
 * The tuner a zap tunes last: neutrino tunes the live one before the
 * service starts, so it is the one feeding the decoder when a session
 * starts; a zap on the same transponder tunes nothing and keeps it.
 */
struct fe_dev {			/* the head of the kernel's struct dvb_device */
	struct list_head l;
	const void *fops;
	void *adapter;
	int type, minor;
	u32 id;
};

static int cap_fe(struct kprobe *p, struct pt_regs *regs)
{
	struct file *f = (struct file *)regs->ARM_r0;
	struct fe_dev *dev;
	u32 id;

	/* FE_SET_PROPERTY or FE_SET_FRONTEND */
	if (_IOC_TYPE(regs->ARM_r1) != 'o' || _IOC_DIR(regs->ARM_r1) != _IOC_WRITE ||
	    (_IOC_NR(regs->ARM_r1) != 82 && _IOC_NR(regs->ARM_r1) != 76) ||
	    probe_kernel_read(&dev, &f->private_data, sizeof(dev)) ||
	    probe_kernel_read(&id, &dev->id, sizeof(id)) || id > 7)
		return 0;
	WRITE_ONCE(last_fe, id);
	return 0;
}

/*
 * A channel opened while the live service is csa-alt (a recording, timeshift
 * or stream of it): opened with descrambling, the hardware runs plain csa over
 * its packets and wrecks them before a reader sees them. Opened without, the
 * packets come as they are sent and the readers' path descrambles them.
 */
static u64 st_chopen_plain;

static int cap_chopen(struct kprobe *p, struct pt_regs *regs)
{
	u8 *attrs = (u8 *)regs->ARM_r2;
	u8 descr = 0, off = 0;

	if (own == current || !attrs || !sess ||
	    READ_ONCE(slots[SLOT].algo) != ALGO_CSA_ALT ||
	    probe_kernel_read(&descr, attrs + 4, 1) || !descr)
		return 0;
	if (!probe_kernel_write(attrs + 4, &off, 1))
		st_chopen_plain++;
	if (debug)
		say("channel of %s/%d opened without descrambling, the service is csa-alt (%llu)",
		    current->comm, current->tgid, st_chopen_plain);
	return 0;
}

static struct kprobe probes[] = {
	{ .symbol_name = "cnxt_dmx_channel_open", .pre_handler = cap_chopen },
	{ .symbol_name = "cnxt_video_set_unit_params", .pre_handler = cap_dec },
	{ .symbol_name = "cnxt_cbuf_flush", .pre_handler = cap_flush },
	{ .symbol_name = "cnxt_dmx_set_channel_pid", .pre_handler = cap_pid },
	{ .symbol_name = "cnxt_audio_start", .pre_handler = cap_astart },
	{ .symbol_name = "cnxt_video_start", .pre_handler = cap_vstart },
	{ .symbol_name = "cnxt_vsm_dma_open", .pre_handler = cap_vsm },
	{ .symbol_name = "cnxt_css_module_close", .pre_handler = cap_close },
	{ .symbol_name = "cnxt_css_module_drv_cleanup", .pre_handler = cap_close },
	{ .symbol_name = "cnxt_dmx_set_filter", .pre_handler = cap_setflt },
	{ .symbol_name = "cnxt_dmx_channel_attach_filter", .pre_handler = cap_attflt },
	{ .symbol_name = "cnxt_dmx_channel_detach_filter", .pre_handler = cap_detflt },
	{ .symbol_name = "cnxt_dmx_close_filter", .pre_handler = cap_closeflt },
	{ .symbol_name = "cnxt_dmx_channel_attach", .pre_handler = cap_chatt },
	{ .symbol_name = "cnxt_cbuf_close", .pre_handler = cap_cbclose },
	{ .symbol_name = "cnxt_dmx_channel_close", .pre_handler = cap_chclose },
	{ .symbol_name = "internal_video_notify_all_unit_clients", .pre_handler = cap_vnote },
	{ .symbol_name = "dvb_frontend_ioctl", .pre_handler = cap_fe },
};

#define RS(d, n) do { d = (void *)kallsyms_lookup_name(n); \
	if (!d) { pr_err("dmxcsa: %s missing\n", n); return -ENOENT; } } while (0)
static int resolve(void)
{
	RS(p_open, "cnxt_dmx_open");
	RS(p_close, "cnxt_dmx_close");
	RS(p_dmx_attach, "cnxt_dmx_attach");
	RS(p_dmx_detach, "cnxt_dmx_detach");
	RS(p_ts_attach, "cnxt_tsroute_attach");
	RS(p_ts_detach, "cnxt_tsroute_detach");
	RS(p_chan_open, "cnxt_dmx_channel_open");
	RS(p_chan_close, "cnxt_dmx_channel_close");
	RS(p_chan_attach, "cnxt_dmx_channel_attach");
	RS(p_chan_detach, "cnxt_dmx_channel_detach");
	RS(p_set_pid, "cnxt_dmx_set_channel_pid");
	RS(p_chan_ctrl, "cnxt_dmx_channel_ctrl");
	RS(p_decode_path, "cnxt_dmx_set_channel_decode_path");
	RS(p_vsync, "cnxt_video_sync_stc");
	RS(p_rec_ctrl, "cnxt_dmx_record_ctrl");
	RS(p_cbuf_open, "cnxt_cbuf_open");
	RS(p_cbuf_close, "cnxt_cbuf_close");
	RS(p_cbuf_attach, "cnxt_cbuf_attach");
	p_cbuf_attach3 = (void *)p_cbuf_attach;
	RS(p_cbuf_detach, "cnxt_cbuf_detach");
	p_cbuf_detach3 = (void *)p_cbuf_detach;
	RS(p_cbuf_flush, "cnxt_cbuf_flush");
	RS(p_cbuf_used, "cnxt_cbuf_get_used");
	RS(p_cbuf_read, "cnxt_cbuf_read_data");
	RS(p_cbuf_ptrs, "cnxt_cbuf_get_pointers");
	RS(p_cbuf_who, "cnxt_cbuf_get_attachment");
	RS(p_dma_start, "cnxt_dmx_dma_input_start");
	RS(p_dma_stop, "cnxt_dmx_dma_input_stop");
	RS(p_dma_add, "cnxt_dmx_dma_input_add_buffer");
	RS(p_dma_left, "cnxt_dmx_dma_input_get_num_bytes_left");
	RS(p_vunit, "cnxt_video_set_unit_params");
	RS(p_vstart, "cnxt_video_start");
	RS(p_voff_set, "cnxt_video_set_pts_offset");
	RS(p_voff_get, "cnxt_video_get_pts_offset");
	RS(p_aoff_set, "cnxt_audio_set_pts_offset");
	RS(p_aoff_get, "cnxt_audio_get_pts_offset");
	RS(p_vstop, "cnxt_video_stop");
	RS(p_vflush, "cnxt_video_flush");
	return 0;
}

static int hook_ctrl(void)
{
	unsigned long tgt = kallsyms_lookup_name("cnxt_lnx_dmx_channel_ctrl");
	unsigned long *base = slot - KEY_IDX;
	int i;

	if (!tgt)
		return -ENOENT;
	for (i = 1; i < 100; i++)
		if (base[i] == tgt)
			break;
	if (i == 100)
		return -ENOENT;
	cslot = base + i;
	orig_ctrl = (void *)(*cslot);
	ACCESS_ONCE(*cslot) = (unsigned long)wrap_ctrl;
	smp_wmb();

	/* the readers' reads: without the entry they get what the driver has */
	tgt = kallsyms_lookup_name("cnxt_lnx_cbuf_read_data");
	rdbuf = vmalloc(RBUFSZ);
	/* the buffer entries come before the key's */
	for (i = -100; tgt && rdbuf && i < 100; i++)
		if (slot[i] == tgt)
			break;
	if (tgt && rdbuf && i < 100) {
		rslot = slot + i;
		orig_read = (void *)(*rslot);
		ACCESS_ONCE(*rslot) = (unsigned long)wrap_read;
		smp_wmb();
	} else {
		pr_warn("dmxcsa: no read entry in the driver, readers get it scrambled\n");
	}

	/* the recordings' buffers */
	tgt = kallsyms_lookup_name("cnxt_lnx_cbuf_get_pointers");
	for (i = -100; tgt && rdbuf && i < 100; i++)
		if (slot[i] == tgt)
			break;
	if (tgt && rdbuf && i < 100) {
		pslot = slot + i;
		orig_ptrs = (void *)(*pslot);
		ACCESS_ONCE(*pslot) = (unsigned long)wrap_ptrs;
		smp_wmb();
	} else {
		pr_warn("dmxcsa: no pointer entry in the driver, recordings get it scrambled\n");
	}
	return 0;
}

static void unhook_ctrl(void)
{
	if (!cslot)
		return;
	ACCESS_ONCE(*cslot) = (unsigned long)orig_ctrl;
	if (rslot)
		ACCESS_ONCE(*rslot) = (unsigned long)orig_read;
	if (pslot)
		ACCESS_ONCE(*pslot) = (unsigned long)orig_ptrs;
	smp_wmb();
	msleep(50);
	while (atomic_read(&inflight))
		msleep(10);
	cslot = NULL;
	rslot = NULL;
	pslot = NULL;
}

static int hook_key(void)
{
	unsigned long tgt, init0, cb, cs, ro, *p;
	struct module *mod;

	tgt = kallsyms_lookup_name("cnxt_lnx_dmx_set_channel_key");
	init0 = kallsyms_lookup_name("cnxt_lnx_dmx_init");
	if (!tgt || !init0)
		return -ENOENT;
	preempt_disable();
	mod = __module_text_address(tgt);
	preempt_enable();
	if (!mod)
		return -ENODEV;
	cb = (unsigned long)mod->module_core;
	cs = mod->core_size;
	ro = mod->core_ro_size;
	for (p = (unsigned long *)(cb + ro); (unsigned long)(p + 1) <= cb + cs; p++)
		if (*p == tgt && (unsigned long)(p - KEY_IDX) >= cb + ro &&
		    *(p - KEY_IDX) == init0) {
			slot = p;
			break;
		}
	if (!slot)
		return -ENOENT;
	orig_set_key = (void *)(*slot);
	ACCESS_ONCE(*slot) = (unsigned long)wrap_set_key;
	smp_wmb();
	return 0;
}

static void unhook_key(void)
{
	if (!slot)
		return;
	ACCESS_ONCE(*slot) = (unsigned long)orig_set_key;
	smp_wmb();
	while (atomic_read(&inflight))
		msleep(10);
	msleep(50);
}

/* ------------------------------------------------------------ our units */

/* a record channel on the tap unit, with its buffer; the first one switches
 * the unit to recording, between opening and attaching as neutrino does */
static int open_rec(void **ch, void **buf, u32 size, bool first)
{
	buf_arg_t ba;
	ch_arg_t ca;
	int rc;

	memset(&ba, 0, sizeof(ba));
	ba.type = 1; ba.size = size; ba.u2 = 512; ba.hwm = (size * 7) >> 3; ba.u5 = 512; ba.poolid = 4;
	rc = p_cbuf_open(buf, &ba, NULL, NULL);
	if (rc || !*buf) {
		*buf = NULL;
		return rc ? rc : -EIO;
	}
	memset(&ca, 0, sizeof(ca)); ca.type = 6; ca.u[1] = 2;
	rc = p_chan_open(tap_dev, ch, &ca, NULL, NULL);
	if (rc || !*ch) {
		*ch = NULL;
		return rc ? rc : -EIO;
	}
	if (first)
		p_rec_ctrl(tap_dev, 1);
	p_chan_attach(*ch, 14, 0, *buf);
	p_cbuf_attach3(*buf, 1, *ch);
	p_set_pid(*ch, 0x1fff);
	p_cbuf_flush(*buf, 0);
	return 0;
}

static u32 tap_piece;		/* the tap channel's buffer, as opened */

static int open_tap(void)
{
	dev_arg_t da;
	u32 size = clamp(READ_ONCE(tap_kb), 64, 8192) * 1024;
	int rc;

	memset(&da, 0, sizeof(da));
	da.number = TAP_UNIT_FREE; da.u1 = 1; da.u3 = 3; da.u6 = 1;
	rc = p_open(&tap_dev, &da, NULL, NULL);
	tap_unit = TAP_UNIT_FREE;
	if (rc || !tap_dev) {
		pr_info("dmxcsa: demux%d not there (rc=%d), the tap takes demux%d\n",
			TAP_UNIT_FREE, rc, TAP_UNIT_LAST);
		tap_dev = NULL;
		da.number = TAP_UNIT_LAST;
		rc = p_open(&tap_dev, &da, NULL, NULL);
		tap_unit = TAP_UNIT_LAST;
	}
	if (rc || !tap_dev) {
		pr_err("dmxcsa: demux%d open rc=%d\n", tap_unit, rc);
		tap_dev = NULL;
		return -EIO;
	}
	/* one already on a route is neutrino's: kept as it is */
	tap_route = route_of(tap_dev);
	tap_ts_own = tap_dmx_own = false;
	tapp.node = tap_unit;
	rc = open_rec(&tap_ch, &tap_buf, size, true);
	if (rc) {
		pr_err("dmxcsa: demux%d tap rc=%d\n", tap_unit, rc);
		return -EIO;
	}
	/* one pid per record channel: the sound gets its own */
	rc = open_rec(&tap_ch2, &tap_buf2, size, false);
	if (rc)
		pr_err("dmxcsa: demux%d sound tap rc=%d\n", tap_unit, rc);
	tap_piece = size;
	return 0;
}

static int open_dma_video(void)
{
	dev_arg_t da;
	ch_arg_t ca;
	/* cAudioChannel's open arguments */
	s32 aa[10] = { 2, 1, 0, 9, 157, 6, 0, 0, 0, 0 };
	int rc;

	/* playback demux, as neutrino's movieplayer and timeshift open it:
	 * source 2 (DMA), u3 8 (playback) */
	memset(&da, 0, sizeof(da));
	da.number = DMA_UNIT; da.u1 = 2; da.u3 = 8; da.u6 = 0;
	rc = p_open(&dma_dev, &da, NULL, NULL);
	if (rc || !dma_dev) {
		pr_err("dmxcsa: demux%d open rc=%d\n", DMA_UNIT, rc);
		dma_dev = NULL;
		return -EIO;
	}
	/* the video channel, attached to the decoder's buffer at the take-over */
	memset(&ca, 0, sizeof(ca)); ca.type = 1; ca.u[0] = 1; ca.u[1] = 0; ca.u[2] = 1;
	rc = p_chan_open(dma_dev, &vid_ch, &ca, NULL, NULL);
	if (rc || !vid_ch) {
		pr_err("dmxcsa: demux%d video channel rc=%d\n", DMA_UNIT, rc);
		vid_ch = NULL;
		p_close(dma_dev);
		dma_dev = NULL;
		return -EIO;
	}
	rc = p_chan_open(dma_dev, &aud_ch, (ch_arg_t *)aa, NULL, NULL);
	if (rc) {
		pr_err("dmxcsa: demux%d sound channel rc=%d\n", DMA_UNIT, rc);
		aud_ch = NULL;
	}
	/* the dma input starts with the take-over: earlier it disturbs the
	 * shared clock */
	dma_on = false;
	return 0;
}

static void close_units(void);

/* under the lock, as our own calls */
static int open_units(void)
{
	int rc = open_tap();

	if (rc)
		close_units();
	return rc;
}

static void close_rec(void *ch, void *buf)
{
	if (ch) {
		p_chan_ctrl(ch, 0, 0);
		p_set_pid(ch, 0x1fff);
		if (buf) {
			p_cbuf_detach3(buf, 1, ch);
			p_chan_detach(ch, 14, 0, buf);
		}
		p_chan_close(ch);
	}
	if (buf)
		p_cbuf_close(buf);
}

/*
 * Once open, our units stay until the module goes: closing them while the
 * softcam still had its filters on the tuner's unit left the driver's tables
 * broken, and its next filter close ended in an oops in
 * cnxt_dmx_channel_close with the unit's lock held. Between services the
 * taps only rest, without pids; the playback unit closes.
 */
static void units_rest(void)
{
	dbg_step("units rest");
	if (tap_ch)
		tap_tune(tap_ch, tap_buf, 0x1fff);
	if (tap_ch2)
		tap_tune(tap_ch2, tap_buf2, 0x1fff);
	close_dma();
}

/* the playback unit, opened again with the next take-over */
static void close_dma(void)
{
	if (aud_ch) {
		p_chan_ctrl(aud_ch, 0, 0);
		p_set_pid(aud_ch, 0x1fff);
		p_chan_close(aud_ch);
	}
	if (vid_ch) {
		p_chan_ctrl(vid_ch, 0, 0);
		p_set_pid(vid_ch, 0x1fff);
		p_chan_close(vid_ch);
	}
	if (dma_dev) {
		if (dma_on)
			p_dma_stop(dma_dev, 2, 1);
		p_close(dma_dev);
	}
	aud_ch = vid_ch = NULL;
	dma_dev = NULL;
	dma_on = false;
	fifo_tail = fifo_head;
	dbg_step("dma closed");
}

/* the decoder and sound were handed back before */
static void close_units(void)
{
	dbg_step("closing units");
	close_dma();
	close_rec(tap_ch, tap_buf);
	close_rec(tap_ch2, tap_buf2);
	tap_route_set(NULL);
	if (tap_dev)
		p_close(tap_dev);
	dbg_step("tap closed");
	aud_ch = vid_ch = tap_ch = tap_ch2 = NULL;
	tap_buf = tap_buf2 = NULL;
	dma_dev = tap_dev = NULL;
	dma_on = false;
	units_open = false;
}

static void free_all(void)
{
	int i;

	delay_end();
	rdr_reap(true);
	if (eng)
		engine_free(eng);
	engine_exit();
	vfree(rdbuf);
	if (pbuf)
		dmxcsa_buf_free(pbuf);
	vfree(stage);
	vfree(obuf);
	vfree(w.buf);
	vfree(fifo);
	for (i = 0; i < NCH; i++)
		kfree(chunk[i]);
	kfree(tz_buf);
}

/* ---------------------------------------------------------- /proc/dmxcsa */

#define LABEL	"  %-12s"
#define CONT	"              "	/* a value going on in the next line */
#define TAP_KIND	"%-11s"

static void label(struct seq_file *m, const char *l)
{
	seq_printf(m, LABEL, l);
}

static void show_ts(struct seq_file *m, const char *name, u32 id)
{
	if (id)
		seq_printf(m, "%s 0x%04X  ", name, id & 0xffff);
	else
		seq_printf(m, "%s -       ", name);
}

static void seq_age(struct seq_file *m, u64 ns)
{
	unsigned long s = (unsigned long)div_u64(ns, NSEC_PER_SEC);

	if (s >= 3600)
		seq_printf(m, "%luh %lum", s / 3600, (s / 60) % 60);
	else if (s >= 60)
		seq_printf(m, "%lum %lus", s / 60, s % 60);
	else
		seq_printf(m, "%lus", s);
}

/* the share of one core the work ran over a span, to a tenth; the tap is
 * read by the worker itself */
static void seq_cpu(struct seq_file *m, u64 worker_ns, u64 span)
{
	u64 w = span ? div64_u64(worker_ns * 1000, span) : 0;
	u32 wt;

	w = div_u64_rem(w, 10, &wt);
	seq_printf(m, ", cpu %llu.%u %% of a core (worker %llu.%u, tap reader 0.0)",
		   w, wt, w, wt);
}

#ifdef CONFIG_CPU_FREQ
static const char *cpufreq_gov(const struct cpufreq_policy *pol)
{
	if (pol->governor)
		return pol->governor->name;
	return pol->policy == CPUFREQ_POLICY_PERFORMANCE ? "performance" : "powersave";
}
#endif

/* without cpufreq the cores run at one rate: the platform's pll tells it,
 * once at load, as it logs each time it is asked */
static unsigned int arm_mhz;

static void clock_init(void)
{
	unsigned long (*get)(void) = (void *)kallsyms_lookup_name("get_arm_freq");

	if (get)
		arm_mhz = get() / 1000000;
}

static void show_cpufreq(struct seq_file *m)
{
	int n = 0;
#ifdef CONFIG_CPU_FREQ
	char gov[CPUFREQ_NAME_LEN] = "";
	bool same = true;
	int cpu, pass;
#endif

	label(m, "clock");
#ifdef CONFIG_CPU_FREQ
	/* the first pass only finds out whether all domains run one governor */
	for (pass = 0; pass < 2; pass++) {
		for_each_online_cpu(cpu) {
			struct cpufreq_policy *pol = cpufreq_cpu_get(cpu);

			if (!pol)
				continue;
			if (pol->cpu != cpu) {
				cpufreq_cpu_put(pol);
				continue;
			}
			if (!pass) {
				if (!gov[0])
					snprintf(gov, sizeof(gov), "%s", cpufreq_gov(pol));
				else if (strcmp(gov, cpufreq_gov(pol)))
					same = false;
			} else {
				seq_printf(m, "%scpu%d %u of %u MHz", n++ ? ", " : "", cpu,
					   pol->cur / 1000, pol->cpuinfo.max_freq / 1000);
				if (pol->max < pol->cpuinfo.max_freq)
					seq_printf(m, " limited to %u", pol->max / 1000);
				if (!same)
					seq_printf(m, " (%s)", cpufreq_gov(pol));
			}
			cpufreq_cpu_put(pol);
		}
	}
	if (n && same)
		seq_printf(m, " (%s)", gov);
#endif
	if (!n && arm_mhz)
		seq_printf(m, "%u MHz (no scaling)", arm_mhz);
	else if (!n)
		seq_puts(m, "no cpu frequency scaling");
	seq_puts(m, "\n");
}

static void show_load(struct seq_file *m)
{
	u32 w = READ_ONCE(load_worker);
	unsigned int cores = num_online_cpus();

	label(m, "load");
	seq_printf(m, "%u.%u %% of %u core%s (worker %u.%u, tap reader 0.0)\n",
		   w / 10, w % 10, cores, cores == 1 ? "" : "s", w / 10, w % 10);
}

static void show_since_load(struct seq_file *m, const struct totals *t)
{
	u64 now = local_clock();

	seq_puts(m, "\nsince load: ");
	seq_age(m, now - load_ns);
	seq_printf(m, ", %u service%s", n_sess, n_sess == 1 ? "" : "s");
	seq_cpu(m, t->cpu_ns, now - load_ns);
	seq_putc(m, '\n');

	label(m, "packets");
	seq_printf(m, "%llu scrambled, %llu descrambled, %llu without key\n",
		   t->scr, t->desc, t->nokey);
	label(m, "pes starts");
	seq_printf(m, "%llu ok, %llu bad\n", t->pes_ok, t->pes_bad);
	label(m, "words");
	seq_printf(m, "even %llu, odd %llu", t->cw[0], t->cw[1]);
	if (st_cw_halves >= 8)
		seq_puts(m, cw_bent() ? ", crccws ENABLED" : ", crccws disabled (ok)");
	seq_putc(m, '\n');
	label(m, "ca ioctls");
	seq_printf(m, "%llu seen, %llu used, last on ca%d\n", st_ioctl, st_ioctl_known,
		   last_ca_id);
	label(m, "tap");
	seq_printf(m, TAP_KIND "%llu overflows, %llu continuity gaps,\n" CONT
		   "%llu split packets joined, set up again %llu times,\n" CONT
		   "%llu pids on their own\n", "recording", t->tap_ovf, t->tap_cc,
		   t->tap_split, t->tap_again, st_tap_readd);
	label(m, "decoders");
	seq_printf(m, "%llu filters moved, %llu back, %llu passed, started again %llu,\n",
		   (u64)n_take + n_atake, (u64)n_back + n_aback, 0ULL, (u64)n_take);
	seq_printf(m, CONT "%llu clock queries\n", 0ULL);
	if (relink) {
		label(m, "relinked");
		seq_printf(m, "%llu pids\n", 0ULL);
	}
	label(m, "io");
	seq_printf(m, "%llu reads (%llu MB), %llu writes, %llu write errors",
		   t->reads, t->bytes >> 20, t->writes, t->werrs);
	if (t->werrs)
		seq_printf(m, " (last %ld)", st_werr_last);
	seq_putc(m, '\n');
	label(m, "time");
	seq_printf(m, "read %llu, checked %llu, taken %llu, packets %llu, csa %llu,\n" CONT
		   "written %llu ms, %llu batches, %llu packets\n",
		   div_u64(cost_ns[COST_READ], NSEC_PER_MSEC),
		   div_u64(cost_ns[COST_CHECK], NSEC_PER_MSEC),
		   div_u64(cost_ns[COST_TAKE], NSEC_PER_MSEC),
		   div_u64(cost_ns[COST_RUN] - min(cost_ns[COST_RUN], cost_ns[COST_CSA]), NSEC_PER_MSEC),
		   div_u64(cost_ns[COST_CSA], NSEC_PER_MSEC),
		   div_u64(cost_ns[COST_FEED], NSEC_PER_MSEC), cost_batches, cost_lanes);
	if (st_waits[1]) {
		label(m, "waited");
		seq_printf(m, "%llu times for a word of the decoder's, %d ms at most\n",
			   st_waits[1], st_wait_ms[1]);
	}
	label(m, "readers");
	seq_printf(m, "%llu reads, %llu bytes", st_rd_reads, st_rd_bytes);
	if (st_waits[0])
		seq_printf(m, ", waited %llu times for a word, %d ms at most",
			   st_waits[0], st_wait_ms[0]);
	seq_putc(m, '\n');
}

/* under the lock */
static void show_service(struct seq_file *m, const struct totals *now, const char *video)
{
	struct totals d;
	u64 ns = local_clock() - sess_ns;
	u64 age_ms = div_u64(ns, NSEC_PER_MSEC);
	u32 kbit;
	char ca[48];
	u16 sid;

	d.scr = now->scr - tot_base.scr;
	d.desc = now->desc - tot_base.desc;
	d.nokey = now->nokey - tot_base.nokey;
	d.pes_ok = now->pes_ok - tot_base.pes_ok;
	d.pes_bad = now->pes_bad - tot_base.pes_bad;
	d.cw[0] = now->cw[0] - tot_base.cw[0];
	d.cw[1] = now->cw[1] - tot_base.cw[1];
	d.cpu_ns = now->cpu_ns - tot_base.cpu_ns;
	d.reads = now->reads - tot_base.reads;
	d.bytes = now->bytes - tot_base.bytes;
	d.writes = now->writes - tot_base.writes;
	d.werrs = now->werrs - tot_base.werrs;
	d.tap_ovf = now->tap_ovf - tot_base.tap_ovf;
	d.tap_cc = now->tap_cc - tot_base.tap_cc;
	d.tap_split = now->tap_split - tot_base.tap_split;
	d.tap_again = now->tap_again - tot_base.tap_again;

	seq_printf(m, "\nthis service: demux%d -> demux%d, for ", tap_unit, DMA_UNIT);
	seq_age(m, ns);
	seq_cpu(m, d.cpu_ns, ns);
	seq_putc(m, '\n');

	label(m, "video");
	seq_printf(m, "%s\n", video);
	label(m, "service");
	sid = svc_sid();
	if (sid)
		seq_printf(m, "decoder 0  0x%04X  ", sid);
	else
		seq_puts(m, "decoder 0  -       ");
	show_ts(m, "tsid", READ_ONCE(ts_tsid));
	show_ts(m, "onid", READ_ONCE(ts_onid));
	svc_ecm(ca, sizeof(ca), sid, " ");
	seq_printf(m, "ca %s\n", ca[0] ? ca : "-");
	label(m, "packets");
	seq_printf(m, "%llu scrambled, %llu descrambled, %llu without key\n",
		   d.scr, d.desc, d.nokey);
	label(m, "pes starts");
	seq_printf(m, "%llu ok, %llu bad\n", d.pes_ok, d.pes_bad);
	label(m, "words");
	seq_printf(m, "even %llu, odd %llu", d.cw[0], d.cw[1]);
	if (slots[SLOT].mode_known)
		seq_printf(m, ", table 0x%02X", slots[SLOT].ecm_mode);
	else
		seq_puts(m, ", table wait");
	seq_printf(m, " (%llu probe%s)\n", st_probes, st_probes == 1 ? "" : "s");
	if (cw_bent()) {
		label(m, "");
		seq_printf(m, "crccws ENABLED - the softcam rewrites them (%llu/%llu halves), csa-alt stays scrambled\n",
			   st_cw_sum, st_cw_halves);
	}
	if (line_on) {
		label(m, "delay");
		seq_printf(m, "%d ms%s, raised %llu times, last late %d ms\n",
			   nd.ms, nd.automatic ? " (automatic)" : "", nd.raises, nd.last_late);
		label(m, "line");
		seq_printf(m, "%zu of %zu KB, %llu dropped\n", line_used(&line) >> 10,
			   line.size >> 10, line.dropped);
		if (nd.ms > EARLY_LAST_MS)
			seq_printf(m, CONT "descrambled ahead, %zu KB ready\n",
				   line_used(&out) >> 10);
	}

	label(m, "tap");
	seq_printf(m, TAP_KIND "demux%d, continuous", "recording", tap_unit);
	if (st_tap_gap >= 0)
		seq_printf(m, ", gaps up to %d ms", st_tap_gap);
	seq_putc(m, '\n');
	seq_printf(m, CONT "%llu overflows, %llu continuity gaps, %llu split packets joined,\n"
		   CONT "set up again %llu times",
		   d.tap_ovf, d.tap_cc, d.tap_split, d.tap_again);
	if (tap_piece)
		seq_printf(m, ", pieces %u KB", tap_piece >> 10);
	seq_putc(m, '\n');
	seq_printf(m, CONT "unread at most %u ms, a read took at most %u ms,\n"
		   CONT "up to %zu KB waiting\n",
		   st_read_pause_ms, st_read_slow_ms, st_read_waiting >> 10);
	/* the whole stream of the service, since it started */
	kbit = age_ms ? (u32)div64_u64(d.bytes * 8, age_ms) : 0;
	label(m, "io");
	seq_printf(m, "%llu reads (%llu MB, %u.%u Mbit/s), %llu writes, %llu write errors\n",
		   d.reads, d.bytes >> 20, kbit / 1000, kbit % 1000 / 100, d.writes, d.werrs);
	seq_printf(m, CONT "longest pause to the decoder %u ms\n", st_out_pause_ms);
}

/* under the lock */
static void show_decoders(struct seq_file *m)
{
	char b[16];
	bool first = true;

	snprintf(b, sizeof(b), "demux%d", tap_unit);
	seq_puts(m, "\ndecoders\n");
	if (sess) {
		label(m, "filters");
		seq_printf(m, "%-6s  %04X  %-9s %s", b, vpid & 0x1fff, "video", "running");
		if (swapped)
			seq_printf(m, "  -> demux%d", DMA_UNIT);
		seq_putc(m, '\n');
		first = false;
	}
	if (aswapped) {
		seq_puts(m, CONT);
		seq_printf(m, "%-6s  %04X  %-9s %s  -> demux%d\n", b, apid_now & 0x1fff,
			   "audio", "running", DMA_UNIT);
	}
	if (first) {
		label(m, "filters");
		seq_puts(m, "none\n");
	}
	label(m, "in use");
	seq_puts(m, "none\n");
}

/*
 * One line per reader, as main.c's show_readers(). Neutrino has no picture in
 * picture on this box and no sound tap of its own: a reader is a recording,
 * timeshift or stream, its service the live one.
 */
static void show_readers(struct seq_file *m)
{
	u16 sid = svc_sid();
	int i, n = 0;

	seq_putc(m, '\n');
	mutex_lock(&lk);
	for (i = 0; i < MAX_RDR; i++) {
		struct crdr *r = &rdr[i];

		if (!r->eng || r->gone)
			continue;
		if (!n++)
			seq_printf(m, "%-14s", "readers");
		else
			seq_puts(m, CONT);
		seq_printf(m, "demux%d -> descrambled, line %zu of %zu KB, %llu dropped",
			   r->unit, line_used(&r->line) >> 10, r->line.size >> 10,
			   r->line.dropped);
		if (sid)
			seq_printf(m, ", service 0x%04X", sid);
		seq_puts(m, ", recording, timeshift or stream\n");
	}
	mutex_unlock(&lk);
	if (!n) {
		seq_printf(m, "%-14s", "readers");
		seq_puts(m, "none\n");
	}
}

/* under the lock: the one slot there is, the live service's words */
static void show_slots(struct seq_file *m, const struct totals *now)
{
	char b[48], pb[16];
	bool alt = active_now();
	u64 done = now->desc - tot_base.desc, in = now->scr - tot_base.scr;

	bool h0 = slots[SLOT].have_cw[0], h1 = slots[SLOT].have_cw[1];

	if (!sess || (!h0 && !h1)) {
		seq_printf(m, "\n%-14s", "slots");
		seq_puts(m, "none\n");
		return;
	}
	seq_puts(m, "\nslots\n");
	snprintf(b, sizeof(b), "ca%d/%u", tap_unit, 0);
	label(m, b);
	snprintf(b, sizeof(b), "%s%s%s", h0 ? "even" : "", h0 && h1 ? "+" : "", h1 ? "odd" : "");
	seq_printf(m, "%-8s %-9s ", alt ? "CSA-ALT" : "hardware", b);
	if (alt && slots[SLOT].mode_known)
		seq_printf(m, "table 0x%02X ", slots[SLOT].ecm_mode);
	else if (alt)
		seq_puts(m, "table wait ");
	else
		seq_puts(m, "table -    ");
	if (apid_now)
		snprintf(pb, sizeof(pb), "%04X %04X", vpid & 0x1fff, apid_now & 0x1fff);
	else
		snprintf(pb, sizeof(pb), "%04X", vpid & 0x1fff);
	seq_printf(m, " %s  %llu/%llu\n", pb, done, in);
}

static int dmxcsa_proc_show(struct seq_file *m, void *v)
{
	struct totals now;
	char video[96];
	bool act = active_now();

	seq_printf(m, "dmxcsa %s%s\n", DMXCSA_VERSION, DMXCSA_BUILD);
	/* active: the tap runs; enabled: none for now; disabled: switched off */
	label(m, "state");
	seq_puts(m, !enabled ? "disabled" : act ? "active" : "enabled, idle");
	if (enabled && act)
		seq_printf(m, ", demux%d descrambled -> demux%d (dvr%d) -> decoder",
			   tap_unit, DMA_UNIT, DMA_UNIT);
	seq_putc(m, '\n');
	if (lastmsg[0]) {
		label(m, "last");
		seq_printf(m, "%s (", lastmsg);
		seq_age(m, ktime_get_ns() - lastmsg_ns);
		seq_puts(m, " ago)\n");
	}
	label(m, "settings");
	seq_printf(m, "%s %u/batch, delay ", dmxcsa_bitslice(), dvbcsa_bs_batch_size());
	if (delay < 0)
		seq_puts(m, "automatic");
	else if (delay)
		seq_printf(m, "%d ms", delay);
	else
		seq_puts(m, "off");
	seq_printf(m, ", rebind %d, relink %d, pace %d, tap %d KB, feed ", rebind,
		   relink, pace_on, clamp(READ_ONCE(tap_kb), 64, 8192));
	if (READ_ONCE(delay) < 0 || READ_ONCE(delay) > EARLY_LAST_MS)
		seq_puts(m, "steady, descrambled ahead");
	else
		seq_printf(m, "%d KB/%d ms", CH_PKTS * TS_LEN >> 10, FEED_WAIT_MS);
	if (READ_ONCE(prebuffer))
		seq_printf(m, ", prebuffer %d ms", clamp(READ_ONCE(prebuffer), 0, PREBUFFER_MAX_MS));
	seq_putc(m, '\n');
	show_cpufreq(m);
	show_load(m);

	if (act)
		video_text(video, sizeof(video));
	mutex_lock(&lk);
	now = tot;
	show_since_load(m, &now);
	if (act && sess)
		show_service(m, &now, video);
	show_decoders(m);
	mutex_unlock(&lk);
	show_readers(m);
	mutex_lock(&lk);
	show_slots(m, &now);
	mutex_unlock(&lk);
	return 0;
}

static int dmxcsa_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, dmxcsa_proc_show, NULL);
}

static const struct file_operations dmxcsa_proc_fops = {
	.owner   = THIS_MODULE,
	.open    = dmxcsa_proc_open,
	.read    = seq_read,
	.llseek  = seq_lseek,
	.release = single_release,
};

/* ------------------------------------------------------- load and unload */

static void unprobe(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(probes); i++)
		if (probes[i].addr)
			unregister_kprobe(&probes[i]);
	if (rdprobe.kp.addr)
		unregister_kretprobe(&rdprobe);
}

static int __init cnxt_init(void)
{
	int rc, i;

	if (resolve())
		return -ENOENT;
	load_ns = local_clock();
	clock_init();
	dmxcsa_csa_init();
	slot_reset();
	pbuf = dmxcsa_buf_alloc();
	eng = engine_new(SLOT);
	stage = vmalloc(sizeof(rbuf) + TS_LEN);
	obuf = vmalloc(OUT_PKTS * TS_LEN);
	fifo = vmalloc(FIFO_PKTS * TS_LEN);
	for (i = 0; i < NCH; i++)
		chunk[i] = kmalloc(CH_PKTS * TS_LEN, GFP_KERNEL);
	rc = -ENOMEM;
	if (!pbuf || !eng || !stage || !obuf || !fifo)
		goto fail;
	for (i = 0; i < NCH; i++)
		if (!chunk[i])
			goto fail;
	rc = hook_key();
	if (rc) {
		pr_err("dmxcsa: no key entry in the driver (%d)\n", rc);
		goto fail;
	}
	for (i = 0; i < ARRAY_SIZE(probes); i++) {
		rc = register_kprobe(&probes[i]);
		if (rc) {
			pr_err("dmxcsa: probe on %s failed (%d)\n", probes[i].symbol_name, rc);
			probes[i].addr = NULL;
		}
	}
	if (register_kretprobe(&rdprobe)) {
		pr_err("dmxcsa: probe on %s failed\n", rdprobe.kp.symbol_name);
		rdprobe.kp.addr = NULL;
	}
	INIT_DELAYED_WORK(&work, worker);
	/* jiffies start out 5 minutes short of wrapping, a 0 is far ahead then */
	last_feed = jiffies;
	rc = hook_ctrl();
	if (rc) {
		pr_err("dmxcsa: no channel control entry in the driver (%d)\n", rc);
		goto unhook;
	}
	proc_create("dmxcsa", 0444, NULL, &dmxcsa_proc_fops);
	for (i = 0; i < ARRAY_SIZE(attrs); i++)
		if (sysfs_create_file(&THIS_MODULE->mkobj.kobj, &attrs[i]->attr))
			pr_warn("dmxcsa: /sys/module/dmxcsa/%s is missing\n", attrs[i]->attr.name);
	schedule_delayed_work(&work, HZ / 20);
	return 0;
unhook:
	unprobe();
	unhook_key();
fail:
	free_all();
	return rc;
}

static void __exit cnxt_exit(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(attrs); i++)
		sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &attrs[i]->attr);
	remove_proc_entry("dmxcsa", NULL);
	cancel_delayed_work_sync(&work);
	unhook_ctrl();
	/* the hand-back of a zap, which is proven: under the lock, the
	 * decoder left running, only its buffer goes back */
	mutex_lock(&lk);
	own = current;
	rdr_reap(true);
	hand_back("unload");
	close_units();
	own = NULL;
	mutex_unlock(&lk);
	unprobe();
	unhook_key();
	free_all();
	pr_info("dmxcsa: unloaded\n");
}

module_init(cnxt_init);
module_exit(cnxt_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DVB demux support");
MODULE_VERSION(DMXCSA_VERSION);
#ifdef MODULE_SOFTDEP
MODULE_SOFTDEP("pre: lnxcssDrv");
#endif
