// SPDX-License-Identifier: GPL-2.0
/*
 * The tap from a recpump of our own, on the Broadcom Nexus boxes.
 *
 * Their driver records the tap through a Nexus recpump that hands over only
 * once 188 or 376 KB piled up: a block every half second or more, made for a
 * disk, not for a decoder. The Nexus api is exported - by the Vu+ driver
 * itself, on Gigablue by a module of its own - and a recpump of our own on the
 * parser band of the service's demux, read every few ms, brings the same
 * packets evenly, in pieces of a few KB. Nothing of the driver is changed:
 * its own filters, recordings and timeshift run as before.
 *
 * Only the api's own calls are used. Their settings structs are filled by the
 * api's defaults and only the fields below are set:
 *  - NEXUS_RecpumpOpenSettings: data.dataReadyThreshold, the fifth word;
 *  - NEXUS_RecpumpSettings: data.dataReady, the callback desc from the second
 *    word on - a recpump does not start without one. It is never called for
 *    a client in the kernel, the tap is read by polling, as the api allows.
 * An older Nexus, as the mips drivers that hide their names carry it, has
 * either two words or one word earlier, see NX_OPEN_THRESHOLD.
 * Both as the drivers themselves set them, see bcm7335_recpump_start_pidchannel
 * (Vu+) and dev_dmx_feed_start (Gigablue).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#ifdef DMXCSA_RECPUMP
#include <linux/semaphore.h>
#include <linux/uaccess.h>
#include "dvbdev.h"
#include "dmxdev.h"
#include "dvb_demux.h"
#endif
#include "dmxcsa.h"

#define NEXUS_ANY_ID	0xFEFEFEFE
#define NX_SETTINGS	1024		/* room for any of the settings structs */
#define NX_THRESHOLD	(TS_LEN * 64)
/* the word of the open settings the threshold is, and of the settings the
 * first callback; the Vu+ drivers for mips are as new as the arm ones */
#define NX_OPEN_THRESHOLD	(nx_old() ? 2 : 4)
#define NX_CALLBACK		(nx_old() ? 0 : 1)
/* that older Nexus knows no "any" number: ours are the last third of its 24,
 * the driver takes its own from 0 on and skips one that is in use */
#define NX_OLD_FIRST	16
#define NX_PIDS		16		/* as many as a tap carries */

/*
 * The parser band of a tuner, on the Vu+ driver, is what its chip module says:
 * each counts it its own way - an offset of 0, 4 or 6, a table, the CI and
 * legacy tuners apart - in bcm7335_get_parserband(feed), which every one of
 * them has. It reads nothing of the feed but the source, counted from 1, two
 * pointers deep (feed->[1]->[2]). Not exported: it is looked up and asked
 * with a stand-in that holds just that.
 *
 * The mips chip modules (bcm7356, bcm7424) take the demux's own state as a
 * second argument, as bcm7335_demux_alloc_priv() calls it, and read its input
 * mode from it at 0x10fc: 0 the tuner straight, 1 and 2 through a CI. A zeroed
 * stand-in asks for the straight way; the arm ones take no second argument.
 */
#define VUBAND_CTX	16384		/* past the input mode, with room to spare */
static int (*p_vuband)(void *, void *);
static u32 vuband_ctx[VUBAND_CTX / sizeof(u32)];
static struct module *vuband_mod;

/*
 * The Vu+ driver gives a recording, a timeshift or a stream recpump i for its
 * slot i, the first free one counted from 0, and that one fails if the number
 * is taken (bcm7335_recpump_start_pidchannel: "NEXUS_Recpump_Open NULL").
 * NEXUS_ANY_ID hands out the lowest free number, its slot 0, so ours are
 * opened a third below the end of the recpumps the transport has, as
 * NEXUS_GetTransportCapabilities tells: 32 of 48, 16 of 24. Its slots, 23 or
 * 16, lie below, the numbers it opens fixed, for the video pes and the
 * encoder (44 and 47, 21 on mips), apart from ours.
 */
#define NX_OWN		8		/* a tap per parser band in use, quad pip, and the
					 * services kept ready, see ahead_fn(); 4 of 24 */
#define NX_RECPUMPS_MIN	24
#define NX_RECPUMPS_MAX	64
static unsigned int vu_first;		/* our first number */
static unsigned long nx_own;		/* the numbers of ours that are open */

