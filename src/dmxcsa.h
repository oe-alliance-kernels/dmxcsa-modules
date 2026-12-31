/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * What the backends (dvb/, cnxt/), engine.c, line.c and status.c share.
 */
#ifndef DMXCSA_H
#define DMXCSA_H

#define DMXCSA_VERSION	"2.2.0-next3"

#include <linux/types.h>
#include <linux/compiler.h>
#include <linux/spinlock.h>

#include <linux/ktime.h>
#include <linux/version.h>

/* strlcpy() is gone from 6.8 on */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
#define strlcpy(dst, src, n)	strscpy(dst, src, n)
#endif

/* what 2.6.18 (the dm800, which counts itself 2.6.19) does not have yet; bool
 * and the like come from kcompat.h, which every file sees first */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 20)
#include <linux/hrtimer.h>
#include <linux/time.h>
static inline ktime_t ktime_get(void)
{
	struct timespec ts;

	ktime_get_ts(&ts);
	return timespec_to_ktime(ts);
}

static inline ktime_t ktime_get_real(void)
{
	struct timespec ts;

	getnstimeofday(&ts);
	return timespec_to_ktime(ts);
}
#endif

/* what 3.14 does not have yet */
#ifndef READ_ONCE
#define READ_ONCE(x)		ACCESS_ONCE(x)
#define WRITE_ONCE(x, v)	(ACCESS_ONCE(x) = (v))
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 17, 0)
#include <linux/hrtimer.h>
#define ktime_get_ns()		ktime_to_ns(ktime_get())
#endif
/* and what 3.4 does not have either */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 9, 0)
#include <linux/fs.h>
static inline struct inode *file_inode(const struct file *f)
{
	return f->f_path.dentry->d_inode;
}
#endif
/*
 * Before 2.6.36 a parameter with its own set and get takes the two functions
 * straight, with a kernel_param that is not const.
 */
#include <linux/moduleparam.h>
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 36)
struct kernel_param_ops {
	int (*set)(const char *val, const struct kernel_param *kp);
	int (*get)(char *buf, const struct kernel_param *kp);
};

#define module_param_cb(name, ops, arg, perm)				\
	static int name##_set_old(const char *val, struct kernel_param *kp)	\
	{								\
		return (ops)->set(val, kp);				\
	}								\
	static int name##_get_old(char *buf, struct kernel_param *kp)	\
	{								\
		return (ops)->get(buf, kp);				\
	}								\
	module_param_call(name, name##_set_old, name##_get_old, arg, perm)

static inline int param_get_int_const(char *buf, const struct kernel_param *kp)
{
	return param_get_int(buf, (struct kernel_param *)kp);
}
#define PARAM_GET_INT		param_get_int_const
#else
#define PARAM_GET_INT		param_get_int
#endif

/* and what 2.6.32 (the SH4 boxes) does not have either */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 39)
#include <linux/kernel.h>
static inline int kstrtoint(const char *s, unsigned int base, int *res)
{
	long v;
	int ret = strict_strtol(s, base, &v);

	if (!ret && v != (int)v)
		ret = -ERANGE;
	if (!ret)
		*res = v;
	return ret;
}

static inline int kstrtouint(const char *s, unsigned int base, unsigned int *res)
{
	unsigned long v;
	int ret = strict_strtoul(s, base, &v);

	if (!ret && v != (unsigned int)v)
		ret = -ERANGE;
	if (!ret)
		*res = v;
	return ret;
}
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 37)
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#define pr_warn			pr_warning
#define INIT_WORK_ONSTACK(w, f)	INIT_WORK(w, f)
#define destroy_work_on_stack(w)	do { } while (0)
static inline void *vzalloc(unsigned long size)
{
	void *p = vmalloc(size);

	if (p)
		memset(p, 0, size);
	return p;
}
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 33)
#define strim			strstrip
#endif
/* and what the kernels of dcube (2.6.34) and dm800 (2.6.18) lack, see Makefile */
#ifdef DMXCSA_NO_USLEEP_RANGE
#include <linux/delay.h>
#define usleep_range(min, max)	msleep(((unsigned long)(min) + 999) / 1000)
#endif
#ifdef DMXCSA_NO_KMALLOC_ARRAY
#include <linux/slab.h>
static inline void *kmalloc_array(size_t n, size_t size, gfp_t flags)
{
	return size && n > ULONG_MAX / size ? NULL : kmalloc(n * size, flags);
}
#endif