/* whose api it is, which decides the parser band, see nx_band() */
enum { NX_NONE, NX_VUPLUS, NX_GIGABLUE, NX_HIDDEN };

struct nxtap {
	void *rp;
	int id;				/* its number of ours, -1 = any */
	int band;
	bool started;
	int n;
	u16 pid[NX_PIDS];
	void *pch[NX_PIDS];
};

static void (*p_getdefopen)(void *);
static void *(*p_open)(unsigned int, const void *);
static void (*p_getsettings)(void *, void *);
static int (*p_setsettings)(void *, const void *);
static void (*p_pcgetdef)(void *);
static void *(*p_pcopen)(unsigned int, u16, const void *);
static void (*p_pcclose)(void *);
static int (*p_addpc)(void *, void *, const void *);
static int (*p_rmpc)(void *, void *);
static int (*p_start)(void *);
static void (*p_stop)(void *);
static void (*p_removeall)(void *);
static void (*p_close)(void *);
static int (*p_getbuf)(void *, const void **, size_t *);
static int (*p_readcomplete)(void *, size_t);

static const char *got[22];
static int ngot;
static int driver;
static struct module *hidden_mod;

static bool nx_old(void)
{
#ifdef DMXCSA_RECPUMP
	return driver == NX_HIDDEN;
#else
	return false;
#endif
}

/* the decoder's clock, see nx_clock(); all of them or none */
static void (*p_stcget)(void *, void *);
static int (*p_stcset)(void *, const void *);
static void (*p_syncof)(void *, void **);
static void (*p_syncget)(void *, void *);
static int (*p_syncset)(void *, const void *);
static long (*p_peek)(void *, const void *, size_t);

static void *nx_get(const char *name)
{
	void *p = __symbol_get(name);

	if (p)
		got[ngot++] = name;
	return p;
}

/*
 * A Vu+ driver in one piece (dvb-bcm7356 and its kin up to 2019, dvb-bcm7362)
 * carries Nexus within the chip module and exports none of it: its functions
 * are looked up by name like the parser band, whose module is held. Nothing
 * else will do on a driver that clears the scrambling bits of what it records
 * itself (a vusolo2 one of 2017): its own tap names no parity.
 */
static void *nx_named(const char *name)
{
	unsigned long a = dmxcsa_ksym(name);
	bool in;

	if (!a || !vuband_mod)
		return NULL;
	preempt_disable();
	in = dmxcsa_module_at(a) == vuband_mod;
	preempt_enable();
	return in ? (void *)a : NULL;
}

static void nx_put_all(void)
{
	while (ngot)
		__symbol_put(got[--ngot]);
}

static void nx_data_ready(void *ctx, int param)
{
	/* never called for a client in the kernel, see above */
}

static bool vuband_get(void);
static void vuband_put(void);

/* the api of a Vu+ driver in one piece; all of it or none */
static bool nx_whole(void)
{
	if (!vuband_get())
		return false;
	p_getdefopen = nx_named("NEXUS_Recpump_GetDefaultOpenSettings");
	p_open = nx_named("NEXUS_Recpump_Open");
	p_getsettings = nx_named("NEXUS_Recpump_GetSettings");
	p_setsettings = nx_named("NEXUS_Recpump_SetSettings");
	p_pcgetdef = nx_named("NEXUS_PidChannel_GetDefaultSettings");
	p_pcopen = nx_named("NEXUS_PidChannel_Open");
	p_pcclose = nx_named("NEXUS_PidChannel_Close");
	p_addpc = nx_named("NEXUS_Recpump_AddPidChannel");
	p_rmpc = nx_named("NEXUS_Recpump_RemovePidChannel");
	p_start = nx_named("NEXUS_Recpump_Start");
	p_stop = nx_named("NEXUS_Recpump_Stop");
	p_removeall = nx_named("NEXUS_Recpump_RemoveAllPidChannels");
	p_close = nx_named("NEXUS_Recpump_Close");
	p_getbuf = nx_named("NEXUS_Recpump_GetDataBuffer");
	p_readcomplete = nx_named("NEXUS_Recpump_DataReadComplete");
	if (p_getdefopen && p_open && p_getsettings && p_setsettings &&
	    p_pcgetdef && p_pcopen && p_pcclose && p_addpc && p_rmpc &&
	    p_start && p_stop && p_removeall && p_close && p_getbuf &&
	    p_readcomplete)
		return true;
	vuband_put();
	return false;
}

/* the module the api comes from: the drivers the parser band is known for */
static int nx_driver(void *sym)
{
	struct module *mod;
	int d = NX_NONE;

	preempt_disable();
	mod = dmxcsa_module_at((unsigned long)sym);
	if (mod && !strcmp(mod->name, "dvb_base"))
		d = NX_VUPLUS;
	else if (mod && !strcmp(mod->name, "nexus"))
		d = NX_GIGABLUE;
	preempt_enable();
	return d;
}

/* bcm7335_get_parserband of the Vu+ chip module, its module held */
static bool vuband_get(void)
{
	unsigned long a = dmxcsa_ksym("bcm7335_get_parserband");
	struct module *mod;

	if (!a)
		return false;
	preempt_disable();
	mod = dmxcsa_module_at(a);
	if (mod && !try_module_get(mod))
		mod = NULL;
	preempt_enable();
	if (!mod)
		return false;
	vuband_mod = mod;
	p_vuband = (int (*)(void *, void *))a;
	return true;
}

static void vuband_put(void)
{
	if (vuband_mod)
		module_put(vuband_mod);
	vuband_mod = NULL;
	p_vuband = NULL;
}

/* the parser band the Vu+ driver feeds tuner src (from 0) into */
static int vuband(int src)
{
	u32 source[4] = { 0, 0, src + 1, 0 };
	void *feed[2] = { NULL, source };

	return p_vuband(feed, vuband_ctx);
}

/* the first number of ours on the Vu+ driver, 0 = not known */
static unsigned int vu_first_get(void)
{
	void (*caps)(void *) = ngot ? nx_get("NEXUS_GetTransportCapabilities") :
				      nx_named("NEXUS_GetTransportCapabilities");
	u32 *c;
	unsigned int n = 0;

	if (!caps)
		return 0;
	/* NEXUS_TransportCapabilities: numRecpumps the sixth word */
	c = kzalloc(NX_SETTINGS, GFP_KERNEL);
	if (c) {
		caps(c);
		n = c[5];
		kfree(c);
	}
	if (n < NX_RECPUMPS_MIN || n > NX_RECPUMPS_MAX)
		return 0;
	return n - n / 3;
}

/*
 * The older Nexus counts the users of a pid channel without a lock of its own;
 * its driver does all of that under one semaphore per adapter, and so do we.
 * What a demux keeps for itself names it: its number, the adapter's part,
 * which begins with the semaphore and holds the demux too, and its parser
 * band, of the same number. One that does not look like that has no gate, and
 * the tap stays the driver's.
 */
#ifdef DMXCSA_RECPUMP
#define NX_ADAPTER_MAX	16384		/* the adapter's part, at most */
static struct dvb_device *gate_dev;
static struct semaphore *gate;

static bool nx_gate_get(void)
{
	struct dmxdev *dd = gate_dev ? gate_dev->priv : NULL;
	struct dvb_demux *dmx = dd ? (struct dvb_demux *)dd->demux : NULL;
	unsigned long at = (unsigned long)dmx, part;
	u32 w[3];

	if (!dmx || probe_kernel_read(w, dmx->priv, sizeof(w)))
		return false;
	part = w[1];
	if (w[0] != gate_dev->id || w[2] != gate_dev->id || (part & 3) ||
	    at <= part || at - part >= NX_ADAPTER_MAX ||
	    ((struct semaphore *)part)->count > 1)
		return false;
	gate = (struct semaphore *)part;
	return true;
}

/* a node of the driver's, before nx_init() */
void nx_demux(struct dvb_device *d)
{
	gate_dev = d;
}

static void nx_lock(void)
{
	if (gate)
		down(gate);
}

static void nx_unlock(void)
{
	if (gate)
		up(gate);
}
#else
static bool nx_gate_get(void) { return true; }
void nx_demux(struct dvb_device *d) { }
static void nx_lock(void) { }
static void nx_unlock(void) { }
#endif