/* 64-bit divisions, math64.h came with 2.6.26 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 26)
#include <linux/math64.h>
#else
#include <asm/div64.h>
#include <linux/bitops.h>
static inline u64 div_u64_rem(u64 n, u32 d, u32 *rem)
{
	*rem = do_div(n, d);
	return n;
}

static inline u64 div_u64(u64 n, u32 d)
{
	do_div(n, d);
	return n;
}

static inline u64 div64_u64(u64 n, u64 d)
{
	u32 high = d >> 32;
	u64 q;
	int s;

	if (!high)
		return div_u64(n, d);
	s = 1 + fls(high);
	q = div_u64(n >> s, d >> s);
	if (q)
		q--;
	if (n - q * d >= d)
		q++;
	return q;
}

static inline s64 div_s64(s64 n, s32 d)
{
	u64 q = div_u64(n < 0 ? -n : n, d < 0 ? -d : d);

	return (n < 0) != (d < 0) ? -(s64)q : (s64)q;
}
#endif

/* whether we run in a thread of the kernel's own; PF_KTHREAD came with 2.6.27 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 27)
#define in_kthread()		(current->flags & PF_KTHREAD)
#else
#define in_kthread()		(!current->mm)
#endif

/* the rest of what 2.6.18 (the dm800) lacks */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 20)
#include <linux/kernel.h>
#include <linux/workqueue.h>
#include <linux/cpumask.h>
#include <linux/sched.h>
#define pr_err(fmt, ...)	printk(KERN_ERR fmt, ##__VA_ARGS__)
#define pr_warning(fmt, ...)	printk(KERN_WARNING fmt, ##__VA_ARGS__)
#define pr_info_ratelimited(fmt, ...)	\
	do { if (printk_ratelimit()) printk(KERN_INFO fmt, ##__VA_ARGS__); } while (0)
#define task_tgid_nr(t)		((t)->tgid)
#define is_vmalloc_addr(p)	\
	((unsigned long)(p) >= VMALLOC_START && (unsigned long)(p) < VMALLOC_END)
/* a 32-bit box: a long is an int */
#define atomic_long_inc_not_zero(l)	atomic_inc_not_zero((atomic_t *)(l))
/* no events with their own variables yet: the bare one */
#define kobject_uevent_env(k, a, env)	((void)(env), kobject_uevent(k, a))

static inline bool sysfs_streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	if (*a == *b)
		return true;
	if (!*a && *b == '\n' && !b[1])
		return true;
	return !*b && *a == '\n' && !a[1];
}

/* a work function took the work's data then, here the work itself */
static inline void dmxcsa_init_work(struct work_struct *w, void (*fn)(struct work_struct *))
{
	INIT_WORK(w, (void (*)(void *))fn, w);
}
#undef INIT_WORK
#define INIT_WORK(w, fn)	dmxcsa_init_work(w, fn)
/* one work struct, with its timer, did both; our delayed works go to the long queue */
#define delayed_work		work_struct
#define to_delayed_work(w)	(w)
#define INIT_DELAYED_WORK(w, f)	INIT_WORK(w, f)
#define DECLARE_DELAYED_WORK(n, fn)	\
	struct work_struct n = __WORK_INITIALIZER(n, (void (*)(void *))(fn), &(n))
#define flush_work(w)		flush_workqueue(system_long_wq)
#define cancel_delayed_work_sync(w)	\
	({ cancel_delayed_work(w); flush_workqueue(system_long_wq); 0; })

#define cpumask_clear(m)	cpus_clear(*(m))
#define cpumask_set_cpu(c, m)	cpu_set(c, *(m))
#define cpumask_equal(a, b)	cpus_equal(*(a), *(b))
#define cpumask_empty(m)	cpus_empty(*(m))
#define cpumask_weight(m)	cpus_weight(*(m))
#define cpu_online_mask		(&cpu_online_map)
#define set_cpus_allowed_ptr(t, m)	set_cpus_allowed(t, *(m))

#include <linux/proc_fs.h>
static inline struct proc_dir_entry *proc_create(const char *name, mode_t mode,
						 struct proc_dir_entry *parent,
						 const struct file_operations *fops)
{
	struct proc_dir_entry *p = create_proc_entry(name, mode, parent);

	if (p)
		p->proc_fops = (struct file_operations *)fops;
	return p;
}

/* the time a thread ran, before the CFS scheduler */
#define task_runtime_ns(t)	((t)->sched_time)
#else
#define task_runtime_ns(t)	((t)->se.sum_exec_runtime)
#endif

#include "dvbcsa/dvbcsa.h"

#define TS_LEN		188
/* the widest bitslice word a kernel build has (NEON); a narrower one takes
 * its own batch size, see dvbcsa_bs_batch_size() */
#define BATCH_MAX	128
#define MAX_SLOTS	16
#define MAX_PIDS	8
#define MAX_RDR		16	/* demux files read at once */
#define MAX_DEC		16	/* decoder filters followed */
#define MAX_PATHS	4	/* decoders fed at once: a picture in picture, four windows */
#define PMT_CAS		8	/* ca systems kept per service */
#define ALGO_CSA	0
#define ALGO_CSA_ALT	3

/* the two known csa-alt key tables, most common first */
#define N_ECM_MODES	2
extern const u8 ecm_modes[N_ECM_MODES];

/*
 * One descrambler of one ca node, as the CA client set it up. The ca hook writes the
 * words and counts them; the keys are built from them by each engine, under
 * the lock, where they are used.
 */
struct slot {
	bool used;
	u32 epoch;			/* counts the services this slot has held */
	int algo;
	int node;			/* N of the caN it was set up on */
	u32 index;			/* descrambler index on that node */
	u16 pid[MAX_PIDS];
	int npid;

	u8 cw[2][8];			/* [0] even, [1] odd */
	bool have_cw[2];
	u32 cw_gen[2];			/* counts the words, never reset */
	unsigned long cw_jif[2];	/* when each word arrived */
	u64 cw_ns[2];			/* the same in ns: a reader takes a word only
					 * with its next read, how late it came counts
					 * from here */

	u8 ecm_mode;			/* the key table */
	bool mode_known;
	int probe_next;			/* index into ecm_modes[] */

	bool hw_off;			/* hardware descrambler kept out */

	u64 pkts_in, pkts_done;
};

extern struct slot slots[MAX_SLOTS];
extern spinlock_t slotlock;		/* the ca hook runs in another context */

/*
 * caN serves demuxN - except where the ca client counts its ca nodes from 1
 * (oscam's boxtypes ufs910, duckbox, dbox2: ca0 is the ci there), then
 * ca(N+1) serves demuxN. Learned from the first decoder whose pids show up
 * one ca node further on, see learn_ca_off().
 */
extern int ca_off;

static inline u64 now_ns(void)
{
	return ktime_get_ns();
}

/* when the part up to n of len bytes had arrived */
static inline u64 part_ns(u64 from, u64 to, size_t n, size_t len)
{
	return to > from && len ? from + div_u64((to - from) * n, len) : from;
}

static inline int slot_dmx(const struct slot *s)
{
	return s->node - ca_off;
}

extern int debug;
extern struct dvbcsa_bs_pkt_buf *pbuf;	/* under the lock */

extern u64 st_scrambled, st_descrambled, st_nokey, st_probes;
extern u64 st_pes_ok, st_pes_bad;
/* packets a path took from another that had descrambled them, and those it
 * descrambled itself while two shared */
extern u64 st_memo_hit, st_memo_miss;
extern u64 st_foreign_ns;
/* where the time went since load, in ns: reading the tap, checking what came
 * and putting it on the line, taking it off, going through the packets, the
 * descrambling itself, the decoder's writes */
enum { COST_READ, COST_CHECK, COST_TAKE, COST_RUN, COST_CSA, COST_FEED, COST_N };
extern u64 cost_ns[COST_N], cost_batches, cost_lanes;

/* what a viewer should be told, sent on as a uevent of the module */
enum {
	DMXCSA_EV_RAISED,	/* the delay grew for a late control word */
	DMXCSA_EV_LIMIT,	/* a control word came late and the delay stays */
	DMXCSA_EV_BADCW,	/* a control word does not open the service */
	DMXCSA_EV_N
};
void dmxcsa_event(int what, int node);
bool dmxcsa_main_slot(const struct slot *s);
/* for /sys/module/dmxcsa/badcw: a new word that does not open its period */
struct engine;
void dmxcsa_badcw(const struct engine *e, const u8 *cw);
/* the decoder of a node starts over, as on a channel change */
void dmxcsa_resync(int node);

void say(const char *fmt, ...) __printf(1, 2);

struct file;
/* a file by name from the root of init, see files.c */
struct file *dmx_open(const char *name, int flags);

/* csa_kernel.c */
void dmxcsa_decrypt(const struct dvbcsa_bs_key_s *, const struct dvbcsa_bs_batch_s *,
		    unsigned int, struct dvbcsa_bs_pkt_buf *);
void dmxcsa_key_set_ecm(unsigned char ecm, const unsigned char *cw,
			struct dvbcsa_bs_key_s *key);
const char *dmxcsa_bitslice(void);
unsigned int dvbcsa_bs_batch_size(void);
/* csa_dual.c: picks the bitslice of the dual arm build, before the first use */
#ifdef DMXCSA_DUAL
void dmxcsa_csa_init(void);
#else
static inline void dmxcsa_csa_init(void)
{
	/* built for one word, nothing to pick */
}
#endif

/* ------------------------------------------------------------- line.c */

/*
 * A playback delay: chunks go in with the time they arrived and come out once
 * they are older than the delay. Not locked itself - every line is only
 * touched under the module lock.
 */
struct line_block;

struct line {
	struct line_block *head, *tail;	/* the oldest block, the one written */
	struct line_block *spare;	/* emptied, kept for the tail */
	unsigned int blocks, spares;
	size_t size, max_size;		/* held in blocks, and the ceiling */
	size_t used;			/* what the chunks take, headers included */
	size_t rd;			/* the oldest chunk in the head block */
	size_t head_off;		/* bytes of the oldest chunk already out */
	size_t logged;			/* size last told, for debug */
	u64 bytes_in, chunks, dropped;
	unsigned int skips;		/* log rate limit */
	u64 out_ns;			/* when what was taken last had arrived */
	u64 out_end_ns;			/* and its last chunk */
	int held_ms;			/* how far it may fall behind on top, held */
};

/* a place in the line, to look at what is still in it; good as long as
 * nothing is taken */
struct line_block;
struct line_cur {
	const struct line_block *b;
	size_t pos, off;
};

int line_init(struct line *l, int delay_ms);
void line_free(struct line *l);
bool line_push(struct line *l, const u8 *data, size_t len, u64 now_ns, int delay_ms);
/* Whole packets that are due, at most max bytes, into out. */
size_t line_take(struct line *l, u8 *out, size_t max, u64 now_ns, int delay_ms);
bool line_empty(const struct line *l);
/* Whether at least min bytes have come due, or the oldest packet has waited
 * wait_ms past its delay. */
bool line_ready(const struct line *l, u64 now_ns, int delay_ms, size_t min, int wait_ms);
size_t line_used(const struct line *l);
void line_look_start(const struct line *l, struct line_cur *c);
/* the next packet and when it arrived, false when there is none yet */
bool line_look(struct line_cur *c, u8 *pkt, u64 *stamp_ns);
/* what is older than the delay goes, the bytes of it */
size_t line_skip(struct line *l, u64 now_ns, int delay_ms);

/* ----------------------------------------------------------- engine.c */

/*
 * The descrambler of one slot on one playback path: two registers per parity,
 * the period followed through the stream, the word in force proved on the
 * first pes start of a period.
 */
struct engine;

struct engine *engine_new(int slot);
void engine_free(struct engine *e);
/* at unload, once no engine is left */
void engine_exit(void);
/* what one descrambler counted since it was made, see outputs_show() */
struct engine_count {
	u64 scrambled, descrambled, nokey, pes_ok, pes_bad;
	u64 cw[2];			/* words taken in, even and odd */
};
void engine_count_add(const struct engine *e, struct engine_count *sum);
/* keep_unopened: towards a decoder a period nothing opens stays marked as it
 * came, so the decoder skips it; a file wants the hole blanked. */
void engine_descramble(struct engine *e, u8 *data, size_t len, bool keep_unopened);
/*
 * For a path that can wait: how much of the stream may go out, up to the
 * first packet of a period whose word has not come. due_ns is when the packets
 * came due; from here on the engine goes by that instead of the clock, as what
 * was held back goes out faster than it came.
 */
size_t engine_gate(struct engine *e, const u8 *data, size_t len, u64 due_ns);
/* what is seen of the period ahead while its word is waited for */
struct look {
	unsigned int run;		/* packets of it in a row */
	unsigned int misses;		/* pes starts the word in force did not open */
	bool turned;			/* enough in a row: the period did change */
	bool done;			/* nothing more to learn */
};
/* A packet further on, true when the word in force opens it: the service goes
 * on with the same word. */
bool engine_look(struct engine *e, struct look *k, const u8 *pkt);
/* Wait no longer: for this period, or, the parity having changed in stray
 * packets only, for those due up to until_ns. */
void engine_pass(struct engine *e, u64 until_ns);
/* The word in force opened the period coming out. */
bool engine_open(const struct engine *e);
/* When the word waited for came, 0 when none did, and its parity. */
u64 engine_waited(const struct engine *e, int *parity);
/* The period waited for began at due_ns and goes on further ahead: what lies
 * between is left out. */
void engine_skip(struct engine *e, u64 due_ns);
/* What the delay fell short by, in ms, cleared by reading. */
int engine_take_late(struct engine *e);
/* A raise pushes the periods in flight that much further out, and what was
 * measured so far is covered by it. */
void engine_credit(struct engine *e, int ms);
int engine_slot(const struct engine *e);
/* the pts of the pes that starts in a scrambled packet, under the lock */
bool dmxcsa_peek_pts(const struct slot *s, const u8 *pkt, u64 *pts);
/* the parity of the word the last shortfall was measured on */
int engine_late_parity(const struct engine *e);
/* the parity the output is in, -1 = none yet or nothing descrambled */
int engine_parity(const struct engine *e);
/* how early the word of the last period came, in ms, < 0 late; false = none yet */
bool engine_lead(const struct engine *e, int *ms);
void engine_lead_late(struct engine *e, int parity, int ms);
/* the word in force for a parity */
void engine_cw(const struct engine *e, int parity, u8 *cw);

/* the PTI of the STM SH4 boxes, see stm_pti.c */
struct seq_file;

/* how far a path's stream got with the parity turns of each pid */
#define STM_MARK_PIDS	8
struct stm_mark {
	u16 pid[STM_MARK_PIDS];
	s8 par[STM_MARK_PIDS];
	u32 next[STM_MARK_PIDS];	/* the first turn not reached yet */
	int n;
	unsigned int lag_ms;		/* how far the stream runs behind */
};

unsigned long dmxcsa_ksym(const char *name);
struct module *dmxcsa_module_at(unsigned long addr);

/* playpump.c */
struct file;
#ifdef DMXCSA_PLAYPUMP_LOCK
ssize_t playpump_write(struct file *f, const char *b, size_t n);
#else
static inline ssize_t playpump_write(struct file *f, const char *b, size_t n)
{
	return -ENODEV;
}
#endif

/* the tap from a nexus recpump of our own, see nexus_tap.c */
struct nxtap;
struct dvb_device;
#ifndef __sh__
/* the api's functions the tap calls, see nexus_find.c */
enum nx_fn {
	NXF_GETDEFOPEN, NXF_OPEN, NXF_GETSETTINGS, NXF_SETSETTINGS, NXF_PCGETDEF,
	NXF_PCOPEN, NXF_PCCLOSE, NXF_ADDPC, NXF_RMPC, NXF_START, NXF_STOP,
	NXF_REMOVEALL, NXF_CLOSE, NXF_GETBUF, NXF_READCOMPLETE, NXF_N
};
struct module *nx_find(unsigned long *fn, bool tell);
int nx_init(void);
void nx_exit(void);
void nx_demux(struct dvb_device *d);
bool nx_usable(void);
bool nx_sound_short(void);
int nx_band(int node, int src, int dvr_base);
struct nxtap *nx_open(int band);
void nx_close(struct nxtap *t);
int nx_pids(struct nxtap *t, const u16 *want, int n);
ssize_t nx_read(struct nxtap *t, char *buf, size_t len);
void nx_clock(struct module *drv);
#else
static inline int nx_init(void) { return 0; }
static inline void nx_exit(void) { }
static inline void nx_demux(struct dvb_device *d) { }
static inline bool nx_usable(void) { return false; }
static inline bool nx_sound_short(void) { return false; }
static inline int nx_band(int node, int src, int dvr_base) { return -1; }
static inline struct nxtap *nx_open(int band) { return NULL; }
static inline void nx_close(struct nxtap *t) { }
static inline int nx_pids(struct nxtap *t, const u16 *want, int n) { return -ENODEV; }
static inline ssize_t nx_read(struct nxtap *t, char *buf, size_t len) { return -ENODEV; }
static inline void nx_clock(struct module *drv) { }
#endif

#ifdef __sh__
int stm_pti_init(void);
void stm_pti_exit(void);
bool stm_pti_active(void);
void stm_pti_show(struct seq_file *m);
/* puts back the scrambling bits the controller cleared */
void stm_pti_mark(struct stm_mark *m, u8 *data, size_t len);
#else
static inline int stm_pti_init(void) { return 0; }
static inline void stm_pti_exit(void) { }
static inline bool stm_pti_active(void) { return false; }
static inline void stm_pti_show(struct seq_file *m) { }
static inline void stm_pti_mark(struct stm_mark *m, u8 *data, size_t len) { }
#endif

#endif