int nx_init(void)
{
	if (sizeof(void *) != 4)
		return 0;
	p_getdefopen = nx_get("NEXUS_Recpump_GetDefaultOpenSettings");
	p_open = nx_get("NEXUS_Recpump_Open");
	p_getsettings = nx_get("NEXUS_Recpump_GetSettings");
	p_setsettings = nx_get("NEXUS_Recpump_SetSettings");
	p_pcgetdef = nx_get("NEXUS_PidChannel_GetDefaultSettings");
	p_pcopen = nx_get("NEXUS_PidChannel_Open");
	p_pcclose = nx_get("NEXUS_PidChannel_Close");
	p_addpc = nx_get("NEXUS_Recpump_AddPidChannel");
	p_rmpc = nx_get("NEXUS_Recpump_RemovePidChannel");
	p_start = nx_get("NEXUS_Recpump_Start");
	p_stop = nx_get("NEXUS_Recpump_Stop");
	p_removeall = nx_get("NEXUS_Recpump_RemoveAllPidChannels");
	p_close = nx_get("NEXUS_Recpump_Close");
	p_getbuf = nx_get("NEXUS_Recpump_GetDataBuffer");
	p_readcomplete = nx_get("NEXUS_Recpump_DataReadComplete");
	if (ngot == 15)
		driver = nx_driver(p_open);
	if (!ngot && nx_whole()) {
		driver = NX_VUPLUS;
	} else if (!ngot) {
		/* a driver that hides its names: found by their shape, its
		 * module held for as long as they are used */
		unsigned long fn[NXF_N];

		hidden_mod = nx_find(fn, true);
		if (hidden_mod) {
			p_getdefopen = (void *)fn[NXF_GETDEFOPEN];
			p_open = (void *)fn[NXF_OPEN];
			p_getsettings = (void *)fn[NXF_GETSETTINGS];
			p_setsettings = (void *)fn[NXF_SETSETTINGS];
			p_pcgetdef = (void *)fn[NXF_PCGETDEF];
			p_pcopen = (void *)fn[NXF_PCOPEN];
			p_pcclose = (void *)fn[NXF_PCCLOSE];
			p_addpc = (void *)fn[NXF_ADDPC];
			p_rmpc = (void *)fn[NXF_RMPC];
			p_start = (void *)fn[NXF_START];
			p_stop = (void *)fn[NXF_STOP];
			p_removeall = (void *)fn[NXF_REMOVEALL];
			p_close = (void *)fn[NXF_CLOSE];
			p_getbuf = (void *)fn[NXF_GETBUF];
			p_readcomplete = (void *)fn[NXF_READCOMPLETE];
			driver = NX_HIDDEN;
			vu_first = nx_old() ? NX_OLD_FIRST : 0;
		}
	}
	if (driver == NX_VUPLUS && !p_vuband && !vuband_get()) {
		pr_info("dmxcsa: the Vu+ driver tells no parser band, the tap stays its own\n");
		driver = NX_NONE;
	}
	if (driver == NX_VUPLUS) {
		vu_first = vu_first_get();
		if (!vu_first) {
			pr_info("dmxcsa: the Vu+ driver tells no number of recpumps, the tap stays its own\n");
			vuband_put();
			driver = NX_NONE;
		}
	}
	if (nx_old() && !nx_gate_get()) {
		pr_info("dmxcsa: %s: no semaphore of the driver's, the tap stays its own\n",
			hidden_mod->name);
		module_put(hidden_mod);
		hidden_mod = NULL;
		vu_first = 0;
		driver = NX_NONE;
	}
	if (driver == NX_NONE) {
		nx_put_all();
		return 0;
	}
	if (driver == NX_GIGABLUE) {
		p_peek = (void *)dmxcsa_ksym("probe_kernel_read");
		if (!p_peek)
			p_peek = (void *)dmxcsa_ksym("copy_from_kernel_nofault");
		p_stcget = nx_get("NEXUS_SimpleStcChannel_GetSettings");
		p_stcset = nx_get("NEXUS_SimpleStcChannel_SetSettings");
		p_syncof = nx_get("NEXUS_SimpleStcChannel_GetSyncChannel");
		p_syncget = nx_get("NEXUS_SyncChannel_GetSettings");
		p_syncset = nx_get("NEXUS_SyncChannel_SetSettings");
	}
	if (driver == NX_HIDDEN)
		pr_info("dmxcsa: the tap comes from a recpump of our own, its api found in %s by its shape\n",
			hidden_mod->name);
	else if (driver == NX_VUPLUS)
		pr_info("dmxcsa: the tap comes from a recpump of our own, number %u on, a third below the end\n",
			vu_first);
	else
		pr_info("dmxcsa: the tap comes from a recpump of our own\n");
	return 0;
}

/*
 * A decoder fed from a dvr runs without a clock reference, and the Gigablue
 * driver has its clock follow the sound: every correction of the sound it
 * decodes sets the clock anew. The decoder that passes AC3 through corrects by
 * whole frames only and drops frame after frame while the clock jumps - silence
 * for up to 20 seconds after a channel change. Following whichever stream came
 * first, Nexus' own default, it leaves the clock alone within its tolerance.
 * And as the picture is running when the sound is started beside it, the sound
 * is kept muted until Nexus has both in step, another two seconds. Without that
 * mute both are there at once. Once in step it moves the sound by the time the
 * picture takes to the screen, some 30 ms in two goes: whole frames of AC3 are
 * missing each time. So the sound is taken out of that, its time stamps alone
 * keep it with the picture. Its next start puts it back in.
 * The driver sets it at each start of a decoder, so does this, after it.
 *
 * Its module keeps the handles of its clocks at fixed places, looked for once.
 * Each Nexus object points to a description of its type, which begins with an
 * offset and the type's name. A debug build of Nexus has the pointer one word
 * further on. A driver that keeps it elsewhere shows none and is left as it is.
 */
#ifdef CONFIG_ARM
#define NX_OBJ_DESC	24
#define NX_DESC_NAME	4
#define NX_CLOCKS	16		/* one per decoder, some kept twice */
#define NX_CLOCK_TRIES	3
#define NX_STC_MODE	0		/* words of the clock's settings */
#define NX_STC_FOLLOWS	8
#define NX_STC_SYNC	13
#define NX_SYNC_AUDIO	1		/* the sounds in the sync settings */
#define NX_SYNC_AUDIOS	6
enum { STC_PCR, STC_AUTO };
enum { FOLLOWS_FIRST, FOLLOWS_VIDEO, FOLLOWS_AUDIO };
enum { SYNC_OFF, SYNC_MUTED, SYNC_UNMUTED };	/* what is out of step meanwhile */

static u32 *clocks[NX_CLOCKS];
static int nclocks, clock_tries;

/* the word at that place if it points into the driver, else 0 */
static u32 nx_own_word(u32 at)
{
	struct module *mod;
	bool in;
	u32 v;

	if ((at & 3) || p_peek(&v, (void *)at, sizeof(v)))
		return 0;
	preempt_disable();
	mod = v ? dmxcsa_module_at(v) : NULL;
	in = mod && mod == dmxcsa_module_at((unsigned long)p_stcset);
	preempt_enable();
	return in ? v : 0;
}

static bool nx_is_clock(u32 obj)
{
	static const char type[] = "NEXUS_SimpleStcChannel";
	char name[sizeof(type)];
	u32 at;

	/* ordinary memory only, what else is there may be a register */
	if ((obj & 3) || !virt_addr_valid(obj))
		return false;
	at = nx_own_word(obj + NX_OBJ_DESC);
	if (!at)
		at = nx_own_word(obj + NX_OBJ_DESC + sizeof(at));
	at = at ? nx_own_word(at + NX_DESC_NAME) : 0;
	return at && !p_peek(name, (void *)at, sizeof(name)) &&
	       !memcmp(name, type, sizeof(type));
}

static bool nx_within(struct module *mod, unsigned long at)
{
	bool in;

	preempt_disable();
	in = dmxcsa_module_at(at) == mod;
	preempt_enable();
	return in;
}

/* the module's struct lies within its own data */
static void nx_find_clocks(struct module *mod)
{
	unsigned long at = (unsigned long)mod & PAGE_MASK;
	u32 v;

	if (!mod || !nx_within(mod, (unsigned long)mod))
		return;
	while (nx_within(mod, at - sizeof(v)))
		at -= PAGE_SIZE;
	for (; nclocks < NX_CLOCKS; at += sizeof(v)) {
		if (!(at & ~PAGE_MASK) && !nx_within(mod, at))
			break;
		if (!p_peek(&v, (void *)at, sizeof(v)) && nx_is_clock(v))
			clocks[nclocks++] = (u32 *)at;
	}
	if (debug)
		pr_info("dmxcsa: the driver keeps %d clocks\n", nclocks);
}

static int nx_sound_alone(void *clock, u32 *set)
{
	void *sync = NULL;

	if (!p_syncof || !p_syncget || !p_syncset)
		return 0;
	p_syncof(clock, &sync);
	if (!sync)
		return 0;
	memset(set, 0, NX_SETTINGS);
	p_syncget(sync, set);
	memset(set + NX_SYNC_AUDIO, 0, NX_SYNC_AUDIOS * sizeof(*set));
	return p_syncset(sync, set);
}

/* drv: the driver of the decoders, which are running */
void nx_clock(struct module *drv)
{
	static DEFINE_MUTEX(lock);
	u32 *set, h;
	int i, r;

	if (driver != NX_GIGABLUE || !p_peek || !p_stcget || !p_stcset)
		return;
	set = kmalloc(NX_SETTINGS, GFP_KERNEL);
	if (!set)
		return;
	mutex_lock(&lock);
	if (!nclocks && clock_tries < NX_CLOCK_TRIES) {
		clock_tries++;
		nx_find_clocks(drv);
	}
	for (i = 0; i < nclocks; i++) {
		if (p_peek(&h, clocks[i], sizeof(h)) || !nx_is_clock(h))
			continue;
		memset(set, 0, NX_SETTINGS);
		p_stcget((void *)h, set);
		if (set[NX_STC_MODE] != STC_AUTO || set[NX_STC_FOLLOWS] != FOLLOWS_AUDIO)
			continue;
		set[NX_STC_FOLLOWS] = FOLLOWS_FIRST;
		if (set[NX_STC_SYNC] == SYNC_MUTED)
			set[NX_STC_SYNC] = SYNC_UNMUTED;
		r = p_stcset((void *)h, set);
		if (!r)
			r = nx_sound_alone((void *)h, set);
		if (r || debug)
			pr_info("dmxcsa: the decoder's clock no longer follows the sound (%d)\n", r);
	}
	mutex_unlock(&lock);
	kfree(set);
}
#else
void nx_clock(struct module *drv) { }
#endif

void nx_exit(void)
{
	driver = NX_NONE;
	vu_first = 0;
	nx_put_all();
	vuband_put();
	if (hidden_mod)
		module_put(hidden_mod);
	hidden_mod = NULL;
}

/*
 * The parser band a node's tuner feeds, -1 = none: the Vu+ driver has one per
 * tuner, as its chip module counts it (see vuband), Gigablue's one per demux
 * node, of the same number, that it points at the tuner the node is set to
 * (dev_dmx_feed_start, dev_dmx_set_source). The driver that hides its names
 * does the same: DMX_SET_SOURCE on demux N switches parser band N, and only
 * that one, to the tuner.
 */
int nx_band(int node, int src, int dvr_base)
{
	if (src < 0 || src >= dvr_base)
		return -1;
	if (driver == NX_VUPLUS)
		return vuband(src);
	if (driver == NX_GIGABLUE || driver == NX_HIDDEN)
		return node;
	return -1;
}

static struct nxtap *nx_open_locked(int band)
{
	struct nxtap *t;
	u32 *s;

	if (driver == NX_NONE || band < 0)
		return NULL;
	t = kzalloc(sizeof(*t), GFP_KERNEL);
	s = kzalloc(NX_SETTINGS, GFP_KERNEL);
	if (!t || !s)
		goto fail;
	t->band = band;
	t->id = -1;
	p_getdefopen(s);
	s[NX_OPEN_THRESHOLD] = NX_THRESHOLD;	/* data.dataReadyThreshold */
	if (vu_first) {
		int i;

		/* the lowest number of ours not open; one the api refuses,
		 * taken by someone else, is skipped */
		for (i = 0; i < min_t(int, NX_OWN, vu_first / 4) && !t->rp; i++) {
			if (test_and_set_bit(i, &nx_own))
				continue;
			t->rp = p_open(vu_first + i, s);
			if (t->rp)
				t->id = i;
			else
				clear_bit(i, &nx_own);
		}
	} else {
		t->rp = p_open(NEXUS_ANY_ID, s);
	}
	if (!t->rp)
		goto fail;
	memset(s, 0, NX_SETTINGS);
	p_getsettings(t->rp, s);
	s[NX_CALLBACK] = (u32)(unsigned long)nx_data_ready;	/* data.dataReady */
	s[NX_CALLBACK + 1] = 0;
	s[NX_CALLBACK + 2] = 0;
	if (p_setsettings(t->rp, s)) {
		p_close(t->rp);
		if (t->id >= 0)
			clear_bit(t->id, &nx_own);
		goto fail;
	}
	kfree(s);
	return t;
fail:
	kfree(s);
	kfree(t);
	return NULL;
}

struct nxtap *nx_open(int band)
{
	struct nxtap *t;

	nx_lock();
	t = nx_open_locked(band);
	nx_unlock();
	return t;
}

void nx_close(struct nxtap *t)
{
	int i;

	if (!t)
		return;
	nx_lock();
	if (t->started)
		p_stop(t->rp);
	p_removeall(t->rp);
	p_close(t->rp);
	if (t->id >= 0)
		clear_bit(t->id, &nx_own);
	for (i = 0; i < t->n; i++)
		p_pcclose(t->pch[i]);
	nx_unlock();
	kfree(t);
}

/* the recpump carries exactly these pids; 0 = all came on */
static int nx_pids_locked(struct nxtap *t, const u16 *want, int n)
{
	u32 *s;
	int i, j, ret = 0;

	/* the ones no longer wanted go */
	for (i = 0; i < t->n; ) {
		for (j = 0; j < n && want[j] != t->pid[i]; j++)
			;
		if (j < n) {
			i++;
			continue;
		}
		p_rmpc(t->rp, t->pch[i]);
		p_pcclose(t->pch[i]);
		t->n--;
		t->pid[i] = t->pid[t->n];
		t->pch[i] = t->pch[t->n];
	}
	s = kzalloc(NX_SETTINGS, GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	/* the new ones come */
	for (j = 0; j < n && t->n < NX_PIDS; j++) {
		void *pc;

		for (i = 0; i < t->n && t->pid[i] != want[j]; i++)
			;
		if (i < t->n)
			continue;
		memset(s, 0, NX_SETTINGS);
		if (p_pcgetdef)
			p_pcgetdef(s);
		pc = p_pcopen(t->band, want[j], p_pcgetdef ? s : NULL);
		if (!pc) {
			ret = -EBUSY;
			continue;
		}
		if (p_addpc(t->rp, pc, NULL)) {
			p_pcclose(pc);
			ret = -EBUSY;
			continue;
		}
		t->pid[t->n] = want[j];
		t->pch[t->n++] = pc;
	}
	kfree(s);
	if (!t->started && t->n) {
		if (p_start(t->rp))
			return -EIO;
		t->started = true;
	}
	return ret;
}

int nx_pids(struct nxtap *t, const u16 *want, int n)
{
	int ret;

	nx_lock();
	ret = nx_pids_locked(t, want, n);
	nx_unlock();
	return ret;
}

/* what the recpump holds, up to len; -EAGAIN when nothing */
ssize_t nx_read(struct nxtap *t, char *buf, size_t len)
{
	size_t got = 0;
	int k;

	for (k = 0; k < 2 && got < len; k++) {
		const void *p;
		size_t n = 0, m;

		if (p_getbuf(t->rp, &p, &n) || !n)
			break;
		m = min(n, len - got);
		memcpy(buf + got, p, m);
		p_readcomplete(t->rp, m);
		got += m;
		/* the rest up to the wrap is all there was */
		if (m < n)
			break;
	}
	return got ? (ssize_t)got : -EAGAIN;
}

/* 0 leaves the tap to the driver, as on a box whose api is not exported; on
 * the next path set up, so a zap */
static int recpump = 1;
module_param(recpump, int, 0644);
MODULE_PARM_DESC(recpump, "0/1");

bool nx_usable(void)
{
	return driver != NX_NONE && READ_ONCE(recpump);
}

/* the sound decoder has next to nothing in hand, see feed_min() */
bool nx_sound_short(void)
{
#ifdef CONFIG_ARM
	return driver == NX_HIDDEN;
#else
	return false;
#endif
}
