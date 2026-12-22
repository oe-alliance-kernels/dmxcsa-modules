// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * dmxcsa - descramble CSA-ALT in the kernel, invisibly to userspace.
 *
 * The hardware descrambler cannot do csa-alt, so that one service has to be
 * descrambled in software. Everything else - free services, plain csa - never
 * touches this module and stays on the hardware path exactly as it is.
 *
 * The arrangement is the one a userspace software descrambler uses, moved into
 * the kernel:
 *
 *   the service's demux node stays on the tuner, untouched. Section filters,
 *   the CA client's ecm filters, recordings: all as before.
 *
 *   we tap that node the way a recording does, descramble, and feed the
 *   result into a second node that reads from its own dvr (the "shadow").
 *
 *   only the decoder's filters move: stopped on the service's node, started
 *   again on the shadow. Whatever userspace does with those filters afterwards
 *   is carried out on the shadow instead.
 *
 * No node ever changes its source while something is open on it, and no
 * second node is put on the tuner. Both were tried and both upset the vendor
 * driver: its bookkeeping of which hardware core a filter was started on does
 * not survive a source change, and a second node on one tuner starves the
 * first one's section filters.
 *
 * Keys, pids and the algorithm come from what the CA client writes to the ca
 * device (pmt_mode 0..5, extended_cw_api = 1). Which of the two csa-alt key tables a
 * service uses is not signalled anywhere, so it is tried: the right table
 * turns a payload unit start into a pes start code, the wrong one into noise.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/ctype.h>
#include <linux/kallsyms.h>
#include <linux/fs.h>
#include <linux/namei.h>
#include <linux/file.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/kthread.h>
#include <linux/workqueue.h>
#include <linux/completion.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/sysfs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/delay.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 20)
#include <linux/ratelimit.h>
#endif
#include <linux/hrtimer.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/ktime.h>
#include <linux/sched.h>
#include <linux/dvb/dmx.h>
#include <linux/dvb/video.h>
#include <linux/dvb/audio.h>
#include <linux/version.h>
#include <linux/cpumask.h>
#include <linux/smp.h>
#include <linux/cpufreq.h>
#ifdef __sh__
#include <linux/clk.h>
#endif
#if defined(CONFIG_ARM) || defined(CONFIG_ARM64)
#include <asm/cputype.h>
#endif

/* signal_pending() moved here in 4.11 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0)
#include <linux/sched/signal.h>
#endif
/* struct sched_param, for what has no sched_set_fifo_low() yet */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0) && LINUX_VERSION_CODE < KERNEL_VERSION(5, 9, 0)
#include <uapi/linux/sched/types.h>
#endif

/* from 5.10 on, set_fs() goes away arch by arch */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0) || defined(CONFIG_SET_FS)
#define HAVE_SET_FS
#else
#include <linux/mman.h>
#include <linux/sched/mm.h>
#endif

#include "dvbdev.h"
#include "dmxdev.h"
#include "dmxcsa.h"

/* setting a demux node's source left the mainline api; the drivers kept it */
#ifndef DMX_SET_SOURCE
#define DMX_SOURCE_FRONT0	0
#define DMX_SOURCE_DVR0		16
#define DMX_SET_SOURCE		_IOW('o', 49, int)
#endif

/* strlcpy() is gone from 6.8 on */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
#define strlcpy(dst, src, n)	strscpy(dst, src, n)
#endif

/* module attributes are const from 6.14 on */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
#define MODATTR_CONST	const
#else
#define MODATTR_CONST
#endif
/* and before 3.2 they are handed the module, not its kobject */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 2, 0)
#define MODATTR_OWNER	struct module_kobject
#else
#define MODATTR_OWNER	struct module
#endif

/*
 * Before 2.6.36 a parameter with its own set and get takes the two functions
 * straight, with a kernel_param that is not const, and there are no system
 * workqueues to queue on: our own stands in for system_long_wq.
 */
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

static struct workqueue_struct *old_long_wq;
#define system_long_wq		old_long_wq
#else
#define PARAM_GET_INT		param_get_int
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 7, 0)
/* before 3.7: a work already waiting is queued anew instead of moved */
static bool mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw,
			     unsigned long delay)
{
	cancel_delayed_work(dw);
	return queue_delayed_work(wq, dw, delay);
}
#endif

/*
 * Before 2.6.36 the dvb nodes have the old ioctl, called under the big kernel
 * lock. An unlocked_ioctl beside it is called first, so the hooks go there as
 * everywhere else, and what they hand on goes to the old one, which stays.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 36)
#include <linux/smp_lock.h>
static long old_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	long ret;

	lock_kernel();
	ret = f->f_op->ioctl(file_inode(f), f, cmd, arg);
	unlock_kernel();
	return ret;
}
#define fops_ioctl(fo)		((fo)->unlocked_ioctl ?: (fo)->ioctl ? old_ioctl : NULL)
#define fops_unhooked(fn)	((fn) == old_ioctl ? NULL : (fn))
#else
#define fops_ioctl(fo)		((fo)->unlocked_ioctl)
#define fops_unhooked(fn)	(fn)
#endif

/* a reference on a file that may be on its way out: from 6.13 on the count is
 * a file_ref_t */
static inline bool file_get_live(struct file *f)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
	return file_ref_get(&f->f_ref);
#else
	return atomic_long_inc_not_zero(&f->f_count);
#endif
}

/*
 * From 5.7 on kallsyms_lookup_name() is no longer exported. A kprobe placed
 * on it hands over its address, and it is called through that instead.
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 7, 0) && defined(CONFIG_KPROBES)
#include <linux/kprobes.h>

static unsigned long (*ksym_lookup)(const char *name);

static int ksym_init(void)
{
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };
	int ret = register_kprobe(&kp);

	if (ret < 0)
		return ret;
	ksym_lookup = (unsigned long (*)(const char *))kp.addr;
	unregister_kprobe(&kp);
	return ksym_lookup ? 0 : -ENOENT;
}
#define kallsyms_lookup_name(name)	(ksym_lookup ? ksym_lookup(name) : 0UL)
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 7, 0)
/* no kprobes either (the wetekplay2): no symbol is found, every caller has
 * its way without */
static int ksym_init(void)
{
	return 0;
}
#define kallsyms_lookup_name(name)	((void)(name), 0UL)
#else
static int ksym_init(void)
{
	return 0;
}
#endif

/* the same lookup for the other files, which do not see the kprobe */
unsigned long dmxcsa_ksym(const char *name)
{
	return kallsyms_lookup_name(name);
}

/* the module an address lies in, with preemption off; NULL without kallsyms
 * where the kernel no longer exports __module_address */
struct module *dmxcsa_module_at(unsigned long addr)
{
#ifdef DMXCSA_MODULE_ADDRESS
	return __module_address(addr);
#else
	static struct module *(*module_address)(unsigned long);

	if (!module_address)
		module_address = (void *)kallsyms_lookup_name("__module_address");
	return module_address ? module_address(addr) : NULL;
#endif
}

#define BUFSZ		(TS_LEN * 348)
#define TAP_BUFFER	((size_t)clamp(READ_ONCE(tap_kb), 64, 8192) * 1024)
#define TAP_RECORDING	(1024 * 1024)	/* what a recording asks for */
#define MAX_CA		24
#define MAX_NODES	32
#define MAX_DEC		16
#define MAX_TAP		16
#define MAX_RDR		16
#define RBUFSZ		(TS_LEN * 1024)
#define MAX_PATHS	4	/* decoders fed at once: a picture in picture, four windows */
#define MAX_XOUT	4	/* decoders of one node fed apart, see struct dpath */

/* a path buffer, from vmalloc once memory is too split up for 64 KB in one
 * piece, as on the SH4 boxes with half their RAM held by the player */
static void *buf_alloc(size_t size)
{
	void *p = kmalloc(size, GFP_KERNEL | __GFP_NOWARN);

	if (!p)
		p = vmalloc(size);
	return p;
}

static void buf_free(const void *p)
{
	if (is_vmalloc_addr(p))
		vfree(p);
	else
		kfree(p);
}

static struct task_struct *worker[MAX_PATHS];	/* one per path */
static struct task_struct *reader[MAX_PATHS];	/* its tap's, see reader_fn() */

#ifndef HAVE_SET_FS
/*
 * Without set_fs() the kernel cannot hand its own buffers to code that copies
 * from and to user memory - the drivers' read, write and ioctl. Such calls go
 * through user memory instead: each worker and each reader uses a buffer in
 * the address space of the process that loaded the module, kept for good; any
 * other caller maps one in its own for the call.
 */
#define UBUFSZ		PAGE_ALIGN(BUFSZ)

static struct mm_struct *umm;
static void __user *uarea[2 * MAX_PATHS];	/* the workers', then the readers' */

static void __user *umap(size_t n)
{
	unsigned long a;
	int i;

	for (i = 0; current->mm == umm && i < MAX_PATHS; i++) {
		if (current == worker[i])
			return n <= UBUFSZ ? uarea[i] : NULL;
		if (current == reader[i])
			return n <= UBUFSZ ? uarea[MAX_PATHS + i] : NULL;
	}
	if (!current->mm)
		return NULL;
	a = vm_mmap(NULL, 0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, 0);
	return IS_ERR_VALUE(a) ? NULL : (void __user *)a;
}

static void uunmap(void __user *u, size_t n)
{
	int i;

	for (i = 0; i < 2 * MAX_PATHS; i++)
		if (u == uarea[i])
			return;
	vm_munmap((unsigned long)u, n);
}

/* an ioctl with a kernel argument; a value or no argument passes as it is */
static long ucall(long (*fn)(struct file *, unsigned int, unsigned long),
		  struct file *f, unsigned int cmd, void *karg)
{
	size_t n = _IOC_SIZE(cmd);
	void __user *u;
	long r;

	if (!karg || !n || _IOC_DIR(cmd) == _IOC_NONE)
		return fn(f, cmd, (unsigned long)karg);
	u = umap(n);
	if (!u)
		return -ENOMEM;
	if (copy_to_user(u, karg, n))
		r = -EFAULT;
	else
		r = fn(f, cmd, (unsigned long)u);
	if (r >= 0 && (_IOC_DIR(cmd) & _IOC_READ) && copy_from_user(karg, u, n))
		r = -EFAULT;
	uunmap(u, n);
	return r;
}

static int uinit(void)
{
	unsigned long a;
	int i;

	umm = get_task_mm(current);
	if (!umm)
		return -EINVAL;
	for (i = 0; i < 2 * MAX_PATHS; i++) {
		a = vm_mmap(NULL, 0, UBUFSZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, 0);
		if (IS_ERR_VALUE(a)) {
			mmput(umm);
			umm = NULL;
			return -ENOMEM;
		}
		uarea[i] = (void __user *)a;
	}
	return 0;
}

static void uexit(void)
{
	if (umm)
		mmput(umm);
	umm = NULL;
}
#endif

/* the playback delay, as a userspace software descrambler has it */
#define MAX_DELAY_MS		6000
#define AUTO_START_MS		100	/* small, so zapping stays quick */
#define RAISE_MARGIN_MS		100

const u8 ecm_modes[N_ECM_MODES] = { 0x04, 0x0a };

static int adapter;
module_param(adapter, int, 0444);

/* userspace hands out the first nodes for live and the last ones for playback,
 * so one from the middle is the least likely to be asked for */
#define SHADOW_LAST	(-2)	/* "last": the last node, once they are counted */
#ifdef DMXCSA_SHADOW_LAST
static int shadow = SHADOW_LAST;
#else
static int shadow = -1;
#endif

static int enabled = 1;
module_param(enabled, int, 0644);
MODULE_PARM_DESC(enabled, "0 = off");

int debug;
module_param(debug, int, 0644);
MODULE_PARM_DESC(debug, "0-3");

/* -1 automatic: starts small, a value starts there; both grow by what a late
 * control word measured, 0 holds nothing back. Read when a service starts. */
static int delay = -1;
module_param(delay, int, 0644);
MODULE_PARM_DESC(delay, "ms: -1 auto, 0 off, 1-6000");

/* Some drivers take a pid back only from the one pid channel they
 * last saw for it; a channel freed before that keeps the old service's keys
 * and descrambles whatever pid gets it next. There every filter start on a
 * node with csa-alt pids puts their channels back on the clear path. */
#ifndef DMXCSA_RELINK
#define DMXCSA_RELINK	0
#endif
static int relink = DMXCSA_RELINK;
module_param(relink, int, 0644);
MODULE_PARM_DESC(relink, "0/1");

/* Behind a tap that hands over in blocks the decoder's stream is paced by its
 * pcr, see pace_out(). The decoder of the et9x00 ran dry on it and repeated
 * frames; fed what has come due at once it plays clean. */
#ifndef DMXCSA_PACE
#define DMXCSA_PACE	1
#endif

/* what the build was made from, after the version on the status page only */
#ifndef DMXCSA_BUILD
#define DMXCSA_BUILD	""
#endif
static int pace_on = DMXCSA_PACE;
module_param_named(pace, pace_on, int, 0644);
MODULE_PARM_DESC(pace, "0/1");

/* The decoder's stream starts with this much buffered: the line holds the
 * first packets of a service that much longer and then lets all that is due
 * go at once, the rest comes on as before. The decoder keeps it in hand for
 * good, as behind a playback buffer that fills before it plays; the channel
 * change takes that much longer. Read when a service starts. */
#define PREBUFFER_MAX_MS	2000
static int prebuffer;
module_param(prebuffer, int, 0644);
MODULE_PARM_DESC(prebuffer, "ms: 0 off, 1-2000");

/* The decoder's stream is descrambled ahead of its time and goes out in many
 * small pieces, see live_early(). -1: where the decoder needs it. Read when a
 * service starts. */
static int feed_steady = -1;
module_param(feed_steady, int, 0644);
MODULE_PARM_DESC(feed_steady, "-1 auto, 0/1");

static bool steady_wanted(void)
{
	int want = READ_ONCE(feed_steady);

	return want < 0 ? nx_sound_short() : want > 0;
}

/* The tap's buffer. Most drivers hand the tap over whatever their own buffer
 * holds and need room for it; the Vu+ driver fills its buffer up to 376 KB and
 * hands over no more than the tap has room for, so a smaller one gives it
 * shorter blocks, see DMXCSA_TAP_KB in the Makefile. */
#ifndef DMXCSA_TAP_KB
#define DMXCSA_TAP_KB	2048
#endif
static int tap_kb = DMXCSA_TAP_KB;
module_param(tap_kb, int, 0644);
MODULE_PARM_DESC(tap_kb, "KB, 64-8192");

#ifndef DMXCSA_REBIND
#define DMXCSA_REBIND	0
#endif
/* what is replayed on a decoder whose filters moved, as its owner set it up */
#define REBIND_PLAY	1	/* stop before, play after */
#define REBIND_SOURCE	2	/* select its source again */
#define REBIND_TYPE	4	/* set its stream type again */
#define REBIND_NOCLOCK	16	/* no clock reference on the shadow */
#define REBIND_STARTSEQ	32	/* started the way userspace starts it */
/* Where stopping the clock filter stops the system time until userspace
 * starts the picture again, the path is not set up anew after a dark period. */
#define REBIND_KEEPPATH	64
/* With the clock filter held off the shadow, a further decoder - a picture in
 * picture, a window of a mosaic - still gets its own there. Where it has
 * nothing else to run by, the windows beside the one with the sound stuttered
 * without it; on the Vu+ 4K drivers measured a window of a mosaic stayed black
 * with it and its dvr ran full. So it is never set by itself, only by hand. */
#define REBIND_XCLOCK	128
#define REBIND_HOOKED	(~REBIND_KEEPPATH)	/* the bits that need the decoder hooks */
/* -1: the build target's value, and the full start sequence on drivers with
 * fast channel change devices - once a player has paused a decoder there, it
 * plays on only when let go explicitly */
static int rebind = -1;
#define FCC_IOCTL_SYM	"video_primer_ioctl"	/* the driver's fast channel change */
module_param(rebind, int, 0644);
MODULE_PARM_DESC(rebind, "bitmask; -1 = per target");

/* ---------------------------------------------------------------- state */

struct slot slots[MAX_SLOTS];
DEFINE_SPINLOCK(slotlock);

/* ------------------------------------------------------------- ca hook */

struct ca_pid_k   { u32 pid; s32 index; };
struct ca_descr_k { u32 index; u32 parity; u8 cw[8]; };
struct ca_mode_k  { u32 index; int algo; int cipher_mode; };
struct ca_data_k  { u32 index; int parity; int data_type; u32 length; u8 *data; };

#define CA_SET_DESCR_		_IOW('o', 134, struct ca_descr_k)
#define CA_SET_PID_		_IOW('o', 135, struct ca_pid_k)
#define CA_SET_DESCR_MODE_	_IOW('o', 136, struct ca_mode_k)
#define CA_SET_DESCR_DATA_	_IOW('o', 137, struct ca_data_k)

struct cahook {
	struct file_operations *fops;
	long (*orig)(struct file *, unsigned int, unsigned long);
	int minor;
	int id;		/* N of caN */
};

static struct cahook cah[MAX_CA];
static int ncah;
static atomic_t ca_inflight = ATOMIC_INIT(0);
static int last_ca_id = -1;	/* node the last ca ioctl came in on */

/* fast channel change, further down: a picture waits for its decoder file */
static bool fcc_waiting;
static void fcc_kick(void);

/* ------------------------------------------------------- decoder nodes */

/*
 * Some drivers tie a decoder to the demux its filters ran on when
 * the decoder was started, not to where they run now. There a decoder whose
 * filters moved has to be started again - through the file of its owner,
 * which only the decoder's own nodes show us.
 */
#define MAX_AV		8

struct avdev {
	struct file_operations *fops;
	long (*orig)(struct file *, unsigned int, unsigned long);
	int (*release_orig)(struct inode *, struct file *);
	int minor;
	int id;
	bool video;
	struct file *owner;	/* the file that started it, under avlock */
	struct file *user;	/* the last file that worked it, under avlock */
	bool playing, frozen;
	struct file *held;	/* stopped by us, to be started again */
	unsigned long source, type;	/* as the last caller set them */
	bool have_source, have_type;
};

static struct avdev av[MAX_AV];
static int nav;
static DEFINE_SPINLOCK(avlock);
/* the owner's calls wait while a decoder is closed and opened under it */
static DECLARE_RWSEM(av_sem);
static atomic_t av_inflight = ATOMIC_INIT(0);
static u64 st_restarts;
static u64 st_mosaic_held, st_mosaic_quiet;
/* the last time a window of a mosaic was started, see mosaic_starting() */
static unsigned long mosaic_jif;

static struct avdev *av_by_minor(int minor)
{
	int i;

	for (i = 0; i < nav; i++)
		if (av[i].minor == minor)
			return &av[i];
	return NULL;
}

/* by its node, else by the table it was opened through */
static struct avdev *av_of(struct file *f)
{
	struct avdev *a = av_by_minor(iminor(file_inode(f)));
	int i;

	for (i = 0; !a && i < nav; i++)
		if (av[i].fops == f->f_op)
			a = &av[i];
	return a;
}

/* what a call that went through tells about the decoder */
static void av_note(struct avdev *a, struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned long flags;

	spin_lock_irqsave(&avlock, flags);
	a->user = f;
	switch (cmd) {
	case VIDEO_SELECT_SOURCE:
	case AUDIO_SELECT_SOURCE:
		a->source = arg;
		a->have_source = true;
		break;
	case VIDEO_SET_STREAMTYPE:
	case AUDIO_SET_BYPASS_MODE:
		a->type = arg;
		a->have_type = true;
		break;
	case VIDEO_PLAY:
		WRITE_ONCE(mosaic_jif, jiffies);
	case AUDIO_PLAY:
		a->owner = f;
		a->playing = true;
		a->frozen = false;
		break;
	case VIDEO_STOP:
	case AUDIO_STOP:
		if (a->owner == f)
			a->playing = false;
		break;
	case VIDEO_FREEZE:
	case AUDIO_PAUSE:
		if (a->owner == f)
			a->frozen = true;
		break;
	case VIDEO_CONTINUE:
	case AUDIO_CONTINUE:
		if (a->owner == f)
			a->frozen = false;
		break;
	}
	spin_unlock_irqrestore(&avlock, flags);
}

static bool av_on_shadow(int id);

static long av_ioctl_hook(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct avdev *a = av_of(f);
	bool locked;
	long ret;

	if (!a)
		return -ENODEV;
	atomic_inc(&av_inflight);
	/* only what changes the decoder waits for our restart. A call that
	 * reads may block for good: on some drivers a userspace reader sits in
	 * one on every decoder, waiting for the next command - holding the lock there
	 * would let no restart and then no call of the owner through. */
	locked = !(_IOC_DIR(cmd) & _IOC_READ);
	if (locked)
		down_read(&av_sem);
	ret = a->orig(f, cmd, arg);
	if (locked)
		up_read(&av_sem);
	/* what the owner does with its decoder, the polling left out */
	if (debug > 1 && !(_IOC_DIR(cmd) & _IOC_READ))
		pr_info("dmxcsa: %s%d %p ioctl %02X arg %lX -> %ld\n", a->video ? "video" : "audio",
			a->id, f, _IOC_NR(cmd), arg, ret);
	if (!ret) {
		av_note(a, f, cmd, arg);
		if (a->video && READ_ONCE(fcc_waiting))
			fcc_kick();
		if ((cmd == VIDEO_PLAY || cmd == AUDIO_PLAY) && av_on_shadow(a->id))
			nx_clock(a->fops->owner);
	}
	atomic_dec(&av_inflight);
	return ret;
}

static int av_release_hook(struct inode *ino, struct file *f)
{
	struct avdev *a = av_of(f);
	unsigned long flags;
	int ret;

	if (!a)
		return 0;
	if (debug > 1)
		pr_info("dmxcsa: %s%d %p closed\n", a->video ? "video" : "audio", a->id, f);
	atomic_inc(&av_inflight);
	spin_lock_irqsave(&avlock, flags);
	if (a->owner == f) {
		a->owner = NULL;
		a->playing = false;
	}
	if (a->user == f)
		a->user = NULL;
	spin_unlock_irqrestore(&avlock, flags);
	down_read(&av_sem);
	ret = a->release_orig ? a->release_orig(ino, f) : 0;
	up_read(&av_sem);
	atomic_dec(&av_inflight);
	return ret;
}

/* stop a running decoder through its owner's file, and keep that file */
static void av_hold(bool video, int id)
{
	struct avdev *a = NULL;
	struct file *f = NULL;
	unsigned long flags;
	int i;

	for (i = 0; i < nav; i++)
		if (av[i].video == video && av[i].id == id)
			a = &av[i];
	if (!a || a->held)
		return;
	spin_lock_irqsave(&avlock, flags);
	/* a file whose last reference is gone is on its way out */
	if (a->owner && a->playing && !a->frozen &&
	    file_get_live(a->owner))
		f = a->owner;
	spin_unlock_irqrestore(&avlock, flags);
	if (!f)
		return;
	down_write(&av_sem);
	a->orig(f, video ? VIDEO_STOP : AUDIO_STOP, video ? 1 : 0);
	if ((rebind & REBIND_SOURCE) && a->have_source)
		a->orig(f, video ? VIDEO_SELECT_SOURCE : AUDIO_SELECT_SOURCE, a->source);
	if ((rebind & REBIND_TYPE) && a->have_type)
		a->orig(f, video ? VIDEO_SET_STREAMTYPE : AUDIO_SET_BYPASS_MODE, a->type);
	up_write(&av_sem);
	a->held = f;
}

/* start what we stopped, unless its owner has stopped it meanwhile */
static void av_start(struct avdev *a, int step)
{
	struct file *f = a->held;
	unsigned long flags;
	bool play;

	if (!f)
		return;
	spin_lock_irqsave(&avlock, flags);
	play = a->owner == f && a->playing;
	spin_unlock_irqrestore(&avlock, flags);
	if (!play)
		return;
	if (!(rebind & REBIND_STARTSEQ)) {
		if (step == 1)
			a->orig(f, a->video ? VIDEO_PLAY : AUDIO_PLAY, 0);
		return;
	}
	/* the full start sequence: sound paused and played, then the picture
	 * frozen, played at normal speed and let go, and the sound let go last */
	if (a->video && step == 1) {
		a->orig(f, VIDEO_FREEZE, 0);
		a->orig(f, VIDEO_PLAY, 0);
		a->orig(f, VIDEO_SLOWMOTION, 0);
		a->orig(f, VIDEO_FAST_FORWARD, 0);
		a->orig(f, VIDEO_CONTINUE, 0);
	} else if (!a->video && step == 0) {
		a->orig(f, AUDIO_PAUSE, 0);
		a->orig(f, AUDIO_PLAY, 0);
	} else if (!a->video && step == 2) {
		a->orig(f, AUDIO_CONTINUE, 0);
	}
}

/*
 * The sound held back by a path start for the picture's hand-over from the
 * fast channel change, under lock. The Vu+ driver tells the sound which clock
 * to follow by the filters started, and the sound takes that clock when it
 * starts: started before the picture filter of the hand-over, it stayed on a
 * clock nobody set any more and lost every frame - no sound until the next
 * channel change.
 */
static bool av_sound_late;

/* sound: start the sound as well; without, it stays held for later */
static void av_release(bool sound)
{
	int i, step;

	/* the whole start in one go, as the stop: no call of the owner's in between */
	atomic_inc(&av_inflight);
	down_write(&av_sem);
	for (step = 0; step < 3; step++)
		for (i = 0; i < nav; i++)
			if (sound || av[i].video)
				av_start(&av[i], step);
	up_write(&av_sem);
	atomic_dec(&av_inflight);
	av_sound_late = !sound;
	for (i = 0; i < nav; i++) {
		if (!av[i].held || (!sound && !av[i].video))
			continue;
		fput(av[i].held);
		av[i].held = NULL;
		st_restarts++;
	}
	if (nav)
		nx_clock(av[0].fops->owner);
}

static void av_release_held(void)
{
	av_release(true);
}

/* does a picture wait on the fast channel change to be taken over? */
static bool fcc_handover_due(void);

/*
 * How much picture time the first video decoder shows per second, asked
 * through its owner's file once a second while debug is on: 1000 is a picture
 * running at speed.
 */
#ifndef VIDEO_GET_PTS
#define VIDEO_GET_PTS	_IOR('o', 57, __u64)
#endif
#define PTS_HIST	12
static int pts_hist[PTS_HIST];	/* ms of picture per second, -1 = no answer */
static unsigned int pts_hist_n;
static u64 pts_prev;
static unsigned long pts_jif;
static bool pts_have;

static void pts_sample(void)
{
	struct avdev *a = NULL;
	struct file *f = NULL;
	unsigned long flags, now = jiffies;
#ifdef HAVE_SET_FS
	mm_segment_t old;
#endif
	u64 pts = 0;
	long r;
	int i, ms = -1;

	if (!debug || (pts_jif && time_before(now, pts_jif + HZ)))
		return;
	for (i = 0; i < nav; i++)
		if (av[i].video && av[i].id == 0)
			a = &av[i];
	if (!a)
		return;
	spin_lock_irqsave(&avlock, flags);
	if (a->owner && a->playing && file_get_live(a->owner))
		f = a->owner;
	spin_unlock_irqrestore(&avlock, flags);
	if (f) {
		down_read(&av_sem);
#ifdef HAVE_SET_FS
		old = get_fs();
		set_fs(KERNEL_DS);
		r = a->orig(f, VIDEO_GET_PTS, (unsigned long)&pts);
		set_fs(old);
#else
		r = ucall(a->orig, f, VIDEO_GET_PTS, &pts);
#endif
		up_read(&av_sem);
		fput(f);
		if (!r) {
			if (pts_have && pts_jif) {
				u64 d = (pts - pts_prev) & 0x1ffffffffULL;
				unsigned int wall = jiffies_to_msecs(now - pts_jif);

				/* a jump backwards shows as a huge step forwards */
				if (d > 0x100000000ULL)
					d = 0;
				ms = wall ? (int)div_u64(div_u64(d, 90) * 1000, wall) : 0;
			}
			pts_prev = pts;
			pts_have = true;
		} else {
			pts_have = false;
		}
	} else {
		pts_have = false;
	}
	pts_jif = now;
	pts_hist[pts_hist_n++ % PTS_HIST] = ms;
}

/* ------------------------------------------------------------ data path */

/*
 * Our own files - the tap, the shadows, their dvrs - are opened, set up and
 * closed in kernel threads only, never in the call of whoever brought them
 * about. Drivers tie what is set up through a file to the process it was set
 * up in and tear it down when that process ends: a restart of userspace took
 * the pids off a tap of ours that was still open. A call from userspace that
 * has to touch them hands the work to own_task and waits for it; the caller
 * may hold the lock, so nothing handed over ever takes it.
 */
struct own_job {
	void (*fn)(void *);
	void *arg;
	struct completion done;
	struct list_head l;
};

static LIST_HEAD(own_jobs);
static DEFINE_SPINLOCK(own_qlock);
static DECLARE_WAIT_QUEUE_HEAD(own_wq);
static struct task_struct *own_task;

static void own_run(void (*fn)(void *), void *arg)
{
	struct own_job j;

	if (in_kthread() || !own_task) {
		fn(arg);
		return;
	}
	j.fn = fn;
	j.arg = arg;
	init_completion(&j.done);
	spin_lock(&own_qlock);
	list_add_tail(&j.l, &own_jobs);
	spin_unlock(&own_qlock);
	wake_up(&own_wq);
	wait_for_completion(&j.done);
}

static struct own_job *own_next(void)
{
	struct own_job *j = NULL;

	spin_lock(&own_qlock);
	if (!list_empty(&own_jobs)) {
		j = list_first_entry(&own_jobs, struct own_job, l);
		list_del(&j->l);
	}
	spin_unlock(&own_qlock);
	return j;
}

static int own_fn(void *unused)
{
	struct own_job *j;

#ifndef HAVE_SET_FS
	kthread_use_mm(umm);
#endif
	while (!kthread_should_stop()) {
		wait_event_interruptible(own_wq, !list_empty(&own_jobs) || kthread_should_stop());
		while ((j = own_next())) {
			j->fn(j->arg);
			complete(&j->done);
		}
	}
	while ((j = own_next())) {
		j->fn(j->arg);
		complete(&j->done);
	}
#ifndef HAVE_SET_FS
	kthread_unuse_mm(umm);
#endif
	return 0;
}

/*
 * A file a kernel thread closes is released later, by a worker of the kernel:
 * a tap of ours lingered on, a dvr let its demux go back to the tuner after
 * the next one was open. Ours are released at once. None of them is a decoder
 * filter, so the release never waits for the lock.
 */
static void (*fput_sync)(struct file *);

static void own_close(struct file *f)
{
	if (fput_sync && in_kthread()) {
		get_file(f);
		filp_close(f, NULL);
		fput_sync(f);
	} else {
		filp_close(f, NULL);
	}
}

/* a decoder filter somebody set up on a demux node */
struct decf {
	struct file *f;		/* theirs - listed only between its first
				 * ioctl and its release, see dmx_release_hook */
	int node;
	struct dmx_pes_filter_params par;
	bool running;
	bool back;		/* on its way back to its own node */
	struct file *sh;	/* our stand-in on the shadow node, or NULL */
	int shn;		/* that shadow node */
	pid_t tgid;		/* the process that set it up */
	bool gone;		/* that process is ending, see owner_leaving() */
};

static struct decf dec[MAX_DEC];

/* does a filter of this decoder run on our shadow; a look without the lock */
static bool av_on_shadow(int id)
{
	int i;

	for (i = 0; i < MAX_DEC; i++)
		if (READ_ONCE(dec[i].sh) && dec[i].par.pes_type % 5 <= 1 &&
		    dec[i].par.pes_type / 5 == id)
			return true;
	return false;
}

/* somebody else's transport stream tap on a demux node: a recording, a
 * timeshift, a stream going out over the network */
struct rdrf {
	struct file *f;		/* listed only until its release, like decf */
	int node;
	struct pbpath *p;		/* its delay and descramblers, under the lock */
	u16 pid[MAX_TAP];	/* the pids it reads, see rdr_pids(); under both locks */
	int npid;
};

static struct rdrf rdr[MAX_RDR];

/* a reader's pids, taken for its service and kind to be worked out without the
 * module lock, which the workers want */
struct rdrsnap {
	int node;
	int npid;
	u16 pid[MAX_TAP];
};

static DEFINE_SPINLOCK(rdrlock);
static u8 *rbuf;		/* their data while we work on it; under lock */
static u8 *cbuf;		/* what of it goes on to our decoder; under lock */

/* the first reader on the node that reads a pid, -1 for none. Under the lock
 * or rdrlock. */
static int rdr_reading(int node, u16 pid)
{
	int i, j;

	for (i = 0; i < MAX_RDR; i++)
		if (rdr[i].f && rdr[i].node == node)
			for (j = 0; j < rdr[i].npid; j++)
				if (rdr[i].pid[j] == pid)
					return i;
	return -1;
}
static DEFINE_MUTEX(lock);	/* dec[] and all paths */
struct dvbcsa_bs_pkt_buf *pbuf;	/* under the lock */
static DEFINE_SPINLOCK(stclock);

/*
 * The way a service node's decoders are fed: tapped on that node, descrambled,
 * written to the dvr of a shadow node, and the decoder filters run there. One
 * for each node a decoder plays a csa-alt service from - the main picture,
 * a picture in picture on another tuner, the windows of a mosaic - each with
 * a worker of its own, so that a decoder that makes another wait in its write
 * holds up no other. Decoders on one node share its path.
 *
 * The tap is read by a thread of its own, see reader_fn(). It takes nothing
 * but rd_lock, under which the tap, live and its line change; the worker and
 * everything else takes it inside the module lock, never the other way round.
 */
struct dpath {
	int idx;
	int node;		/* whose decoders run on the shadow, -1 = free */
	int sh;			/* the shadow node, -1 = none chosen yet */
	struct mutex rd_lock;
	struct file *tap, *dvr;
#define NX_UNASKED	-2	/* not set up yet */
#define NX_VTUNER	-3	/* its frontend is a vtuner, see fe_vtuner() */
	struct nxtap *nx;	/* the tap from a recpump of our own, see nexus_tap.c */
	int nx_band;		/* its parser band, -1 = none, NX_UNASKED, NX_VTUNER */
	struct file *stc;	/* the shadow, for clock queries; under stclock */
	struct pbpath *live;	/* its delay and descramblers */
	u16 tap_pid[MAX_TAP];
	u8 tap_cc[MAX_TAP];	/* last continuity counter, TAP_CC_NONE = none yet */
	int tap_n;
	/* each pid's packets counted in the tap's own, see tap_gone() */
	u32 tap_pkts;		/* packets the tap brought since it was set up */
	u32 tap_last[MAX_TAP];	/* tap_pkts at the pid's last packet */
	u32 tap_gap[MAX_TAP];	/* the most packets between two of the pid's */
	u16 tap_seen[MAX_TAP];	/* the pid's packets, counted up to TAP_STEADY */
	u32 gone_at[MAX_TAP];	/* tap_pkts when another filter on the pid closed */
	unsigned long gone;	/* bits: pids watched since then */
	unsigned long lost;	/* bits: pids that stopped coming since then */
	unsigned long readded;	/* bits: pids set up again once already */
	size_t tap_size;
	bool tap_rec;		/* set up the way a recording sets its own up */
	bool tap_heard;		/* brought something since it was set up */
	bool tap_probed;	/* silent, and looked into */
	unsigned long tap_jif;	/* when it was set up */
	u64 read_ns;		/* the last read of the tap ended, 0 = none yet */
	u64 got_ns;		/* the last read that brought something */
	u8 carry[TS_LEN];	/* the start of a packet the last read broke off */
	size_t carry_n;
	size_t waiting;		/* read back to back since it last ran empty */
	bool feed_held;		/* the owner stopped its decoder filters, see feed() */
	u64 wrote_ns;		/* the last write to its own decoder, 0 = none yet */
	bool noclock;		/* its pcr held back on the shadow, see shadow_on() */
	bool shadow_lost;	/* its dvr went away under us */
	bool regroup;		/* its first decoder left, see xout_alone() */
	bool tap_again;		/* a pid of its tap was let go, see pes_note() */
	bool stale;		/* a dark period ended; set up anew */
	bool ahead;		/* starts from what was kept ready, see ahead_take() */
	bool ahead_go;		/* its picture decoder is ready for it */
	unsigned long ahead_until;
	unsigned long retry_jif;
	char *buf;		/* what the tap brought, read by the worker */
	char *rdbuf;		/* the same, read by the reader */
	char *obuf;		/* what the delay line releases */
	/* the further decoders of the node by their index - a picture in
	 * picture of the same service, the windows of a mosaic: each its own
	 * shadow and dvr, fed the same packets, as two decoders cannot share
	 * one stream. -1 / NULL = none */
	int xsh[MAX_XOUT];
	struct file *xdvr[MAX_XOUT];
	/* the pids as they go into the dvrs, see path_pid() */
	u16 pmap_from[MAX_TAP];
	int pmap_n;
	u8 *xbuf;		/* a further decoder's renumbered copy */
};

static struct dpath paths[MAX_PATHS];
static atomic_t path_starting = ATOMIC_INIT(0);	/* path_up() moves decoders, see ca_seen() */

/*
 * Some drivers sort what is written to a dvr out by pid alone, whatever source
 * the shadow reads: two services with the same picture pid ended up mixed in
 * both windows, and a picture in picture of the same service got every packet
 * twice. So every decoder's dvr gets its pids renumbered into a range of its
 * own - the path's and the decoder's - and its filters on the shadow ask for
 * those.
 */
#define REMAP_BASE	0x1e00

static u16 remapped(const struct dpath *dp, int out, int i)
{
	return REMAP_BASE + (dp->idx * MAX_XOUT + out) * MAX_TAP + i;
}

/* the pid decoder out (0 the path's own) of a path gets for one of its
 * service's pids */
static u16 path_pid(struct dpath *dp, int out, u16 pid)
{
	int i;

	if (pid >= 0x1fff)
		return pid;
	for (i = 0; i < dp->pmap_n; i++)
		if (dp->pmap_from[i] == pid)
			return remapped(dp, out, i);
	if (dp->pmap_n == MAX_TAP)
		return pid;
	dp->pmap_from[dp->pmap_n++] = pid;
	return remapped(dp, out, i);
}

/* renumber the packets as decoder out gets them, from b to t */
static void path_renumber(const struct dpath *dp, int out, const u8 *b, u8 *t, size_t n)
{
	size_t k;
	int i;

	if (b != t)
		memcpy(t, b, n);
	if (!dp->pmap_n)
		return;
	for (k = 0; k + TS_LEN <= n; k += TS_LEN) {
		u8 *q = t + k;
		u16 pid = ((q[1] & 0x1f) << 8) | q[2], to;

		for (i = 0; i < dp->pmap_n; i++)
			if (dp->pmap_from[i] == pid) {
				to = remapped(dp, out, i);
				q[1] = (q[1] & 0xe0) | (to >> 8);
				q[2] = to & 0xff;
				break;
			}
	}
}

/* which of the node's decoders a filter is for: 0 the first, 1 the next ... */
static int dec_index(const struct dmx_pes_filter_params *p)
{
	return p->pes_type < 20 && p->pes_type / 5 < MAX_XOUT ? p->pes_type / 5 : 0;
}

static int n_nodes;			/* demux nodes on our adapter */
static int foreign_src[MAX_NODES];	/* source others set last, -1 = never */
static bool shadow_fixed;		/* given at load, kept whatever happens */

/* the path serving a node; lockless callers get a snapshot */
static struct dpath *path_of(int node)
{
	int i;

	for (i = 0; node >= 0 && i < MAX_PATHS; i++)
		if (READ_ONCE(paths[i].node) == node)
			return &paths[i];
	return NULL;
}

/* a node one of the paths feeds its decoders through */
static bool is_shadow(int node)
{
	int i;

	int k;

	for (i = 0; i < MAX_PATHS; i++) {
		if (paths[i].sh == node && (paths[i].node >= 0 || !i))
			return true;
		for (k = 1; k < MAX_XOUT; k++)
			if (paths[i].xsh[k] == node)
				return true;
	}
	return false;
}

#ifdef DMXCSA_NEUTRINO
/* a node a path feeds its decoders through right now */
static bool is_shadow_now(int node)
{
	int i, k;

	for (i = 0; i < MAX_PATHS; i++) {
		if (paths[i].node < 0)
			continue;
		if (paths[i].sh == node)
			return true;
		for (k = 1; k < MAX_XOUT; k++)
			if (paths[i].xsh[k] == node)
				return true;
	}
	return false;
}
#endif

/* one table shared by all demux nodes, or a copy per node (4.4 makes one
 * for every device it registers) - either way the same functions */
static struct file_operations *dmx_fops[MAX_NODES];
static int n_dmx_fops;
static long (*dmx_orig)(struct file *, unsigned int, unsigned long);
static int (*dmx_release_orig)(struct inode *, struct file *);
static ssize_t (*dmx_read_orig)(struct file *, char __user *, size_t, loff_t *);
static int dmx_minor[MAX_NODES];
/*
 * The one node whose dvr leads to the decoder, -1 = any does. A Solo2 clone's
 * driver (dvb-bcm7356 of March 2017) runs its ordinary nodes on dvb-core's
 * functions, which take what is written to their dvr for a software demux, and
 * nothing of it gets to the decoder. Its own functions, with the playback pump
 * behind the dvr, run one extra node, the last.
 */
static int dvr_node = -1;

/*
 * The shadow can be set while running, to try another node: it is taken from
 * the next channel change on. A node a driver does not lead to its decoder
 * shows only by trying. -1 picks one again, "last" takes the last node, the
 * one userspace plays back on and on some drivers the only one that leads to
 * the decoder.
 */
static int shadow_set(const char *val, const struct kernel_param *kp)
{
	int v, ret = 0;

	if (sysfs_streq(val, "last"))
		v = n_nodes ? n_nodes - 1 : SHADOW_LAST;
	else
		ret = kstrtoint(val, 0, &v);
	if (ret)
		return ret;
	if ((v < -1 && v != SHADOW_LAST) || v >= MAX_NODES)
		return -EINVAL;
	/* once loaded, only a node there is, and not the tuners' first */
	if (n_nodes && v >= 0 && (v < 1 || v >= n_nodes || dmx_minor[v] < 0))
		return -EINVAL;
	mutex_lock(&lock);
	shadow = v;
	if (n_nodes)
		shadow_fixed = v >= 0;
	mutex_unlock(&lock);
	if (n_nodes)
		say("shadow %s from the next channel change", v >= 0 ? "set" : "picked again");
	return 0;
}

static const struct kernel_param_ops shadow_ops = {
	.set = shadow_set,
	.get = PARAM_GET_INT,
};
module_param_cb(shadow, &shadow_ops, &shadow, 0644);
MODULE_PARM_DESC(shadow, "node; -1 auto, last = last");
static atomic_t dmx_inflight = ATOMIC_INIT(0);

static u64 st_reads, st_bytes, st_writes, st_werrs;
static long st_werr_last;	/* what the last failed write got back */
u64 st_scrambled, st_descrambled, st_nokey, st_probes;
u64 cost_ns[COST_N], cost_batches, cost_lanes;
static u64 st_ioctl, st_ioctl_known;
static u64 st_cw[2], st_cw_zero, st_cw_same;
static u64 st_cw_halves, st_cw_sum;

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
u64 st_pes_ok, st_pes_bad;
static u64 st_moved, st_back, st_carried, st_stc;
static u64 st_relinks;
static u64 st_rd_reads, st_rd_bytes;
static u64 st_waits[2];			/* for a word: readers, decoders */
static int st_wait_ms[2];		/* the longest */
static u32 last_nr[6];
static int last_nr_i;
static char lastmsg[160];
static u64 lastmsg_ns;		/* when it was said */
/* the service the status page counts for, see stats_zap() */
static int zap_node = -1;
static unsigned long zap_keep_until;
/* a path set up anew for the service still playing keeps the node's delay */
static bool delay_keep;
static u64 load_ns;

/* from csa_kernel.c */
struct dvbcsa_bs_pkt_buf *dmxcsa_buf_alloc(void);
void dmxcsa_buf_free(struct dvbcsa_bs_pkt_buf *b);

static struct file *open_dev(const char *kind, int nr, int flags);
static void owner_later(int n);
#ifdef DMXCSA_NEUTRINO
static bool dec0_on(int node);
#endif
static struct file *open_dvr(int nr, long *err);
struct dpath;
static bool xout_up(struct dpath *dp, int k);
static void xout_down(struct dpath *dp);
static int dev_node(struct dvb_device *d, const char *kind);
static int node_minor(struct dvb_device *d, const char *kind);
static bool dev_file(struct dvb_device *d, const char *kind);

/* where the stream to the decoder lost data or ran late, for
 * /sys/module/dmxcsa/drops; noted under the lock */
enum { DROP_TAP_OVF, DROP_TAP_GAP, DROP_LINE_FULL, DROP_LINE_SKIP, DROP_PACE_FULL,
       DROP_PACE_LATE, DROP_WRITE, DROP_FURTHER, DROP_UNFED, DROP_N };
static void drop_note(int node, int kind, u64 count, u64 bytes, int a, int b);

void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(lastmsg, sizeof(lastmsg), fmt, ap);
	va_end(ap);
	lastmsg_ns = ktime_get_ns();
	pr_info("dmxcsa: %s\n", lastmsg);
}

/* the slots we descramble ourselves - everything else is the hardware's */
static bool ours(const struct slot *s)
{
	return s->algo == ALGO_CSA_ALT;
}

/*
 * A descrambler index is counted per ca node - two services on two nodes both
 * get index 0 - so a slot is known by node and index together. Call with
 * slotlock held.
 */
static struct slot *slot_get(int node, u32 index, bool create)
{
	struct slot *s;
	int i, free = -1;

	for (i = 0; i < MAX_SLOTS; i++) {
		if (slots[i].used && slots[i].node == node &&
		    slots[i].index == index)
			return &slots[i];
		if (!slots[i].used && free < 0)
			free = i;
	}
	if (!create || free < 0)
		return NULL;

	s = &slots[free];
	s->used = true;
	s->epoch++;
	s->node = node;
	s->index = index;
	s->npid = 0;
	s->algo = ALGO_CSA;
	s->hw_off = false;
	s->mode_known = false;
	s->probe_next = 0;
	s->ecm_mode = ecm_modes[0];
	s->have_cw[0] = s->have_cw[1] = false;
	s->pkts_in = s->pkts_done = 0;
	return s;
}

/* the slot of ours that a pid on a node belongs to */
static struct slot *slot_for_pid(int node, u16 pid)
{
	int i, j;

	for (i = 0; i < MAX_SLOTS; i++) {
		if (!slots[i].used || slot_dmx(&slots[i]) != node || !ours(&slots[i]))
			continue;
		for (j = 0; j < slots[i].npid; j++)
			if (slots[i].pid[j] == pid)
				return &slots[i];
	}
	return NULL;
}

/* is anything on this node ours to descramble */
static bool node_has_alt(int node)
{
	int i;

	for (i = 0; i < MAX_SLOTS; i++)
		if (slots[i].used && slot_dmx(&slots[i]) == node &&
		    slots[i].npid && ours(&slots[i]))
			return true;
	return false;
}

/* ---------------------------------------------------------- ca ioctls */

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

/* a path or reader runs on the node, as a line of outputs shows it */
static bool node_shown(int node)
{
	bool shown = false;
	int i;

	mutex_lock(&lock);
	for (i = 0; i < MAX_PATHS && !shown; i++)
		shown = paths[i].node == node && paths[i].live;
	for (i = 0; i < MAX_RDR && !shown; i++)
		shown = rdr[i].f && rdr[i].p && rdr[i].node == node;
	mutex_unlock(&lock);
	return shown;
}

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
		    node < 0 || node >= MAX_NODES || !node_shown(node))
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

/* under slotlock: the armed test is for this slot's service */
static bool test_for(const struct slot *s)
{
	int node = READ_ONCE(test_node);

	return s->algo == ALGO_CSA_ALT && s->pkts_in && (node < 0 || slot_dmx(s) == node);
}

static const struct kernel_param_ops test_cw_ops = {
	.set = test_cw_set,
	.get = test_cw_get,
};
module_param_cb(test_cw, &test_cw_ops, NULL, 0644);
MODULE_PARM_DESC(test_cw, "testing only");

/* under slotlock; the word is new */
static void fake_word(const struct slot *s, int p, u8 *cw)
{
	if (forging.left && (forging.node != s->node || forging.index != s->index ||
			     forging.epoch != s->epoch))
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
	bool same = held.node == s->node && held.index == s->index &&
		    held.epoch == s->epoch;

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

/* from the worker: a held word whose time has come */
static void hold_tell(void)
{
	unsigned long flags;
	struct slot *s;
	int p;

	if (!READ_ONCE(held.par[0]) && !READ_ONCE(held.par[1]))
		return;
	spin_lock_irqsave(&slotlock, flags);
	for (p = 0; p < 2; p++) {
		if (!held.par[p] || time_before(jiffies, held.due[p]))
			continue;
		held.par[p] = false;
		s = slot_get(held.node, held.index, false);
		if (s && s->epoch == held.epoch)
			cw_store(s, p, held.cw[p]);
	}
	spin_unlock_irqrestore(&slotlock, flags);
}

static void ca_seen(int node, unsigned int cmd, unsigned long arg)
{
	unsigned long flags;

	st_ioctl++;
	last_nr[last_nr_i++ % 6] = (_IOC_NR(cmd) << 16) | _IOC_SIZE(cmd);

	switch (cmd) {
	case CA_SET_PID_: {
		struct ca_pid_k p;
		struct slot *s;
		bool added;
		int i;

		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return;
		if (p.index < 0) {
			/* index -1 means drop; clear the pid on this node */
			spin_lock_irqsave(&slotlock, flags);
			for (i = 0; i < MAX_SLOTS; i++) {
				int j, k;

				if (!slots[i].used || slots[i].node != node)
					continue;
				for (j = 0; j < slots[i].npid; j++) {
					if (slots[i].pid[j] != p.pid)
						continue;
					for (k = j; k + 1 < slots[i].npid; k++)
						slots[i].pid[k] = slots[i].pid[k + 1];
					slots[i].npid--;
					break;
				}
				/* service gone: the next one on this index is
				 * plain until its mode says otherwise */
				if (slots[i].used && !slots[i].npid) {
					slots[i].used = false;
					slots[i].algo = ALGO_CSA;
					slots[i].hw_off = false;
					slots[i].mode_known = false;
					slots[i].probe_next = 0;
					slots[i].have_cw[0] = slots[i].have_cw[1] = false;
				}
			}
			spin_unlock_irqrestore(&slotlock, flags);
			return;
		}

		spin_lock_irqsave(&slotlock, flags);
		s = slot_get(node, p.index, true);
		if (!s) {
			spin_unlock_irqrestore(&slotlock, flags);
			return;
		}
		for (i = 0; i < s->npid; i++)
			if (s->pid[i] == p.pid)
				break;
		added = i == s->npid;
		if (added) {
			/* a player that never takes its pids back fills the
			 * slot up; the oldest goes so the service now playing
			 * gets in */
			if (s->npid == MAX_PIDS) {
				memmove(s->pid, s->pid + 1, (MAX_PIDS - 1) * sizeof(s->pid[0]));
				s->npid--;
			}
			s->pid[s->npid++] = (u16)p.pid;
		}
		spin_unlock_irqrestore(&slotlock, flags);
		st_ioctl_known++;
		/* a picture on the fast channel change may turn out ours now,
		 * where its path runs already - named on any node, the one the
		 * device keeps it ready on too. A path coming up looks at it
		 * once it is done. */
		if (added && !atomic_read(&path_starting))
			fcc_kick();
		break;
	}
	case CA_SET_DESCR_MODE_: {
		struct ca_mode_k m;
		struct slot *s;

		if (copy_from_user(&m, (void __user *)arg, sizeof(m)))
			return;

		spin_lock_irqsave(&slotlock, flags);
		s = slot_get(node, m.index, true);
		if (s && s->algo != m.algo) {
			s->algo = m.algo;
			/* a fresh service: forget what we thought we knew */
			s->epoch++;
			s->mode_known = false;
			s->probe_next = 0;
			s->ecm_mode = ecm_modes[0];
		}
		spin_unlock_irqrestore(&slotlock, flags);
		st_ioctl_known++;
		break;
	}
	case CA_SET_DESCR_: {
		struct ca_descr_k d;
		struct slot *s;
		int p, i;

		if (copy_from_user(&d, (void __user *)arg, sizeof(d)))
			return;
		if (d.parity > 1)
			return;
		p = d.parity;

		/* the CA client sends CA_SET_DESCR for both parities, but the half it
		 * did not renew is all zeroes - that is no key for this parity.
		 * Storing it would descramble with zeroes, so it is dropped. */
		for (i = 0; i < 8; i++)
			if (d.cw[i])
				break;
		if (i == 8) {
			st_cw_zero++;
			return;
		}

		spin_lock_irqsave(&slotlock, flags);
		s = slot_get(node, d.index, true);
		if (!s) {
			spin_unlock_irqrestore(&slotlock, flags);
			return;
		}
		if (!memcmp(s->cw[p], d.cw, 8) && s->have_cw[p]) {
			/* the word in force once more changes nothing */
			spin_unlock_irqrestore(&slotlock, flags);
			st_cw_same++;
			return;
		}
		if (ours(s))
			cw_sum_count(d.cw);
		fake_word(s, p, d.cw);
		if (!hold_word(s, p, d.cw))
			cw_store(s, p, d.cw);
		spin_unlock_irqrestore(&slotlock, flags);
		st_ioctl_known++;
		break;
	}
	default:
		break;
	}
}

/* by its node, else by the table it was opened through - never lost */
static struct cahook *cah_of(struct file *f)
{
	int i, minor = iminor(file_inode(f));

	for (i = 0; i < ncah; i++)
		if (cah[i].minor == minor)
			return &cah[i];
	for (i = 0; i < ncah; i++)
		if (cah[i].fops == f->f_op)
			return &cah[i];
	return NULL;
}

static long korig(struct cahook *h, struct file *f, unsigned int cmd, void *karg)
{
#ifdef HAVE_SET_FS
	mm_segment_t old = get_fs();
	long r;

	set_fs(KERNEL_DS);
	r = h->orig(f, cmd, (unsigned long)karg);
	set_fs(old);
	return r;
#else
	return ucall(h->orig, f, cmd, karg);
#endif
}

/*
 * Some drivers keep one pid channel per pid. A channel freed while its
 * pid is still given out stays on that slot's keys, and the pid that gets it
 * next is run through plain csa - a csa-alt pid reaches us wrecked. Linking a
 * pid to its slot and taking it back at once puts the channel the driver last
 * gave it on the clear path, so this follows every filter start on a node
 * with csa-alt pids.
 */
static void relink_node(int node)
{
	struct ca_pid_k on[32];
	struct cahook *h = NULL;
	unsigned long flags;
	struct file *f;
	int i, j, n = 0;

	if (!relink || node < 0)
		return;
	spin_lock_irqsave(&slotlock, flags);
	for (i = 0; i < MAX_SLOTS; i++) {
		if (!slots[i].used || slot_dmx(&slots[i]) != node || !ours(&slots[i]))
			continue;
		for (j = 0; j < slots[i].npid && n < ARRAY_SIZE(on); j++) {
			on[n].pid = slots[i].pid[j];
			on[n].index = slots[i].index;
			n++;
		}
	}
	spin_unlock_irqrestore(&slotlock, flags);
	if (!n)
		return;

	f = open_dev("ca", node + ca_off, O_RDWR | O_NONBLOCK);
	if (!f)
		return;
	for (i = 0; i < ncah; i++)
		if (cah[i].fops == f->f_op)
			h = &cah[i];
	for (i = 0; h && i < n; i++) {
		struct ca_pid_k off = { on[i].pid, -1 };

		korig(h, f, CA_SET_PID_, &on[i]);
		korig(h, f, CA_SET_PID_, &off);
	}
	own_close(f);
	st_relinks += n;
	if (debug >= 3)
		say("ca%d: %d pids relinked", node + ca_off, n);
}

/*
 * A csa-alt service is ours alone. Given its pids and control words, the
 * hardware descrambler runs plain csa over those packets and wrecks them
 * before we get to see them. So it is told nothing about such a slot - and
 * since the pids arrive before the mode does, they are taken back again.
 * Returns true when the call is answered here and must not go on.
 */
static bool keep_from_hw(struct cahook *h, struct file *f, unsigned int cmd,
			 unsigned long arg)
{
	struct ca_pid_k pids[MAX_PIDS];
	unsigned long flags;
	struct slot *s;
	int i, n = 0;
	bool off;

	switch (cmd) {
	case CA_SET_DESCR_MODE_: {
		struct ca_mode_k m;
		bool alt;

		if (copy_from_user(&m, (void __user *)arg, sizeof(m)))
			return false;
		alt = m.algo == ALGO_CSA_ALT;

		spin_lock_irqsave(&slotlock, flags);
		s = slot_get(h->id, m.index, false);
		if (s && s->hw_off != alt) {
			s->hw_off = alt;
			for (i = 0; i < s->npid; i++) {
				pids[n].pid = s->pid[i];
				pids[n].index = alt ? -1 : (s32)m.index;
				n++;
			}
		}
		spin_unlock_irqrestore(&slotlock, flags);

		for (i = 0; i < n; i++)
			korig(h, f, CA_SET_PID_, &pids[i]);

		/* the vendor driver does not know this call at all and says
		 * EINVAL on every zap. Plain csa is what it does anyway and
		 * csa-alt is ours, so both are honoured - report that. */
		return alt || m.algo == ALGO_CSA;
	}
	case CA_SET_PID_: {
		struct ca_pid_k q;

		if (copy_from_user(&q, (void __user *)arg, sizeof(q)))
			return false;
		if (q.index < 0)
			return false;	/* removals always reach the hardware */
		spin_lock_irqsave(&slotlock, flags);
		s = slot_get(h->id, q.index, false);
		off = s && s->hw_off;
		spin_unlock_irqrestore(&slotlock, flags);
		return off;
	}
	case CA_SET_DESCR_: {
		struct ca_descr_k d;

		if (copy_from_user(&d, (void __user *)arg, sizeof(d)))
			return false;
		spin_lock_irqsave(&slotlock, flags);
		s = slot_get(h->id, d.index, false);
		off = s && s->hw_off;
		spin_unlock_irqrestore(&slotlock, flags);
		return off;
	}
	default:
		return false;
	}
}

/* debug 3: every ca call and where it went */
static void ca_trace(int node, unsigned int cmd, unsigned long arg, const char *to, long ret)
{
	union { struct ca_pid_k p; struct ca_mode_k m; struct ca_descr_k d; } u;

	switch (cmd) {
	case CA_SET_PID_:
		if (!copy_from_user(&u.p, (void __user *)arg, sizeof(u.p)))
			say("TRACE ca%d pid %04X idx %d -> %s %ld", node, u.p.pid, u.p.index, to, ret);
		break;
	case CA_SET_DESCR_MODE_:
		if (!copy_from_user(&u.m, (void __user *)arg, sizeof(u.m)))
			say("TRACE ca%d mode idx %u algo %d -> %s %ld", node, u.m.index, u.m.algo, to, ret);
		break;
	case CA_SET_DESCR_:
		if (!copy_from_user(&u.d, (void __user *)arg, sizeof(u.d)))
			say("TRACE ca%d cw idx %u par %u %02X%02X -> %s %ld", node, u.d.index, u.d.parity, u.d.cw[0], u.d.cw[1], to, ret);
		break;
	default:
		say("TRACE ca%d cmd %08X -> %s %ld", node, cmd, to, ret);
	}
}

static long ca_hook(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct cahook *h = cah_of(f);
	long ret = 0;

	if (!h || !h->orig)
		return -ENOTTY;

	atomic_inc(&ca_inflight);
	last_ca_id = h->id;
	ca_seen(h->id, cmd, arg);
	if (!keep_from_hw(h, f, cmd, arg)) {
		ret = h->orig(f, cmd, arg);
		if (debug >= 3)
			ca_trace(h->id, cmd, arg, "hw", ret);
	} else if (debug >= 3)
		ca_trace(h->id, cmd, arg, "held", 0);
	atomic_dec(&ca_inflight);
	return ret;
}

/* ------------------------------------------------------- kernel file io */

#ifdef HAVE_SET_FS
static ssize_t kread(struct file *f, char *b, size_t n)
{
	mm_segment_t old = get_fs();
	loff_t pos = 0;
	ssize_t r;

	set_fs(KERNEL_DS);
	r = vfs_read(f, b, n, &pos);
	set_fs(old);
	return r;
}

static ssize_t kwrite(struct file *f, const char *b, size_t n)
{
	mm_segment_t old = get_fs();
	loff_t pos = 0;
	ssize_t r;

	set_fs(KERNEL_DS);
	r = vfs_write(f, b, n, &pos);
	set_fs(old);
	return r;
}
#else
/* the device nodes only read and write user memory; files with iterators
 * take kernel buffers as they are */
static ssize_t kread(struct file *f, char *b, size_t n)
{
	void __user *u;
	loff_t pos = 0;
	ssize_t r;

	if (!f->f_op->read)
		return kernel_read(f, b, n, &pos);
	u = umap(n);
	if (!u)
		return -ENOMEM;
	r = f->f_op->read(f, u, n, &pos);
	if (r > 0 && copy_from_user(b, u, r))
		r = -EFAULT;
	uunmap(u, n);
	return r;
}

/* may write less than asked, as any write may */
static ssize_t kwrite(struct file *f, const char *b, size_t n)
{
	void __user *u;
	loff_t pos = 0;
	ssize_t r;

	if (!f->f_op->write)
		return kernel_write(f, b, n, &pos);
	n = min_t(size_t, n, UBUFSZ);
	u = umap(n);
	if (!u)
		return -ENOMEM;
	if (copy_to_user(u, b, n))
		r = -EFAULT;
	else
		r = f->f_op->write(f, u, n, &pos);
	uunmap(u, n);
	return r;
}
#endif

/* a small file of a driver as text, trimmed; false if it is missing or empty */
static bool file_text(const char *path, char *b, size_t size)
{
	struct file *f = filp_open(path, O_RDONLY, 0);
	ssize_t n;
	char *s;

	b[0] = 0;
	if (IS_ERR(f))
		return false;
	n = kread(f, b, size - 1);
	filp_close(f, NULL);
	if (n <= 0) {
		b[0] = 0;
		return false;
	}
	b[n] = 0;
	s = strim(b);
	memmove(b, s, strlen(s) + 1);
	return b[0];
}

/* whether s holds word, of any case */
static bool has_word(const char *s, const char *word)
{
	size_t i;

	for (; *s; s++) {
		for (i = 0; word[i] && tolower(s[i]) == tolower(word[i]); i++)
			;
		if (!word[i])
			return true;
	}
	return false;
}

/*
 * Whether frontend fe is a vtuner (SAT>IP and the like): its stream comes from
 * a client in userspace, not from a tuner, so it has no parser band a recpump
 * could record, whatever band the driver names for it. The drivers list it in
 * /proc/bus/nim_sockets under the name the client gave it, "SAT>IP DVB-S2
 * VTUNER" from satipclient.
 */
#define NIM_SOCKETS_MAX	16384
static bool fe_vtuner(int fe)
{
	char *b, *p, *l;
	bool vt = false, ret = false;
	int cur = -1;

	if (fe < 0)
		return false;
	b = kmalloc(NIM_SOCKETS_MAX, GFP_KERNEL);
	if (!b)
		return false;
	if (file_text("/proc/bus/nim_sockets", b, NIM_SOCKETS_MAX)) {
		for (p = b; (l = strsep(&p, "\n")) != NULL && !ret; ) {
			l = strim(l);
			/* a socket's frontend is its number, or the one it names */
			if (!strncmp(l, "NIM Socket ", 11)) {
				ret = cur == fe && vt;
				cur = (int)simple_strtol(l + 11, NULL, 10);
				vt = false;
			} else if (!strncmp(l, "Name:", 5)) {
				vt = has_word(l + 5, "vtuner");
			} else if (!strncmp(l, "Frontend_Device:", 16)) {
				cur = (int)simple_strtol(strim(l + 16), NULL, 10);
			}
		}
		ret = ret || (cur == fe && vt);
	}
	kfree(b);
	return ret;
}

/* a number from a small file of a driver, 0 if there is none */
static unsigned int file_uint(const char *path, unsigned int base)
{
	char b[16];
	unsigned int v;

	if (!file_text(path, b, sizeof(b)) || kstrtouint(b, base, &v))
		return 0;
	return v;
}

/* the dvr source numbers do not always start at DMX_SOURCE_DVR0; some boxes
 * offset them. enigma2 learns the base from this file, so the shadow's dvr
 * source matches what the driver expects. Absent or unreadable -> the default,
 * which is what every box without the file uses. */
static int dvr_src_base = DMX_SOURCE_DVR0;

static void read_dvr_src_base(void)
{
	struct file *f = filp_open("/proc/stb/frontend/dvr_source_offset", O_RDONLY, 0);
	char b[16];
	ssize_t n;
	int v;

	if (IS_ERR(f))
		return;
	n = kread(f, b, sizeof(b) - 1);
	filp_close(f, NULL);
	if (n > 0) {
		b[n] = 0;
		if (!kstrtoint(strim(b), 10, &v) && v >= 0)
			dvr_src_base = v;
	}
}

/* ------------------------------------------------------------ the paths */

/* how the tap hands over in the first seconds of a path, see tap_watch() */
struct tapwatch {
	bool on;
	u64 start_ns;			/* path set up */
	u64 last_ns;
	int handovers, gap_ms;
};

/* what goes on to the decoder, paced by its pcr, see pace_out() */
struct pace {
	u8 *buf;
	size_t head, len;
	bool based;
	int pcrpid;			/* -1 = not known yet, any pcr is taken */
	u64 base_pcr, base_ns, last_pcr;
	u64 seg_next, seg_step;		/* the packets up to the next pcr */
	int lead_ms;			/* how long after it came the newest pcr in hand was due */
	u64 blk_ns;			/* when the last piece came, see pace_push() */
	size_t blk_bytes;		/* what came of the block so far */
	bool blk_seen;			/* its first pcr checked against the schedule */
	u64 blk_pcr;			/* the first pcr of the last block, 0 = none */
	u64 blk1_ns;			/* when the path's first block came, 0 = none yet */
	int gap_ms;			/* from the first block to the second, 0 = not yet */
};

/* what this driver hands the tap over at once, the same on every service: the
 * middle of the last blocks */
#define PACE_BLOCKS	8
static u32 pace_block[PACE_BLOCKS];
static unsigned int pace_blocks;
#define PACE_LEAD_MAX	2000

/*
 * A playback path is one way the service's packets leave us: the decoder fed
 * through the shadow, or a reader - a recording, a timeshift, a stream, and
 * where userspace plays the sound itself, the sound. Each path runs its own
 * delay line and its own descrambler per slot.
 *
 * The delay itself belongs to the service's node and is the same for every
 * path on it, so that a picture and a sound read from that node stay
 * together. It is set when the first path on the node starts.
 */
/*
 * Where the decoder's stream goes out steady, see feed_steady, a word that
 * comes late leaves the decoders without data until it is there. Their clock
 * runs on meanwhile, and the sound decoder of a passthrough comes back a frame
 * or so off and goes on skipping frames until it is started again. So the
 * decoders the node feeds are paused while the word is waited for, through
 * their owner's files as a pause of the owner's would be, and go on once they
 * have stood exactly as long as the delay was raised by: the raise is then
 * time they stood, not data they missed. Only once the period did change and
 * the word in force does not open it: a wait that ends with the one in force
 * going on, or in stray packets, raises nothing and must not leave the clock
 * behind. A wait longer than a raise can still take up ends no raise: they go
 * on as soon as it is that long. One that ends in a skip starts the decoder
 * over at the next word anyway.
 */
#define HOLD_GRACE_MS	50		/* for the raise, taken after the word came */
#define HOLD_SLEEP_US	20000		/* the last of it slept, finer than a tick */

struct pbhold {
	struct delayed_work dw;
	bool armed;			/* from a word sure to be missing until they go on */
	bool tried;			/* paused what played */
	unsigned int which;		/* paused: video ids in bits 0-3, sound 4-7 */
	u64 since, ended;		/* when they were paused, the wait's end */
	int ms;				/* raised by meanwhile */
	int room;			/* what a raise can still take up */
};

struct pbwait {
	bool file;			/* for a file or the network, see path_plays() */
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

struct pbpath {
	int node;
	bool decoder;			/* the shadow's feed, not a reader */
	bool delayed;
	int shift_pending;		/* raised, not yet in the pace's schedule */
	int clock_owed_ms;		/* raised, the clock not yet set back by it */
	struct tapwatch watch;		/* the tap, see tap_watch() */
	struct pace pace;		/* the decoder's stream, see pace_out() */
	bool pace_due;			/* its tap turned out to come in blocks */
	int prebuffer_ms;		/* still to hold at the start, see prebuffer */
	int prebuffer_set;		/* as asked for at the start, laid in again by a raise */
	bool prebuffer_again;		/* raised, the prebuffer not yet laid in again */
	struct line line;
	struct line out;		/* opened ahead of its time, see live_early() */
	bool steady;			/* what goes out goes through it */
	u64 took_ns, took_end_ns;	/* when what live_take() gave had arrived */
	struct engine *eng[MAX_SLOTS];
	struct stm_mark mark;		/* sh4 only, see stm_pti_mark() */
	struct pbwait wait;		/* for a word that is late, see path_gate() */
	struct pbhold hold;		/* its decoders paused meanwhile, see hold_fn() */
	u64 start_ns;			/* when it came up, see outputs_show() */
	u64 bytes;			/* what went through it */
	u64 werrs;			/* writes to the decoder that failed */
	/* the counts of the paths before it for the same service, see path_free() */
	struct engine_count base;
	u64 dropped_base;
};

struct nodedelay {
	int ms;				/* in force */
	bool automatic;			/* grows by late words: not off */
	int paths;
	u64 raises;
	int ahead;			/* ms the path started with from the fast channel change's keep, 0 = none */
	int last_late;
	u8 raised_cw[8];		/* the word the last raise was for */
	unsigned int limits;		/* log rate limit */
};

static struct nodedelay nd[MAX_NODES];

/*
 * The counts of a node's last decoder path, for one set up anew for the same
 * service - after a dark period, or as the shadow moved - to go on with.
 */
struct pathcarry {
	bool valid;
	u64 start_ns, bytes, werrs, dropped;
	struct engine_count c;
};

static struct pathcarry carry[MAX_NODES];

/*
 * The pmt section filters others have set, see sid_note(): enigma2 reads the
 * pmts of further services of the transponder now and then, while the one of
 * the service it plays runs on for as long as it plays.
 */
#define MAX_PMTF	32
#define PMT_PIDS	24
#define PMT_CAS		8
struct pmtf {
	struct file *f;
	int node;
	u16 sid;
	bool running;
	bool once;			/* ends by itself after a section: does not tell */
	u64 ns;				/* when it was set */
};
static struct pmtf pmtf[MAX_PMTF];

/* the pids the last pmt read of a service on a node named, see pmt_read():
 * enigma2 reads a pmt once and then waits on another filter for a new version */
struct pmtc {
	int node;
	u16 sid;
	u16 es[PMT_PIDS];
	int nes;
	u32 video;			/* bits: which of es[] carry a picture */
	u32 audio;			/* and which sound */
	u32 ca[PMT_CAS];		/* ca system << 16 | ecm pid, as the pmt lists them */
	int nca;
	u64 ns;
};
static struct pmtc pmtc[MAX_PMTF];
static DEFINE_SPINLOCK(pmtlock);

/* the service a node plays: the program number of the oldest pmt filter on it
 * that still runs, 0 = not known */
static u16 node_sid(int node)
{
	unsigned long flags;
	u64 best = ~0ULL;
	u16 sid = 0;
	int i;

	spin_lock_irqsave(&pmtlock, flags);
	for (i = 0; i < MAX_PMTF; i++)
		if (pmtf[i].f && pmtf[i].node == node && pmtf[i].running && !pmtf[i].once &&
		    pmtf[i].ns < best) {
			best = pmtf[i].ns;
			sid = pmtf[i].sid;
		}
	spin_unlock_irqrestore(&pmtlock, flags);
	return sid;
}

static void secf_set(struct file *f, int pid, int node, u8 table);

/* see secf_set() */
static void secf_note(struct file *f, int pid, int node, u8 table)
{
	unsigned long flags;

	spin_lock_irqsave(&pmtlock, flags);
	secf_set(f, pid, node, table);
	spin_unlock_irqrestore(&pmtlock, flags);
}

/* a file's pmt filter is set (sid >= 0), started or stopped (sid -1 with
 * running as it is now), or goes (f only, sid -2) */
static void pmtf_note(struct file *f, int node, int sid, bool running, bool once)
{
	unsigned long flags;
	int i, free = -1;

	spin_lock_irqsave(&pmtlock, flags);
	for (i = 0; i < MAX_PMTF; i++) {
		if (pmtf[i].f == f)
			break;
		if (!pmtf[i].f && free < 0)
			free = i;
	}
	if (i == MAX_PMTF) {
		if (sid < 0 || free < 0)
			goto out;
		i = free;
	}
	if (sid == -2) {
		pmtf[i].f = NULL;
	} else if (sid >= 0) {
		pmtf[i].f = f;
		pmtf[i].node = node;
		pmtf[i].sid = sid;
		pmtf[i].running = running;
		pmtf[i].once = once;
		pmtf[i].ns = ktime_get_ns();
	} else {
		pmtf[i].running = running;
	}
out:
	spin_unlock_irqrestore(&pmtlock, flags);
}

/*
 * What enigma2 reads from a pmt filter: the section names the pids of the
 * service, so a decoder's pid tells which service it plays when more than
 * one runs on a node - a picture in picture on the transponder of the main
 * one.
 */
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

/* does a pmt filter still run for the service of a cache entry; under pmtlock */
static bool pmtc_live(const struct pmtc *c)
{
	int i;

	for (i = 0; c->nes && i < MAX_PMTF; i++)
		if (pmtf[i].f && pmtf[i].node == c->node && pmtf[i].sid == c->sid &&
		    pmtf[i].running && !pmtf[i].once)
			return true;
	return false;
}

/* is a the better entry to give up than b; under pmtlock */
static bool pmtc_older(const struct pmtc *a, const struct pmtc *b)
{
	bool la = pmtc_live(a), lb = pmtc_live(b);

	return la != lb ? lb : a->ns < b->ns;
}

/* the transport stream a node is tuned to: 0x10000 | its id, 0 = not seen */
static u32 nd_tsid[MAX_NODES], nd_onid[MAX_NODES];

/*
 * The section filters others set on the pat, sdt and eit pids, the only
 * reads ts_read() looks at: any other read may be a stream whose bytes look
 * like a table now and then. And those on ecms (tables 0x80, 0x81): the
 * softcam reads the ecms of the one ca system it descrambles with, so of a
 * service's ecm pids the one with a filter is the one in use.
 */
#define MAX_SECF	48
static struct {
	struct file *f;
	u16 pid;
	s8 node;
	bool ecm;
} secf[MAX_SECF];

/* a filter set on a file (pid >= 0) or gone (-1); under pmtlock */
static void secf_set(struct file *f, int pid, int node, u8 table)
{
	bool ecm = (table & 0xf0) == 0x80 && pid > 0x1f;
	int i, free = -1;

	if (pid != 0x00 && pid != 0x11 && pid != 0x12 && !ecm)
		pid = -1;
	for (i = 0; i < MAX_SECF; i++) {
		if (secf[i].f == f) {
			if (pid < 0) {
				WRITE_ONCE(secf[i].f, NULL);
			} else {
				secf[i].pid = pid;
				secf[i].node = node;
				secf[i].ecm = ecm;
			}
			return;
		}
		if (!secf[i].f && free < 0)
			free = i;
	}
	if (pid >= 0 && free >= 0) {
		secf[free].pid = pid;
		secf[free].node = node;
		secf[free].ecm = ecm;
		WRITE_ONCE(secf[free].f, f);
	}
}

/* the pid of a file's filter on a pat, sdt or eit, -1 = none of those */
static int secf_pid(struct file *f)
{
	int i;

	for (i = 0; i < MAX_SECF; i++)
		if (READ_ONCE(secf[i].f) == f)
			return secf[i].ecm ? -1 : secf[i].pid;
	return -1;
}

/* whether the ecms of a pid are read on a node; under pmtlock */
static bool secf_ecm(int node, u16 pid)
{
	int i;

	for (i = 0; i < MAX_SECF; i++)
		if (secf[i].f && secf[i].ecm && secf[i].node == node && secf[i].pid == pid)
			return true;
	return false;
}

/*
 * Told by the tables enigma2 reads on the node anyway: the pat names the
 * stream, the sdt and the eit of the stream itself also its network. A new
 * stream forgets the network until one of those names it.
 */
static void ts_read(struct file *f, int node, const char __user *ubuf, size_t len)
{
	unsigned long flags;
	int tsid, onid = -1, sl, pid = secf_pid(f);
	u8 b[12];

	if (pid < 0 || node < 0 || node >= MAX_NODES || len < sizeof(b) ||
	    copy_from_user(b, ubuf, sizeof(b)))
		return;
	sl = ((b[1] & 0x0f) << 8) | b[2];
	/* a whole long section, the one in force: no pes data */
	if (!(b[1] & 0x80) || sl < 9 || 3 + sl > len || !(b[5] & 1))
		return;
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
	spin_lock_irqsave(&pmtlock, flags);
	if (nd_tsid[node] != (0x10000 | tsid)) {
		nd_tsid[node] = 0x10000 | tsid;
		nd_onid[node] = 0;
	}
	if (onid >= 0)
		nd_onid[node] = 0x10000 | onid;
	spin_unlock_irqrestore(&pmtlock, flags);
}

/* an es descriptor loop that marks private data as sound: ac-3, e-ac-3,
 * dts, aac */
static bool pmt_sound(const u8 *d, int len)
{
	int pos;

	for (pos = 0; pos + 2 <= len; pos += 2 + d[pos + 1])
		if (d[pos] == 0x6a || d[pos] == 0x7a || d[pos] == 0x7b || d[pos] == 0x7c)
			return true;
	return false;
}

static void pmt_read(struct file *f, const char __user *ubuf, size_t len)
{
	unsigned long flags;
	u16 es[PMT_PIDS];
	u32 ca[PMT_CAS], video = 0, audio = 0;
	int i, n = 0, nca = 0, pos, end, sid, l;
	u8 *b;

	spin_lock_irqsave(&pmtlock, flags);
	for (i = 0; i < MAX_PMTF && pmtf[i].f != f; i++)
		;
	spin_unlock_irqrestore(&pmtlock, flags);
	if (i == MAX_PMTF || len < 16)
		return;
	len = min_t(size_t, len, 1024);
	b = kmalloc(len, GFP_KERNEL);
	if (!b)
		return;
	if (copy_from_user(b, ubuf, len) || b[0] != 0x02)
		goto out;
	end = min_t(int, 3 + (((b[1] & 0x0f) << 8) | b[2]) - 4, len);
	sid = (b[3] << 8) | b[4];
	es[n++] = ((b[8] & 0x1f) << 8) | b[9];		/* the pcr */
	l = ((b[10] & 0x0f) << 8) | b[11];
	if (12 + l <= end)
		pmt_ca(b + 12, l, ca, &nca);
	pos = 12 + l;
	while (pos + 5 <= end && n < PMT_PIDS) {
		l = ((b[pos + 3] & 0x0f) << 8) | b[pos + 4];
		switch (b[pos]) {		/* stream types of a picture, of sound */
		case 0x01: case 0x02: case 0x10: case 0x1b: case 0x24: case 0x42: case 0xea:
			video |= 1U << n;
			break;
		case 0x03: case 0x04: case 0x0f: case 0x11: case 0x81: case 0x87:
			audio |= 1U << n;
			break;
		case 0x06:			/* private: sound by its descriptor */
			if (pos + 5 + l <= end && pmt_sound(b + pos + 5, l))
				audio |= 1U << n;
		}
		es[n++] = ((b[pos + 1] & 0x1f) << 8) | b[pos + 2];
		if (pos + 5 + l <= end)
			pmt_ca(b + pos + 5, l, ca, &nca);
		pos += 5 + l;
	}
	spin_lock_irqsave(&pmtlock, flags);
	if (pmtf[i].f == f && pmtf[i].sid == sid) {
		struct pmtc *c = NULL;
		int j;

		/* its own entry, else the oldest no filter runs for any more: the
		 * pmts of the other services of a transponder come and go, the one
		 * of a service that plays was read once */
		for (j = 0; j < MAX_PMTF; j++)
			if (pmtc[j].nes && pmtc[j].node == pmtf[i].node && pmtc[j].sid == sid) {
				c = &pmtc[j];
				break;
			} else if (!c || pmtc_older(&pmtc[j], c)) {
				c = &pmtc[j];
			}
		c->node = pmtf[i].node;
		c->sid = sid;
		memcpy(c->es, es, n * sizeof(es[0]));
		c->nes = n;
		c->video = video;
		c->audio = audio;
		memcpy(c->ca, ca, nca * sizeof(ca[0]));
		c->nca = nca;
		c->ns = ktime_get_ns();
	}
	spin_unlock_irqrestore(&pmtlock, flags);
out:
	kfree(b);
}

/* the service on a node whose pmt names the pid, 0 = none does */
static u16 pid_sid(int node, int pid)
{
	unsigned long flags;
	u16 sid = 0;
	int i, j;

	spin_lock_irqsave(&pmtlock, flags);
	/* among the services a pmt filter still runs for */
	for (i = 0; i < MAX_PMTF && !sid; i++) {
		if (!pmtc[i].nes || pmtc[i].node != node)
			continue;
		for (j = 0; j < pmtc[i].nes && pmtc[i].es[j] != pid; j++)
			;
		if (j == pmtc[i].nes)
			continue;
		for (j = 0; j < MAX_PMTF; j++)
			if (pmtf[j].f && pmtf[j].node == node && pmtf[j].sid == pmtc[i].sid &&
			    pmtf[j].running && !pmtf[j].once) {
				sid = pmtc[i].sid;
				break;
			}
	}
	spin_unlock_irqrestore(&pmtlock, flags);
	return sid;
}

/* the ca system and ecm pid pair a service's last pmt on a node names and
 * whose ecms are read, as outputs_show() lists it, "" = none known; a second
 * one only while the softcam tries several */
static int sid_ecm(char *b, size_t size, int node, u16 sid, const char *sep, bool *found)
{
	unsigned long flags;
	int i, j, len = 0;

	if (size)
		b[0] = 0;
	if (found)
		*found = false;
	if (!sid)
		return 0;
	spin_lock_irqsave(&pmtlock, flags);
	for (i = 0; i < MAX_PMTF; i++)
		if (pmtc[i].nes && pmtc[i].node == node && pmtc[i].sid == sid)
			break;
	if (found)
		*found = i < MAX_PMTF;
	for (j = 0; i < MAX_PMTF && j < pmtc[i].nca; j++)
		if (secf_ecm(node, pmtc[i].ca[j] & 0x1fff))
			len += scnprintf(b + len, size - len, "%s%04X:%04X", len ? sep : "",
					 pmtc[i].ca[j] >> 16, pmtc[i].ca[j] & 0x1fff);
	spin_unlock_irqrestore(&pmtlock, flags);
	return len;
}

/*
 * The service of a node as outputs_show() and the logs name it: the one its
 * lowest decoder plays, as the pmts tell, else the oldest pmt filter running
 * on it. Reads dec[] as the logs do.
 */
static u16 node_service(int node)
{
	int i, best = -1, id = 32;
	u16 sid = 0;

	if (node < 0)
		return 0;
	for (i = 0; i < MAX_DEC; i++) {
		int t = dec[i].par.pes_type;

		if (dec[i].f && dec[i].node == node && t % 5 <= 1 && t / 5 < id) {
			id = t / 5;
			best = i;
		}
	}
	if (best >= 0)
		sid = pid_sid(node, dec[best].par.pid);
	return sid ? sid : node_sid(node);
}

/* the decoder's playback path on a node, while it runs on a shadow */
static struct pbpath *live_of(int node)
{
	struct dpath *dp = path_of(node);

	return dp ? dp->live : NULL;
}

/* one decoder paused or going on through its owner's file; not one its owner
 * paused or that we stopped */
static long hold_one(bool video, int id, bool on)
{
	struct avdev *a = NULL;
	struct file *f = NULL;
	unsigned long flags;
	long r;
	int i;

	for (i = 0; i < nav; i++)
		if (av[i].video == video && av[i].id == id)
			a = &av[i];
	if (!a)
		return -ENODEV;
	spin_lock_irqsave(&avlock, flags);
	if (a->owner && a->playing && !a->frozen && !a->held && file_get_live(a->owner))
		f = a->owner;
	spin_unlock_irqrestore(&avlock, flags);
	if (!f)
		return -ENODEV;
	down_read(&av_sem);
	if (video)
		r = a->orig(f, on ? VIDEO_FREEZE : VIDEO_CONTINUE, 0);
	else
		r = a->orig(f, on ? AUDIO_PAUSE : AUDIO_CONTINUE, 0);
	up_read(&av_sem);
	fput(f);
	return r;
}

/* pausing: the node's decoders, the picture first; going on: those in which */
static unsigned int hold_decoders(int node, unsigned int which, bool on)
{
	unsigned int done = 0;
	int i;

	for (i = 0; on && i < MAX_DEC; i++) {
		int type = READ_ONCE(dec[i].par.pes_type), kind = type % 5, id = type / 5;

		if (READ_ONCE(dec[i].f) && dec[i].node == node && !dec[i].gone &&
		    kind <= 1 && id <= 3)
			which |= 1U << (id + (kind == 1 ? 0 : 4));
	}
	for (i = 0; i < 8; i++)
		if ((which & 1U << i) && !hold_one(i < 4, i & 3, on))
			done |= 1U << i;
	return done;
}

static void hold_fn(struct work_struct *work)
{
	struct pbhold *h = container_of(to_delayed_work(work), struct pbhold, dw);
	struct pbpath *p = container_of(h, struct pbpath, hold);
	u64 now = ktime_get_ns(), until, cap;
	int ms;

	if (!READ_ONCE(h->armed))
		return;
	smp_rmb();
	cap = h->since + (u64)h->room * NSEC_PER_MSEC;
	if (READ_ONCE(p->wait.on) && now < cap) {
		if (!h->tried) {
			h->which = hold_decoders(p->node, 0, true);
			h->tried = true;
		}
		queue_delayed_work(system_long_wq, &h->dw,
				   usecs_to_jiffies(div_u64(cap - now, NSEC_PER_USEC)) + 1);
		return;
	}
	ms = READ_ONCE(h->ms);
	if (!READ_ONCE(p->wait.on)) {
		until = ms ? h->since + (u64)ms * NSEC_PER_MSEC :
			(READ_ONCE(h->ended) ?: now) + (u64)HOLD_GRACE_MS * NSEC_PER_MSEC;
		if (now < until && until - now > (u64)HOLD_SLEEP_US * NSEC_PER_USEC) {
			queue_delayed_work(system_long_wq, &h->dw,
					   usecs_to_jiffies(div_u64(until - now, NSEC_PER_USEC) - HOLD_SLEEP_US));
			return;
		}
		if (now < until)
			usleep_range(div_u64(until - now, NSEC_PER_USEC),
				     div_u64(until - now, NSEC_PER_USEC) + 200);
	}
	if (h->which) {
		hold_decoders(p->node, h->which, false);
		say("demux%d: decoders stood %llu ms for a raise by %d ms", p->node,
		    div_u64(ktime_get_ns() - h->since, NSEC_PER_MSEC), ms);
	}
	h->which = 0;
	h->tried = false;
	WRITE_ONCE(h->armed, false);
}

/* the word waited for is missing: the period did change without it */
static void hold_arm(struct pbpath *p)
{
	struct pbhold *h = &p->hold;

	if (!p->steady || !nd[p->node].automatic || READ_ONCE(h->armed) ||
	    nd[p->node].ms >= MAX_DELAY_MS)
		return;
	h->since = ktime_get_ns();
	h->ended = 0;
	h->ms = 0;
	h->room = MAX_DELAY_MS - nd[p->node].ms;
	smp_wmb();
	WRITE_ONCE(h->armed, true);
	mod_delayed_work(system_long_wq, &h->dw, 0);
}

/* the wait is over, or the delay was raised for it */
static void hold_kick(struct pbpath *p, int raised)
{
	struct pbhold *h = &p->hold;

	if (!p->steady || !READ_ONCE(h->armed))
		return;
	if (raised)
		WRITE_ONCE(h->ms, h->ms + raised);
	else
		WRITE_ONCE(h->ended, ktime_get_ns());
	mod_delayed_work(system_long_wq, &h->dw, 0);
}

static struct pbpath *path_new(int node, bool decoder)
{
	struct nodedelay *n = &nd[node];
	struct pbpath *p = kzalloc(sizeof(*p), GFP_KERNEL);

	if (!p)
		return NULL;
	p->node = node;
	p->decoder = decoder;
	p->start_ns = ktime_get_ns();
	if (decoder && delay_keep && carry[node].valid) {
		p->start_ns = carry[node].start_ns;
		p->bytes = carry[node].bytes;
		p->werrs = carry[node].werrs;
		p->dropped_base = carry[node].dropped;
		p->base = carry[node].c;
	}
	if (decoder)
		carry[node].valid = false;

	if (!n->paths++ && !delay_keep) {
		int want = READ_ONCE(delay);

		n->automatic = want != 0;
		n->ms = want < 0 ? AUTO_START_MS : min(want, MAX_DELAY_MS);
		n->raises = 0;
		n->last_late = 0;
		memset(n->raised_cw, 0, sizeof(n->raised_cw));
		n->limits = 0;
	}
	if (decoder)
		p->prebuffer_set = p->prebuffer_ms = clamp(READ_ONCE(prebuffer), 0, PREBUFFER_MAX_MS);
	/* also with no delay at all: what the demux hands over a few packets at
	 * a time leaves the line in one piece */
	if (line_init(&p->line, max(n->ms, AUTO_START_MS) + p->prebuffer_ms))
		pr_warn("dmxcsa: no memory for a delay line, running without\n");
	else
		p->delayed = true;
	p->steady = decoder && p->delayed && steady_wanted() && !line_init(&p->out, AUTO_START_MS);
	if (p->steady)
		INIT_DELAYED_WORK(&p->hold.dw, hold_fn);
	return p;
}

static void path_free(struct pbpath *p)
{
	int i;

	if (!p)
		return;
	if (p->steady) {
		cancel_delayed_work_sync(&p->hold.dw);
		if (p->hold.which)
			hold_decoders(p->node, p->hold.which, false);
	}
	if (p->decoder) {
		struct pathcarry *c = &carry[p->node];

		c->start_ns = p->start_ns;
		c->bytes = p->bytes;
		c->werrs = p->werrs;
		c->dropped = p->dropped_base + (p->delayed ? p->line.dropped : 0);
		c->c = p->base;
		for (i = 0; i < MAX_SLOTS; i++)
			engine_count_add(p->eng[i], &c->c);
		c->valid = true;
	}
	for (i = 0; i < MAX_SLOTS; i++)
		engine_free(p->eng[i]);
	vfree(p->pace.buf);
	if (p->delayed)
		line_free(&p->line);
	if (p->steady)
		line_free(&p->out);
	vfree(p->wait.buf);
	nd[p->node].paths--;
	kfree(p);
}

/* every descrambler of every path on the node moves its periods along */
static void node_credit(int node, int ms)
{
	struct pbpath *ps[MAX_RDR + 1], *live = live_of(node);
	int i, j, n = 0;

	if (live)
		ps[n++] = live;
	for (i = 0; i < MAX_RDR; i++)
		if (rdr[i].p && rdr[i].p->node == node)
			ps[n++] = rdr[i].p;
	for (j = 0; j < n; j++)
		for (i = 0; i < MAX_SLOTS; i++)
			if (ps[j]->eng[i])
				engine_credit(ps[j]->eng[i], ms);
}

/*
 * What a late word measured is what the delay fell short by. Automatic covers
 * it in one step, up to the ceiling - stepping would stall the picture once
 * per step. A shortfall even the ceiling would not cover is a word that went
 * missing rather than late, and it leaves the delay as it is. A value the
 * user set is where it starts: it stood still at a late word, the picture
 * broke at every one again.
 */
/* what came of a late word, for /sys/module/dmxcsa/latecw */
enum { LATE_RAISED, LATE_LIMIT, LATE_MAX };
static void late_note(int node, int parity, const u8 *cw, int late, int from, int to,
		      int result);

static void node_late(int node, int late, int parity, const u8 *cw)
{
	/* a held word came late: the test has done its work */
	if (READ_ONCE(held.left) && held.node == node)
		WRITE_ONCE(held.left, 0);
	struct nodedelay *n = &nd[node];
	int was = n->ms, want;

	/* the raise is taken at once, so another path that finds the same
	 * word late afterwards is covered already: one late word, one raise */
	if (n->automatic && !memcmp(cw, n->raised_cw, 8))
		return;
	n->last_late = late;
	/* with no delay at all a late word is what was asked for */
	if (!n->automatic)
		return;

	if (was + late > MAX_DELAY_MS) {
		dmxcsa_event(DMXCSA_EV_LIMIT, node);
		late_note(node, parity, cw, late, was, was, LATE_LIMIT);
		if (++n->limits <= 5 || !(n->limits % 50))
			say("demux%d: control word was %d ms late, more than the delay can take up; it stays at %d ms",
			    node, late, was);
		return;
	}

	want = was + late + max(late / 5, RAISE_MARGIN_MS);
	if (want > MAX_DELAY_MS)
		want = MAX_DELAY_MS;
	if (want <= was) {
		dmxcsa_event(DMXCSA_EV_LIMIT, node);
		late_note(node, parity, cw, late, was, was, LATE_MAX);
		if (++n->limits <= 5 || !(n->limits % 50))
			say("demux%d: control word was %d ms late, the delay cannot grow past %d ms",
			    node, late, was);
		return;
	}

	n->ms = want;
	n->raises++;
	memcpy(n->raised_cw, cw, 8);
	dmxcsa_event(DMXCSA_EV_RAISED, node);
	late_note(node, parity, cw, late, was, want, LATE_RAISED);
	/* No timestamp shift on a raise: leaving pcr/pts untouched lets the
	 * decoder's clock run on behind the wall, as at a fixed delay, instead
	 * of jumping its pcr by the raise, which the decoder's clock on the slow
	 * mipsel boxes cannot catch and freeze-bursts on. The pace's schedule
	 * does move on by it, past the gap: else every block comes that much
	 * later than its due and the raise eats the lead for good. */
	if (live_of(node)) {
		live_of(node)->shift_pending += want - was;
		live_of(node)->clock_owed_ms += want - was;
		hold_kick(live_of(node), want - was);
		/* the late word broke the picture and the sound anyway: the
		 * decoder's prebuffer, which the gap used up, is laid in again
		 * in the same go */
		if (live_of(node)->prebuffer_set)
			live_of(node)->prebuffer_again = true;
	}
	say("demux%d: control word was %d ms late for a %d ms delay, raised to %d ms",
	    node, late, was, want);
	/* the gap moves the periods in flight along with it */
	node_credit(node, want - was);
}

/* descramble a run of whole packets that is leaving through this path */
static void path_run(struct pbpath *p, u8 *data, size_t len)
{
	u64 t = ktime_get_ns();
	int i, late;

	p->bytes += len;
	p->mark.lag_ms = p->delayed ? nd[p->node].ms : 0;
	stm_pti_mark(&p->mark, data, len);
	for (i = 0; i < MAX_SLOTS; i++) {
		struct slot *s = &slots[i];

		if (!s->used || slot_dmx(s) != p->node || s->algo != ALGO_CSA_ALT)
			continue;
		if (!p->eng[i]) {
			p->eng[i] = engine_new(i);
			if (!p->eng[i])
				continue;
		}
		engine_descramble(p->eng[i], data, len, p->decoder);
	}
	cost_ns[COST_RUN] += ktime_get_ns() - t;

	/* a raise credits every descrambler on the node, this path's others
	 * included, so a shortfall is acted on once */
	for (i = 0; i < MAX_SLOTS; i++) {
		if (!p->eng[i])
			continue;
		late = engine_take_late(p->eng[i]);
		if (late > 0 && p->delayed) {
			int parity = engine_late_parity(p->eng[i]);
			u8 cw[8];

			engine_cw(p->eng[i], parity, cw);
			node_late(p->node, late, parity, cw);
		}
	}
}

static u64 now_ns(void)
{
	return ktime_get_ns();
}

/* -------------------------------------------- tap, shadow, hand-over */

/* an ioctl with a kernel argument */
static long kcall(long (*fn)(struct file *, unsigned int, unsigned long),
		  struct file *f, unsigned int cmd, void *karg)
{
#ifdef HAVE_SET_FS
	mm_segment_t old = get_fs();
	long r;

	set_fs(KERNEL_DS);
	r = fn(f, cmd, (unsigned long)karg);
	set_fs(old);
	return r;
#else
	return ucall(fn, f, cmd, karg);
#endif
}

static int node_of(struct file *f);

/* a demux file's own ioctl, past our hook: a node left out has another one */
static long dmx_raw(struct file *f, unsigned int cmd, unsigned long arg)
{
	if (dvr_node >= 0 && node_of(f) == dvr_node)
		return fops_ioctl(f->f_op)(f, cmd, arg);
	return dmx_orig(f, cmd, arg);
}

/* an ioctl on a demux file, past our own hook, with a kernel argument */
static long dmx_call(struct file *f, unsigned int cmd, void *karg)
{
	return kcall(dmx_raw, f, cmd, karg);
}

/*
 * Some drivers know tuner sources only and refuse a dvr as source (EINVAL).
 * There dvb-core hands the node to its dvr when the dvr is opened for
 * writing, as it does for userspace playback.
 */
static bool dvr_by_open;

/* set a node to read from its dvr */
static long dvr_source(struct file *f)
{
	int src = dvr_src_base;
	long ret = dmx_call(f, DMX_SET_SOURCE, &src);

	/* EBUSY: it is the dvr already */
	if (ret == -EBUSY || (ret == -EINVAL && dvr_by_open))
		return 0;
	return ret;
}

/*
 * The order a service's decoder filters are stopped and started in: clock
 * first, then picture, then sound. The vendor driver looks for the clock on
 * the node the picture filter is started on, so the clock has to be there
 * already - which is also the order userspace itself uses.
 */
#define N_RANKS	4

static int rank(const struct dmx_pes_filter_params *p)
{
	if (p->pes_type >= 20)
		return 3;
	switch (p->pes_type % 5) {
	case 4:	return 0;	/* DMX_PES_PCRn */
	case 1:	return 1;	/* DMX_PES_VIDEOn */
	case 0:	return 2;	/* DMX_PES_AUDIOn */
	default: return 3;	/* teletext, subtitles */
	}
}

static int node_of(struct file *f)
{
	int i, minor = iminor(file_inode(f));

	for (i = 0; i < MAX_NODES; i++)
		if (dmx_minor[i] == minor)
			return i;
	return -1;
}

/*
 * Which nodes others are using right now: a file of theirs that has set
 * anything up on a node counts until it is closed - the way userspace knows
 * its own nodes in use. A node once used and given back is free again, also
 * after a scan went through all the tuners. Our own calls do not pass the
 * hook and do not count.
 */
#define MAX_USERS	256

static struct {
	struct file *f;
	int node;
} users[MAX_USERS];
static int node_users[MAX_NODES];
static bool users_lost;		/* more files than we can follow */
static DEFINE_SPINLOCK(userlock);

static void user_note(struct file *f)
{
	unsigned long flags;
	int node = node_of(f), i, free = -1;

	if (node < 0)
		return;
	spin_lock_irqsave(&userlock, flags);
	for (i = 0; i < MAX_USERS; i++) {
		if (users[i].f == f)
			break;
		if (!users[i].f && free < 0)
			free = i;
	}
	if (i == MAX_USERS) {
		if (free >= 0) {
			users[free].f = f;
			users[free].node = node;
			node_users[node]++;
		} else {
			users_lost = true;
		}
	}
	spin_unlock_irqrestore(&userlock, flags);
}

static void user_drop(struct file *f)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&userlock, flags);
	for (i = 0; i < MAX_USERS; i++)
		if (users[i].f == f) {
			node_users[users[i].node]--;
			users[i].f = NULL;
			break;
		}
	spin_unlock_irqrestore(&userlock, flags);
}

/* does anybody else have a node in use */
static bool node_in_use(int node)
{
	/* past what we can follow, a source ever set is all we know */
	if (READ_ONCE(users_lost))
		return foreign_src[node] >= 0;
	return READ_ONCE(node_users[node]) > 0;
}

static struct decf *dec_find(const struct file *f)
{
	int i;

	for (i = 0; i < MAX_DEC; i++)
		if (dec[i].f == f)
			return &dec[i];
	return NULL;
}

/*
 * Some drivers hand the tap over in blocks of a fixed size, seconds apart on a
 * slow stream. The tap keeps its full size - a smaller one loses packets
 * without telling. Once seen, the decoder's stream is paced, see pace_out().
 */
#define TAP_BLOCKY_MS	200	/* a gap this long between handovers */
#define TAP_WATCH_MS	3000	/* watched this long after the path came up */
static bool tap_blocky;		/* the driver's way, seen on any tap */
static u64 st_tap_ovf, st_tap_cc, st_tap_again, st_tap_silent, st_tap_readd;
static u64 st_tap_split;	/* packets a read broke off, joined with the next */
static int st_tap_gap = -1;	/* the longest gap in the last path's first seconds */
/* since the service started: the longest time a tap went unread between two
 * reads, the longest a read took, and the most it held when it was read -
 * what a tap of its size can take */
static unsigned int st_read_pause_ms, st_read_slow_ms;
static size_t st_read_waiting;
/* told in the kernel log from this long on, to set beside the driver's lines */
#define READ_PAUSE_TELL_MS	300
#define READ_SLOW_TELL_MS	100

#define PACE_BLOCK_GAP_MS	50	/* a piece this long after the last starts a block */
#define PACE_SLACK_MS	20	/* a block comes at least this long before it is due */
#define PACE_LEAD_PAD	100	/* floor added to the measured gap before the lead factor */
#define PACE_MAX	(TS_LEN * 32768)
static u64 st_pace_late, st_pace_close, st_pace_rebase, st_pace_drop;
/* how much of the stream a block spans on this service, by the pcr from the
 * start of one block to the next: what the lead has to bridge */
static u64 st_blk_span_sum, st_blk_span_n;
static unsigned int st_blk_span_max;

static void pace_init(struct pbpath *p)
{
	p->pace.pcrpid = -1;
	p->pace.buf = vmalloc(PACE_MAX);
	if (!p->pace.buf)
		pr_warn("dmxcsa: no memory to pace the decoder, running without\n");
}

#define TAP_CC_NONE	0x10
#define TAP_STEADY	32	/* a pid's packets before its gaps tell anything */
#define TAP_LOST_MIN	256	/* packets without a pid before it is gone, at least */
#define TAP_GONE_PKTS	8192	/* packets a pid is watched for after a close */

/* a packet of the tap that does not follow its pid's last one was lost on the
 * way to us - the driver does not always tell */
static void tap_gone(struct dpath *dp);

static void tap_check(struct dpath *dp, const u8 *b, size_t n)
{
	size_t k;
	int i;

	for (k = 0; k + TS_LEN <= n; k += TS_LEN) {
		const u8 *p = b + k;
		int pid = ((p[1] & 0x1f) << 8) | p[2], cc = p[3] & 0x0f;

		if (p[0] != 0x47)
			continue;
		dp->tap_pkts++;
		for (i = 0; i < dp->tap_n && dp->tap_pid[i] != pid; i++)
			;
		if (i == dp->tap_n)
			continue;
		if (dp->tap_seen[i] && dp->tap_pkts - dp->tap_last[i] > dp->tap_gap[i])
			dp->tap_gap[i] = dp->tap_pkts - dp->tap_last[i];
		if (dp->tap_seen[i] < TAP_STEADY)
			dp->tap_seen[i]++;
		dp->tap_last[i] = dp->tap_pkts;
		if (!(p[3] & 0x10))
			continue;
		/* a discontinuity the stream announces itself */
		if ((p[3] & 0x20) && p[4] && (p[5] & 0x80))
			dp->tap_cc[i] = TAP_CC_NONE;
		if (dp->tap_cc[i] != TAP_CC_NONE && cc != dp->tap_cc[i] &&
		    cc != ((dp->tap_cc[i] + 1) & 0x0f)) {
			st_tap_cc++;
			drop_note(dp->node, DROP_TAP_GAP, 1, 0, 0, 0);
		}
		dp->tap_cc[i] = cc;
	}
	if (READ_ONCE(dp->gone))
		tap_gone(dp);
}

/*
 * Whether a pid of the tap still comes after another filter on it closed.
 * Some drivers give each filter a pid channel of its own and close only that
 * one - the Vu+ 4K and Gigablue gb7252 ones -, others share one channel per
 * pid and take it from the tap too - HiSilicon. Setting the tap up again on
 * every close cost the first all the driver held, a Vu+ restarts its
 * recording for a pid added. So the pid is watched instead: gone once the
 * tap brought four times its longest gap, and at least TAP_LOST_MIN
 * packets, without it - counted in the tap's packets, so a dark period or a
 * block that comes late does not count. Under rd_lock, from tap_check().
 */
static void tap_gone(struct dpath *dp)
{
	u32 since;
	int i;

	for (i = 0; i < dp->tap_n; i++) {
		if (!test_bit(i, &dp->gone))
			continue;
		since = dp->tap_pkts - dp->tap_last[i];
		if (since > max_t(u32, 4 * dp->tap_gap[i], TAP_LOST_MIN)) {
			clear_bit(i, &dp->gone);
			set_bit(i, &dp->lost);
			if (worker[dp->idx])
				wake_up_process(worker[dp->idx]);
		} else if (dp->tap_pkts - dp->gone_at[i] > TAP_GONE_PKTS) {
			/* still there: the driver kept it */
			clear_bit(i, &dp->gone);
			clear_bit(i, &dp->readded);
		}
	}
}

static void tap_cc_reset(struct dpath *dp)
{
	memset(dp->tap_cc, TAP_CC_NONE, sizeof(dp->tap_cc));
}

/* the tap's packets counted afresh, nothing watched */
static void tap_count_reset(struct dpath *dp)
{
	dp->tap_pkts = 0;
	memset(dp->tap_last, 0, sizeof(dp->tap_last));
	memset(dp->tap_gap, 0, sizeof(dp->tap_gap));
	memset(dp->tap_seen, 0, sizeof(dp->tap_seen));
	WRITE_ONCE(dp->gone, 0);
	WRITE_ONCE(dp->lost, 0);
	WRITE_ONCE(dp->readded, 0);
}

/*
 * The pids that stopped coming are set up again, each on its own: taken off
 * the tap and added again. Should that fail, or the pid stop again, the
 * whole tap is set up again. From the worker.
 */
static void tap_readd(struct dpath *dp)
{
	bool again = false;
	u16 pid;
	int i;

	mutex_lock(&dp->rd_lock);
	for (i = 0; i < dp->tap_n; i++) {
		if (!test_and_clear_bit(i, &dp->lost))
			continue;
		pid = dp->tap_pid[i];
		if (test_and_set_bit(i, &dp->readded) || !dp->tap ||
		    dmx_call(dp->tap, DMX_REMOVE_PID, &pid) ||
		    dmx_call(dp->tap, DMX_ADD_PID, &pid)) {
			say("demux%d: pid %04X no longer comes, the tap is set up again",
			    dp->node, pid);
			again = true;
			continue;
		}
		dp->tap_cc[i] = TAP_CC_NONE;
		dp->tap_last[i] = dp->gone_at[i] = dp->tap_pkts;
		set_bit(i, &dp->gone);
		st_tap_readd++;
		say("demux%d: pid %04X no longer came after another filter on it closed, set up again",
		    dp->node, pid);
	}
	WRITE_ONCE(dp->lost, 0);
	mutex_unlock(&dp->rd_lock);
	if (again)
		WRITE_ONCE(dp->tap_again, true);
}

/* under rd_lock */
static void tap_close_locked(struct dpath *dp)
{
	if (dp->nx) {
		nx_close(dp->nx);
		dp->nx = NULL;
		dp->tap_n = 0;
	}
	WRITE_ONCE(dp->nx_band, NX_UNASKED);
	if (!dp->tap)
		return;
	dmx_call(dp->tap, DMX_STOP, NULL);
	own_close(dp->tap);
	dp->tap = NULL;
	dp->tap_n = 0;
}

static void tap_close(struct dpath *dp)
{
	mutex_lock(&dp->rd_lock);
	tap_close_locked(dp);
	mutex_unlock(&dp->rd_lock);
}

/*
 * The tap carries exactly the pids the moved decoder filters of its node ask
 * for, and is set up the way a recording sets its own up: one filter, further
 * pids added to it.
 */
/* the driver takes a tap only the way a recording sets its own up: opened
 * for reading, its buffer, the filter set on the pat and started on its own,
 * the service's pids added to it; from the start on the boxes known for it */
#ifdef DMXCSA_TAP_RECORDING
static bool tap_as_recording = true;
static const char *tap_why = "set for this box";
#else
static bool tap_as_recording;
static const char *tap_why;
#endif

static struct file *tap_open(struct dpath *dp)
{
	struct file *f = open_dev("demux", dp->node, tap_as_recording ?
				  O_RDONLY | O_NONBLOCK : O_RDWR | O_NONBLOCK);

	if (f) {
		dp->tap_rec = tap_as_recording;
		if (tap_as_recording)
			dp->tap_size = TAP_RECORDING;
		dmx_call(f, DMX_SET_BUFFER_SIZE, (void *)(unsigned long)dp->tap_size);
		dp->read_ns = 0;
		dp->carry_n = 0;
		dp->waiting = 0;
	}
	return f;
}

static long tap_filter(struct dpath *dp, struct dmx_pes_filter_params *p)
{
	long ret;

	p->flags = tap_as_recording ? 0 : DMX_IMMEDIATE_START;
	if (tap_as_recording)
		p->pid = 0;
	ret = dmx_call(dp->tap, DMX_SET_PES_FILTER, p);
	if (!ret && tap_as_recording)
		ret = dmx_call(dp->tap, DMX_START, NULL);
	return ret;
}

/* a tap there, the driver's or our own recpump */
static bool tap_up(const struct dpath *dp)
{
	return dp->tap || dp->nx;
}

/*
 * On a Broadcom Nexus box the tap is a recpump of our own on the parser band
 * of the node's tuner: the driver's hands over in blocks of up to 376 KB, ours
 * evenly. Under rd_lock; 1 = the tap is there, -1 = no recpump to be had,
 * the driver's tap then.
 */
static int tap_sync_nx(struct dpath *dp, const u16 *want, int n)
{
	int src = foreign_src[dp->node];
	int band = nx_band(dp->node, src, dvr_src_base);

	/* the band a driver names for a vtuner is no tuner's */
	if (band >= 0 && !dp->nx && fe_vtuner(src))
		band = NX_VTUNER;
	if (dp->nx && dp->nx_band != band) {
		nx_close(dp->nx);
		dp->nx = NULL;
	}
	/* also when it fails, for /proc */
	WRITE_ONCE(dp->nx_band, band);
	/* fed from a dvr or a vtuner (SAT>IP), no tuner's band to record */
	if (band < 0)
		return -1;
	if (!dp->nx) {
		dp->nx = nx_open(band);
		if (!dp->nx) {
			say("demux%d: no recpump on parser band %d, the driver's tap instead",
			    dp->node, band);
			return -1;
		}
		/* the driver's tap it took over from, a vtuner's before */
		if (dp->tap) {
			dmx_call(dp->tap, DMX_STOP, NULL);
			own_close(dp->tap);
			dp->tap = NULL;
		}
		dp->read_ns = 0;
		dp->carry_n = 0;
		dp->waiting = 0;
	}
	if (nx_pids(dp->nx, want, n))
		say("demux%d: the recpump did not take every pid", dp->node);
	return 1;
}

static void tap_sync(struct dpath *dp)
{
	struct dmx_pes_filter_params p;
	u16 want[MAX_TAP];
	int n = 0, i, j;
	long ret;
	bool same;

	/* the tap kept ready for it is taken over first, see ahead_take() */
	if (!dp || dp->node < 0 || dp->ahead)
		return;
	for (i = 0; i < MAX_DEC; i++) {
		if (!dec[i].f || !dec[i].sh || dec[i].node != dp->node)
			continue;
		/* read along, see rdr_pids() */
		if (tap_as_recording && rdr_reading(dp->node, dec[i].par.pid) >= 0)
			continue;
		for (j = 0; j < n; j++)
			if (want[j] == dec[i].par.pid)
				break;
		if (j == n && n < MAX_TAP)
			want[n++] = dec[i].par.pid;
	}

	same = n == dp->tap_n;
	for (i = 0; same && i < n; i++) {
		for (j = 0; j < dp->tap_n; j++)
			if (dp->tap_pid[j] == want[i])
				break;
		same = j < dp->tap_n;
	}
	if (same)
		return;

	mutex_lock(&dp->rd_lock);
	if (!n) {
		tap_close_locked(dp);
		mutex_unlock(&dp->rd_lock);
		return;
	}
	/* the recpump switched off since: its tap goes; a driver's tap stays
	 * until a recpump takes over, see tap_sync_nx() */
	if (dp->nx && !nx_usable())
		tap_close_locked(dp);
	if (nx_usable() && tap_sync_nx(dp, want, n) > 0)
		goto set;
	if (!dp->tap) {
		dp->tap = tap_open(dp);
		if (!dp->tap) {
			mutex_unlock(&dp->rd_lock);
			return;
		}
	}

	memset(&p, 0, sizeof(p));
	p.pid = want[0];
	p.input = DMX_IN_FRONTEND;
	p.output = DMX_OUT_TSDEMUX_TAP;
	p.pes_type = DMX_PES_OTHER;
	ret = tap_filter(dp, &p);
	if (ret && !tap_as_recording) {
		long first = ret;

		tap_as_recording = true;
		own_close(dp->tap);
		dp->tap = tap_open(dp);
		ret = dp->tap ? tap_filter(dp, &p) : -ENODEV;
		if (ret) {
			tap_as_recording = false;
			say("tap on demux%d refused (%ld), also as a recording takes it (%ld)",
			    dp->node, first, ret);
			tap_close_locked(dp);
			mutex_unlock(&dp->rd_lock);
			return;
		}
		say("tap on demux%d refused (%ld), taken as a recording takes it", dp->node, first);
		tap_why = "demux refused";
	}
	if (ret) {
		say("tap on demux%d refused (%ld)", dp->node, ret);
		tap_close_locked(dp);
		mutex_unlock(&dp->rd_lock);
		return;
	}
	for (i = tap_as_recording ? 0 : 1; i < n; i++) {
		ret = dmx_call(dp->tap, DMX_ADD_PID, &want[i]);
		if (ret)
			say("tap on demux%d: pid %04X refused (%ld)", dp->node, want[i], ret);
	}
set:
	memcpy(dp->tap_pid, want, sizeof(dp->tap_pid));
	dp->tap_n = n;
	tap_cc_reset(dp);
	tap_count_reset(dp);
	dp->carry_n = 0;
	dp->tap_jif = jiffies;
	WRITE_ONCE(dp->tap_heard, false);
	dp->tap_probed = false;
	mutex_unlock(&dp->rd_lock);
	if (reader[dp->idx])
		wake_up_process(reader[dp->idx]);
	relink_node(dp->node);
}

/* start one decoder filter on the shadow node of its path; it must not be
 * running on its own node at this point */
static bool shadow_on(struct dpath *dp, struct decf *d)
{
	struct dmx_pes_filter_params p = d->par;
	int k = dec_index(&p), n = dp->sh;
	struct file *sh;

	if (d->sh)
		return true;
#ifdef DMXCSA_NEUTRINO
	/* alone on the node, it is fed as the first one */
	if (k && dec0_on(dp->node) && xout_up(dp, k))
#else
	if (k && xout_up(dp, k))
#endif
		n = dp->xsh[k];
	sh = open_dev("demux", n, O_RDWR | O_NONBLOCK);
	if (!sh)
		return false;
	d->shn = n;
	/* held on the shadow, but not started there - a further decoder's too,
	 * unless asked for, see REBIND_XCLOCK */
	if (dp->noclock && p.pes_type < 20 && p.pes_type % 5 == 4 &&
	    (!k || !(READ_ONCE(rebind) & REBIND_XCLOCK))) {
		d->sh = sh;
		st_moved++;
		return true;
	}

	if (d->running)
		p.flags |= DMX_IMMEDIATE_START;
	else
		p.flags &= ~DMX_IMMEDIATE_START;
	p.pid = path_pid(dp, n == dp->sh ? 0 : k, p.pid);
	if (dmx_call(sh, DMX_SET_PES_FILTER, &p)) {
		say("pid %04X cannot be started on demux%d", p.pid, n);
		own_close(sh);
		return false;
	}
	d->sh = sh;
	st_moved++;
	return true;
}

/* take one decoder filter off the shadow node again */
static void shadow_off(struct decf *d)
{
	if (!d->sh)
		return;
	dmx_call(d->sh, DMX_STOP, NULL);
	own_close(d->sh);
	d->sh = NULL;
}

/* set a filter up on its own node again, as its owner last asked for it */
static void restore(struct decf *d)
{
	struct dmx_pes_filter_params p = d->par;

	if (d->running)
		p.flags |= DMX_IMMEDIATE_START;
	else
		p.flags &= ~DMX_IMMEDIATE_START;
	dmx_call(d->f, DMX_SET_PES_FILTER, &p);
	st_back++;
}

/*
 * A raise stops the stream to the decoder for as long as it buys, and the
 * clock of most decoders follows the stream again after it. The Amlogic driver
 * leaves the clock of a demux fed from a dvr running by itself: after the
 * pause the sound counted as late for good and was thrown away, from a raise
 * of about a second on. So the clock is set back there by what was raised, by
 * the driver's own call for it, as soon as that is known: what the decoder has
 * in hand waits, and goes on with the stream. Under the lock.
 */
#ifdef CONFIG_AMLOGIC_DRIVER
#define RAISE_SETS_CLOCK	1
#else
#define RAISE_SETS_CLOCK	0
#endif

/* the driver takes a step of more than 250 ms only: a smaller one goes past
 * its mark by this much and back */
#define CLOCK_STEP_MS		250
#define CLOCK_PAST_MS		1000

struct aml_clock {
	__u64 pcr;			/* 90 kHz, its lower 32 bits */
	__u64 base;
};
#define AML_SET_CLOCK		_IOW('o', 55, struct aml_clock)

static void clock_back(struct dpath *dp, struct pbpath *live)
{
	struct dmx_stc stc = { 0 };
	struct aml_clock c = { .base = 1 };
	int ms = live->clock_owed_ms;
	u32 to;
	long r;

	live->clock_owed_ms = 0;
	if (!dp->stc)
		return;
	r = dmx_call(dp->stc, DMX_GET_STC, &stc);
	to = (u32)(div_u64(stc.stc, stc.base ? stc.base : 1) - (u64)ms * 90);
	if (!r && ms <= CLOCK_STEP_MS) {
		c.pcr = (u32)(to - CLOCK_PAST_MS * 90);
		r = dmx_call(dp->stc, AML_SET_CLOCK, &c);
	}
	if (!r) {
		c.pcr = to;
		r = dmx_call(dp->stc, AML_SET_CLOCK, &c);
	}
	if (r || debug)
		say("demux%d: clock set back by %d ms (%ld)", live->node, ms, r);
}

/* a pcr or pes time stamp: 33 bits of 90 kHz */
#define TS_MASK		((1ULL << 33) - 1)

/* where the driver will not let a decoder follow its filters, the decoders
 * fed by a node are stopped before the filters move and started after */
static void decoders_stop(int node, struct decf *fresh)
{
	int i;

	if (!(rebind & REBIND_PLAY) || !nav)
		return;
	for (i = 0; i < MAX_DEC; i++) {
		int type = dec[i].par.pes_type, kind = type % 5, id = type / 5;

		if (dec[i].f && dec[i].node == node && &dec[i] != fresh &&
		    !dec[i].gone && kind <= 1 && id <= 3)
			av_hold(kind == 1, id);
	}
}

/* does the descrambler of this node still hold pids, of whatever kind */
static bool node_has_pids(int node)
{
	unsigned long flags;
	bool has = false;
	int i;

	spin_lock_irqsave(&slotlock, flags);
	for (i = 0; i < MAX_SLOTS; i++)
		if (slots[i].used && slot_dmx(&slots[i]) == node && slots[i].npid)
			has = true;
	spin_unlock_irqrestore(&slotlock, flags);
	return has;
}

static DECLARE_WAIT_QUEUE_HEAD(paths_wq);	/* a path went down */

static void ahead_claim(struct dpath *dp);
static void ahead_unclaim(int node);

static void path_down(struct dpath *dp)
{
	struct pbpath *live;
	struct file *stc;
	bool staying;
	int i, r, node = dp->node;

	if (node < 0)
		return;

	spin_lock(&stclock);
	stc = dp->stc;
	dp->stc = NULL;
	spin_unlock(&stclock);
	if (stc)
		own_close(stc);

	/* its pids are gone: the service is being left and its owner stops the
	 * decoders itself. Started again here they would only take that stop
	 * a second longer. They are ours to start again where the service
	 * goes on without us. */
	staying = node_has_pids(node);
	if (staying)
		decoders_stop(node, NULL);
	/* off the shadow first, all of them, then back onto their own node */
	for (r = 0; r < N_RANKS; r++)
		for (i = 0; i < MAX_DEC; i++)
			if (dec[i].f && dec[i].sh && dec[i].node == node &&
			    rank(&dec[i].par) == r) {
				shadow_off(&dec[i]);
				dec[i].back = true;
			}
	for (r = 0; r < N_RANKS; r++)
		for (i = 0; i < MAX_DEC; i++)
			if (dec[i].f && dec[i].back && dec[i].node == node &&
			    rank(&dec[i].par) == r) {
				dec[i].back = false;
				if (!dec[i].gone)
					restore(&dec[i]);
			}
	if (staying)
		av_release_held();

	if (dp->ahead) {
		dp->ahead = false;
		ahead_unclaim(node);
	}
	tap_close(dp);
	if (dp->dvr) {
		own_close(dp->dvr);
		dp->dvr = NULL;
		owner_later(dp->sh);
	}
	xout_down(dp);
	dp->pmap_n = 0;
	mutex_lock(&dp->rd_lock);
	live = dp->live;
	dp->live = NULL;
	mutex_unlock(&dp->rd_lock);
	path_free(live);
	say("demux%d: decoder back on its own node", node);
	WRITE_ONCE(dp->node, -1);
	wake_up(&paths_wq);
}

/* a node this path may take as its shadow */
/*
 * Nodes whose dvr the driver takes no writes on (EINVAL on open): some take
 * them only on the last node, the one userspace plays back on first. That one
 * is a shadow only where every node between refuses.
 */
static u64 dvr_refused;

static bool dvr_ok(int n)
{
	return n >= 64 || !(dvr_refused & (1ULL << n));
}

static bool dvr_only_last(void)
{
	int n;

	for (n = 1; n < n_nodes - 1; n++)
		if (dvr_ok(n))
			return false;
	return true;
}

#ifdef DMXCSA_NEUTRINO
static bool dev_lookup(const char *name, int *minor);

/* the frontends of our adapter, counted once */
static int n_tuners(void)
{
	static int n = -1;
	char name[64];
	int minor;

	if (n < 0)
		for (n = 0; n < MAX_NODES; n++) {
			snprintf(name, sizeof(name), "/dev/dvb/adapter%d/frontend%d", adapter, n);
			if (!dev_lookup(name, &minor))
				break;
		}
	return n;
}

/* a node behind the tuners whose dvr has not refused us */
static bool spare_behind(void)
{
	int n;

	for (n = n_tuners(); n < n_nodes; n++)
		if (dmx_minor[n] >= 0 && dvr_ok(n))
			return true;
	return false;
}
#endif

static bool shadow_free(const struct dpath *dp, int n)
{
	int i;

	if (n < 1 || n >= MAX_NODES || dmx_minor[n] < 0 || node_in_use(n) || !dvr_ok(n))
		return false;
#ifdef DMXCSA_NEUTRINO
	/* Neutrino takes the first nodes for its tuners, one each, and starts
	 * its filters there the moment it first sets one to its tuner - once,
	 * whatever they answer. So the shadows are the nodes behind them, the
	 * last one too, and never a node it has set. A box with no node behind
	 * them keeps the choice of the others. */
	if (foreign_src[n] >= 0 && foreign_src[n] < dvr_src_base)
		return false;
	if (spare_behind()) {
		if (n < n_tuners() || n >= n_nodes)
			return false;
	} else if (n > n_nodes - 2 && !(n == n_nodes - 1 && dvr_only_last())) {
		return false;
	}
#else
	if (n > n_nodes - 2 && !(n == n_nodes - 1 && dvr_only_last()))
		return false;
#endif
	for (i = 0; i < MAX_PATHS; i++) {
		int k;

		if (&paths[i] != dp && paths[i].sh == n && (paths[i].node >= 0 || !i))
			return false;
		for (k = 1; k < MAX_XOUT; k++)
			if (paths[i].xsh[k] == n)
				return false;
	}
	return true;
}

/*
 * A further decoder of the node gets a shadow of its own: a free node near the
 * middle besides the path's, its dvr as source, its dvr opened. Without one
 * free it shares the path's shadow.
 */
static bool xout_up(struct dpath *dp, int k)
{
	int kk, n;
	struct file *f;
	long ret;

	if (dp->xdvr[k])
		return true;
	for (kk = 0; kk < n_nodes; kk++) {
		n = n_nodes / 2 + ((kk & 1) ? (kk + 1) / 2 : -(kk / 2));
		if (n == dp->sh || !shadow_free(dp, n))
			continue;
		f = open_dev("demux", n, O_RDWR | O_NONBLOCK);
		if (!f)
			continue;
		ret = dvr_source(f);
		own_close(f);
		if (ret)
			continue;
		dp->xdvr[k] = open_dvr(n, &ret);
		if (dp->xdvr[k]) {
			dp->xsh[k] = n;
			say("demux%d: decoder %d runs via demux%d", dp->node, k, n);
			return true;
		}
		if (ret == -EINVAL && n < 64)
			dvr_refused |= 1ULL << n;
	}
	return false;
}

/* a further decoder whose last filter left: its dvr goes now, not with the
 * path, see video_open() */
static void xout_prune(struct dpath *dp)
{
	int i, k;

	if (!dp || dp->node < 0)
		return;
	for (k = 1; k < MAX_XOUT; k++) {
		if (!dp->xdvr[k])
			continue;
		for (i = 0; i < MAX_DEC; i++)
			if (dec[i].f && dec[i].sh && dec[i].node == dp->node &&
			    dec[i].shn == dp->xsh[k])
				break;
		if (i < MAX_DEC)
			continue;
		own_close(dp->xdvr[k]);
		dp->xdvr[k] = NULL;
		owner_later(dp->xsh[k]);
		dp->xsh[k] = -1;
		say("demux%d: decoder %d left, its dvr closed", dp->node, k);
	}
}

static void xout_down(struct dpath *dp)
{
	int k;

	for (k = 1; k < MAX_XOUT; k++) {
		if (dp->xdvr[k]) {
			own_close(dp->xdvr[k]);
			owner_later(dp->xsh[k]);
		}
		dp->xdvr[k] = NULL;
		dp->xsh[k] = -1;
	}
}

/*
 * userspace takes nodes for its tuners from the front and for playback from the
 * back, sets their source when it does, and knows nothing of ours. A shadow
 * is a node nobody else has set a source on yet, as near the middle as there
 * is one - the first and the last are left to userspace. Each path has a
 * shadow of its own.
 */
/* a set shadow goes to the path set up now, unless another path runs on it */
static bool shadow_takes_fixed(const struct dpath *dp)
{
	int i;

	if (!shadow_fixed)
		return false;
	for (i = 0; i < MAX_PATHS; i++)
		if (&paths[i] != dp && paths[i].node >= 0 && paths[i].sh == shadow)
			return false;
	return true;
}

static void shadow_pick(struct dpath *dp)
{
	int k, n;

	if (shadow_takes_fixed(dp)) {
		dp->sh = shadow;
		return;
	}
	for (k = 0; k < n_nodes; k++) {
		n = n_nodes / 2 + ((k & 1) ? (k + 1) / 2 : -(k / 2));
#ifdef DMXCSA_NEUTRINO
		/* Neutrino puts its tuners on the first nodes: the last first */
		if (spare_behind())
			n = n_nodes - 1 - k;
#endif
		if (n != shadow || !shadow_fixed) {
			if (!shadow_free(dp, n))
				continue;
			dp->sh = n;
			if (!dp->idx && !shadow_fixed)
				shadow = n;
			return;
		}
	}
	dp->sh = -1;
}

/* like a playback demux, the shadow gets its dvr as source each time
 * it is taken; a tuner set on it meanwhile closed what the dvr feeds */
static bool shadow_source(struct dpath *dp)
{
	struct file *f = dp->sh >= 0 ? open_dev("demux", dp->sh, O_RDWR | O_NONBLOCK) : NULL;
	long ret = -ENODEV;

	if (f) {
		ret = dvr_source(f);
		own_close(f);
	}
	return !ret;
}

#ifdef DMXCSA_NEUTRINO
/*
 * Neutrino sets a node to its tuner the first time it opens it, and never
 * again. Was the node one of our shadows then, the release of our dvr there
 * takes that setting away: once the release is through, the node gets the
 * tuner its owner set.
 */
static u64 owner_due;			/* nodes to hand back to their owner */
static unsigned long owner_jif;		/* not before */

static void owner_later(int n)
{
	if (n < 0 || n >= 64 || foreign_src[n] < 0 || foreign_src[n] >= dvr_src_base)
		return;
	owner_due |= 1ULL << n;
	owner_jif = jiffies + HZ / 5;
}

/* under the lock */
static void owner_back(void)
{
	struct file *f;
	int n, src;
	long ret;

	for (n = 0; n < n_nodes && n < 64; n++) {
		if (!(owner_due & (1ULL << n)))
			continue;
		owner_due &= ~(1ULL << n);
		src = foreign_src[n];
		/* a shadow again meanwhile: its release comes later */
		if (src < 0 || src >= dvr_src_base || is_shadow_now(n))
			continue;
		f = open_dev("demux", n, O_RDWR | O_NONBLOCK);
		if (!f)
			continue;
		ret = dmx_call(f, DMX_SET_SOURCE, &src);
		own_close(f);
		say("demux%d: back on the source its owner set (%d): %ld", n, src, ret);
	}
}

/* a decoder filter of the node's first decoder */
static bool dec0_on(int node)
{
	int i;

	for (i = 0; i < MAX_DEC; i++)
		if (dec[i].f && dec[i].node == node && dec[i].par.pes_type < 5)
			return true;
	return false;
}

/*
 * A further decoder kept its own shadow after the first one left - a picture
 * in picture whose service the main picture no longer shows. It then takes
 * the path's shadow, and the other is free for the next service. When the
 * first one comes back, the further one gets its own again, where one is
 * free.
 */
static bool xout_alone(struct dpath *dp)
{
	int i, k, n;

	for (k = 1; k < MAX_XOUT; k++)
		if (dp->xdvr[k])
			return !dec0_on(dp->node);
	if (!dec0_on(dp->node))
		return false;
	for (i = 0; i < MAX_DEC; i++)
		if (dec[i].f && dec[i].sh && dec[i].node == dp->node &&
		    dec[i].par.pes_type < 20 && dec_index(&dec[i].par) &&
		    dec[i].shn == dp->sh)
			break;
	if (i == MAX_DEC)
		return false;
	for (n = 1; n < n_nodes; n++)
		if (n != dp->sh && shadow_free(dp, n))
			return true;
	return false;
}
#else
static void owner_later(int n)
{
}
#endif

/* someone else set a source on a node */
static void note_source(struct file *f, unsigned long arg)
{
	int node = node_of(f), src, i;
#ifdef DMXCSA_NEUTRINO
	int k;
#endif

	if (node < 0 || get_user(src, (int __user *)arg))
		return;
	foreign_src[node] = src;
	for (i = 0; i < MAX_PATHS; i++) {
		if (paths[i].node < 0 || src >= dvr_src_base)
			continue;
		if (node == paths[i].sh)
			paths[i].shadow_lost = true;
#ifdef DMXCSA_NEUTRINO
		/* a further decoder's shadow moves as well */
		for (k = 1; k < MAX_XOUT; k++)
			if (node == paths[i].xsh[k])
				paths[i].shadow_lost = true;
#endif
	}
}

static void stats_zap(int node);
static void load_kick(void);

/* fresh: a filter that has never been started on its own node */
static void path_up(struct dpath *dp, int node, struct decf *fresh)
{
	struct pbpath *live;
	struct file *stc;
	bool paced, same;
	long err;
	int i, r, others = 0;

	if (time_before(jiffies, dp->retry_jif))
		return;
	for (;;) {
		shadow_pick(dp);
		if (!shadow_source(dp)) {
			dp->retry_jif = jiffies + HZ;
			return;
		}
		dp->dvr = open_dvr(dp->sh, &err);
		if (dp->dvr || err != -EINVAL || dp->sh >= 64 ||
		    (shadow_fixed && dp->sh == shadow))
			break;
		dvr_refused |= 1ULL << dp->sh;
		say("demux%d: the driver takes no writes on its dvr, the shadow moves", dp->sh);
	}
	if (!dp->dvr) {
		dp->retry_jif = jiffies + HZ;
		return;
	}
	/* set up anew for the service still playing - after a dark period, or
	 * as the shadow moved: its numbers and its learned delay stay */
	same = node == zap_node && time_before(jiffies, zap_keep_until);
	zap_keep_until = jiffies;
	for (i = 0; i < MAX_PATHS; i++)
		if (&paths[i] != dp && paths[i].node >= 0)
			others++;
	if (!others && !same)
		stats_zap(node);
	atomic_inc(&path_starting);
	WRITE_ONCE(dp->node, node);
	load_kick();
	WRITE_ONCE(dp->feed_held, false);
	if (!dp->nx)
		WRITE_ONCE(dp->nx_band, NX_UNASKED);
	dp->tap_size = TAP_BUFFER;
	paced = tap_blocky && pace_on;
	dp->noclock = (rebind & REBIND_NOCLOCK) != 0;
	if (!same)
		nd[node].ahead = 0;
	delay_keep = same;
	live = path_new(node, true);
	delay_keep = false;
	if (live && live->delayed && paced)
		pace_init(live);
	if (live) {
		live->watch.on = true;
		live->watch.start_ns = now_ns();
	}
	mutex_lock(&dp->rd_lock);
	dp->live = live;
	mutex_unlock(&dp->rd_lock);
	decoders_stop(node, fresh);

	/* stopped where they were started, all of them, then started where we
	 * feed - each start and stop meets the hardware core of its own node */
	for (r = 0; r < N_RANKS; r++)
		for (i = 0; i < MAX_DEC; i++)
			if (dec[i].f && dec[i].node == node && dec[i].running &&
			    &dec[i] != fresh && !dec[i].gone &&
			    rank(&dec[i].par) == r)
				dmx_call(dec[i].f, DMX_STOP, NULL);
	for (r = 0; r < N_RANKS; r++)
		for (i = 0; i < MAX_DEC; i++)
			if (dec[i].f && dec[i].node == node && !dec[i].gone &&
			    rank(&dec[i].par) == r && !shadow_on(dp, &dec[i]) &&
			    &dec[i] != fresh)
				restore(&dec[i]);
	if (!same && live && live->delayed && !live->pace.buf)
		ahead_claim(dp);
	tap_sync(dp);
	/* the sound starts after the picture's hand-over, in fcc_work_fn() */
	av_release(!fcc_handover_due());

	stc = open_dev("demux", dp->sh, O_RDWR | O_NONBLOCK);
	spin_lock(&stclock);
	dp->stc = stc;
	spin_unlock(&stclock);

	say("demux%d: decoder runs via demux%d, %d pids, delay %s%d ms", node, dp->sh, dp->tap_n,
	    nd[node].automatic ? "automatic from " : "", nd[node].ms);
	if (worker[dp->idx])
		wake_up_process(worker[dp->idx]);
	atomic_dec(&path_starting);
	/* a picture on the fast channel change may turn out ours now */
	fcc_kick();
}

/*
 * The Amlogic driver does not turn a dvr write away when the decoder has no
 * room: it waits inside the write, without end, and holds the shadow's demux
 * meanwhile. Once the owner stops a decoder filter - the clock filter stops the
 * system time there, and the decoder takes no more - the next writes fill the
 * decoder, and the owner's next call waits behind the write that never ends.
 * So from the owner's first stop on nothing goes to the decoder until its
 * filters run again or the path is set up anew. The stop is noted before the
 * lock is taken, since the write may be holding it.
 */
#ifdef CONFIG_AMLOGIC_DRIVER
#define FEED_STOPS_WITH_OWNER	1
#else
#define FEED_STOPS_WITH_OWNER	0
#endif
static u64 st_unfed;

static bool decoder_taking(const struct dpath *dp)
{
	return !FEED_STOPS_WITH_OWNER || !READ_ONCE(dp->feed_held);
}

/* the owner stops one of its moved sound, picture or clock filters */
static void feed_hold(const struct decf *d)
{
	struct dpath *dp;
	int type;

	if (!FEED_STOPS_WITH_OWNER || !d || !d->sh)
		return;
	dp = path_of(d->node);
	type = d->par.pes_type;
	if (dp && type < 20 && (type % 5 == 0 || type % 5 == 1 || type % 5 == 4))
		WRITE_ONCE(dp->feed_held, true);
}

/* the owner started its filters again: once none of the moved ones of the
 * node is left stopped, the decoder takes data again. Called with the lock
 * held. */
static void feed_resume(int node)
{
	struct dpath *dp = path_of(node);
	int i;

	if (!dp)
		return;
	for (i = 0; i < MAX_DEC; i++)
		if (dec[i].f && dec[i].sh && dec[i].node == node && !dec[i].running &&
		    dec[i].par.pes_type < 20 && dec[i].par.pes_type % 5 != 2 &&
		    dec[i].par.pes_type % 5 != 3)
			return;
	WRITE_ONCE(dp->feed_held, false);
}

/*
 * Everything must arrive: what is dropped here, the decoder never sees. When
 * the decoder is not taking data yet we wait - but not on the lock, which the
 * hooks, the readers and the other paths need meanwhile. Called with the lock
 * held, from the path's own worker.
 */
/*
 * One thread feeds all decoders of a node, and a dvr whose decoder takes
 * nothing fills up: waited for, it held the other windows of a mosaic up as
 * well - a window whose sound decoder took nothing froze, and the window
 * beside it went black. Only the path's own decoder is waited for; a further
 * one's dvr that is full loses what does not fit.
 */
static u64 st_xdrop;

/*
 * A pause between two writes is not what is heard: the decoder holds what
 * came ahead of its time and plays on from that. Hundreds of pauses over 50
 * and 100 ms went unheard on a gbquad4kpro and a Spark7162. So only the
 * longest pause to the playing service's decoder is kept, and one of
 * OUT_PAUSE_TELL_MS and more, which no decoder bridges, is told in the kernel
 * log and among the drops.
 */
#define OUT_PAUSE_TELL_MS	500
#define OUT_PAUSE_IGNORE_MS	3000	/* longer: a dark period or a hold, not a pause */
static unsigned int st_out_pause_ms;

static void out_pause(struct dpath *dp)
{
	u64 now = now_ns();
	unsigned int ms;

	if (dp->wrote_ns && dp->node == zap_node) {
		ms = (unsigned int)div_u64(now - dp->wrote_ns, NSEC_PER_MSEC);
		if (ms < OUT_PAUSE_IGNORE_MS) {
			if (ms > st_out_pause_ms)
				WRITE_ONCE(st_out_pause_ms, ms);
			if (debug && ms >= 100 && ms < OUT_PAUSE_TELL_MS)
				pr_info("dmxcsa: demux%d: decoder unfed for %u ms\n", dp->node, ms);
			if (ms >= OUT_PAUSE_TELL_MS) {
				drop_note(dp->node, DROP_UNFED, 1, 0, (int)ms, 0);
				pr_info_ratelimited("dmxcsa: demux%d: decoder unfed for %u ms\n",
						    dp->node, ms);
			}
		}
	}
	dp->wrote_ns = now;
}

static ssize_t dvr_write(struct file *f, const char *b, size_t n)
{
	ssize_t w = playpump_write(f, b, n);

	return w == -ENODEV ? kwrite(f, b, n) : w;
}

static void feed_one(struct dpath *dp, struct file **dvr, int sh, const char *b, size_t n,
		     bool patient)
{
	size_t done = 0;
	ssize_t w = 0;
	int tries = 0;

	while (done < n && *dvr && !kthread_should_stop()) {
		struct file *out = *dvr;

		/* the Amlogic driver may wait inside the write until the decoder
		 * makes room - the hooks and readers its owner needs to get there
		 * must not wait behind it. Elsewhere the write returns at once and
		 * the lock is kept: a recording that descrambles alongside it on
		 * another core leaves the sound decoder stalling for 150 ms. Only
		 * this thread closes the dvr. */
		get_file(out);
		if (FEED_STOPS_WITH_OWNER)
			mutex_unlock(&lock);
		w = dvr_write(out, b + done, n - done);
		if (FEED_STOPS_WITH_OWNER)
			mutex_lock(&lock);
		fput(out);

		if (w > 0) {
			done += w;
			tries = 0;
			continue;
		}
		if ((w == -EAGAIN || w == 0) && patient && ++tries < 500) {
			mutex_unlock(&lock);
			usleep_range(1000, 2000);
			mutex_lock(&lock);
			continue;
		}
		break;
	}
	if (done == n) {
		st_writes++;
		if (patient)
			out_pause(dp);
	} else if (!patient && (w == -EAGAIN || w == 0)) {
		st_xdrop += n - done;
		drop_note(dp->node, DROP_FURTHER, 1, n - done, 0, 0);
	} else {
		st_werrs++;
		if (dp->live)
			dp->live->werrs++;
		drop_note(dp->node, DROP_WRITE, 1, n - done, (int)w, 0);
		st_werr_last = *dvr ? (long)w : -EBADF;
		/* the node was set to a tuner behind our back */
		if (w == -EOPNOTSUPP) {
			if (sh >= 0 && foreign_src[sh] < 0)
				foreign_src[sh] = DMX_SOURCE_FRONT0;
			dp->shadow_lost = true;
		}
	}
}

/*
 * The Vu+ driver asks the video decoder it last saw on a node whenever a dvr
 * write finds no room - also after userspace closed that decoder: a window of
 * a mosaic closed, its dvr fed on until it was full, and the driver called
 * into the freed decoder. Userspace closes a dvr with its decoder and never
 * meets this. So a dvr is fed only while its video decoder is open, as far as
 * the decoder hooks tell; where they tell nothing, always.
 */
static bool video_open(int id)
{
	unsigned long flags;
	bool open = true;
	int i;

	spin_lock_irqsave(&avlock, flags);
	for (i = 0; i < nav; i++)
		if (av[i].video && av[i].id == id) {
			open = av[i].user || av[i].owner;
			break;
		}
	spin_unlock_irqrestore(&avlock, flags);
	return open;
}

/*
 * Where all decoders of a node run on further shadows - the windows of a
 * mosaic beside one shown from another node - nothing takes from the path's
 * own dvr. Fed all the same, it filled up, and waiting for it froze every
 * window of the node. Under the lock.
 */
static bool own_dvr_used(const struct dpath *dp)
{
	int i;

	for (i = 0; i < MAX_DEC; i++)
		if (dec[i].f && dec[i].sh && dec[i].node == dp->node && dec[i].shn == dp->sh)
			return true;
	return false;
}

static void feed_all(struct dpath *dp, const char *b, size_t n);

/* to the decoder, the time it takes counted */
static void feed(struct dpath *dp, const char *b, size_t n)
{
	u64 t = now_ns();

	feed_all(dp, b, n);
	cost_ns[COST_FEED] += now_ns() - t;
}

/* the same packets to every decoder of the node */
static void feed_all(struct dpath *dp, const char *b, size_t n)
{
	int k;

	if (!decoder_taking(dp)) {
		st_unfed += n;
		return;
	}
	for (k = 1; k < MAX_XOUT; k++) {
		size_t done, m;

		if (!dp->xdvr[k] || !dp->xbuf || !video_open(k))
			continue;
		for (done = 0; done < n; done += m) {
			m = min_t(size_t, n - done, BUFSZ);
			path_renumber(dp, k, (const u8 *)b + done, dp->xbuf, m);
			feed_one(dp, &dp->xdvr[k], dp->xsh[k], (const char *)dp->xbuf, m, false);
		}
	}
	if (!video_open(0) || !own_dvr_used(dp)) {
		st_unfed += n;
		return;
	}
	path_renumber(dp, 0, (const u8 *)b, (u8 *)b, n);
	feed_one(dp, &dp->dvr, dp->sh, b, n, true);
}

/*
 * Whether a node's decoder filters should run on a shadow: a decoder has a
 * filter on a pid of ours there. A recording alone does not move anything, and
 * a decoder on a free or plain-csa service stays on the hardware path even
 * while a csa-alt recording runs next to it.
 *
 * Any decoder counts, not only the first: a picture in picture, the windows of
 * a mosaic, or the sound of the selected window where the pictures are fed
 * through taps of their own.
 */
/* any slot, of ours or the hardware's, that a pid on a node is set in */
static struct slot *slot_any_pid(int node, u16 pid)
{
	int i, j;

	for (i = 0; i < MAX_SLOTS; i++) {
		if (!slots[i].used || slot_dmx(&slots[i]) != node)
			continue;
		for (j = 0; j < slots[i].npid; j++)
			if (slots[i].pid[j] == pid)
				return &slots[i];
	}
	return NULL;
}

/*
 * Whether a decoder filter carries a service of ours. Its pid in one of our
 * slots is not enough: a pid is unique only on its transponder, and a slot
 * stays while its service runs on elsewhere (fast channel change). Where
 * another filter of the same decoder - the sound beside the picture - sits in
 * a different slot, that one is the decoder's service and ours belongs to
 * another.
 */
static bool pid_ours(int node, u16 pid, int pes_type)
{
	struct slot *s = slot_for_pid(node, pid);
	int i;

	if (!s || pes_type >= 20)
		return s != NULL;
	for (i = 0; i < MAX_DEC; i++) {
		struct slot *t;

		if (!dec[i].f || dec[i].node != node || dec[i].par.pid == pid ||
		    dec[i].par.pes_type >= 20 || dec[i].par.pes_type / 5 != pes_type / 5)
			continue;
		t = slot_any_pid(node, dec[i].par.pid);
		if (t && t != s)
			return false;
	}
	return true;
}

static bool dec_ours(const struct decf *d)
{
	return !d->gone && pid_ours(d->node, d->par.pid, d->par.pes_type);
}

static bool node_wanted(int node)
{
	int i;

	if (!enabled || node < 0)
		return false;
	for (i = 0; i < MAX_DEC; i++)
		if (dec[i].f && dec[i].node == node && dec_ours(&dec[i]))
			return true;
	return false;
}

/* a node that wants a path and has none yet, -1 if there is none */
/*
 * A decoder's path is set up only once its service has a word, as a software
 * descrambler in userspace hands a decoder over only then: until then the
 * decoder has nothing to show anyway, and the windows of a mosaic, all started
 * at once, come up one after another - set up back to back, the Broadcom
 * driver of a four-window mosaic hung.
 */
static bool dec_keyed(const struct decf *d)
{
	struct slot *s = slot_for_pid(d->node, d->par.pid);

	return s && (s->have_cw[0] || s->have_cw[1]);
}

/*
 * Learns ca_off: a decoder whose pid no ca node of its own number holds, while
 * the next ca node holds it and no decoder runs on the demux of that number,
 * belongs to a ca client counting its ca nodes from 1. Once set it stays, the
 * ca client does not change its count while it runs. Only the STM boxes have
 * such a client (oscam's ufs910, duckbox and dbox2 box types); elsewhere a
 * recording of the service on the next demux could look the same.
 */
int ca_off;

static void learn_ca_off(void)
{
	unsigned long flags;
	int i, j, k, node;
	bool found = false;

	if (ca_off || !stm_pti_active())
		return;
	spin_lock_irqsave(&slotlock, flags);
	for (i = 0; i < MAX_DEC && !found; i++) {
		node = dec[i].node;
		if (!dec[i].f || dec[i].gone || node < 0 || slot_any_pid(node, dec[i].par.pid))
			continue;
		for (j = 0; j < MAX_DEC; j++)
			if (dec[j].f && !dec[j].gone && dec[j].node == node + 1)
				break;
		if (j < MAX_DEC)
			continue;
		for (j = 0; j < MAX_SLOTS && !found; j++) {
			if (!slots[j].used || slots[j].node != node + 1 || !ours(&slots[j]))
				continue;
			for (k = 0; k < slots[j].npid; k++)
				if (slots[j].pid[k] == dec[i].par.pid)
					found = true;
		}
	}
	if (found)
		ca_off = 1;
	spin_unlock_irqrestore(&slotlock, flags);
	if (found)
		say("ca%d serves demux%d: the ca client counts its ca nodes from 1", node + 1, node);
}

static int node_unserved(void)
{
	int i;

	learn_ca_off();
	for (i = 0; i < MAX_DEC; i++)
		if (dec[i].f && dec[i].node >= 0 && !path_of(dec[i].node) &&
		    dec_keyed(&dec[i]) && node_wanted(dec[i].node))
			return dec[i].node;
	return -1;
}

/* a path that serves no node and may be set up now */
static struct dpath *path_spare(void)
{
	int i;

	for (i = 0; i < MAX_PATHS; i++)
		if (paths[i].node < 0 && worker[i] &&
		    !time_before(jiffies, paths[i].retry_jif))
			return &paths[i];
	return NULL;
}

/*
 * /sys/module/dmxcsa/active: the demux nodes that carry a csa-alt service, one
 * number each, for whoever wants to show that we are at work. A change wakes
 * those waiting on the file.
 */
static u32 active_told;

static u32 active_nodes(void)
{
	unsigned long flags;
	u32 m = 0;
	int i;

	if (!enabled)
		return 0;
	spin_lock_irqsave(&slotlock, flags);
	for (i = 0; i < MAX_SLOTS; i++)
		if (slots[i].used && slots[i].npid && ours(&slots[i]) &&
		    slot_dmx(&slots[i]) >= 0 && slot_dmx(&slots[i]) < 32)
			m |= 1u << slot_dmx(&slots[i]);
	spin_unlock_irqrestore(&slotlock, flags);
	return m;
}

static ssize_t active_show(MODATTR_CONST struct module_attribute *a, MODATTR_OWNER *k,
			   char *buf)
{
	u32 m = active_nodes();
	int i, n = 0;

	for (i = 0; i < 32; i++)
		if (m & (1u << i))
			n += scnprintf(buf + n, PAGE_SIZE - n, "%s%d", n ? " " : "", i);
	n += scnprintf(buf + n, PAGE_SIZE - n, "\n");
	return n;
}

static struct module_attribute active_attr = __ATTR_RO(active);

/* from the worker, with no lock held */
static void active_tell(void)
{
	u32 m = active_nodes();

	if (m == active_told)
		return;
	active_told = m;
	sysfs_notify(&THIS_MODULE->mkobj.kobj, NULL, "active");
}

/*
 * /sys/module/dmxcsa/shadows: for each node whose decoder runs on a shadow,
 * "<node>:<shadow>", so that readers of the clear stream find it. Only the
 * path's own decoder; further decoders' shadows are not listed. A change
 * wakes those waiting on the file.
 */
static int shadows_told[MAX_PATHS][2];

static void shadows_now(int s[MAX_PATHS][2])
{
	int i;

	for (i = 0; i < MAX_PATHS; i++) {
		s[i][0] = READ_ONCE(paths[i].node);
		s[i][1] = s[i][0] >= 0 ? READ_ONCE(paths[i].sh) : -1;
		if (s[i][1] < 0)
			s[i][0] = -1;
	}
}

static ssize_t shadows_show(MODATTR_CONST struct module_attribute *a, MODATTR_OWNER *k,
			    char *buf)
{
	int s[MAX_PATHS][2];
	int i, n = 0;

	shadows_now(s);
	for (i = 0; i < MAX_PATHS; i++)
		if (s[i][0] >= 0)
			n += scnprintf(buf + n, PAGE_SIZE - n, "%s%d:%d", n ? " " : "",
				       s[i][0], s[i][1]);
	n += scnprintf(buf + n, PAGE_SIZE - n, "\n");
	return n;
}

static struct module_attribute shadows_attr = __ATTR_RO(shadows);

/* from the worker, with no lock held */
static void shadows_tell(void)
{
	int s[MAX_PATHS][2];

	shadows_now(s);
	if (!memcmp(s, shadows_told, sizeof(s)))
		return;
	memcpy(shadows_told, s, sizeof(s));
	sysfs_notify(&THIS_MODULE->mkobj.kobj, NULL, "shadows");
}

/* ------------------------------------------------------ word history */

/*
 * The words that came late and the periods no word opened, the last ones of
 * each, for /sys/module/dmxcsa/latecw and badcw: when, on which service as
 * far as the module knows it - its pids and the decoder's - and what came of
 * it. A line per event, oldest first; whoever waits on a file (POLLPRI) is
 * woken by a new one. Noted under the lock, told from the worker.
 */
#define CWLOG_N	16

struct cwlog {
	u64 real_ns;
	u8 cw[8];			/* as the softcam's log shows it */
	int vpid, apid;
	int node;			/* the path's source, as in outputs_show() */
	u16 sid;
	/* late */
	int late, from, to, result;
	int buf_kb, buf_size_kb;
};

static struct cwlog late_log[CWLOG_N], bad_log[CWLOG_N];
static unsigned int late_n, bad_n;
static unsigned long cwlog_new;		/* bit 0 latecw, bit 1 badcw */
static DEFINE_SPINLOCK(cwlock);

static void cwlog_fill(struct cwlog *c, int node, const u8 *cw)
{
	int i;

	memset(c, 0, sizeof(*c));
	c->real_ns = ktime_to_ns(ktime_get_real());
	memcpy(c->cw, cw, 8);
	c->node = node;
	c->sid = node_service(node);
	c->vpid = c->apid = -1;
	for (i = 0; i < MAX_DEC; i++) {
		int t = dec[i].par.pes_type;

		if (!dec[i].f || dec[i].node != node || t >= 5)
			continue;
		if (t == 1 && c->vpid < 0)
			c->vpid = dec[i].par.pid;
		else if (t == 0 && c->apid < 0)
			c->apid = dec[i].par.pid;
	}
}

/* under the lock */
static void late_note(int node, int parity, const u8 *cw, int late, int from, int to,
		      int result)
{
	struct pbpath *live = live_of(node);
	struct cwlog c;
	unsigned long flags;

	cwlog_fill(&c, node, cw);
	c.late = late;
	c.from = from;
	c.to = to;
	c.result = result;
	if (live && live->delayed) {
		c.buf_kb = line_used(&live->line) >> 10;
		c.buf_size_kb = live->line.size >> 10;
	}
	spin_lock_irqsave(&cwlock, flags);
	late_log[late_n++ % CWLOG_N] = c;
	spin_unlock_irqrestore(&cwlock, flags);
	set_bit(0, &cwlog_new);
}

/* the demux node of the path an engine descrambles for */
static int eng_node(const struct engine *e)
{
	int i, j;

	for (i = 0; i < MAX_PATHS; i++)
		for (j = 0; paths[i].live && j < MAX_SLOTS; j++)
			if (paths[i].live->eng[j] == e)
				return paths[i].live->node;
	for (i = 0; i < MAX_RDR; i++)
		for (j = 0; rdr[i].p && j < MAX_SLOTS; j++)
			if (rdr[i].p->eng[j] == e)
				return rdr[i].p->node;
	return -1;
}

/*
 * Whether a slot is the service of the main picture: one of its pids goes to
 * decoder 0. The viewer hears of a word that does not open only for that
 * one - a recording, stream or picture in picture of another service on the
 * same transponder shares the demux, and the event names no more than the
 * demux. From the engine, under the lock.
 */
bool dmxcsa_main_slot(const struct slot *s)
{
	int i, j, node = slot_dmx(s);

	for (i = 0; i < MAX_DEC; i++) {
		if (!dec[i].f || dec[i].node != node || dec[i].par.pes_type % 5 > 1 ||
		    dec[i].par.pes_type / 5)
			continue;
		for (j = 0; j < s->npid; j++)
			if (s->pid[j] == dec[i].par.pid)
				return true;
	}
	return false;
}

/* a new word that does not open its period. From the engine, under the lock. */
void dmxcsa_badcw(const struct engine *e, const u8 *cw)
{
	struct cwlog c;
	unsigned long flags;

	/* a forged word was judged: the test has done its work */
	if (cw[0] == 0xba && cw[1] == 0xd0)
		WRITE_ONCE(forging.left, 0);
	cwlog_fill(&c, eng_node(e), cw);
	spin_lock_irqsave(&cwlock, flags);
	bad_log[bad_n++ % CWLOG_N] = c;
	spin_unlock_irqrestore(&cwlock, flags);
	set_bit(1, &cwlog_new);
}

/*
 * The local time, as the softcam's log shows it: from /etc/localtime, the
 * zone userspace keeps its clock in. Its transitions where they reach this
 * far, else the rule at its end ("CET-1CEST,M3.5.0,M10.5.0/3"). Read again
 * at most every ten minutes, so a zone set anew shows soon.
 */
#define TZ_FILE		"/etc/localtime"
#define TZ_MAX		16384
#define TZ_RECHECK	600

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

static void drop_note(int node, int kind, u64 count, u64 bytes, int a, int b)
{
	u64 real = ktime_to_ns(ktime_get_real());
	u64 sec = div_u64(real, NSEC_PER_SEC);
	struct droplog *l = NULL;
	unsigned long flags;
	unsigned int i;
	int vpid = -1, apid = -1;
	u16 sid = node_service(node);

	for (i = 0; i < MAX_DEC; i++) {
		int t = dec[i].par.pes_type;

		if (!dec[i].f || dec[i].node != node || t >= 5)
			continue;
		if (t == 1 && vpid < 0)
			vpid = dec[i].par.pid;
		else if (t == 0 && apid < 0)
			apid = dec[i].par.pid;
	}
	spin_lock_irqsave(&cwlock, flags);
	/* this second's line of the kind and path, among the last ones */
	for (i = drop_n; i > 0 && i + CWLOG_N > drop_n && i + 8 > drop_n; i--) {
		struct droplog *c = &drop_log[(i - 1) % CWLOG_N];

		if (c->sec != sec)
			break;
		if (c->kind == kind && c->node == node && c->sid == sid) {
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
		l->apid = apid;
		l->node = node;
		l->sid = sid;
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

/*
 * What happened to a service that its viewer should hear of goes out as a
 * change uevent of the module, DMXCSA_EVENT naming it and DMXCSA_DEMUX the
 * node. Noted wherever it happens, sent from the worker with no lock held.
 */
static unsigned long event_nodes[DMXCSA_EV_N];	/* a bit per node */

/*
 * A period no word opened goes to the decoder as packets it has to throw
 * away; behind them some decoders have lost their time line and take
 * the stream only slowly, so the line backs up and never catches up. Where a
 * word opens again the path is set up anew, as on a channel change. Called
 * from the worker, under the lock.
 */
void dmxcsa_resync(int node)
{
	struct dpath *dp = path_of(node);

	if (!dp)
		return;
	if (rebind & REBIND_KEEPPATH)
		say("demux%d: a word opens again after a dark period, the path stays", node);
	else
		dp->stale = true;
}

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

/* how the tap hands over in a path's first seconds: the gaps it leaves. The
 * first gap of a block's length paces this path from there on, and every
 * path after it. */
static void tap_watch(struct pbpath *live)
{
	struct tapwatch *w = &live->watch;
	u64 now = now_ns();

	if (w->last_ns) {
		w->gap_ms = max_t(int, w->gap_ms, div_u64(now - w->last_ns, NSEC_PER_MSEC));
		/* a pause, not the next read of the same handover */
		if (now - w->last_ns > 20 * NSEC_PER_MSEC)
			w->handovers++;
	}
	w->last_ns = now;
	/* the worker sets the pace up, which only it uses */
	if (w->handovers && w->gap_ms >= TAP_BLOCKY_MS && !tap_blocky) {
		tap_blocky = true;
		WRITE_ONCE(live->pace_due, true);
	}
	if (now - w->start_ns < (u64)TAP_WATCH_MS * NSEC_PER_MSEC)
		return;
	w->on = false;
	st_tap_gap = w->gap_ms;
}

/*
 * A tap that hands over in blocks would reach the decoder in blocks, a second
 * of the stream at once and then nothing; the small buffers of its sound
 * decoder run dry in between. So the stream goes on as the tuner hands it
 * over: each packet when its time has come by the pcr, the packets between two
 * pcrs evenly in between.
 *
 * The schedule hangs on the newest pcr in hand when it is set up, the last one
 * the driver had: the lead is how long after it came it is due. What came with
 * it is older and due before, what piled up while the path was set up at once.
 * The next block comes about a block later, as long as the driver takes to
 * fill one at the service's rate: the lead starts there, by the size learned
 * from the blocks of any service before and the rate of what is in hand. A
 * first block that came short, or piled up, changes neither.
 *
 * Each block is set against the schedule as it comes, by its first pcr: one
 * due in less than PACE_SLACK_MS, late already or only close as the rate
 * drops and a block spans more, is counted. The schedule stays as set up at
 * the start: a late block goes out at once and the decoder's own stock bridges
 * it. Moved back by what a block lacked, the decoder went without data that
 * long and kept that much less in hand for good. A raise moves it on, past the
 * gap it makes, see worker_fn().
 */
static bool ts_pcr(const u8 *p, u64 *pcr)
{
	if (p[0] != 0x47 || !(p[3] & 0x20) || p[4] < 7 || !(p[5] & 0x10))
		return false;
	*pcr = ((u64)p[6] << 25) | (p[7] << 17) | (p[8] << 9) | (p[9] << 1) | (p[10] >> 7);
	return true;
}

/* when a pcr is due, by the schedule; also one before the one it hangs on */
static s64 pace_due(const struct pace *pc, u64 pcr)
{
	s64 d = (s64)((pcr - pc->base_pcr) & TS_MASK);

	if (d >= (1LL << 32))
		d -= 1LL << 33;
	return (s64)pc->base_ns + div_s64(d * 100000, 9);
}

/* the middle of the last blocks, 0 while too few came */
static u32 pace_block_size(void)
{
	u32 b[PACE_BLOCKS], t;
	unsigned int n = min_t(unsigned int, pace_blocks, PACE_BLOCKS), i, j;

	if (n < 3)
		return 0;
	memcpy(b, pace_block, sizeof(b));
	for (i = 1; i < n; i++)
		for (j = i; j && b[j - 1] > b[j]; j--) {
			t = b[j];
			b[j] = b[j - 1];
			b[j - 1] = t;
		}
	return b[n / 2];
}

/*
 * The schedule set up at the pcr at from, on the newest one after it. The
 * lead is the time one handover block of bytes plays at the rate in hand,
 * taken 1.75x with a 100 ms floor for headroom (capped at PACE_LEAD_MAX);
 * it is set when the path starts and stays: nothing in the running stream
 * moves it. Gives the span in ms of the pcrs in hand.
 */
static unsigned int pace_anchor(struct pace *pc, size_t from, u64 now)
{
	u64 first = 0, last = 0, pcr;
	size_t n, n_first = 0, n_last = 0;
	bool any = false;

	for (n = from; n + TS_LEN <= pc->len; n += TS_LEN) {
		const u8 *p = pc->buf + (pc->head + n) % PACE_MAX;
		int pid = ((p[1] & 0x1f) << 8) | p[2];

		if ((pc->pcrpid >= 0 && pid != pc->pcrpid) || !ts_pcr(p, &pcr))
			continue;
		/* up to where the stream's clock jumps */
		if (any && ((pcr - last) & TS_MASK) > 90 * 1000)
			break;
		if (!any) {
			first = pcr;
			n_first = n;
		}
		last = pcr;
		n_last = n;
		any = true;
	}
	if (!pc->lead_ms) {
		int lead;

		/* The decoder coasts on one handover block, and a block is
		 * about the same many bytes on every service of a driver -
		 * only its span in time grows when the bit rate dips. Size
		 * the lead from the block's bytes and the rate in hand (the
		 * pcr span of what is buffered over its bytes), not from a
		 * time gap that shrinks in bytes when the rate drops. 1.75x
		 * plus a 100 ms floor leaves room for a dip, capped so an
		 * unlucky measure cannot stretch the zap. */
		u32 blk = pace_block_size();
		u64 span = (last - first) & TS_MASK;
		size_t bytes = n_last - n_first;

		if (blk && any && span && span < 90 * 1000 && bytes) {
			u64 ns = div_u64(div_u64(span * 100000, 9) * blk, bytes);

			lead = (int)div_u64(ns, NSEC_PER_MSEC);
		} else {
			lead = pc->gap_ms ? pc->gap_ms : PACE_LEAD_MAX;
		}
		lead = (lead + PACE_LEAD_PAD) * 7 / 4;
		pc->lead_ms = min(lead, PACE_LEAD_MAX);
	}
	pc->base_pcr = last;
	pc->base_ns = now + (u64)pc->lead_ms * NSEC_PER_MSEC;
	pc->based = true;
	return (unsigned int)div_u64((last - first) & TS_MASK, 90);
}

/* a block, as it comes, set against the schedule */
static void pace_check(struct pbpath *lv, u64 pcr, u64 now)
{
	struct pace *pc = &lv->pace;
	s64 slack = pace_due(pc, pcr) - (s64)now;

	/* the stream's clock jumped back: pace_out() starts anew there */
	if (slack >= (s64)PACE_SLACK_MS * NSEC_PER_MSEC ||
	    slack < -(s64)PACE_LEAD_MAX * NSEC_PER_MSEC)
		return;
	if (debug)
		pr_info("dmxcsa: demux%d: pace block %s %lld ms, lead %d ms\n",
			lv->node, slack < 0 ? "late" : "close",
			div_s64(slack < 0 ? -slack : slack, NSEC_PER_MSEC), pc->lead_ms);
	if (slack < 0) {
		st_pace_late++;
		drop_note(lv->node, DROP_PACE_LATE, 1, 0, (int)div_s64(-slack, NSEC_PER_MSEC),
			  pc->lead_ms);
	} else {
		st_pace_close++;
	}
}

/* a block's first pcr, against the one of the block before */
static void pace_span(struct pace *pc, u64 pcr)
{
	u64 d = (pcr - pc->blk_pcr) & TS_MASK;
	unsigned int ms;

	/* none before, or the stream's clock jumped */
	if (pc->blk_pcr && d && d < (u64)2 * PACE_LEAD_MAX * 90) {
		ms = (unsigned int)div_u64(d, 90);
		WRITE_ONCE(st_blk_span_sum, st_blk_span_sum + ms);
		WRITE_ONCE(st_blk_span_n, st_blk_span_n + 1);
		if (ms > st_blk_span_max)
			WRITE_ONCE(st_blk_span_max, ms);
	}
	pc->blk_pcr = pcr;
}

/* a piece of the stream for the pace; one more than PACE_BLOCK_GAP_MS after
 * the last starts a block */
static size_t pace_push(struct pbpath *lv, const u8 *b, size_t m, u64 now)
{
	struct pace *pc = &lv->pace;
	size_t i;

	if (!pc->blk_ns || now - pc->blk_ns > PACE_BLOCK_GAP_MS * NSEC_PER_MSEC) {
		if (pc->blk_ns) {
			pace_block[pace_blocks % PACE_BLOCKS] = pc->blk_bytes;
			if (++pace_blocks >= 2 * PACE_BLOCKS)
				pace_blocks -= PACE_BLOCKS;
		}
		pc->blk_bytes = 0;
		pc->blk_seen = false;
	}
	pc->blk_ns = now;
	pc->blk_bytes += m;
	for (i = 0; i + TS_LEN <= m; i += TS_LEN) {
		const u8 *p = b + i;
		u64 pcr;

		if (pc->based && !pc->blk_seen &&
		    (pc->pcrpid < 0 || (((p[1] & 0x1f) << 8) | p[2]) == pc->pcrpid) &&
		    ts_pcr(p, &pcr)) {
			pc->blk_seen = true;
			pace_check(lv, pcr, now);
			pace_span(pc, pcr);
		}
		if (pc->len + TS_LEN > PACE_MAX) {
			st_pace_drop++;
			return m - i;
		}
		memcpy(pc->buf + (pc->head + pc->len) % PACE_MAX, p, TS_LEN);
		pc->len += TS_LEN;
	}
	return 0;
}

/* what is due goes on to the decoder */
static void pace_out(struct dpath *dp, struct pbpath *lv)
{
	struct pace *pc = &lv->pace;
	u64 now = now_ns();
	size_t n = 0, j;
	int k, pcrpid = -1;

	/* the decoder's clock pid, each time: a fast channel change moves the
	 * decoder to the next service on the same path, and the pace starts
	 * anew on its pcr as after a zap */
	for (k = 0; k < MAX_DEC; k++)
		if (dec[k].f && dec[k].node == lv->node && dec[k].par.pes_type < 20 &&
		    dec[k].par.pes_type % 5 == 4)
			pcrpid = dec[k].par.pid;
	if (pcrpid >= 0 && pcrpid != pc->pcrpid) {
		if (pc->pcrpid >= 0) {
			if (debug)
				pr_info("dmxcsa: demux%d: pace on pcr pid %04X now, from %04X\n",
					lv->node, pcrpid, pc->pcrpid);
			pc->based = false;
			pc->seg_step = 0;
			pc->blk_pcr = 0;
		}
		pc->pcrpid = pcrpid;
	}
	while (n + TS_LEN <= pc->len && n < BUFSZ) {
		const u8 *p = pc->buf + (pc->head + n) % PACE_MAX;
		int pid = ((p[1] & 0x1f) << 8) | p[2];
		u64 pcr;
		s64 due;

		/* nothing goes out before the lead is measured: the second block
		 * is there, or none came for as long as the lead may be */
		if (!pc->based && !pc->gap_ms &&
		    now - pc->blk1_ns < (u64)PACE_LEAD_MAX * NSEC_PER_MSEC)
			break;

		if ((pc->pcrpid < 0 || pid == pc->pcrpid) && ts_pcr(p, &pcr)) {
			s64 d = pc->based ? (s64)((pcr - pc->last_pcr) & TS_MASK) : 0;

			if (d >= (1LL << 32))
				d -= 1LL << 33;
			/* the first, or the stream's clock jumped: anew from here */
			if (!pc->based || d < 0 || d > 90 * 1000) {
				unsigned int span;

				if (pc->based)
					st_pace_rebase++;
				span = pace_anchor(pc, n, now);
				/* the prebuffer: the schedule waits for it on top of the
				 * lead, so all but the lead is due at once and goes
				 * out in one go; not past most of the buffer */
				if (lv->prebuffer_ms) {
					if (span < (unsigned int)(lv->prebuffer_ms + pc->lead_ms) &&
					    pc->len < PACE_MAX / 4 * 3) {
						pc->based = false;
						break;
					}
					if (debug)
						pr_info("dmxcsa: demux%d: pace prebuffer %u ms in hand, lead %d ms\n",
							lv->node, span, pc->lead_ms);
					lv->prebuffer_ms = 0;
				}
			}
			pc->last_pcr = pcr;
			due = pace_due(pc, pcr);
			if (due > (s64)now)
				break;
			/* the packets up to the next pcr come evenly in between */
			pc->seg_step = 0;
			for (j = 1; n + (j + 1) * TS_LEN <= pc->len; j++) {
				const u8 *q = pc->buf + (pc->head + n + j * TS_LEN) % PACE_MAX;
				u64 pcr2, d2;

				if ((((q[1] & 0x1f) << 8) | q[2]) != pid || !ts_pcr(q, &pcr2))
					continue;
				d2 = (pcr2 - pcr) & TS_MASK;
				if (d2 && d2 < 90 * 1000)
					pc->seg_step = div_u64(div_u64(d2 * 100000, 9), j);
				break;
			}
			pc->seg_next = (u64)due + pc->seg_step;
		} else if (pc->seg_step) {
			if (pc->seg_next > now)
				break;
			pc->seg_next += pc->seg_step;
		}
		n += TS_LEN;
	}
	while (n) {
		size_t run = min(n, PACE_MAX - pc->head);

		feed(dp, (const char *)pc->buf + pc->head, run);
		pc->head = (pc->head + run) % PACE_MAX;
		pc->len -= run;
		n -= run;
	}
}

/* the video decoders are in a mosaic, as the driver tells; asked at most
 * every 20 ms */
static bool decodermode_mosaic(void)
{
	static unsigned long next;
	static bool mosaic;
	struct file *f;
	char b[16] = "";
	ssize_t n;

	if (next && time_before(jiffies, next))
		return mosaic;
	next = jiffies + max(1UL, msecs_to_jiffies(20));
	f = filp_open("/proc/stb/video/decodermode", O_RDONLY, 0);
	if (IS_ERR(f))
		return mosaic = false;
	n = kread(f, b, sizeof(b) - 1);
	filp_close(f, NULL);
	mosaic = n >= 6 && !strncmp(b, "mosaic", 6);
	return mosaic;
}

/*
 * A window of a mosaic started on its tuner while the playpump fed others
 * took the Broadcom driver down - also with the writes held, as the pump plays
 * out what it has. While a mosaic is being started, no dvr is written: until
 * all four windows play and none runs on the scrambled packets of its tuner
 * any more. A mosaic whose pictures take no decoder filter of ours - the
 * windows fed by userspace from the readers, only the sound on a decoder - has
 * nothing to wait for: held, its sound got nothing. Under the lock.
 */
#define MOSAIC_WINDOWS	4
/* no window started for this long: the ones missing do not come */
#define MOSAIC_QUIET_MS	4000

static bool mosaic_starting(void)
{
	unsigned long flags;
	int i, t, playing = 0;
	bool live = false, pictures = false;

	for (i = 0; i < MAX_DEC && !live; i++) {
		if (!dec[i].f || dec[i].gone || dec[i].par.pes_type >= 20 || !dec_ours(&dec[i]))
			continue;
		t = dec[i].par.pes_type;
		pictures |= t % 5 == 1;
		live = dec[i].running && !dec[i].sh && (t % 5 == 1 || t % 5 == 4);
	}
	if (!pictures && !live)
		return false;
	spin_lock_irqsave(&avlock, flags);
	for (i = 0; i < nav; i++)
		if (av[i].video && av[i].playing)
			playing++;
	spin_unlock_irqrestore(&avlock, flags);
	if (!((live || playing < MOSAIC_WINDOWS) && decodermode_mosaic()))
		return false;
	if (time_before(jiffies, READ_ONCE(mosaic_jif) + msecs_to_jiffies(MOSAIC_QUIET_MS)))
		return true;
	st_mosaic_quiet++;
	return false;
}

/* as much as goes on to the decoder in one piece at most */
#define GATHER_MAX	(64 * TS_LEN)

/*
 * The bitslice descrambler works on a batch of packets at a time and costs
 * about the same for a few as for a full one, and every dvr write goes through
 * the driver's demux. So what has come due waits until there is enough of it
 * to fill the batches - or, on a thin stream, until it has waited this long.
 *
 * HiSilicon and Amlogic decoders take large pieces. Elsewhere - Broadcom - the
 * sizes are enigma2's SoftCSA ones: 32 KB, and 4 KB while the sound is MPEG,
 * whose decoders there have tiny buffers and run dry on large, rare writes. So
 * does the one that passes AC3 through on the ARM drivers that hide their names:
 * it keeps two frames or less in hand and skips one each time they are used up.
 * There full batches are opened ahead of their time, see live_early(), and 4 KB
 * go out where that cannot be.
 *
 * Not while the pace runs: it spreads its writes out in small pieces anyway,
 * and the rest of a block kept back for the least would come out as a late
 * block of its own.
 */
#ifndef DMXCSA_FEED_WAIT_MS
#define DMXCSA_FEED_WAIT_MS	100
#endif
/* what goes out in one round of the worker at most, in ms of its time */
#define OUT_BUDGET_MS	20
#define FEED_MIN_SMALL	(4 * 1024)
#ifndef DMXCSA_FEED_BIG
#define FEED_MIN	(32 * 1024)
#define BYPASS_MPEG	1	/* enigma2's AUDIO_SET_BYPASS_MODE for MPEG audio */

/* the sound decoder of the path's own decoder plays MPEG audio */
static bool audio_mpeg(void)
{
	unsigned long flags;
	bool mpeg = false;
	int i;

	spin_lock_irqsave(&avlock, flags);
	for (i = 0; i < nav; i++)
		if (!av[i].video && av[i].id == 0 && av[i].have_type)
			mpeg = av[i].type == BYPASS_MPEG;
	spin_unlock_irqrestore(&avlock, flags);
	return mpeg;
}
#endif

/* steady: in small pieces whatever the sound, see the feed_steady switch */
static size_t feed_min(bool steady)
{
	if (steady)
		return FEED_MIN_SMALL;
#ifdef DMXCSA_FEED_BIG
	return BUFSZ;
#else
	return audio_mpeg() ? FEED_MIN_SMALL : FEED_MIN;
#endif
}

/*
 * On a chip with big and little cores the bitslice runs much faster on a big
 * one - on the DreamOne a Cortex-A73 needs half the time of an A53 for a
 * batch, and left to itself the scheduler puts the workers on the little ones.
 * The little cores are known by their part numbers; where a chip has both, the
 * workers keep to the others.
 */
static cpumask_t big_cpus;

#if defined(CONFIG_ARM) || defined(CONFIG_ARM64)
static void midr_fn(void *arg)
{
	*(u32 *)arg = read_cpuid_id();
}

static bool little_core(u32 midr)
{
	u32 part = (midr >> 4) & 0xfff;

	/* Arm Ltd: Cortex-A7, A35, A53, A55 */
	return (midr >> 24) == 0x41 &&
	       (part == 0xc07 || part == 0xd04 || part == 0xd03 || part == 0xd05);
}

static void find_big_cpus(void)
{
	int cpu;
	u32 midr;

	cpumask_clear(&big_cpus);
	for_each_online_cpu(cpu) {
		if (smp_call_function_single(cpu, midr_fn, &midr, 1))
			return;
		if (!little_core(midr))
			cpumask_set_cpu(cpu, &big_cpus);
	}
	/* all of a kind: the scheduler knows best */
	if (cpumask_equal(&big_cpus, cpu_online_mask))
		cpumask_clear(&big_cpus);
}
#else
static void find_big_cpus(void)
{
	cpumask_clear(&big_cpus);
}
#endif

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
#define LOOK_AHEAD_MS	1000		/* the parity has to have changed by then */
#define WAIT_TELL_MS	20		/* shorter: only looked ahead, not waited */
#define SKIP_MIN_MS	100		/* not worth a jump in the stream */
#define SOUND_GAP_MS	500		/* a player's sound, after a wait */

/* what this path carries is played right away, by the decoder or by userspace */
static bool path_plays(struct pbpath *p, const u8 *data, size_t len)
{
	u16 first = 0;
	size_t i;

	if (p->decoder)
		return true;
	for (i = 0; !p->wait.file && i + TS_LEN <= len; i += TS_LEN) {
		u16 pid = ((data[i + 1] & 0x1f) << 8) | data[i + 2];

		if (data[i] != 0x47)
			continue;
		if (!pid)
			p->wait.file = true;
		/* two scrambled pids with a payload */
		if (!(data[i + 3] & 0x80) || !(data[i + 3] & 0x10))
			continue;
		if (first && pid != first)
			p->wait.file = true;
		first = pid;
	}
	return !p->wait.file;
}

static void wait_over(struct pbpath *p, const char *why)
{
	struct pbwait *w = &p->wait;
	int ms = (int)div_u64(now_ns() - w->since, NSEC_PER_MSEC);

	w->on = false;
	hold_kick(p, 0);
	if (!w->file)
		p->line.held_ms = 0;
	if (ms < WAIT_TELL_MS)
		return;
	st_waits[p->decoder]++;
	st_wait_ms[p->decoder] = max(st_wait_ms[p->decoder], ms);
	if (debug)
		say("demux%d: %s waited %d ms for its cw: %s", p->node,
		    p->decoder ? "decoder" : "reader", ms, why);
}

/* what was held back too long to be played is left out */
static void wait_skip(struct pbpath *p)
{
	size_t n = p->wait.len + line_skip(&p->line, now_ns(), nd[p->node].ms);

	p->wait.len = 0;
	if (debug)
		say("demux%d: %s goes on %zu KB further ahead", p->node,
		    p->decoder ? "decoder" : "reader", n >> 10);
}

/* look through what is held back and what follows it: true where the word in
 * force opens it */
static bool wait_look(struct pbpath *p, struct engine *e, int ahead_ms, bool *stray)
{
	struct pbwait *w = &p->wait;
	u8 pkt[TS_LEN];
	size_t n;
	u64 at;

	if (!w->looked) {
		w->looked = true;
		memset(&w->look, 0, sizeof(w->look));
		line_look_start(&p->line, &w->cur);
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

/* The word a path that plays waited for came: true when nothing goes out yet. */
static bool wait_came(struct pbpath *p, u64 due)
{
	struct pbwait *w = &p->wait;
	struct engine *e = p->eng[w->slot];
	bool behind = now_ns() - due > (u64)SKIP_MIN_MS * NSEC_PER_MSEC, stray = false;
	int parity;
	u64 word = e ? engine_waited(e, &parity) : 0;
	u8 cw[8];

	if (!word) {
		/* another service, or none */
		if (behind)
			wait_skip(p);
		return behind;
	}
	w->looked = false;
	if (wait_look(p, e, LOOK_AHEAD_MS, &stray)) {
		if (word > due) {
			int late = (int)div_u64(word - due, NSEC_PER_MSEC);

			engine_cw(e, parity, cw);
			engine_lead_late(e, parity, late);
			node_late(p->node, late, parity, cw);
		}
		if (!p->decoder && now_ns() - w->since > (u64)SKIP_MIN_MS * NSEC_PER_MSEC) {
			/* userspace went on playing until it ran dry: only a gap in
			 * the sound makes it take up the clock again */
			w->len = 0;
			line_skip(&p->line, w->ns + (u64)SOUND_GAP_MS * NSEC_PER_MSEC, 0);
			return true;
		}
		return now_ns() - w->ns < (u64)nd[p->node].ms * NSEC_PER_MSEC;
	}
	/* it does not open the period, or nothing in hand can tell */
	if (w->look.misses < 2 || !behind)
		return false;
	engine_skip(e, due);
	wait_skip(p);
	return true;
}

/*
 * How much of what is due may go out. kept: it lies in the path's buffer, what
 * may not go out is kept back there first and then waited for. Under the lock,
 * a decoder's under its rd_lock as well.
 */
static size_t path_gate(struct pbpath *p, const u8 *data, size_t len, u64 arrived_ns, bool kept)
{
	u64 due = arrived_ns + (u64)nd[p->node].ms * NSEC_PER_MSEC;
	struct pbwait *w = &p->wait;
	int i, who = -1, ahead = LOOK_AHEAD_MS;
	bool stray = false, plays;
	size_t ok = len, n;

	/* with the delay switched off a late word costs its period */
	if (!nd[p->node].automatic)
		return len;
	plays = path_plays(p, data, len);
	for (i = 0; i < MAX_SLOTS; i++) {
		if (!p->eng[i] || slot_dmx(&slots[i]) != p->node)
			continue;
		n = engine_gate(p->eng[i], data, len, due);
		if (n < ok) {
			ok = n;
			who = i;
		}
	}
	if (ok) {
		if (w->on) {
			wait_over(p, "it came");
			if (plays && wait_came(p, due))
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
		p->line.held_ms = MAX_DELAY_MS;
	}
	/* what plays is not held up to tell stray packets: what the delay has in
	 * hand has to do */
	if (plays)
		ahead = clamp(nd[p->node].ms, AUTO_START_MS, LOOK_AHEAD_MS);
	if (wait_look(p, p->eng[who], ahead, &stray)) {
		engine_pass(p->eng[who], 0);
		wait_over(p, "the one in force goes on");
		return len;
	}
	if (stray) {
		engine_pass(p->eng[who], due);
		wait_over(p, "stray packets, not a new period");
		return len;
	}
	if (w->look.done)
		hold_arm(p);
	if (now_ns() - arrived_ns < (u64)MAX_DELAY_MS * NSEC_PER_MSEC)
		return 0;
	wait_over(p, "it did not come");
	if (plays && now_ns() - due > (u64)SKIP_MIN_MS * NSEC_PER_MSEC) {
		engine_skip(p->eng[who], due);
		wait_skip(p);
		return 0;
	}
	engine_pass(p->eng[who], 0);
	return len;
}

/* the rest of what was taken off the line, from ok on, is kept back; false
 * without the memory for it */
static bool path_keep(struct pbpath *p, const u8 *data, size_t ok, size_t len)
{
	struct pbwait *w = &p->wait;

	if (!w->buf)
		w->buf = vmalloc(p->decoder ? BUFSZ : RBUFSZ);
	if (!w->buf)
		return false;
	memcpy(w->buf, data + ok, len - ok);
	w->off = 0;
	w->ns = p->line.out_ns;
	w->end_ns = p->line.out_end_ns;
	WRITE_ONCE(w->len, len - ok);
	return true;
}

/*
 * Small pieces at an even pace and full batches for the descrambler at once:
 * what waits out the delay is opened while it waits, a batch at a time, and goes
 * out piece by piece as it comes due. Only as long as the word in force opens
 * the stream. A word that is not there yet has until then to come, and only then
 * is it late.
 */
#define EARLY_BATCH	(128 * TS_LEN)
#define EARLY_LAST_MS	20		/* opened this long before it is due, full or not */
#define OUT_PIECE	(16 * TS_LEN)

/* how far ahead of its time, 0 = not */
static int live_early(const struct pbpath *live)
{
	int i, ms = min(nd[live->node].ms, AUTO_START_MS);
	bool open = false;

	if (!live->steady || live->pace.buf || live->prebuffer_ms || live->wait.on ||
	    ms <= EARLY_LAST_MS)
		return 0;
	for (i = 0; i < MAX_SLOTS; i++) {
		if (!live->eng[i] || !slots[i].used || slot_dmx(&slots[i]) != live->node ||
		    slots[i].algo != ALGO_CSA_ALT)
			continue;
		if (!engine_open(live->eng[i]))
			return 0;
		open = true;
	}
	return open ? ms : 0;
}

/* when the part up to n of len bytes had arrived */
static u64 part_ns(u64 from, u64 to, size_t n, size_t len)
{
	return to > from && len ? from + div_u64((to - from) * n, len) : from;
}

static void out_push(struct pbpath *live, const u8 *b, size_t len)
{
	size_t n, m;

	for (n = 0; n < len; n += m) {
		m = min_t(size_t, len - n, OUT_PIECE);
		if (!line_push(&live->out, b + n, m,
			       part_ns(live->took_ns, live->took_end_ns, n, len),
			       nd[live->node].ms))
			drop_note(live->node, DROP_LINE_FULL, 1, m,
				  line_used(&live->out) >> 10, live->out.size >> 10);
	}
}

/* to the decoder with what has come due; a pace that took over finds it empty */
static void out_due(struct dpath *dp, struct pbpath *live)
{
	int ms = live->pace.buf ? 0 : nd[live->node].ms;
	size_t m;

	while ((m = line_take(&live->out, (u8 *)dp->obuf, BUFSZ, now_ns(), ms)))
		feed(dp, dp->obuf, m);
}

/* What goes on to the decoder next, into buf. Under the lock and rd_lock. */
static size_t live_take(struct pbpath *live, u8 *buf)
{
	struct pbwait *w = &live->wait;
	int early = live_early(live), ms = nd[live->node].ms;
	size_t m, ok;

	if (w->len) {
		bool due = now_ns() - w->ns >= (u64)ms * NSEC_PER_MSEC;

		if (!due && !early)
			return 0;
		m = path_gate(live, w->buf + w->off, w->len, w->ns, due);
		if (m) {
			memcpy(buf, w->buf + w->off, m);
			live->took_ns = w->ns;
			live->took_end_ns = part_ns(w->ns, w->end_ns, m, w->len);
			if (live->steady)
				w->ns = live->took_end_ns;
			w->off += m;
			WRITE_ONCE(w->len, w->len - m);
			return m;
		}
		/* still held, unless it was left out */
		if (w->len)
			return 0;
		ms = nd[live->node].ms;
		early = live_early(live);
	}
	/* the prebuffer: nothing goes before the first packets are that much
	 * older than the delay, then all that is due; behind the pace it is the
	 * pace's to hold, see pace_out() */
	if (live->prebuffer_ms && !live->pace.buf &&
	    line_ready(&live->line, now_ns(), nd[live->node].ms + live->prebuffer_ms, 1, 0))
		live->prebuffer_ms = 0;
	if (live->prebuffer_ms && !live->pace.buf)
		return 0;
	if (early ? !line_ready(&live->line, now_ns(), ms - early, EARLY_BATCH,
				early - EARLY_LAST_MS) :
		    !line_ready(&live->line, now_ns(), ms,
				live->pace.buf ? 1 : feed_min(live->steady),
				live->pace.buf ? 0 : DMXCSA_FEED_WAIT_MS))
		return 0;
	m = line_take(&live->line, buf, early ? EARLY_BATCH : BUFSZ, now_ns(), ms - early);
	live->took_ns = live->line.out_ns;
	live->took_end_ns = live->line.out_end_ns;
	ok = m ? path_gate(live, buf, m, live->line.out_ns, false) : 0;
	if (ok == m || !path_keep(live, buf, ok, m))
		return m;
	if (live->steady) {
		live->took_end_ns = part_ns(live->took_ns, live->took_end_ns, ok, m);
		w->ns = live->took_end_ns;
	}
	/* all of it kept: looked into at once, it may go out after all */
	return ok ? ok : live_take(live, buf);
}

/*
 * One read of the tap, the time it went unread before and the read itself
 * measured: what kept us away, and what the driver kept us in. What came goes
 * into the delay line, stamped now. Under rd_lock, or by the worker alone.
 */
static ssize_t tap_read(struct dpath *dp, struct pbpath *live, char *buf)
{
	u64 start = now_ns(), end;
	unsigned int away = 0, took;
	size_t have = dp->carry_n, rest;
	ssize_t n;

	if (dp->read_ns)
		away = (unsigned int)div_u64(start - dp->read_ns, NSEC_PER_MSEC);
	/* the packet the last read broke off goes first, the read completes it */
	memcpy(buf, dp->carry, have);
	n = dp->nx ? nx_read(dp->nx, buf + have, BUFSZ - have) :
		     kread(dp->tap, buf + have, BUFSZ - have);
	end = now_ns();
	cost_ns[COST_READ] += end - start;
	took = (unsigned int)div_u64(end - start, NSEC_PER_MSEC);
	dp->read_ns = end;

	if (away > st_read_pause_ms)
		WRITE_ONCE(st_read_pause_ms, away);
	if (took > st_read_slow_ms)
		WRITE_ONCE(st_read_slow_ms, took);
	if (away >= READ_PAUSE_TELL_MS)
		pr_info_ratelimited("dmxcsa: demux%d: tap unread for %u ms\n", dp->node, away);
	if (took >= READ_SLOW_TELL_MS)
		pr_info_ratelimited("dmxcsa: demux%d: a read of the tap took %u ms\n", dp->node, took);

	/* a full read leaves more behind; the run of them ends where the tap
	 * ran empty */
	if (n > 0)
		dp->waiting += n;
	if (n < (ssize_t)(BUFSZ - have)) {
		if (dp->waiting > st_read_waiting)
			WRITE_ONCE(st_read_waiting, dp->waiting);
		dp->waiting = 0;
	}

	if (n == -EOVERFLOW) {
		st_tap_ovf++;
		drop_note(dp->node, DROP_TAP_OVF, 1, 0, 0, 0);
		/* the driver threw its buffer away, the piece kept has no rest */
		dp->carry_n = 0;
	}
	if (n <= 0)
		return n;
	/* the path's first two blocks as they come from the driver give the
	 * pace its lead, see pace_anchor() */
	if (live && live->delayed && !READ_ONCE(live->pace.gap_ms)) {
		if (!live->pace.blk1_ns)
			WRITE_ONCE(live->pace.blk1_ns, end);
		else if (end - dp->got_ns > (u64)PACE_BLOCK_GAP_MS * NSEC_PER_MSEC)
			WRITE_ONCE(live->pace.gap_ms,
				   max_t(int, (int)div_u64(end - live->pace.blk1_ns, NSEC_PER_MSEC), 1));
	}
	dp->got_ns = end;
	WRITE_ONCE(dp->tap_heard, true);
	st_reads++;
	st_bytes += n;
	/* the driver does not hand the tap over in whole packets: a read can
	 * end inside one; that piece waits for the next read, so the packets
	 * stay in step */
	n += have;
	rest = n % TS_LEN;
	if (rest)
		st_tap_split++;
	memcpy(dp->carry, buf + n - rest, rest);
	dp->carry_n = rest;
	n -= rest;
	if (!n)
		return 0;
	tap_check(dp, (u8 *)buf, n);
	/* a recpump of our own hands over evenly, see nexus_tap.c */
	if (live && live->watch.on && !dp->nx)
		tap_watch(live);
	if (live && live->delayed &&
	    !line_push(&live->line, buf, n, end, nd[dp->node].ms + live->prebuffer_ms +
		       (READ_ONCE(live->wait.len) ? MAX_DELAY_MS : 0)))
		drop_note(dp->node, DROP_LINE_FULL, 1, n, line_used(&live->line) >> 10,
			  live->line.size >> 10);
	cost_ns[COST_CHECK] += now_ns() - end;
	return n;
}

/* the reader has the tap: there is one, and a line to read into */
static bool read_apart(const struct dpath *dp)
{
	return reader[dp->idx] && dp->live && dp->live->delayed;
}

/* full reads back to back at most, then the cpu goes round once */
#define READ_RUN_MAX	32

/* a short sleep that counts as one, not as waiting for a device: usleep_range()
 * would put the reader into the load average for good */
static void reader_nap(unsigned int min_us, unsigned int max_us)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 28)
	ktime_t t = ktime_set(0, min_us * NSEC_PER_USEC);

	set_current_state(TASK_INTERRUPTIBLE);
	schedule_hrtimeout_range(&t, (u64)(max_us - min_us) * NSEC_PER_USEC, HRTIMER_MODE_REL);
#else
	/* no hrtimer sleep yet: a tick at least */
	schedule_timeout_interruptible(usecs_to_jiffies(min_us) ?: 1);
#endif
}

/*
 * The tap's own thread. Descrambling and the decoder's writes take their time,
 * and a worker that read the tap in between left it unread for more than a
 * second on a slow cpu - long enough for the driver to run it over, a gap in
 * the picture. The reader does nothing but read: it takes no lock but its
 * path's rd_lock, so neither the module lock nor a decoder that waits holds it
 * up, and what it reads is stamped when it came. It runs ahead of everything
 * else on the cpu, see reader_prio().
 */
static int reader_fn(void *arg)
{
	struct dpath *dp = arg;
	unsigned int run = 0;

#ifndef HAVE_SET_FS
	kthread_use_mm(umm);
#endif
	while (!kthread_should_stop()) {
		ssize_t n = -ENODEV;

		mutex_lock(&dp->rd_lock);
		if (tap_up(dp) && read_apart(dp))
			n = tap_read(dp, dp->live, dp->rdbuf);
		mutex_unlock(&dp->rd_lock);

		if (n == BUFSZ && ++run < READ_RUN_MAX) {
			cond_resched();
			continue;
		}
		run = 0;
		if (n == -EOVERFLOW || n == BUFSZ)
			reader_nap(200, 500);
		else if (n == -ENODEV)
			schedule_timeout_interruptible(HZ / 20);	/* woken by tap_sync() */
		else if (n >= 0 || n == -EAGAIN || n == -EWOULDBLOCK)
			reader_nap(2000, 4000);
		else
			msleep_interruptible(20);
	}
#ifndef HAVE_SET_FS
	kthread_unuse_mm(umm);
#endif
	return 0;
}

/* the lowest real-time priority: above every ordinary thread, the descrambling
 * included, below the drivers' own */
static void reader_prio(struct task_struct *t)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 9, 0)
	sched_set_fifo_low(t);
#else
	struct sched_param sp = { .sched_priority = 1 };

	sched_setscheduler(t, SCHED_FIFO, &sp);
#endif
}

/*
 * One worker per path. Each takes its path down when its node no longer
 * wants it, and any of them sets up a spare path for a node that wants one.
 * The first also does what goes on with no path at all: the status file, the
 * events, the held words.
 */
static void tap_look_into(struct dpath *dp);
static void ahead_take(struct dpath *dp);

static int worker_fn(void *arg)
{
	struct dpath *dp = arg, *spare;
	size_t gathered = 0;
	u64 skipped, start;
	bool held = false, hold, busy = false;

#ifndef HAVE_SET_FS
	kthread_use_mm(umm);
#endif
	while (!kthread_should_stop()) {
		struct pbpath *live;
		ssize_t n = -EAGAIN;
		int node, want;

		mutex_lock(&lock);
		node = dp->node;
		if (READ_ONCE(dp->lost) && node >= 0)
			tap_readd(dp);
		if (READ_ONCE(dp->tap_again)) {
			WRITE_ONCE(dp->tap_again, false);
			/* also a tap closed while a reader had all its pids */
			if (node >= 0) {
				dp->tap_n = 0;
				tap_sync(dp);
				st_tap_again++;
			}
		}
#ifdef DMXCSA_NEUTRINO
		/* after the dvr's release, which may come later */
		if (owner_due && !time_before(jiffies, owner_jif))
			owner_back();
		/* a zap on the node keeps its filters: they go only when the
		 * service leaves the node, so at once */
		if (node >= 0 && xout_alone(dp))
			dp->regroup = true;
#endif
		if (node >= 0 && (!node_wanted(node) || dp->shadow_lost || dp->stale || dp->regroup)) {
			want = node_wanted(node) ? node : -1;
			/* not again at once, should no free node be left */
			if (dp->shadow_lost) {
				say("demux%d was taken by its owner, the shadow moves", dp->sh);
				dp->retry_jif = jiffies + HZ / 5;
			} else if (dp->regroup) {
				say("demux%d: its first decoder left, the next takes its shadow", node);
			} else if (dp->stale) {
				say("demux%d: a word opens again after a dark period, the decoder starts over",
				    node);
				/* where the kernel has no __fput_sync, files this
				 * thread closes go later, through the delayed fput: the
				 * old dvr's release would hang its demux back on the
				 * tuner after the new one is open, and some drivers then
				 * refuse every write */
				dp->retry_jif = jiffies + HZ / 5;
			}
			dp->shadow_lost = false;
			dp->stale = false;
			dp->regroup = false;
			/* the same service goes on: its numbers and delay stay;
			 * not after a zap, where the next comes on the same node */
			if (want >= 0)
				zap_keep_until = jiffies + 2 * HZ;
			path_down(dp);
			fcc_kick();
			if (want >= 0)
				path_up(dp, want, NULL);
		}
		want = node_unserved();
		if (want >= 0) {
			spare = dp->node < 0 && !time_before(jiffies, dp->retry_jif) ?
				dp : path_spare();
			if (spare)
				path_up(spare, want, NULL);
		}

		if (dp->ahead && (READ_ONCE(dp->ahead_go) || time_after(jiffies, dp->ahead_until)))
			ahead_take(dp);

		/* the pace starts anew after the wait, as after a zap */
		hold = mosaic_starting();
		if (held && !hold) {
			st_mosaic_held++;
			if (dp->live)
				dp->live->pace.based = false;
		}
		held = hold;

		live = dp->live;
		busy = false;
		if (live && READ_ONCE(live->pace_due)) {
			WRITE_ONCE(live->pace_due, false);
			if (live->delayed && !live->pace.buf && pace_on)
				pace_init(live);
		}
		/* without a reader of its own, or without a line, the worker
		 * reads the tap itself */
		if (tap_up(dp) && !read_apart(dp)) {
			mutex_lock(&dp->rd_lock);
			n = tap_read(dp, live, dp->buf);
			mutex_unlock(&dp->rd_lock);
			if (n > 0 && live && live->delayed) {
				gathered += n;
			} else if (n > 0) {
				if (live)
					path_run(live, (u8 *)dp->buf, n);
				if (dp->dvr && !hold)
					feed(dp, dp->buf, n);
			}
		}
		/* what has come due goes out; feed() may drop the lock while the
		 * decoder takes it, but only this thread ever takes the path down.
		 * The demux hands over a few packets per read: they go on together
		 * once it has no more, not each read on its own. */
		if (n > 0 && gathered < GATHER_MAX)
			goto unlock;
		gathered = 0;
		if (RAISE_SETS_CLOCK && live && live->clock_owed_ms)
			clock_back(dp, live);
		/* the reader's drops are its own to tell */
		skipped = live && live->delayed ? live->line.skips : 0;
		start = now_ns();
		while (live && live->delayed && dp->dvr && !hold) {
			size_t m = 0;

			/* the module lock is not held for long, nor the cpu: the
			 * rest goes out on the next round */
			if (now_ns() - start > (u64)OUT_BUDGET_MS * NSEC_PER_MSEC) {
				busy = true;
				break;
			}
			if (live->steady && live->pace.buf)
				out_due(dp, live);
			u64 t = now_ns();

			mutex_lock(&dp->rd_lock);
			m = live_take(live, (u8 *)dp->obuf);
			mutex_unlock(&dp->rd_lock);
			cost_ns[COST_TAKE] += now_ns() - t;
			if (!m)
				break;
			/* packets past a raise come that much later: the pace's
			 * schedule moves on by it, their stamps stay. A raise
			 * decided on these very packets has its gap still ahead
			 * of them */
			if (live->shift_pending) {
				if (live->pace.based)
					live->pace.base_ns += (u64)live->shift_pending * NSEC_PER_MSEC;
				if (debug)
					say("demux%d: pace moved on by %d ms with the delay",
					    live->node, live->shift_pending);
				live->shift_pending = 0;
			}
			/* the prebuffer again, held as at the start; behind the
			 * pace by anchoring it anew */
			if (live->prebuffer_again) {
				live->prebuffer_again = false;
				live->prebuffer_ms = live->prebuffer_set;
				if (live->pace.buf)
					live->pace.based = false;
				if (debug)
					say("demux%d: prebuffer of %d ms laid in again with the raise",
					    live->node, live->prebuffer_set);
			}
			path_run(live, (u8 *)dp->obuf, m);
			if (live->steady && !live->pace.buf) {
				out_push(live, (u8 *)dp->obuf, m);
				out_due(dp, live);
			} else if (!live->pace.buf) {
				feed(dp, dp->obuf, m);
			} else {
				size_t lost = pace_push(live, (u8 *)dp->obuf, m, now_ns());

				if (lost)
					drop_note(live->node, DROP_PACE_FULL, 1, lost,
						  live->pace.lead_ms, 0);
				/* a block the tap handed over at once leaves the line
				 * at once: what has come due goes out between its
				 * pieces, not only once all of it is descrambled */
				if (live->pace.based)
					pace_out(dp, live);
			}
		}
		if (live && live->steady && dp->dvr && !hold)
			out_due(dp, live);
		/* taken past a head that had fallen behind for good */
		if (live && live->delayed && live->line.skips > skipped)
			drop_note(live->node, DROP_LINE_SKIP, live->line.skips - skipped, 0, 0, 0);
		if (!dp->idx)
			pts_sample();
unlock:
		if (dp->live && dp->live->pace.buf && dp->dvr && !hold)
			pace_out(dp, dp->live);
		node = dp->node;
		mutex_unlock(&lock);
		tap_look_into(dp);
		if (!dp->idx) {
			active_tell();
			shadows_tell();
			cwlog_tell();
			event_tell();
			hold_tell();
		}
		/* reading on back to back is no sleep either, nor a round that
		 * ran out of its time */
		cond_resched();

		/* a spare path waits to be woken; the first keeps the pace */
		if (node < 0 && dp->idx)
			schedule_timeout_interruptible(HZ / 10);
		else if (busy)
			;
		else if (n == -EAGAIN || n == -EWOULDBLOCK || n == 0)
			msleep_interruptible(5);
		else if (n < 0)
			msleep_interruptible(50);
	}

	mutex_lock(&lock);
	path_down(dp);
	mutex_unlock(&lock);
#ifndef HAVE_SET_FS
	kthread_unuse_mm(umm);
#endif
	return 0;
}

/*
 * A tap the driver took the usual way and then never fed: on a protek4kx2 it
 * stayed silent while the service played, where a recording's gets the
 * stream. A tap set up the way a recording sets its own up, on the service's
 * picture pid, tells such a driver from a pid that is dark: it is taken over
 * only once that tap brought the pid.
 */
#define TAP_SILENT_MS	1500
#define PROBE_WAIT_MS	1000
#define PROBE_BUF	(8 * 188)

/* the pid the probe asks for: the picture, else the first one tapped */
static int probe_pid(struct dpath *dp, int node)
{
	int i, pid = -1;

	mutex_lock(&lock);
	for (i = 0; i < MAX_DEC && pid < 0; i++)
		if (dec[i].f && dec[i].node == node && dec[i].par.pes_type == 1)
			pid = dec[i].par.pid;
	if (pid < 0 && dp->tap_n)
		pid = dp->tap_pid[0];
	mutex_unlock(&lock);
	return pid;
}

/* not under the lock: it waits */
static bool recording_brings(int node, u16 pid)
{
	struct dmx_pes_filter_params p;
	struct file *f;
	ssize_t n;
	bool got = false;
	u8 *b;
	int i, j;

	b = kmalloc(PROBE_BUF, GFP_KERNEL);
	if (!b)
		return false;
	f = open_dev("demux", node, O_RDONLY | O_NONBLOCK);
	if (!f) {
		kfree(b);
		return false;
	}
	dmx_call(f, DMX_SET_BUFFER_SIZE, (void *)(unsigned long)TAP_RECORDING);
	memset(&p, 0, sizeof(p));
	p.pid = 0;
	p.input = DMX_IN_FRONTEND;
	p.output = DMX_OUT_TSDEMUX_TAP;
	p.pes_type = DMX_PES_OTHER;
	if (!dmx_call(f, DMX_SET_PES_FILTER, &p) && !dmx_call(f, DMX_START, NULL) &&
	    !dmx_call(f, DMX_ADD_PID, &pid))
		for (i = 0; i < PROBE_WAIT_MS / 20 && !got; i++) {
			n = kread(f, b, PROBE_BUF);
			for (j = 0; j + 188 <= n && !got; j += 188)
				got = b[j] == 0x47 && (((b[j + 1] & 0x1f) << 8) | b[j + 2]) == pid;
			if (n <= 0)
				msleep(20);
		}
	dmx_call(f, DMX_STOP, NULL);
	own_close(f);
	kfree(b);
	return got;
}

/* set by hand, no silent tap is looked into any more */
static bool silent_done;

static bool tap_silent(struct dpath *dp)
{
	return dp->tap && !silent_done && !dp->tap_rec && !dp->tap_probed &&
	       !READ_ONCE(dp->tap_heard) &&
	       time_after(jiffies, dp->tap_jif + msecs_to_jiffies(TAP_SILENT_MS));
}

/* by the path's worker, not under the lock */
static void tap_look_into(struct dpath *dp)
{
	unsigned long jif = dp->tap_jif;
	int node = dp->node, pid;
	bool brings;

	if (node < 0 || !tap_silent(dp))
		return;
	dp->tap_probed = true;
	pid = probe_pid(dp, node);
	if (pid < 0)
		return;
	brings = recording_brings(node, pid);

	mutex_lock(&lock);
	/* still the same tap, and still nothing from it */
	if (dp->node == node && dp->tap && dp->tap_jif == jif && !READ_ONCE(dp->tap_heard)) {
		if (brings) {
			say("tap on demux%d brought nothing for %d ms, a recording's gets pid %04X: taken as a recording takes it",
			    node, TAP_SILENT_MS, pid);
			st_tap_silent++;
			tap_as_recording = true;
			tap_why = "demux stayed silent";
			tap_close(dp);
			tap_sync(dp);
		} else {
			say("tap on demux%d brought nothing for %d ms, a recording's no pid %04X either: left as it is",
			    node, TAP_SILENT_MS, pid);
		}
	}
	mutex_unlock(&lock);
}

/* a running tap set up anew the way the switch now says; by own_task */
static void tap_redo(void *arg)
{
	struct dpath *dp = arg;

	if (!dp->tap)
		return;
	tap_close(dp);
	tap_sync(dp);
}

/* set by hand, the tap stays the way it is told: no silent one is looked into */
static int tap_recording_set(const char *val, const struct kernel_param *kp)
{
	bool v;
	int i, n;

	if (kstrtoint(val, 0, &n) || n < 0 || n > 1)
		return -EINVAL;
	v = n;
	mutex_lock(&lock);
	silent_done = true;
	if (v != tap_as_recording) {
		tap_as_recording = v;
		tap_why = "set by hand";
		for (i = 0; i < MAX_PATHS; i++)
			if (paths[i].tap)
				own_run(tap_redo, &paths[i]);
	}
	mutex_unlock(&lock);
	say("taps set up %s", v ? "the way a recording sets its own up" : "the usual way");
	return 0;
}

static int tap_recording_get(char *buf, const struct kernel_param *kp)
{
	return sprintf(buf, "%d\n", tap_as_recording);
}

static const struct kernel_param_ops tap_recording_ops = {
	.set = tap_recording_set,
	.get = tap_recording_get,
};
module_param_cb(tap_recording, &tap_recording_ops, NULL, 0644);
MODULE_PARM_DESC(tap_recording, "0/1");

/* ------------------------------------------------------ foreign readers */

static int rdr_node(const struct file *f)
{
	int i;

	for (i = 0; i < MAX_RDR; i++)
		if (rdr[i].f == f)
			return rdr[i].node;
	return -1;
}

/* a file is, or stops being, a transport stream tap. What it leaves behind
 * is freed here, under the lock - never while a raise walks the paths. */
static void rdr_track(struct file *f, bool is_tap)
{
	struct pbpath *gone = NULL;
	unsigned long flags;
	int i, free = -1;

	if (!is_tap && rdr_node(f) < 0)
		return;
	mutex_lock(&lock);
	spin_lock_irqsave(&rdrlock, flags);
	for (i = 0; i < MAX_RDR; i++) {
		if (rdr[i].f == f)
			break;
		if (!rdr[i].f && free < 0)
			free = i;
	}
	if (i < MAX_RDR) {
		if (!is_tap) {
			rdr[i].f = NULL;
			gone = rdr[i].p;
			rdr[i].p = NULL;
		}
	} else if (is_tap && free >= 0) {
		rdr[free].node = node_of(f);
		rdr[free].p = NULL;
		rdr[free].npid = 0;
		rdr[free].f = f;
	}
	spin_unlock_irqrestore(&rdrlock, flags);
	path_free(gone);
	mutex_unlock(&lock);
}

static int rdr_index(const struct file *f)
{
	int i;

	for (i = 0; i < MAX_RDR; i++)
		if (rdr[i].f == f)
			return i;
	return -1;
}

/*
 * Where the tap had to be set up the way a recording sets its own up, the
 * driver takes a pid into one such tap of a node only: a recording of the
 * service the decoder shows was refused its picture and sound. So while a
 * recording, a timeshift or a stream reads pids our decoder shows, the tap
 * leaves them to it, and what that reader is handed - still scrambled, before
 * its own delay - goes on into the decoder's line as well, as if the tap had
 * brought it. Under the lock.
 */
static u64 st_rd_fed;

static void rdr_feed(int r, int node, const u8 *b, size_t n)
{
	struct dpath *dp = tap_as_recording ? path_of(node) : NULL;
	struct pbpath *live = dp ? dp->live : NULL;
	size_t k, m = 0;

	if (!live || !live->delayed || !cbuf)
		return;
	for (k = 0; k + TS_LEN <= n; k += TS_LEN) {
		const u8 *q = b + k;
		u16 pid = ((q[1] & 0x1f) << 8) | q[2];
		int i;

		if (q[0] != 0x47 || rdr_reading(node, pid) != r)
			continue;
		for (i = 0; i < MAX_DEC; i++)
			if (dec[i].f && dec[i].sh && dec[i].node == node &&
			    dec[i].par.pid == pid)
				break;
		if (i == MAX_DEC)
			continue;
		memcpy(cbuf + m, q, TS_LEN);
		m += TS_LEN;
	}
	if (m) {
		bool in;

		mutex_lock(&dp->rd_lock);
		in = line_push(&live->line, cbuf, m, now_ns(), nd[node].ms + live->prebuffer_ms);
		mutex_unlock(&dp->rd_lock);
		if (!in)
			drop_note(node, DROP_LINE_FULL, 1, m, line_used(&live->line) >> 10,
				  live->line.size >> 10);
		st_rd_fed += m;
	}
}

/*
 * A recording reads the service's node and would get it scrambled - the
 * hardware cannot help and the node itself is not ours to feed. So what such
 * a reader is handed gets descrambled on its way out: in the reader's thread,
 * after the read.
 *
 * With a delay, what the read brought goes into the reader's line and what
 * has come due comes out instead - the same delay as the picture, so a late
 * word is in time for a recording as well. Once a reader has a path, all it
 * reads goes through it, so nothing overtakes anything.
 */
static ssize_t rdr_through(struct file *f, char __user *ubuf, size_t len,
			   ssize_t ret, bool *pending)
{
	struct pbpath *p = NULL;
	size_t off = 0, out = 0;
	u64 start;
	int i, node;

	*pending = false;
	node = rdr_node(f);
	if (node < 0)
		return ret;

	mutex_lock(&lock);
	i = rdr_index(f);
	if (i >= 0) {
		p = rdr[i].p;
		/* switched off: the reader gets what the driver hands it, a path
		 * it had goes as the decoder's does */
		if (p && !enabled) {
			unsigned long flags;

			spin_lock_irqsave(&rdrlock, flags);
			rdr[i].p = NULL;
			spin_unlock_irqrestore(&rdrlock, flags);
			path_free(p);
			p = NULL;
		} else if (!p && enabled && ret >= TS_LEN && node_has_alt(node)) {
			p = rdr[i].p = path_new(node, false);
		}
	}
	if (!p) {
		mutex_unlock(&lock);
		return ret;
	}

	if (!p->delayed) {
		while (ret > 0 && off + TS_LEN <= (size_t)ret) {
			size_t chunk = min_t(size_t, ret - off, RBUFSZ);

			chunk -= chunk % TS_LEN;
			if (copy_from_user(rbuf, ubuf + off, chunk))
				break;
			rdr_feed(i, node, rbuf, chunk);
			path_run(p, rbuf, chunk);
			if (copy_to_user(ubuf + off, rbuf, chunk))
				break;
			off += chunk;
		}
		st_rd_reads++;
		st_rd_bytes += off;
		mutex_unlock(&lock);
		return ret;
	}

	while (ret > 0 && off < (size_t)ret) {
		size_t chunk = min_t(size_t, ret - off, RBUFSZ);

		if (copy_from_user(rbuf, ubuf + off, chunk))
			break;
		rdr_feed(i, node, rbuf, chunk);
		line_push(&p->line, rbuf, chunk, now_ns(),
			  nd[node].ms + (p->wait.len ? MAX_DELAY_MS : 0));
		off += chunk;
	}

	/* the module lock is held throughout: a catching-up consumer must not
	 * drain its whole backlog under it, or a live worker on another path is
	 * starved and its line runs away. What is left goes out on the next
	 * read, same as the worker's OUT_BUDGET_MS round. */
	start = now_ns();
	while (out + TS_LEN <= len) {
		struct pbwait *w = &p->wait;
		u8 *b = rbuf;
		size_t m, ok;

		if (now_ns() - start > (u64)OUT_BUDGET_MS * NSEC_PER_MSEC)
			break;
		if (w->len) {
			/* kept back before: it goes first */
			if (now_ns() - w->ns < (u64)nd[node].ms * NSEC_PER_MSEC)
				break;
			b = w->buf + w->off;
			m = min(w->len, len - out);
			m -= m % TS_LEN;
			m = path_gate(p, b, m, w->ns, true);
			w->off += m;
			w->len -= m;
		} else {
			m = line_take(&p->line, rbuf, min_t(size_t, len - out, RBUFSZ),
				      now_ns(), nd[node].ms);
			ok = m ? path_gate(p, rbuf, m, p->line.out_ns, false) : 0;
			if (ok < m && path_keep(p, rbuf, ok, m)) {
				m = ok;
				if (!m)
					continue;
			}
		}
		if (!m)
			break;
		path_run(p, b, m);
		if (copy_to_user(ubuf + out, b, m))
			break;
		out += m;
	}
	st_rd_reads++;
	st_rd_bytes += out;
	*pending = !line_empty(&p->line) || p->wait.len;
	mutex_unlock(&lock);

	if (out)
		return out;
	/* taken in, nothing due yet: as if the read had found nothing */
	if (ret >= 0 || ret == -EAGAIN)
		return -EAGAIN;
	return ret;
}

/*
 * Readers on a shadow - a bitrate counter, an audio channel probe, a scramble
 * monitor - ask for the service's own pids, while the stream there carries
 * them renumbered (see path_renumber()). Their filters are set on the stand-in
 * pids instead, and a ts reader gets its packets back under the pids it asked
 * for. Only the path's own decoder's pids, not those of further decoders.
 */
#define MAX_SHR	32
#define SHR_CHUNK	(TS_LEN * 21)	/* within a page, never short of memory */

struct shr {
	struct file *f;
	bool ts;
	int n;
	u16 from[MAX_TAP], to[MAX_TAP];
};

static struct shr shr[MAX_SHR];
static DEFINE_SPINLOCK(shrlock);

/* the stand-in of a service pid on the shadow node, -1 for none */
static int shadow_pid(int node, u16 pid)
{
	int i, j, to = -1;

	if (node < 0)
		return -1;
	/* filters on any node come here: those not on a shadow pass without
	 * waiting for the lock, which a worker holds while it descrambles */
	for (i = 0; i < MAX_PATHS; i++)
		if (READ_ONCE(paths[i].node) >= 0 && READ_ONCE(paths[i].sh) == node)
			break;
	if (i == MAX_PATHS)
		return -1;
	mutex_lock(&lock);
	for (i = 0; i < MAX_PATHS && to < 0; i++) {
		struct dpath *dp = &paths[i];

		if (dp->node < 0 || dp->sh != node)
			continue;
		for (j = 0; j < dp->pmap_n; j++)
			if (dp->pmap_from[j] == pid) {
				to = remapped(dp, 0, j);
				break;
			}
	}
	mutex_unlock(&lock);
	return to;
}

static struct shr *shr_find(struct file *f)
{
	int i;

	for (i = 0; i < MAX_SHR; i++)
		if (shr[i].f == f)
			return &shr[i];
	return NULL;
}

/* add = false: from is the only pid the file has now, or none with from < 0 */
static void shr_note(struct file *f, int from, int to, bool ts, bool add)
{
	unsigned long flags;
	struct shr *s;
	int i;

	spin_lock_irqsave(&shrlock, flags);
	s = shr_find(f);
	if (!s && from >= 0)
		s = shr_find(NULL);
	if (s && !add) {
		s->n = 0;
		s->f = NULL;
	}
	if (s && from >= 0 && s->n < MAX_TAP) {
		/* pids are added only to a ts filter */
		if (!add || s->f != f)
			s->ts = ts || add;
		s->f = f;
		s->from[s->n] = from;
		s->to[s->n++] = to;
	}
	if (s && from < 0 && add)
		for (i = 0; i < s->n; i++)
			if (s->to[i] == to) {
				s->from[i] = s->from[--s->n];
				s->to[i] = s->to[s->n];
				if (!s->n)
					s->f = NULL;
				break;
			}
	spin_unlock_irqrestore(&shrlock, flags);
}

/* the stand-in a file's filter has for one of its pids, -1 for none */
static int shr_to(struct file *f, u16 from)
{
	unsigned long flags;
	struct shr *s;
	int i, to = -1;

	spin_lock_irqsave(&shrlock, flags);
	s = shr_find(f);
	for (i = 0; s && i < s->n; i++)
		if (s->from[i] == from)
			to = s->to[i];
	spin_unlock_irqrestore(&shrlock, flags);
	return to;
}

static bool shr_ts(struct file *f)
{
	unsigned long flags;
	struct shr *s;
	bool ts;

	spin_lock_irqsave(&shrlock, flags);
	s = shr_find(f);
	ts = s && s->ts;
	spin_unlock_irqrestore(&shrlock, flags);
	return ts;
}

/* the packets a ts reader got, back under the pids it asked for */
static void shr_unmap(struct file *f, char __user *ubuf, ssize_t len)
{
	u16 from[MAX_TAP], to[MAX_TAP];
	unsigned long flags;
	struct shr *s;
	size_t chunk;
	ssize_t at, k;
	u8 *b;
	int i, n = 0;

	spin_lock_irqsave(&shrlock, flags);
	s = shr_find(f);
	if (s) {
		n = s->n;
		memcpy(from, s->from, sizeof(from));
		memcpy(to, s->to, sizeof(to));
	}
	spin_unlock_irqrestore(&shrlock, flags);
	len -= len % TS_LEN;
	if (!n || !len)
		return;

	/* a page at a time, one copy in and one out each */
	chunk = min_t(size_t, len, SHR_CHUNK);
	b = kmalloc(chunk, GFP_KERNEL);
	if (!b)
		return;
	for (at = 0; at < len; at += chunk) {
		size_t m = min_t(size_t, len - at, chunk);
		bool changed = false;

		if (copy_from_user(b, ubuf + at, m))
			break;
		for (k = 0; k + TS_LEN <= m; k += TS_LEN) {
			u8 *q = b + k;
			u16 pid = ((q[1] & 0x1f) << 8) | q[2];

			if (q[0] != 0x47)
				continue;
			for (i = 0; i < n; i++)
				if (to[i] == pid) {
					q[1] = (q[1] & 0xe0) | (from[i] >> 8);
					q[2] = from[i] & 0xff;
					changed = true;
					break;
				}
		}
		if (changed && copy_to_user(ubuf + at, b, m))
			break;
	}
	kfree(b);
}

/* a filter set on a shadow by somebody else: on the stand-in pid */
static bool shr_ioctl(struct file *f, unsigned int cmd, unsigned long arg, long *ret)
{
	struct dmx_pes_filter_params p;
	int node = node_of(f), to;
	u16 pid;

	if (node < 0 || dec_find(f))
		return false;
	if (cmd == DMX_SET_PES_FILTER) {
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)) ||
		    p.output == DMX_OUT_DECODER)
			return false;
		to = shadow_pid(node, p.pid);
		if (to < 0) {
			shr_note(f, -1, -1, false, false);
			return false;
		}
		pid = p.pid;
		p.pid = to;
		*ret = dmx_call(f, cmd, &p);
		shr_note(f, *ret ? -1 : pid, to, p.output == DMX_OUT_TS_TAP ||
			 p.output == DMX_OUT_TSDEMUX_TAP, false);
		return true;
	}
	if (cmd != DMX_ADD_PID && cmd != DMX_REMOVE_PID)
		return false;
	if (copy_from_user(&pid, (void __user *)arg, sizeof(pid)))
		return false;
	to = cmd == DMX_ADD_PID ? shadow_pid(node, pid) : shr_to(f, pid);
	if (to < 0)
		return false;
	{
		u16 t = to;

		*ret = dmx_call(f, cmd, &t);
	}
	if (!*ret)
		shr_note(f, cmd == DMX_ADD_PID ? pid : -1, to, false, true);
	return true;
}

static ssize_t dmx_read_hook(struct file *f, char __user *ubuf, size_t len,
			     loff_t *pos)
{
	bool pending, ts = shr_ts(f);
	ssize_t ret;

	/* a tap is read in whole packets: what comes out of a path is, and a
	 * reader asking for 4096 bytes would else put more in than it takes */
	if (len >= TS_LEN && (ts || rdr_node(f) >= 0))
		len -= len % TS_LEN;

	atomic_inc(&dmx_inflight);
	for (;;) {
		ret = dmx_read_orig(f, ubuf, len, pos);
		if (ts && ret > 0)
			shr_unmap(f, ubuf, ret);
		else if (ret > 0) {
			pmt_read(f, ubuf, ret);
			ts_read(f, node_of(f), ubuf, ret);
		}
		ret = rdr_through(f, ubuf, len, ret, &pending);
		/* a blocking reader waits until something is due */
		if (ret != -EAGAIN || (f->f_flags & O_NONBLOCK) || !pending)
			break;
		if (signal_pending(current)) {
			ret = -ERESTARTSYS;
			break;
		}
		msleep(10);
	}
	atomic_dec(&dmx_inflight);
	return ret;
}

/* ----------------------------------------------------------- demux hook */

/*
 * Some drivers keep one pid channel per pid on a node and hand it to every
 * filter on that pid. When somebody else's filter lets go of it - stopped, set
 * to another pid, closed - the channel goes, and the pid leaves our tap with
 * it while the tap still counts it as running: on a Vu+ a restart of enigma2
 * left the tap's first pid gone and the record channel running on for the
 * others, which is how its driver comes to read a feed that is no more. So the
 * pes filters of others are noted, and when one on a pid our tap carries is
 * closed, the tap's thread sets the tap up again. A filter only stopped takes
 * nothing with it - the radiotext reader stops its own on the sound pid seconds
 * into every service - and setting the tap up again costs the decoder a gap.
 */
#define MAX_PESF	64

struct pesf {
	struct file *f;
	int node;
	u16 pid;
};

static struct pesf pesf[MAX_PESF];
static DEFINE_SPINLOCK(pesflock);

/* the pid somebody else's pes filter is on, -1 for none */
static int pes_pid(struct file *f)
{
	unsigned long flags;
	int i, pid = -1;

	spin_lock_irqsave(&pesflock, flags);
	for (i = 0; i < MAX_PESF; i++)
		if (pesf[i].f == f) {
			pid = pesf[i].pid;
			break;
		}
	spin_unlock_irqrestore(&pesflock, flags);
	return pid;
}

static void pes_set(struct file *f, int pid)
{
	unsigned long flags;
	int i, free = -1;

	spin_lock_irqsave(&pesflock, flags);
	for (i = 0; i < MAX_PESF; i++) {
		if (pesf[i].f == f)
			break;
		if (!pesf[i].f && free < 0)
			free = i;
	}
	if (i == MAX_PESF)
		i = pid >= 0 ? free : -1;
	if (i >= 0) {
		if (pid < 0) {
			pesf[i].f = NULL;
		} else {
			pesf[i].f = f;
			pesf[i].node = node_of(f);
			pesf[i].pid = pid;
		}
	}
	spin_unlock_irqrestore(&pesflock, flags);
}

/* a pid left on a node: if our tap carries it, it is watched whether it
 * still comes, see tap_gone(); one too rare to tell is left as it is */
static void pes_gone(int node, int pid, const char *how)
{
	struct dpath *dp;
	int i;

	if (pid < 0 || node < 0)
		return;
	dp = path_of(node);
	if (!dp || !READ_ONCE(dp->tap))
		return;
	for (i = 0; i < READ_ONCE(dp->tap_n) && i < MAX_TAP; i++)
		if (dp->tap_pid[i] == pid) {
			if (READ_ONCE(dp->tap_seen[i]) < TAP_STEADY)
				return;
			if (debug)
				pr_info("dmxcsa: demux%d: pid %04X %s by %s, watched\n", node, pid,
					how, current->comm);
			WRITE_ONCE(dp->gone_at[i], READ_ONCE(dp->tap_pkts));
			set_bit(i, &dp->gone);
			return;
		}
}

/*
 * The service a node plays: enigma2 and Neutrino set a section filter for the
 * service's pmt on its demux, table 0x02 with the program number in the two
 * bytes that follow, and keep it running while the service plays. Any other
 * filter set on the file ends what it noted.
 */
static void sid_note(struct file *f, unsigned long arg)
{
	struct dmx_sct_filter_params p;
	int node = node_of(f);

	if (node < 0 || node >= MAX_NODES ||
	    copy_from_user(&p, (void __user *)arg, sizeof(p))) {
		pmtf_note(f, -1, -2, false, false);
		return;
	}
	secf_note(f, p.pid, node, p.filter.filter[0]);
	if (debug > 1)
		pr_info("dmxcsa: demux%d: section filter pid %04X table %02X/%02X%s (%s)\n",
			node, p.pid, p.filter.filter[0], p.filter.mask[0],
			p.flags & DMX_ONESHOT ? " once" : "", current->comm);
	if (p.filter.filter[0] != 0x02 || p.filter.mask[0] != 0xff ||
	    p.filter.mask[1] != 0xff || p.filter.mask[2] != 0xff) {
		pmtf_note(f, -1, -2, false, false);
		return;
	}
	pmtf_note(f, node, (p.filter.filter[1] << 8) | p.filter.filter[2],
		  p.flags & DMX_IMMEDIATE_START, p.flags & DMX_ONESHOT);
	if (debug)
		say("demux%d: pmt filter, pid %04X, service %02X%02X%s (%s)", node, p.pid,
		    p.filter.filter[1], p.filter.filter[2],
		    p.flags & DMX_ONESHOT ? ", once" : "", current->comm);
}

/* somebody else's call on a demux file, before (old) and after it is made */
static void pes_note(struct file *f, unsigned int cmd, unsigned long arg, int old)
{
	struct dmx_pes_filter_params p;
	struct decf *d = dec_find(f);
	int pid = -1;

	/* a decoder filter of ours runs on the shadow: what is asked of it
	 * is carried out there, its own node is not touched */
	if (d && d->sh)
		old = -1;
	switch (cmd) {
	case DMX_SET_PES_FILTER:
		pmtf_note(f, -1, -2, false, false);
		secf_note(f, -1, 0, 0);
		if (!copy_from_user(&p, (void __user *)arg, sizeof(p)))
			pid = p.pid;
		pes_set(f, pid);
		if (old != pid)
			pes_gone(node_of(f), old, "set to another pid");
		break;
	case DMX_SET_FILTER:
		pes_set(f, -1);
		pes_gone(node_of(f), old, "set to sections");
		sid_note(f, arg);
		break;
	}
}


/*
 * A process that ends closes its files one after the other, and some drivers
 * tear down what it set up as it goes - also what our files of its service
 * still use. So when the first decoder filter of an ending process goes, all
 * of its filters count as gone, and every path that served them is taken down
 * by its own thread before the call returns. Returns the paths that are to
 * go. Under the lock.
 */
static unsigned int owner_leaving(pid_t tgid)
{
	unsigned int going = 0;
	int i;

	for (i = 0; i < MAX_DEC; i++)
		if (dec[i].f && dec[i].tgid == tgid)
			dec[i].gone = true;
	for (i = 0; i < MAX_PATHS; i++)
		if (paths[i].node >= 0 && !node_wanted(paths[i].node)) {
			going |= 1U << i;
			if (worker[i])
				wake_up_process(worker[i]);
		}
	return going;
}

static bool paths_down(unsigned int going)
{
	int i;

	for (i = 0; i < MAX_PATHS; i++)
		if ((going & (1U << i)) && READ_ONCE(paths[i].node) >= 0)
			return false;
	return true;
}

/* what a userspace call does to our files, in own_task, see own_run() */
enum { JOB_OFF, JOB_SET, JOB_MOVE, JOB_CMD, JOB_RELINK, JOB_TAP };

struct dec_job {
	int kind;
	struct decf *d;
	struct dpath *dp;
	struct dmx_pes_filter_params p;
	unsigned int cmd;
	int node;
	long ret;
};

static void dec_job_fn(void *arg)
{
	struct dec_job *j = arg;
	struct decf *d = j->d;
	struct dpath *pd;

	switch (j->kind) {
	case JOB_OFF:		/* off the shadow, the file put to another use or released */
		shadow_off(d);
		memset(d, 0, sizeof(*d));
		tap_sync(path_of(j->node));
		xout_prune(path_of(j->node));
		break;
	case JOB_SET:		/* the owner sets a moved filter anew */
		pd = path_of(d->node);
		if (pd)
			j->p.pid = path_pid(pd, d->shn == pd->sh ? 0 : dec_index(&j->p), j->p.pid);
		j->ret = dmx_call(d->sh, DMX_SET_PES_FILTER, &j->p);
		tap_sync(path_of(d->node));
		break;
	case JOB_MOVE:		/* a filter of ours, moved now */
		if (j->dp->node < 0) {
			path_up(j->dp, d->node, d);
		} else if (shadow_on(j->dp, d) && !dec_index(&d->par)) {
			/* the first decoder joins a path that runs already - the
			 * picture in picture's: its picture may still be on the
			 * fast channel change. A path start looks at it once it
			 * is done, not while the decoders are moved. */
			fcc_kick();
		}
		tap_sync(path_of(d->node));
		break;
	case JOB_CMD:
		j->ret = dmx_call(d->sh, j->cmd, NULL);
		break;
	case JOB_RELINK:
		relink_node(j->node);
		break;
	case JOB_TAP:
		tap_sync(j->dp);
		break;
	}
}

/*
 * A reader's pids as it sets them, see rdr_feed(). One it adds that our tap
 * carries is taken off the tap before the driver sees the call; one it drops
 * goes back to the tap after.
 */
static bool rdr_pid_set(struct file *f, u16 pid, bool on)
{
	unsigned long flags;
	int i, j;
	bool changed = false;

	spin_lock_irqsave(&rdrlock, flags);
	i = rdr_index(f);
	if (i >= 0) {
		for (j = 0; j < rdr[i].npid && rdr[i].pid[j] != pid; j++)
			;
		if (on && j == rdr[i].npid && j < MAX_TAP) {
			rdr[i].pid[rdr[i].npid++] = pid;
			changed = true;
		} else if (!on && j < rdr[i].npid) {
			rdr[i].pid[j] = rdr[i].pid[--rdr[i].npid];
			changed = true;
		}
	}
	spin_unlock_irqrestore(&rdrlock, flags);
	return changed;
}

static void rdr_pids_clear(struct file *f)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&rdrlock, flags);
	i = rdr_index(f);
	if (i >= 0)
		rdr[i].npid = 0;
	spin_unlock_irqrestore(&rdrlock, flags);
}

/* the tap of the node takes its pids back, by its own thread */
static void rdr_tap_again(int node)
{
	struct dpath *dp = path_of(node);

	if (dp) {
		WRITE_ONCE(dp->tap_again, true);
		if (worker[dp->idx])
			wake_up_process(worker[dp->idx]);
	}
}

/* before the call: a pid added is the reader's from now on. Kept on every box,
 * paths and /proc tell its service by them; only a tap set up as a recording
 * gives them up. */
static void rdr_pids_before(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct dmx_pes_filter_params p;
	struct dec_job job = { .kind = JOB_TAP };
	u16 pid;
	int node = node_of(f);

	if (node < 0)
		return;
	if (cmd == DMX_SET_PES_FILTER) {
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return;
		if (p.output != DMX_OUT_TSDEMUX_TAP && p.output != DMX_OUT_TS_TAP)
			return;
		rdr_track(f, true);
		pid = p.pid;
	} else if (cmd == DMX_ADD_PID) {
		if (rdr_node(f) < 0 || copy_from_user(&pid, (void __user *)arg, sizeof(pid)))
			return;
	} else {
		return;
	}
	if (debug > 1)
		pr_info("dmxcsa: demux%d: reader pid %04X%s (%s)\n", node, pid,
			cmd == DMX_SET_PES_FILTER ? " first" : "", current->comm);
	/* only the tap needs the module lock; the list alone is rdrlock's */
	if (!tap_as_recording) {
		if (cmd == DMX_SET_PES_FILTER)
			rdr_pids_clear(f);
		rdr_pid_set(f, pid, true);
		return;
	}
	mutex_lock(&lock);
	if (cmd == DMX_SET_PES_FILTER)
		rdr_pids_clear(f);
	rdr_pid_set(f, pid, true);
	job.dp = path_of(node);
	if (job.dp)
		own_run(dec_job_fn, &job);
	mutex_unlock(&lock);
}

/* after the call: a pid refused or dropped goes back to the tap */
static void rdr_pids_after(struct file *f, unsigned int cmd, unsigned long arg, long ret)
{
	u16 pid;
	int node = node_of(f);
	bool again = false;

	bool tap = tap_as_recording;

	if (node < 0 || rdr_node(f) < 0)
		return;
	if (tap)
		mutex_lock(&lock);
	if (cmd == DMX_SET_PES_FILTER) {
		/* the pids it had before */
		again = true;
	} else if (cmd == DMX_ADD_PID && ret) {
		again = !copy_from_user(&pid, (void __user *)arg, sizeof(pid)) &&
			rdr_pid_set(f, pid, false);
	} else if (cmd == DMX_REMOVE_PID) {
		again = !copy_from_user(&pid, (void __user *)arg, sizeof(pid)) &&
			rdr_pid_set(f, pid, false);
	} else if (cmd == DMX_SET_FILTER) {
		rdr_pids_clear(f);
		again = true;
	}
	if (tap) {
		if (again)
			rdr_tap_again(node);
		mutex_unlock(&lock);
	}
}


/*
 * All demux nodes share one file_operations, so there is one hook for all of
 * them and the node is told by its minor.
 *
 * We keep a list of the decoder filters set up on any node. While a node's
 * decoder runs on the shadow, what its owner asks of such a filter is carried
 * out on our stand-in instead. The original call is made under the same lock,
 * so a filter can never be started on its own node and moved at once.
 */
static bool dec_ioctl(struct file *f, unsigned int cmd, unsigned long arg, long *ret)
{
	struct dmx_pes_filter_params p;
	struct dec_job job;
	struct dpath *dp;
	struct decf *d;
	int i;

	if (cmd == DMX_SET_PES_FILTER) {
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return false;
		if (debug > 1)
			pr_info("dmxcsa: demux%d pes filter pid %04X output %d type %d\n",
				node_of(f), p.pid, p.output, p.pes_type);
		rdr_track(f, p.output == DMX_OUT_TSDEMUX_TAP ||
			     p.output == DMX_OUT_TS_TAP);
		if (p.output != DMX_OUT_DECODER && !dec_find(f))
			return false;
	} else if (!dec_find(f)) {
		return false;
	}
	if (cmd == DMX_STOP)
		feed_hold(dec_find(f));

	mutex_lock(&lock);
	d = dec_find(f);
	if (cmd != DMX_STOP)
		WRITE_ONCE(mosaic_jif, jiffies);

	switch (cmd) {
	case DMX_SET_PES_FILTER:
		if (p.output != DMX_OUT_DECODER) {
			/* the file is put to another use */
			if (d) {
				job.kind = JOB_OFF;
				job.d = d;
				job.node = d->node;
				own_run(dec_job_fn, &job);
			}
			*ret = dmx_orig(f, cmd, arg);
			break;
		}
		if (!d) {
			for (i = 0; i < MAX_DEC && dec[i].f; i++)
				;
			if (i == MAX_DEC) {
				*ret = dmx_orig(f, cmd, arg);
				break;
			}
			d = &dec[i];
			memset(d, 0, sizeof(*d));
			d->f = f;
			d->node = node_of(f);
			d->tgid = task_tgid_nr(current);
		}
		d->par = p;
		d->running = !!(p.flags & DMX_IMMEDIATE_START);

		if (d->sh) {
			job.kind = JOB_SET;
			job.d = d;
			job.p = p;
			own_run(dec_job_fn, &job);
			*ret = job.ret;
			st_carried++;
			if (d->running)
				feed_resume(d->node);
		} else if (enabled && d->node >= 0 &&
			   ((dp = path_of(d->node)) ||
			    (dec_ours(d) && dec_keyed(d) && (dp = path_spare())))) {
			job.kind = JOB_MOVE;
			job.d = d;
			job.dp = dp;
			own_run(dec_job_fn, &job);
			if (d->sh)
				*ret = 0;	/* never started on its own node at all */
			else
				*ret = dmx_orig(f, cmd, arg);
		} else {
			*ret = dmx_orig(f, cmd, arg);
		}
		break;

	case DMX_START:
	case DMX_STOP:
		if (!d) {
			*ret = dmx_orig(f, cmd, arg);
			break;
		}
		d->running = cmd == DMX_START;
		if (d->sh) {
			job.kind = JOB_CMD;
			job.d = d;
			job.cmd = cmd;
			own_run(dec_job_fn, &job);
			*ret = job.ret;
			st_carried++;
		} else {
			*ret = dmx_orig(f, cmd, arg);
		}
		if (cmd == DMX_START)
			feed_resume(d->node);
		break;
	}
	mutex_unlock(&lock);
	return true;
}

/*
 * The clock of a node is asked for on any of its files, not only on the
 * filters, and often. While the clock filter runs on the shadow the node
 * itself has none, so the question goes where the clock is - through a file
 * of its own, so that it neither waits for the worker nor depends on a
 * filter. If the shadow has no answer the node is asked after all.
 */
static bool stc_ioctl(struct file *f, unsigned long arg, long *ret)
{
	struct dpath *dp = path_of(node_of(f));
	struct file *sh = NULL;

	if (!dp)
		return false;

	spin_lock(&stclock);
	if (dp->stc) {
		sh = dp->stc;
		get_file(sh);
	}
	spin_unlock(&stclock);
	if (!sh)
		return false;

	*ret = dmx_raw(sh, DMX_GET_STC, arg);
	fput(sh);
	if (*ret)
		return false;
	st_stc++;
	return true;
}

static long dmx_ioctl_hook(struct file *f, unsigned int cmd, unsigned long arg)
{
	long ret = 0;
	bool done = false;
	int old = -1;

	atomic_inc(&dmx_inflight);
	user_note(f);
	if (cmd == DMX_SET_PES_FILTER || cmd == DMX_SET_FILTER)
		old = pes_pid(f);
	if (cmd == DMX_SET_PES_FILTER || cmd == DMX_ADD_PID)
		rdr_pids_before(f, cmd, arg);
	if (debug > 1 && (cmd == DMX_START || cmd == DMX_STOP || cmd == DMX_SET_SOURCE))
		pr_info("dmxcsa: demux%d %s %lX\n", node_of(f),
			cmd == DMX_START ? "start" : cmd == DMX_STOP ? "stop" : "source", arg);
	if (cmd == DMX_SET_SOURCE)
		note_source(f, arg);
	if (cmd == DMX_SET_PES_FILTER || cmd == DMX_ADD_PID || cmd == DMX_REMOVE_PID)
		done = shr_ioctl(f, cmd, arg, &ret);
	else if (cmd == DMX_SET_FILTER)
		shr_note(f, -1, -1, false, false);
	if (!done && (cmd == DMX_SET_PES_FILTER || cmd == DMX_START || cmd == DMX_STOP))
		done = dec_ioctl(f, cmd, arg, &ret);
	else if (!done && cmd == DMX_GET_STC)
		done = stc_ioctl(f, arg, &ret);
	if (!done)
		ret = dmx_orig(f, cmd, arg);
	if (cmd == DMX_SET_PES_FILTER || cmd == DMX_SET_FILTER)
		pes_note(f, cmd, arg, old);
	if ((cmd == DMX_START || cmd == DMX_STOP) && !ret)
		pmtf_note(f, -1, -1, cmd == DMX_START, false);
	if (cmd == DMX_SET_PES_FILTER || cmd == DMX_ADD_PID || cmd == DMX_REMOVE_PID ||
	    cmd == DMX_SET_FILTER)
		rdr_pids_after(f, cmd, arg, ret);
	if (relink && !ret && (cmd == DMX_SET_PES_FILTER || cmd == DMX_START ||
			       cmd == DMX_ADD_PID)) {
		struct dec_job job = { .kind = JOB_RELINK, .node = node_of(f) };

		own_run(dec_job_fn, &job);
	}
	atomic_dec(&dmx_inflight);
	return ret;
}

/* a listed file goes away: its stand-in goes with it, and the entry before
 * the file itself does, so the list never holds a dead pointer */
static int dmx_release_hook(struct inode *ino, struct file *f)
{
	struct decf *d;
	int ret, pid, rnode;

	atomic_inc(&dmx_inflight);
	pid = pes_pid(f);
	rnode = tap_as_recording ? rdr_node(f) : -1;
	user_drop(f);
	pmtf_note(f, -1, -2, false, false);
	secf_note(f, -1, 0, 0);
	rdr_track(f, false);
	shr_note(f, -1, -1, false, false);
	if (dec_find(f)) {
		unsigned int going = 0;

		feed_hold(dec_find(f));
		mutex_lock(&lock);
		d = dec_find(f);
		if (d) {
			struct dec_job job = { .kind = JOB_OFF, .d = d, .node = d->node };

			if ((current->flags & PF_EXITING) && !d->gone)
				going = owner_leaving(d->tgid);
			own_run(dec_job_fn, &job);
		}
		mutex_unlock(&lock);
		if (going && !wait_event_timeout(paths_wq, paths_down(going), HZ))
			say("the paths of an ending process were not down within a second");
	}
	if (pid >= 0)
		pes_set(f, -1);
	ret = dmx_release_orig(ino, f);
	/* also a decoder filter of ours: it still holds its channel on its
	 * own node, stopped, and lets go of it now */
	pes_gone(node_of(f), pid, "closed");
	if (rnode >= 0)
		rdr_tap_again(rnode);
	atomic_dec(&dmx_inflight);
	return ret;
}

#define MAX_ADAPTERS	8

static struct mutex *dvbdev_mtx;	/* NULL when it cannot be looked up */

/*
 * The dvb adapters, from dvb-core's list. That list and its lock are data
 * symbols, which kallsyms only knows with CONFIG_KALLSYMS_ALL. Without it an
 * open demux node leads to its adapter as well - only to that one, which is
 * the one we serve. Adapters stay while their driver is loaded, so walking
 * one without the lock is safe once boot has registered everything.
 */
static int find_adapters(struct dvb_adapter **a)
{
	struct list_head *list = (void *)kallsyms_lookup_name("dvb_adapter_list");
	struct dmxdev_filter *flt;
	struct dvb_adapter *adap;
	struct file *f;
	int n = 0;

	dvbdev_mtx = (void *)kallsyms_lookup_name("dvbdev_mutex");
	if (list && dvbdev_mtx) {
		mutex_lock(dvbdev_mtx);
		list_for_each_entry(adap, list, list_head)
			if (n < MAX_ADAPTERS)
				a[n++] = adap;
		mutex_unlock(dvbdev_mtx);
		return n;
	}
	dvbdev_mtx = NULL;

	f = open_dev("demux", 0, O_RDONLY | O_NONBLOCK);
	if (!f)
		return 0;
	flt = f->private_data;
	if (flt && flt->dev && flt->dev->dvbdev && flt->dev->dvbdev->adapter)
		a[n++] = flt->dev->dvbdev->adapter;
	filp_close(f, NULL);
	return n;
}

static void dvb_lock(void)
{
	if (dvbdev_mtx)
		mutex_lock(dvbdev_mtx);
}

static void dvb_unlock(void)
{
	if (dvbdev_mtx)
		mutex_unlock(dvbdev_mtx);
}

/* a demux node with the functions we hook */
static bool dmx_usable(const struct dvb_device *d)
{
	const struct file_operations *fo = d->fops;

	return d->type == DVB_DEVICE_DEMUX && fo && fops_ioctl(fo) && fo->release && fo->read;
}

/* functions out of a module, where the ordinary nodes run dvb-core's */
static bool driver_own(const struct file_operations *fo)
{
	struct module *m, *core;

	preempt_disable();
	m = dmxcsa_module_at((unsigned long)fops_ioctl(fo));
	core = dmxcsa_module_at((unsigned long)dmx_orig);
	preempt_enable();
	return m && m != core;
}

static int hook_dmx(void)
{
	struct dvb_adapter *adaps[MAX_ADAPTERS];
	struct dvb_device *ref = NULL, *own = NULL;
	int i, a, n, ret = 0, nodes = 0, n_own = 0, ref_node = 0, own_node = 0;
	u32 reg = 0, nofile = 0;

	for (i = 0; i < MAX_NODES; i++)
		dmx_minor[i] = -1;

	n = find_adapters(adaps);
	if (!n)
		return -ENODEV;

	dvb_lock();
	/* the demux the others are held against: the lowest node, where the
	 * driver's own live TV runs. The nodes are the numbers userspace knows
	 * them by, see dev_node(). */
	for (a = 0; a < n; a++) {
		struct dvb_device *d;

		list_for_each_entry(d, &adaps[a]->device_list, list_head) {
			int node = dmx_usable(d) ? dev_node(d, "demux") : -1;

			if (node >= 0 && (!ref || node < ref_node)) {
				ref = d;
				ref_node = node;
			}
		}
	}
	if (ref) {
		dmx_orig = fops_ioctl(ref->fops);
		dmx_release_orig = ref->fops->release;
		dmx_read_orig = ref->fops->read;
		nx_demux(ref);
	}
	for (a = 0; a < n; a++) {
		struct dvb_device *d;

		list_for_each_entry(d, &adaps[a]->device_list, list_head) {
			struct file_operations *fo = (struct file_operations *)d->fops;
			int node;

			if (!dmx_usable(d))
				continue;
			node = dev_node(d, "demux");
			if (node < 0)
				continue;
			/* a node of other functions, an extra one some drivers
			 * add: left out, as a node without a device file */
			if (fops_ioctl(fo) != dmx_orig || fo->release != dmx_release_orig ||
			    fo->read != dmx_read_orig) {
				if (driver_own(fo)) {
					own = d;
					own_node = node;
					n_own++;
				}
				say("demux%d runs other functions (ioctl %ps, read %ps, release %ps), it is left out",
				    node, fops_ioctl(fo), fo->read, fo->release);
				if (node < MAX_NODES) {
					nodes = max_t(int, nodes, node + 1);
					reg |= 1U << node;
				}
				continue;
			}
			/* never install twice on one table - that cost us
			 * four oopses */
			for (i = 0; i < n_dmx_fops; i++)
				if (dmx_fops[i] == fo)
					break;
			if (i == n_dmx_fops && n_dmx_fops < MAX_NODES)
				dmx_fops[n_dmx_fops++] = fo;
			if (node < MAX_NODES) {
				dmx_minor[node] = node_minor(d, "demux");
				nodes = max_t(int, nodes, node + 1);
				reg |= 1U << node;
				if (!dev_file(d, "demux"))
					nofile |= 1U << node;
			}
		}
	}
	/*
	 * A node the driver registers without a device file cannot be opened,
	 * by userspace nor by us: a static /dev may hold fewer nodes than the
	 * driver has (the ufs910's Titan image has demux0 and 1 of 4). Without
	 * any file /dev is not filled yet, and the nodes are taken as they are.
	 */
	if (nofile && nofile != reg) {
		for (i = 0; i < nodes; i++) {
			if (!(nofile & (1U << i)))
				continue;
			dmx_minor[i] = -1;
			say("demux%d has no device file, it is left out", i);
		}
	}
	/* the only node of the driver's own, behind all others: that one */
	if (n_own == 1 && own_node == nodes - 1 && own_node > 0 && own_node < MAX_NODES &&
	    (shadow < 0 || shadow == own_node) && (!nofile || dev_file(own, "demux"))) {
		dvr_node = shadow = own_node;
		shadow_fixed = true;
		dmx_minor[shadow] = node_minor(own, "demux");
		dvr_refused = ~(u64)(1U << shadow);
		say("demux%d is the driver's own, only its dvr leads to the decoder", shadow);
	}
	/* "last", given at load or built in for a box whose driver leads only
	 * the last node to its decoder */
	if (shadow == SHADOW_LAST) {
		for (shadow = nodes - 1; shadow > 0 && dmx_minor[shadow] < 0; shadow--)
			;
		if (shadow < 1)
			shadow = -1;
		shadow_fixed = shadow >= 0;
	}
	/* the middle, or the node next to it that has a file */
	for (i = 0; shadow < 0 && i < nodes; i++) {
		int m = nodes / 2 + ((i & 1) ? (i + 1) / 2 : -(i / 2));

		if (m >= 1 && m < nodes && dmx_minor[m] >= 0)
			shadow = m;
	}
	if (shadow < 0)
		shadow = nodes / 2;
	n_nodes = nodes;
	if (!n_dmx_fops || shadow < 0 || shadow >= MAX_NODES || dmx_minor[shadow] < 0)
		ret = ret ? ret : -ENODEV;
	if (!ret) {
		for (i = 0; i < n_dmx_fops; i++) {
			dmx_fops[i]->unlocked_ioctl = dmx_ioctl_hook;
			dmx_fops[i]->release = dmx_release_hook;
			dmx_fops[i]->read = dmx_read_hook;
		}
	} else {
		n_dmx_fops = 0;
	}
	dvb_unlock();
	return ret;
}

static void unhook_dmx(void)
{
	int i, busy_calls, waited = 0;

	if (!n_dmx_fops)
		return;
	for (i = 0; i < n_dmx_fops; i++) {
		struct file_operations *fo = dmx_fops[i];

		if (fo->unlocked_ioctl == dmx_ioctl_hook &&
		    fo->release == dmx_release_hook && fo->read == dmx_read_hook) {
			fo->unlocked_ioctl = fops_unhooked(dmx_orig);
			fo->release = dmx_release_orig;
			fo->read = dmx_read_orig;
		} else {
			pr_err("dmxcsa: demux hooks %d are no longer ours\n", i);
		}
	}

	do {
		busy_calls = atomic_read(&dmx_inflight);
		if (!busy_calls)
			break;
		msleep(100);
		waited++;
	} while (waited < 100);

	if (busy_calls)
		pr_err("dmxcsa: unloaded with %d demux calls in flight\n", busy_calls);
}

/* ------------------------------------------------- fast channel change */

/*
 * Some drivers keep the picture of the services next in line ready on
 * devices of their own (fast channel change): userspace hands such a device
 * tuner, pids and codec, and on a channel change the device hands its picture
 * to the decoder. That picture comes straight from the tuner and passes no
 * demux filter of ours - a csa-alt service stays black. For those the
 * hand-over is not passed on: the picture is started the ordinary way
 * instead, through a filter on the service's node that we move like any
 * other, and the decoder file userspace keeps open. Free and plain csa
 * services keep the fast change.
 */
#define FCC_SET_VPID		100
#define FCC_SET_PCRPID		102
#define FCC_SET_VCODEC		103
#define FCC_SET_FRONTEND_ID	105
#define FCC_START		106
#define FCC_STOP		107
#define FCC_DECODER_START	108
#define FCC_DECODER_STOP	109
#define MAX_FCC			8

struct fccdev {
	struct file *f;		/* userspace's, from its first call to its release */
	int fe, vpid, vtype;
	bool started;		/* it keeps its picture ready */
	bool clear;		/* its service is not scrambled */
	unsigned long driving_jif;
	bool played;		/* ours, and its picture decoder started */
	bool driving;		/* the device feeds the decoder */
	bool taken;		/* we feed it instead, through flt */
	bool pending;		/* ours, the decoder file not open again yet */
	bool given_up;		/* taking it failed; not again until the next hand-over */
	unsigned long pending_jif;
	struct file *flt;
	int node;
};

static struct fccdev fcc[MAX_FCC];
static struct file_operations *fcc_fops[MAX_FCC];
static int n_fcc_fops;
static long (*fcc_orig)(struct file *, unsigned int, unsigned long);
static int (*fcc_release_orig)(struct inode *, struct file *);
static DEFINE_MUTEX(fcc_mtx);	/* fcc[]; taken before the path lock */
static atomic_t fcc_inflight = ATOMIC_INIT(0);
static u64 st_fcc_taken;

static void ahead_reset(int node);
static void ahead_go(int node);
static void ahead_wake(void);

static struct fccdev *fcc_of(struct file *f, bool create)
{
	int i;

	for (i = 0; i < MAX_FCC; i++)
		if (fcc[i].f == f)
			return &fcc[i];
	if (!create)
		return NULL;
	for (i = 0; i < MAX_FCC; i++)
		if (!fcc[i].f) {
			memset(&fcc[i], 0, sizeof(fcc[i]));
			fcc[i].f = f;
			fcc[i].fe = fcc[i].vpid = fcc[i].vtype = fcc[i].node = -1;
			return &fcc[i];
		}
	return NULL;
}

/*
 * The node on the device's tuner that has the picture pid as one of ours.
 * Loaded while a player runs, we have not seen the tuner of a node in use
 * since before, and userspace sets it again only when it takes the node anew.
 * With no node known on the device's tuner, the one such node that has the
 * pid is on it.
 */
static int fcc_node(const struct fccdev *c)
{
	int n, unknown = -1, n_unknown = 0;
	bool alt, tuner_known = false;
	unsigned long flags;

	if (c->fe < 0 || c->vpid <= 0 || c->vpid >= 0x1fff)
		return -1;
	for (n = 0; n < n_nodes; n++) {
		int src = READ_ONCE(foreign_src[n]);

		if (is_shadow(n) || (src >= 0 && src != c->fe))
			continue;
		if (src >= 0)
			tuner_known = true;
		spin_lock_irqsave(&slotlock, flags);
		alt = pid_ours(n, c->vpid, DMX_PES_VIDEO0);
		spin_unlock_irqrestore(&slotlock, flags);
		if (!alt)
			continue;
		if (src >= 0)
			return n;
		unknown = n;
		n_unknown++;
	}
	if (tuner_known || n_unknown != 1)
		return -1;
	/* the tap goes by it as well */
	WRITE_ONCE(foreign_src[unknown], c->fe);
	say("demux%d: tuner %d, as the fast channel change has it", unknown, c->fe);
	return unknown;
}

/* the first picture decoder's file as userspace keeps it open */
static struct file *video_user_get(void)
{
	unsigned long flags;
	struct file *f = NULL;
	int i;

	for (i = 0; i < nav; i++) {
		if (!av[i].video || av[i].id)
			continue;
		spin_lock_irqsave(&avlock, flags);
		if (av[i].user && file_get_live(av[i].user))
			f = av[i].user;
		spin_unlock_irqrestore(&avlock, flags);
		break;
	}
	return f;
}

/*
 * Take the picture over: the device is told to let go when it drives the
 * decoder, a filter on the service's node is started, and the decoder file
 * comes back, held, for fcc_play() - NULL when it is not to be taken over
 * (yet). Under fcc_mtx, no other lock held.
 */
static struct file *fcc_take(struct fccdev *c, bool driving)
{
	struct dmx_pes_filter_params p;
	struct file *vf, *flt;
	int node = fcc_node(c);

	if (node < 0 || c->given_up)
		return NULL;
	vf = video_user_get();
	if (!vf)
		return NULL;
	flt = open_dev("demux", node, O_RDWR | O_NONBLOCK);
	if (!flt) {
		fput(vf);
		c->given_up = true;
		return NULL;
	}
	if (driving)
		fcc_orig(c->f, FCC_DECODER_STOP, 0);

	av_ioctl_hook(vf, VIDEO_SELECT_SOURCE, VIDEO_SOURCE_DEMUX);
	if (c->vtype >= 0)
		av_ioctl_hook(vf, VIDEO_SET_STREAMTYPE, c->vtype);
	memset(&p, 0, sizeof(p));
	p.pid = c->vpid;
	p.input = DMX_IN_FRONTEND;
	p.output = DMX_OUT_DECODER;
	p.pes_type = DMX_PES_VIDEO0;
	if (kcall(dmx_ioctl_hook, flt, DMX_SET_PES_FILTER, &p) ||
	    kcall(dmx_ioctl_hook, flt, DMX_START, NULL)) {
		say("demux%d: picture pid %04X cannot be started", node, c->vpid);
		own_close(flt);
		if (driving)
			fcc_orig(c->f, FCC_DECODER_START, 0);
		fput(vf);
		c->given_up = true;
		return NULL;
	}
	c->flt = flt;
	c->node = node;
	c->taken = true;
	c->played = false;
	c->driving = c->pending = false;
	return vf;
}

/*
 * Start the picture as userspace does. Userspace has let its decoder go by
 * now, though the picture was still to come, and may do so again at any time:
 * the Vu+ driver then takes the decoder for playing. Frozen like that it waits
 * 1.8 s for a first picture of a decoder that does not run, and a play does
 * not start it - no picture until the next channel change. So it is stopped
 * first, and userspace's calls wait until it is started. Called with fcc_mtx
 * held.
 */
static void fcc_play(struct fccdev *c, struct file *vf)
{
	static const struct { unsigned int cmd; unsigned long arg; } seq[] = {
		{ VIDEO_STOP, 1 }, { VIDEO_FREEZE, 0 }, { VIDEO_PLAY, 0 },
		{ VIDEO_SLOWMOTION, 0 }, { VIDEO_FAST_FORWARD, 0 }, { VIDEO_CONTINUE, 0 },
	};
	struct avdev *a = av_of(vf);
	long ret;
	int i;

	if (a) {
		atomic_inc(&av_inflight);
		down_write(&av_sem);
		for (i = 0; i < ARRAY_SIZE(seq); i++) {
			ret = a->orig(vf, seq[i].cmd, seq[i].arg);
			if (!ret)
				av_note(a, vf, seq[i].cmd, seq[i].arg);
			if (debug > 1)
				pr_info("dmxcsa: video%d %p (ours) ioctl %02X -> %ld\n", a->id, vf,
					_IOC_NR(seq[i].cmd), ret);
		}
		up_write(&av_sem);
		atomic_dec(&av_inflight);
		st_fcc_taken++;
		c->played = true;
		ahead_reset(c->node);
		ahead_go(c->node);
		say("demux%d: picture pid %04X taken off the fast channel change",
		    c->node, c->vpid);
	}
	fput(vf);
}

/*
 * The picture filter is ours, closed in a kernel thread like our other files.
 * It is listed as a decoder filter, so its release takes the lock, which a
 * caller waiting in own_run() may hold: where userspace drops it, a worker of
 * the kernel closes it instead.
 */
struct flt_close {
	struct work_struct w;
	struct file *flt;
};

static void flt_close_now(struct file *flt)
{
	kcall(dmx_ioctl_hook, flt, DMX_STOP, NULL);
	own_close(flt);
}

static void flt_close_fn(struct work_struct *w)
{
	struct flt_close *fc = container_of(w, struct flt_close, w);

#ifndef HAVE_SET_FS
	kthread_use_mm(umm);
#endif
	flt_close_now(fc->flt);
#ifndef HAVE_SET_FS
	kthread_unuse_mm(umm);
#endif
}

static void flt_close(struct file *flt)
{
	struct flt_close fc;

	if (in_kthread()) {
		flt_close_now(flt);
		return;
	}
	fc.flt = flt;
	INIT_WORK_ONSTACK(&fc.w, flt_close_fn);
	queue_work(system_long_wq, &fc.w);
	flush_work(&fc.w);
	destroy_work_on_stack(&fc.w);
}

/* stop what fcc_take started; the device keeps its own picture ready */
static void fcc_give(struct fccdev *c)
{
	struct file *vf;

	if (!c->taken)
		return;
	vf = video_user_get();
	if (vf) {
		av_ioctl_hook(vf, VIDEO_STOP, 1);
		fput(vf);
	}
	flt_close(c->flt);
	c->flt = NULL;
	c->taken = false;
}

static long fcc_ioctl_hook(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct fccdev *c;
	long ret;

	atomic_inc(&fcc_inflight);
	mutex_lock(&fcc_mtx);
	c = fcc_of(f, true);
	if (debug > 1)
		pr_info("dmxcsa: fcc %p ioctl %u arg %lX\n", f, cmd, arg);

	switch (cmd) {
	case FCC_DECODER_START:
		if (c && (c->taken || c->pending)) {
			ret = 0;
			break;
		}
		if (c)
			c->given_up = false;
		/* not passed on: userspace opens the decoder file again only
		 * after the hand-over, the picture is started once it has */
		if (c && enabled && fcc_node(c) >= 0) {
			c->pending = true;
			c->pending_jif = jiffies;
			WRITE_ONCE(fcc_waiting, true);
			fcc_kick();
			ret = 0;
			break;
		}
		ret = fcc_orig(f, cmd, arg);
		if (!ret && c) {
			c->driving = true;
			c->driving_jif = jiffies;
			ahead_wake();
		}
		break;
	case FCC_DECODER_STOP:
		if (c && (c->taken || c->pending)) {
			fcc_give(c);
			c->pending = false;
			ret = 0;
			break;
		}
		ret = fcc_orig(f, cmd, arg);
		if (c)
			c->driving = false;
		break;
	case FCC_START:
	case FCC_STOP:
		if (c) {
			fcc_give(c);
			c->driving = c->pending = false;
		}
		ret = fcc_orig(f, cmd, arg);
		if (c) {
			c->started = cmd == FCC_START && !ret;
			c->clear = false;
		}
		ahead_wake();
		break;
	default:
		ret = fcc_orig(f, cmd, arg);
		if (ret || !c)
			break;
		if (cmd == FCC_SET_FRONTEND_ID)
			c->fe = arg;
		else if (cmd == FCC_SET_VPID)
			c->vpid = arg;
		else if (cmd == FCC_SET_VCODEC)
			c->vtype = arg;
		break;
	}
	mutex_unlock(&fcc_mtx);
	atomic_dec(&fcc_inflight);
	return ret;
}

static int fcc_release_hook(struct inode *ino, struct file *f)
{
	struct fccdev *c;
	int ret;

	atomic_inc(&fcc_inflight);
	mutex_lock(&fcc_mtx);
	c = fcc_of(f, false);
	if (c) {
		fcc_give(c);
		memset(c, 0, sizeof(*c));
	}
	mutex_unlock(&fcc_mtx);
	ret = fcc_release_orig(ino, f);
	atomic_dec(&fcc_inflight);
	return ret;
}

/*
 * A held-back hand-over is carried out once the decoder file is open again;
 * if it never is, the device gets its hand-over after all. A service whose
 * words come only after the hand-over is still on the device; once its
 * picture pid turns out to be ours it is taken over. Run as work on the
 * queue for long work, when a hand-over comes, the decoder file is used
 * while one waits, or a decoder starts going through the shadow: starting a
 * picture may wait for the decoder for a second or two, which neither
 * userspace nor our worker can afford. Nothing runs while nothing happens.
 */
static void fcc_work_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(fcc_dwork, fcc_work_fn);

static void fcc_kick(void)
{
	if (n_fcc_fops)
		mod_delayed_work(system_long_wq, &fcc_dwork, 0);
}

/* a path start's sound, held for the hand-over, goes now. Under fcc_mtx */
static void fcc_sound_go(void)
{
	mutex_lock(&lock);
	if (av_sound_late)
		av_release_held();
	mutex_unlock(&lock);
}

static bool fcc_handover_due(void)
{
	int i;

	if (!n_fcc_fops)
		return false;
	for (i = 0; i < MAX_FCC; i++)
		if (READ_ONCE(fcc[i].f) && !READ_ONCE(fcc[i].taken) && !READ_ONCE(fcc[i].given_up) &&
		    (READ_ONCE(fcc[i].driving) || READ_ONCE(fcc[i].pending)))
			return true;
	return false;
}

static void fcc_work_fn(struct work_struct *w)
{
	unsigned long due = 0;
	struct fccdev *c;
	struct file *vf;
	bool wait = false;
	int i;

	if (!enabled) {
		mutex_lock(&fcc_mtx);
		fcc_sound_go();
		mutex_unlock(&fcc_mtx);
		return;
	}
#ifndef HAVE_SET_FS
	kthread_use_mm(umm);
#endif
	mutex_lock(&fcc_mtx);
	for (i = 0; i < MAX_FCC; i++) {
		c = &fcc[i];
		if (!c->f)
			continue;
		if (c->taken) {
			if (fcc_node(c) == c->node)
				continue;
			fcc_give(c);
			c->given_up = true;
			if (!fcc_orig(c->f, FCC_DECODER_START, 0))
				c->driving = true;
			say("tuner %d pid %04X: not ours, picture given back to the fast channel change",
			    c->fe, c->vpid);
			continue;
		}
		vf = NULL;
		if (c->pending) {
			vf = fcc_take(c, false);
			if (!vf && (c->given_up || time_after(jiffies, c->pending_jif + 2 * HZ))) {
				c->pending = false;
				c->given_up = true;
				if (!fcc_orig(c->f, FCC_DECODER_START, 0))
					c->driving = true;
				say("tuner %d pid %04X: picture left to the fast channel change", c->fe, c->vpid);
			}
		} else if (c->driving) {
			vf = fcc_take(c, true);
		}
		if (vf)
			fcc_play(c, vf);
		if (c->pending && (!wait || time_before(c->pending_jif + 2 * HZ, due))) {
			due = c->pending_jif + 2 * HZ;
			wait = true;
		}
	}
	fcc_sound_go();
	WRITE_ONCE(fcc_waiting, wait);
	mutex_unlock(&fcc_mtx);
#ifndef HAVE_SET_FS
	kthread_unuse_mm(umm);
#endif
	/* once more when the oldest wait runs out */
	if (wait)
		queue_delayed_work(system_long_wq, &fcc_dwork,
				   time_after(due, jiffies) ? due - jiffies + 1 : 1);
}

/*
 * The services next in line, kept ready. The device hands its picture over at
 * once because it has the last key frame in hand; ours began with the zap,
 * waited for the next key frame and then for that one's time, 1.3 to 4.8 s in
 * all. So while a device keeps a csa-alt service ready, a recpump of ours reads
 * that service along, scrambled as it comes, the last AHEAD_MS of it. A key
 * frame is told by the random access flag, which is never scrambled. On the
 * channel change the path takes the recpump over with what it has read, and
 * starts at the youngest key frame whose time has come, leaving out the sound
 * before it. By how much that is behind the live stream is the delay the path
 * starts with.
 */
static int ahead_on = 1;
module_param_named(fcc_ahead, ahead_on, int, 0644);
MODULE_PARM_DESC(fcc_ahead, "0/1");

#define AHEAD_MAX	3
#define AHEAD_MS	4000
#define AHEAD_WAIT_MS	1500	/* for the picture decoder */
#define AHEAD_KEYS	8
#define AHEAD_HAND_MS	100	/* what goes out at once beyond the key frame's time */
#define AHEAD_SOUND_MS	150	/* the sound starts that much before it */
#define AHEAD_EARLY_MS	5000	/* that long for the first word of a service tuned to */
#define AHEAD_PTS_MS	700	/* from a key frame to its time, when it cannot be told */

struct ahead {
	struct nxtap *nx;		/* NULL = free */
	int node, band;
	u16 vpid;
	u16 pid[MAX_PIDS];
	int npid;
	bool claimed;			/* a path waits to take it over */
	bool early;			/* read before its first word came */
	bool clear;			/* what it reads is not scrambled */
	struct line line;
	u8 carry[TS_LEN];
	size_t carry_n;
};

static struct ahead ahead[AHEAD_MAX];
static DEFINE_MUTEX(ahead_mtx);		/* ahead[]; the innermost mutex */
static struct task_struct *ahead_task;
static u8 *ahead_buf;			/* under ahead_mtx */

static void ahead_close(struct ahead *a)
{
	if (!a->nx)
		return;
	nx_close(a->nx);
	line_free(&a->line);
	memset(a, 0, sizeof(*a));
}

/* what its recpump holds goes into the line, what is too old leaves it */
static void ahead_read(struct ahead *a)
{
	int run, i;

	for (run = 0; run < 32; run++) {
		size_t have = a->carry_n, rest;
		ssize_t n;

		memcpy(ahead_buf, a->carry, have);
		n = nx_read(a->nx, (char *)ahead_buf + have, BUFSZ - have);
		if (n <= 0)
			break;
		n += have;
		rest = n % TS_LEN;
		memcpy(a->carry, ahead_buf + n - rest, rest);
		a->carry_n = rest;
		line_push(&a->line, ahead_buf, n - rest, now_ns(), AHEAD_MS);
		for (i = 0; a->early && i + TS_LEN <= n - rest; i += TS_LEN) {
			const u8 *q = ahead_buf + i;

			if ((((q[1] & 0x1f) << 8) | q[2]) == a->vpid && (q[3] & 0x10) &&
			    !(q[3] & 0xc0))
				a->clear = true;
		}
		if (n < BUFSZ)
			break;
	}
	line_skip(&a->line, now_ns(), AHEAD_MS);
}

/* the pids of the slot that has the picture pid */
static int ahead_pids(int node, u16 vpid, u16 *pid)
{
	unsigned long flags;
	struct slot *s;
	int n = 0;

	spin_lock_irqsave(&slotlock, flags);
	s = slot_for_pid(node, vpid);
	if (s) {
		n = s->npid;
		memcpy(pid, s->pid, sizeof(s->pid));
	}
	spin_unlock_irqrestore(&slotlock, flags);
	return n;
}

/*
 * A service just tuned to, not kept ready before: its words come some time
 * after its stream, and nothing tells before them that it is ours. Read along
 * from the start its first key frame need not be waited for after the first
 * word. Its pids are those of the decoder filters on the device's tuner. Gives
 * the node, -1 when there is nothing to read. Under fcc_mtx.
 */
static int ahead_early(const struct fccdev *c, u16 *pid, int *npid)
{
	unsigned long flags;
	int i, j, n, node = -1;

	if (c->clear || c->taken || c->fe < 0 || c->vpid <= 0 || c->vpid >= 0x1fff ||
	    time_after(jiffies, c->driving_jif + msecs_to_jiffies(AHEAD_EARLY_MS)))
		return -1;
	spin_lock_irqsave(&slotlock, flags);
	for (n = 0; n < n_nodes && node < 0; n++) {
		if (READ_ONCE(foreign_src[n]) != c->fe || is_shadow(n) ||
		    slot_any_pid(n, c->vpid))
			continue;
		pid[0] = c->vpid;
		*npid = 1;
		for (i = 0; i < MAX_DEC; i++) {
			u16 p = dec[i].par.pid;

			if (!dec[i].f || dec[i].gone || dec[i].node != n || dec[i].par.pes_type > 4)
				continue;
			node = n;
			for (j = 0; j < *npid && pid[j] != p; j++)
				;
			if (j == *npid && j < MAX_PIDS)
				pid[(*npid)++] = p;
		}
	}
	spin_unlock_irqrestore(&slotlock, flags);
	return node;
}

/* a recpump for each csa-alt service a device keeps ready, and for no other -
 * but for the one just tuned to, until it is known what it is */
static void ahead_plan(void)
{
	struct { int node; u16 vpid; bool early; int npid; u16 pid[MAX_PIDS]; } want[MAX_FCC];
	int n = 0, i, j, band, npid;
	u16 pid[MAX_PIDS];

	mutex_lock(&fcc_mtx);
	mutex_lock(&ahead_mtx);
	for (i = 0; i < AHEAD_MAX; i++)
		for (j = 0; ahead[i].nx && ahead[i].clear && j < MAX_FCC; j++)
			if (fcc[j].f && fcc[j].driving && fcc[j].vpid == ahead[i].vpid)
				fcc[j].clear = true;
	mutex_unlock(&ahead_mtx);
	for (i = 0; i < MAX_FCC; i++) {
		struct fccdev *c = &fcc[i];
		int node;

		if (!c->f || !c->started || !enabled ||
		    !READ_ONCE(ahead_on) || !nx_usable())
			continue;
		node = fcc_node(c);
		want[n].early = node < 0 && c->driving;
		if (want[n].early)
			node = ahead_early(c, want[n].pid, &want[n].npid);
		/* taken over, it is the path's once that is up */
		if (node < 0 || ((c->taken || c->driving) && path_of(node)))
			continue;
		want[n].node = node;
		want[n++].vpid = c->vpid;
	}
	mutex_unlock(&fcc_mtx);

	mutex_lock(&ahead_mtx);
	for (i = 0; i < AHEAD_MAX; i++) {
		struct ahead *a = &ahead[i];

		if (!a->nx || a->claimed)
			continue;
		for (j = 0; j < n && (want[j].node != a->node || want[j].vpid != a->vpid); j++)
			;
		if (j == n)
			ahead_close(a);
	}
	for (j = 0; j < n; j++) {
		struct ahead *a = NULL, *spare = NULL;

		for (i = 0; i < AHEAD_MAX; i++) {
			if (ahead[i].nx && ahead[i].node == want[j].node)
				a = &ahead[i];
			else if (!ahead[i].nx && !spare)
				spare = &ahead[i];
		}
		if (want[j].early) {
			npid = want[j].npid;
			memcpy(pid, want[j].pid, sizeof(pid));
		} else {
			npid = ahead_pids(want[j].node, want[j].vpid, pid);
		}
		if (!npid || (a && (a->claimed || (a->npid == npid &&
						   !memcmp(a->pid, pid, npid * sizeof(*pid))))))
			continue;
		if (!a) {
			int src = foreign_src[want[j].node];

			band = nx_band(want[j].node, src, dvr_src_base);
			if (!spare || band < 0 || fe_vtuner(src))
				continue;
			a = spare;
			if (line_init(&a->line, AHEAD_MS))
				continue;
			a->nx = nx_open(band);
			if (!a->nx) {
				line_free(&a->line);
				continue;
			}
			a->node = want[j].node;
			a->band = band;
			a->vpid = want[j].vpid;
			a->early = want[j].early;
			if (debug)
				say("demux%d: picture pid %04X %s", a->node, a->vpid,
				    a->early ? "read from its start" : "kept ready");
		}
		a->npid = npid;
		memcpy(a->pid, pid, sizeof(a->pid));
		nx_pids(a->nx, pid, npid);
	}
	mutex_unlock(&ahead_mtx);
}

static int ahead_fn(void *arg)
{
	unsigned long next = jiffies;
	int i, n;

	while (!kthread_should_stop()) {
		if (!time_before(jiffies, next)) {
			ahead_plan();
			next = jiffies + HZ / 10;
		}
		n = 0;
		mutex_lock(&ahead_mtx);
		for (i = 0; i < AHEAD_MAX; i++)
			if (ahead[i].nx) {
				ahead_read(&ahead[i]);
				n++;
			}
		mutex_unlock(&ahead_mtx);
		if (n)
			msleep_interruptible(10);
		else
			schedule_timeout_interruptible(HZ / 10);
	}
	mutex_lock(&ahead_mtx);
	for (i = 0; i < AHEAD_MAX; i++)
		ahead_close(&ahead[i]);
	mutex_unlock(&ahead_mtx);
	return 0;
}

static void ahead_wake(void)
{
	if (ahead_task)
		wake_up_process(ahead_task);
}

static struct ahead *ahead_of(int node)
{
	int i;

	for (i = 0; i < AHEAD_MAX; i++)
		if (ahead[i].nx && ahead[i].node == node)
			return &ahead[i];
	return NULL;
}

/* a path that starts on a service kept ready waits for its picture decoder:
 * what came before that would be lost. Under the lock. */
static void ahead_claim(struct dpath *dp)
{
	struct ahead *a;
	int i;

	if (!ahead_task || !READ_ONCE(ahead_on) || !nd[dp->node].automatic ||
	    nd[dp->node].paths != 1)
		return;
	mutex_lock(&ahead_mtx);
	a = ahead_of(dp->node);
	for (i = 0; a && i < MAX_FCC; i++) {
		const struct fccdev *c = &fcc[i];

		if (!READ_ONCE(c->f) || READ_ONCE(c->vpid) != a->vpid ||
		    !(READ_ONCE(c->pending) || READ_ONCE(c->taken) || READ_ONCE(c->driving)))
			continue;
		a->claimed = true;
		dp->ahead = true;
		dp->ahead_until = jiffies + msecs_to_jiffies(AHEAD_WAIT_MS);
		WRITE_ONCE(dp->ahead_go, READ_ONCE(c->taken) && READ_ONCE(c->played));
		break;
	}
	mutex_unlock(&ahead_mtx);
}

static void ahead_unclaim(int node)
{
	struct ahead *a;

	mutex_lock(&ahead_mtx);
	a = ahead_of(node);
	if (a)
		a->claimed = false;
	mutex_unlock(&ahead_mtx);
}

/* a picture taken over with no start from the keep due: the main picture
 * changed service on a path that runs already, see nodedelay.ahead. Under
 * fcc_mtx. */
static void ahead_reset(int node)
{
	int i;

	if (node < 0 || node >= MAX_NODES)
		return;
	mutex_lock(&lock);
	for (i = 0; i < MAX_PATHS; i++)
		if (paths[i].node == node && paths[i].ahead)
			break;
	if (i == MAX_PATHS)
		nd[node].ahead = 0;
	mutex_unlock(&lock);
}

/* the picture decoder of a node started */
static void ahead_go(int node)
{
	int i;

	for (i = 0; i < MAX_PATHS; i++)
		if (paths[i].node == node) {
			WRITE_ONCE(paths[i].ahead_go, true);
			if (worker[i])
				wake_up_process(worker[i]);
		}
}

struct ahead_key {
	struct line_cur cur;
	u64 ns, due_ns;		/* when it came, when its time is by the stream's clock */
	bool told;
};

/*
 * Into the path's line from the youngest key frame on whose time had come when
 * now - delay was live; the delay is set to fit. Gives the delay, -1 when there
 * is no key frame.
 */
static int ahead_fill(struct dpath *dp, struct pbpath *live, struct ahead *a, int delay_ms)
{
	struct ahead_key key[AHEAD_KEYS], *k = NULL;
	u64 now = now_ns(), ns, pcr = 0, pts, last = 0;
	struct slot *s = slot_for_pid(a->node, a->vpid);
	struct line_cur cur, at;
	u8 pkt[TS_LEN];
	size_t m = 0;
	int n = 0, i, ms;

	line_look_start(&a->line, &cur);
	for (at = cur; line_look(&cur, pkt, &ns); at = cur) {
		u16 pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
		int lead = AHEAD_PTS_MS;
		bool told = false;

		ts_pcr(pkt, &pcr);
		if (pid != a->vpid || !(pkt[3] & 0x20) || !pkt[4] || !(pkt[5] & 0x40))
			continue;
		if (pcr && s && dmxcsa_peek_pts(s, pkt, &pts)) {
			u64 d = div_u64((pts - pcr) & TS_MASK, 90);

			if (d < AHEAD_MS) {
				lead = d;
				told = true;
			}
		}
		/* before the first word's period, nothing opens it */
		if (a->early && !told)
			continue;
		if (n == AHEAD_KEYS)
			memmove(key, key + 1, --n * sizeof(*key));
		key[n].cur = at;
		key[n].ns = ns;
		key[n].due_ns = ns + (u64)lead * NSEC_PER_MSEC;
		key[n++].told = told;
	}
	if (!n)
		return -1;
	for (i = n - 1; i >= 0 && !k; i--)
		if (now >= key[i].due_ns + (u64)(delay_ms + AHEAD_HAND_MS) * NSEC_PER_MSEC)
			k = &key[i];
	if (!k)
		k = &key[0];
	ms = max_t(int, delay_ms, (int)div_s64((s64)(now - k->due_ns), NSEC_PER_MSEC) - AHEAD_HAND_MS);

	cur = k->cur;
	while (line_look(&cur, pkt, &ns)) {
		u16 pid = ((pkt[1] & 0x1f) << 8) | pkt[2];

		if (pid != a->vpid && ns + (u64)AHEAD_SOUND_MS * NSEC_PER_MSEC < k->due_ns)
			continue;
		if (m && (ns != last || m + TS_LEN > BUFSZ)) {
			line_push(&live->line, (u8 *)dp->obuf, m, last, ms);
			m = 0;
		}
		memcpy(dp->obuf + m, pkt, TS_LEN);
		m += TS_LEN;
		last = ns;
	}
	if (m)
		line_push(&live->line, (u8 *)dp->obuf, m, last, ms);
	say("demux%d: starts %u ms back on a key frame kept ready, %d of %d, its time %u ms after it%s, delay %d ms",
	    dp->node, (unsigned int)div_u64(now - k->ns, NSEC_PER_MSEC), (int)(k - key) + 1, n,
	    (unsigned int)div_u64(k->due_ns - k->ns, NSEC_PER_MSEC), k->told ? "" : " (guessed)", ms);
	return ms;
}

/* the path takes over what was kept ready, the recpump with it. Under the lock,
 * by the path's own worker. */
static void ahead_take(struct dpath *dp)
{
	struct pbpath *live = dp->live;
	struct ahead *a;
	int ms;

	dp->ahead = false;
	mutex_lock(&dp->rd_lock);
	mutex_lock(&ahead_mtx);
	a = ahead_of(dp->node);
	if (a && live && live->delayed && !tap_up(dp)) {
		ahead_read(a);
		if (nd[dp->node].paths == 1) {
			ms = ahead_fill(dp, live, a, nd[dp->node].ms);
			if (ms > 0) {
				nd[dp->node].ms = min(ms, MAX_DELAY_MS);
				nd[dp->node].ahead = nd[dp->node].ms;
			}
		}
		dp->nx = a->nx;
		WRITE_ONCE(dp->nx_band, a->band);
		dp->read_ns = 0;
		dp->carry_n = 0;
		dp->waiting = 0;
		a->nx = NULL;
		line_free(&a->line);
		memset(a, 0, sizeof(*a));
	} else if (a) {
		a->claimed = false;
	}
	mutex_unlock(&ahead_mtx);
	mutex_unlock(&dp->rd_lock);
	tap_sync(dp);
}

static void ahead_start(void)
{
	struct task_struct *t;

	if (!n_fcc_fops || !nx_usable())
		return;
	ahead_buf = vmalloc(BUFSZ);
	if (!ahead_buf)
		return;
	t = kthread_create(ahead_fn, NULL, "dmxcsa-fcc");
	if (IS_ERR(t))
		return;
	reader_prio(t);
	ahead_task = t;
	wake_up_process(t);
}

static void ahead_stop(void)
{
	if (ahead_task)
		kthread_stop(ahead_task);
	ahead_task = NULL;
	vfree(ahead_buf);
	ahead_buf = NULL;
}

/*
 * The devices have no place in the dvb adapter, so their tables are found
 * through the driver's ioctl function: every table in its module that
 * carries it and its release.
 */
static void hook_fcc(void)
{
	unsigned long ioc = kallsyms_lookup_name(FCC_IOCTL_SYM);
	unsigned long rel = kallsyms_lookup_name("video_primer_release");
	unsigned long base, size, a;
	struct module *mod;
	int i;

	if (!ioc || !rel || !nav)
		return;
	preempt_disable();
	mod = dmxcsa_module_at(ioc);
	preempt_enable();
	if (!mod)
		return;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	base = (unsigned long)mod->mem[MOD_DATA].base;
	size = mod->mem[MOD_DATA].size;
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(4, 5, 0)
	base = (unsigned long)mod->core_layout.base;
	size = mod->core_layout.size;
#else
	base = (unsigned long)mod->module_core;
	size = mod->core_size;
#endif
	for (a = ALIGN(base, sizeof(long));
	     a + sizeof(struct file_operations) <= base + size && n_fcc_fops < MAX_FCC;
	     a += sizeof(long)) {
		struct file_operations *fo = (struct file_operations *)a;

		if ((unsigned long)fo->unlocked_ioctl == ioc &&
		    (unsigned long)fo->release == rel)
			fcc_fops[n_fcc_fops++] = fo;
	}
	if (!n_fcc_fops)
		return;
	fcc_orig = (long (*)(struct file *, unsigned int, unsigned long))ioc;
	fcc_release_orig = (int (*)(struct inode *, struct file *))rel;
	for (i = 0; i < n_fcc_fops; i++) {
		fcc_fops[i]->unlocked_ioctl = fcc_ioctl_hook;
		fcc_fops[i]->release = fcc_release_hook;
	}
	say("fast channel change: %d devices", n_fcc_fops);
}

static void unhook_fcc(void)
{
	int i, n = n_fcc_fops, waited = 0;

	for (i = 0; i < n; i++) {
		if (fcc_fops[i]->unlocked_ioctl == fcc_ioctl_hook) {
			fcc_fops[i]->unlocked_ioctl = fcc_orig;
			fcc_fops[i]->release = fcc_release_orig;
		}
	}
	while (atomic_read(&fcc_inflight) && waited++ < 100)
		msleep(100);
	n_fcc_fops = 0;		/* no more work queued */
	cancel_delayed_work_sync(&fcc_dwork);
	mutex_lock(&fcc_mtx);
	for (i = 0; i < MAX_FCC; i++)
		if (fcc[i].f)
			fcc_give(&fcc[i]);
	mutex_unlock(&fcc_mtx);
}

/* ------------------------------------------------------------ reporting */

/*
 * What the status page counts. The page shows it twice: since the module was
 * loaded, and since the service now playing came up - there the numbers are
 * the difference to what was counted when it did.
 */
struct stats {
	u64 reads, bytes, writes, werrs;
	u64 scrambled, descrambled, nokey, probes, pes_ok, pes_bad;
	u64 ioctl, ioctl_known, cw[2];
	u64 moved, back, carried, stc, restarts, fcc_taken;
	u64 tap_ovf, tap_cc, tap_again, tap_split;
	u64 pace_late, pace_close, pace_rebase, pace_drop;
	u64 cpu_worker, cpu_reader;	/* ns our threads ran */
};

/* the time a set of our threads ran, as the scheduler counts it */
static u64 threads_ns(struct task_struct *const *t)
{
	u64 ns = 0;
	int i;

	for (i = 0; i < MAX_PATHS; i++)
		if (t[i])
			ns += READ_ONCE(task_runtime_ns(t[i]));
	return ns;
}

/*
 * The load of the last second for the status page: once a second the time
 * our threads ran against the time all online cores had, as the cpu line of
 * /proc/stat counts the box. Only while a path runs: a path coming up starts
 * it, and with the last one gone the load is 0 and nothing ticks.
 */
static void load_work_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(load_dwork, load_work_fn);
static u64 tick_ns, load_worker_ns, load_reader_ns;	/* at the last tick */
static u32 load_worker, load_reader;	/* tenths of a percent, the last second */
static bool load_stop;

static void load_work_fn(struct work_struct *w)
{
	u64 now = now_ns();
	u64 wk = threads_ns(worker), rd = threads_ns(reader);
	u64 all = (now - tick_ns) * num_online_cpus();
	bool running = false;
	int i;

	for (i = 0; i < MAX_PATHS; i++)
		if (READ_ONCE(paths[i].node) >= 0)
			running = true;
	if (!running) {
		WRITE_ONCE(load_worker, 0);
		WRITE_ONCE(load_reader, 0);
		tick_ns = 0;
		return;
	}
	if (tick_ns && all) {
		WRITE_ONCE(load_worker, (u32)div64_u64((wk - load_worker_ns) * 1000, all));
		WRITE_ONCE(load_reader, (u32)div64_u64((rd - load_reader_ns) * 1000, all));
	}
	tick_ns = now;
	load_worker_ns = wk;
	load_reader_ns = rd;
	if (!READ_ONCE(load_stop))
		queue_delayed_work(system_long_wq, &load_dwork, HZ);
}

static void stats_take(struct stats *s)
{
	s->reads = st_reads;
	s->bytes = st_bytes;
	s->writes = st_writes;
	s->werrs = st_werrs;
	s->scrambled = st_scrambled;
	s->descrambled = st_descrambled;
	s->nokey = st_nokey;
	s->probes = st_probes;
	s->pes_ok = st_pes_ok;
	s->pes_bad = st_pes_bad;
	s->ioctl = st_ioctl;
	s->ioctl_known = st_ioctl_known;
	s->cw[0] = st_cw[0];
	s->cw[1] = st_cw[1];
	s->moved = st_moved;
	s->back = st_back;
	s->carried = st_carried;
	s->stc = st_stc;
	s->restarts = st_restarts;
	s->fcc_taken = st_fcc_taken;
	s->tap_ovf = st_tap_ovf;
	s->tap_cc = st_tap_cc;
	s->tap_again = st_tap_again;
	s->tap_split = st_tap_split;
	s->pace_late = st_pace_late;
	s->pace_rebase = st_pace_rebase;
	s->pace_drop = st_pace_drop;
	s->pace_close = st_pace_close;
	s->cpu_worker = threads_ns(worker);
	s->cpu_reader = threads_ns(reader);
}

static struct stats zap_base;
static u64 zap_ns, st_services;

/*
 * A path came up with no other one running: a new service, and what the page
 * shows for it counts from here. Not where the same node's path was only set
 * up anew - after a dark period, or when the shadow moved - as its numbers
 * belong to the service still playing.
 */
static void stats_zap(int node)
{
	int i;

	stats_take(&zap_base);
	st_read_pause_ms = 0;
	st_read_slow_ms = 0;
	st_read_waiting = 0;
	st_out_pause_ms = 0;
	st_blk_span_sum = 0;
	st_blk_span_n = 0;
	st_blk_span_max = 0;
	/* the time over the change of service is no pause */
	for (i = 0; i < MAX_PATHS; i++)
		paths[i].wrote_ns = 0;
	zap_ns = now_ns();
	zap_node = node;
	st_services++;
}

#define LABEL	"  %-12s"
#define CONT	"              "	/* a value going on in the next line */

static void label(struct seq_file *m, const char *l)
{
	seq_printf(m, LABEL, l);
}

/*
 * How the cores are clocked right now: a governor that keeps them low slows
 * the descrambler down and leaves the decoder short. Each frequency domain once,
 * by the first core of it, the governor behind them all - behind each where
 * they differ.
 */
#ifdef CONFIG_CPU_FREQ
static const char *cpufreq_gov(const struct cpufreq_policy *pol)
{
	if (pol->governor)
		return pol->governor->name;
	return pol->policy == CPUFREQ_POLICY_PERFORMANCE ? "performance" : "powersave";
}
#endif

/* without cpufreq the cores run at one rate; the Broadcom MIPS kernels tell it,
 * on the STM SH4 boxes it is the kernel's cpu clock */
static void show_fixed_clock(struct seq_file *m)
{
	struct file *f;
	unsigned int khz = 0;
	char b[16];
	ssize_t n;

#ifdef __sh__
	struct clk *c = clk_get(NULL, "cpu_clk");

	if (!IS_ERR(c)) {
		khz = clk_get_rate(c) / 1000;
		clk_put(c);
	}
	if (khz) {
		seq_printf(m, "%u MHz (no scaling)", khz / 1000);
		return;
	}
#endif
	f = filp_open("/sys/devices/platform/brcmstb/cpu_khz", O_RDONLY, 0);
	if (!IS_ERR(f)) {
		n = kread(f, b, sizeof(b) - 1);
		filp_close(f, NULL);
		if (n > 0) {
			b[n] = 0;
			if (kstrtouint(strim(b), 10, &khz))
				khz = 0;
		}
	}
	if (khz)
		seq_printf(m, "%u MHz (no scaling)", khz / 1000);
	else
		seq_puts(m, "no cpu frequency scaling");
}

/* a path came up: tick, if not ticking yet */
static void load_kick(void)
{
	if (!READ_ONCE(load_stop))
		queue_delayed_work(system_long_wq, &load_dwork, 0);
}

static void show_load(struct seq_file *m)
{
	u32 w = READ_ONCE(load_worker), r = READ_ONCE(load_reader), t = w + r;
	unsigned int cores = num_online_cpus();

	label(m, "load");
	seq_printf(m, "%u.%u %% of %u core%s (worker %u.%u, tap reader %u.%u)\n",
		   t / 10, t % 10, cores, cores == 1 ? "" : "s", w / 10, w % 10, r / 10, r % 10);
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
				/* the image may cap the cores below what they can do */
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
	if (!n)
		show_fixed_clock(m);
	seq_puts(m, "\n");
}

/*
 * The picture the service sends, as the first video decoder's driver files
 * tell: the sizes in hex, on Amlogic in decimal under /sys, the frame rate in
 * thousandths. Read before the lock, the driver takes its own on the way.
 */
static void video_text(char *out, size_t size)
{
	unsigned int x, y, fr;
	int len;

#ifdef CONFIG_AMLOGIC_DRIVER
	x = file_uint("/sys/class/video/frame_width", 10);
	y = file_uint("/sys/class/video/frame_height", 10);
#else
	x = file_uint("/proc/stb/vmpeg/0/xres", 16);
	y = file_uint("/proc/stb/vmpeg/0/yres", 16);
#endif
	if (!x || !y) {
		snprintf(out, size, "none");
		return;
	}
	len = scnprintf(out, size, "%ux%u %s", x, y,
			file_uint("/proc/stb/vmpeg/0/progressive", 16) ? "progressive" : "interlaced");
	fr = file_uint("/proc/stb/vmpeg/0/framerate", 10);
	if (fr % 1000)
		len += scnprintf(out + len, size - len, ", %u.%03u fps", fr / 1000, fr % 1000);
	else if (fr)
		scnprintf(out + len, size - len, ", %u fps", fr / 1000);
}

/*
 * /sys/module/dmxcsa/outputs: a line for each place descrambled data goes to,
 * for a monitor to go through them one by one: the decoders first, then the
 * readers (recordings, timeshift, streams; on DreamOS also its picture in
 * picture and sound). The node, then key=value pairs: who it is, its state,
 * then its counts since it came up - a line per service and decoder, or per
 * reader. - = not known or none.
 *
 *   sid     the program number its node was told, for a reader its own
 *   tsid    the transport stream of the node, from its pat, sdt or eit
 *   onid    the network of it, from the sdt or eit
 *   role    main: it feeds decoder 0, pip: another one, or a reader that
 *           decodes a picture in picture itself (DreamOS), audio: a reader
 *           on the main picture's sound alone (DreamNextGen), dvr: a
 *           recording, timeshift or stream
 *   dec     the decoders it feeds
 *   decsid  the service of each decoder, as dec= lists them
 *   ecm     ca system:ecm pid from the pmt whose ecms are read, the one in
 *           use; / between them while the softcam tries several. A group
 *           per decoder as dec= lists them, for a reader one for its
 *           service; an empty group = none known
 *   even, odd       control words taken
 *   delay, auto     the delay line in ms, and whether it grows by itself
 *   video, fps      that decoder's picture as its driver files tell
 *   since   ms since the path came up
 */
struct pathline {
	int node;
	u16 sid;
	unsigned int decs;		/* bits: the decoders it feeds */
	unsigned int vids;		/* bits: those with a picture filter */
	u16 dsid[8];			/* the service of each, 0 = not known */
	u8 dsh[8];			/* the shadow of each plus one, 0 = none */
	bool reader;
	bool main_tap;			/* see rdr_is_main() */
	struct rdrsnap rs;		/* its pids, for the rest after the lock */
	const char *role;		/* a reader's, see rdr_role() */
	struct engine_count c;
	u64 bytes, werrs, dropped, since_ms;
	int delay;
	bool automatic;
	u32 tsid, onid;			/* see ts_read() */
	int fe;				/* the tuner feeding the node, -1 = none known */
	int key;			/* parity the output is in, -1 = none */
	u64 raises;			/* of the node's automatic delay */
	int ahead;			/* see nodedelay */
	int lead;			/* ms the last word came early, < 0 late */
	bool has_lead;
};

#define PATHLINES	(MAX_PATHS + MAX_RDR)

/* the picture of one decoder, read without the lock */
static int path_video(char *b, size_t n, int id, unsigned int *fps)
{
	char f[40];
	unsigned int x, y;

	*fps = 0;
#ifdef CONFIG_AMLOGIC_DRIVER
	if (id)
		return scnprintf(b, n, "-");
	x = file_uint("/sys/class/video/frame_width", 10);
	y = file_uint("/sys/class/video/frame_height", 10);
#else
	snprintf(f, sizeof(f), "/proc/stb/vmpeg/%d/xres", id);
	x = file_uint(f, 16);
	snprintf(f, sizeof(f), "/proc/stb/vmpeg/%d/yres", id);
	y = file_uint(f, 16);
#endif
	if (!x || !y)
		return scnprintf(b, n, "-");
	snprintf(f, sizeof(f), "/proc/stb/vmpeg/%d/framerate", id);
	*fps = file_uint(f, 10) / 1000;
	snprintf(f, sizeof(f), "/proc/stb/vmpeg/%d/progressive", id);
	return scnprintf(b, n, "%ux%u%c", x, y, file_uint(f, 16) ? 'p' : 'i');
}

static void rdr_snap(int i, struct rdrsnap *s)
{
	unsigned long flags;

	spin_lock_irqsave(&rdrlock, flags);
	s->node = rdr[i].node;
	s->npid = rdr[i].npid;
	memcpy(s->pid, rdr[i].pid, sizeof(s->pid));
	spin_unlock_irqrestore(&rdrlock, flags);
}

/* the service whose pmt names most of a reader's pids, else the oldest pmt
 * filter running on its node, 0 = not known */
static u16 rdr_sid(const struct rdrsnap *r)
{
	u16 sid[MAX_TAP], best = 0;
	int n[MAX_TAP], j, k, most = 0;

	for (j = 0; j < r->npid; j++) {
		sid[j] = pid_sid(r->node, r->pid[j]);
		n[j] = 0;
		if (!sid[j])
			continue;
		for (k = 0; sid[k] != sid[j]; k++)
			;
		if (++n[k] > most) {
			most = n[k];
			best = sid[k];
		}
	}
	return best ? best : node_sid(r->node);
}

#ifndef DMXCSA_NEUTRINO
#define PID_VIDEO	1
#define PID_AUDIO	2

/* what the pmts on the node name the pid as: PID_VIDEO, PID_AUDIO, 0 */
static int pid_kind(int node, int pid)
{
	unsigned long flags;
	int i, j, kind = 0;

	spin_lock_irqsave(&pmtlock, flags);
	for (i = 0; i < MAX_PMTF; i++)
		if (pmtc[i].nes && pmtc[i].node == node)
			for (j = 0; j < pmtc[i].nes; j++)
				if (pmtc[i].es[j] == pid)
					kind |= (pmtc[i].video & (1U << j) ? PID_VIDEO : 0) |
						(pmtc[i].audio & (1U << j) ? PID_AUDIO : 0);
	spin_unlock_irqrestore(&pmtlock, flags);
	return kind;
}
#endif

/*
 * What a reader is. Recordings, timeshift and streams always carry the pat:
 * "dvr". A tap without it is one DreamOS decodes off itself: with a picture
 * a picture in picture, "pip", with sound only the sound of the main
 * picture, "audio", as DreamNextGen plays it apart from the picture.
 *
 * Neutrino is the exception: it builds the pat and pmt itself and records
 * only video, audio and pcr, so a reader never carries the pat and the test
 * below would read a recording as a pip. Neutrino has no self-decoding pip
 * or audio tap anyway - every reader there is a recording, timeshift or
 * stream -, so the Neutrino build calls them all "dvr".
 */
static const char *rdr_role(const struct rdrsnap *r)
{
#ifdef DMXCSA_NEUTRINO
	return "dvr";
#else
	int j, kind, all = PID_AUDIO, any = 0;

	for (j = 0; j < r->npid; j++) {
		if (!r->pid[j])
			return "dvr";
		kind = pid_kind(r->node, r->pid[j]);
		any |= kind;
		all &= kind;
	}
	if (any & PID_VIDEO)
		return "pip";
	return r->npid && all ? "audio" : "dvr";
#endif
}

/*
 * A picture tap that is the main picture itself: where userspace feeds the
 * first picture decoder from a tap of its own (the GTX Combo), the node's
 * first decoder has its sound and clock filters and no picture filter, and
 * the tap reads the picture of that decoder's service. The oldest such tap is
 * the main picture, a later one a picture in picture of the same service.
 *
 * It gets no line of its own: the clock filter on the picture's pid takes the
 * whole picture onto the shadow, so the path's line counts it already, and the
 * tap takes each packet from the path's work (the memo in engine.c).
 */
static bool rdr_is_main(const struct pathline *ls, int n, int r)
{
	int j;

	if (strcmp(ls[r].role, "pip") || !ls[r].sid)
		return false;
	for (j = 0; j < n; j++)
		if (!ls[j].reader && ls[j].node == ls[r].node && (ls[j].decs & 1) &&
		    !(ls[j].vids & 1) && ls[j].dsid[0] == ls[r].sid)
			break;
	if (j == n)
		return false;
	for (j = 0; j < n; j++)
		if (j != r && ls[j].reader && ls[j].node == ls[r].node &&
		    ls[j].sid == ls[r].sid && !strcmp(ls[j].role, "pip") &&
		    ls[j].since_ms > ls[r].since_ms)
			return false;
	return true;
}

/* under the lock */
static void pathline_fill(struct pathline *l, struct pbpath *p, u64 now)
{
	unsigned long flags;
	int i;

	l->node = p->node;
	l->sid = node_sid(p->node);
	l->key = -1;
	l->c = p->base;
	for (i = 0; i < MAX_SLOTS; i++) {
		engine_count_add(p->eng[i], &l->c);
		if (l->key < 0)
			l->key = engine_parity(p->eng[i]);
		if (!l->has_lead)
			l->has_lead = engine_lead(p->eng[i], &l->lead);
	}
	l->bytes = p->bytes;
	l->werrs = p->werrs;
	l->dropped = p->dropped_base + (p->delayed ? p->line.dropped : 0);
	l->since_ms = div_u64(now - p->start_ns, NSEC_PER_MSEC);
	l->delay = nd[p->node].ms;
	l->automatic = nd[p->node].automatic;
	l->raises = nd[p->node].raises;
	l->ahead = nd[p->node].ahead;
	/* as userspace set it last; a dvr or nothing seen yet is no tuner */
	i = READ_ONCE(foreign_src[p->node]);
	l->fe = i >= DMX_SOURCE_FRONT0 && i < dvr_src_base ? i - DMX_SOURCE_FRONT0 : -1;
	spin_lock_irqsave(&pmtlock, flags);
	l->tsid = nd_tsid[p->node];
	l->onid = nd_onid[p->node];
	spin_unlock_irqrestore(&pmtlock, flags);
}

/* a service, stream or network id: 0x10000 | id for the stream ones, 0 = not
 * known, which is "-" */
static int pl_id(char *b, size_t n, u32 id)
{
	return id ? scnprintf(b, n, "0x%04X", id & 0xffff) : scnprintf(b, n, "-");
}

static ssize_t outputs_show(MODATTR_CONST struct module_attribute *a, MODATTR_OWNER *k,
			  char *buf)
{
	struct pathline *ls = kcalloc(PATHLINES, sizeof(*ls), GFP_KERNEL);
	u64 now = ktime_get_ns();
	int i, j, n = 0, len = 0, mark;

	if (!ls)
		return -ENOMEM;
	mutex_lock(&lock);
	for (i = 0; i < MAX_PATHS && n < PATHLINES; i++) {
		struct dpath *dp = &paths[i];

		if (dp->node < 0 || !dp->live)
			continue;
		pathline_fill(&ls[n], dp->live, now);
		for (j = 0; j < MAX_DEC; j++) {
			int id = dec[j].par.pes_type / 5;

			if (!dec[j].f || dec[j].node != dp->node || dec[j].par.pes_type % 5 > 1 ||
			    id >= 32)
				continue;
			ls[n].decs |= 1U << id;
			if (dec[j].par.pes_type % 5 == 1)
				ls[n].vids |= 1U << id;
			if (id < 8 && !ls[n].dsid[id])
				ls[n].dsid[id] = pid_sid(dp->node, dec[j].par.pid);
			if (id < 8 && !ls[n].dsh[id] && dec[j].sh && dec[j].shn < 255)
				ls[n].dsh[id] = dec[j].shn + 1;
		}
		/* the service of its first decoder, where its pmt tells */
		if (ls[n].decs && __ffs(ls[n].decs) < 8 && ls[n].dsid[__ffs(ls[n].decs)])
			ls[n].sid = ls[n].dsid[__ffs(ls[n].decs)];
		n++;
	}
	for (i = 0; i < MAX_RDR && n < PATHLINES; i++) {
		if (!rdr[i].f || !rdr[i].p)
			continue;
		pathline_fill(&ls[n], rdr[i].p, now);
		ls[n].reader = true;
		rdr_snap(i, &ls[n].rs);
		n++;
	}
	mutex_unlock(&lock);

	for (i = 0; i < n; i++)
		if (ls[i].reader) {
			ls[i].role = rdr_role(&ls[i].rs);
			ls[i].sid = rdr_sid(&ls[i].rs);
		}
	for (i = 0; i < n; i++)
		if (ls[i].reader && rdr_is_main(ls, n, i))
			ls[i].main_tap = true;

	for (i = 0; i < n; i++) {
		struct pathline *l = &ls[i];
		unsigned int fps = 0;
		int first = l->decs ? __ffs(l->decs) : -1;

		if (l->main_tap)
			continue;

		/* who: node, service, transport stream, role, decoders */
		len += scnprintf(buf + len, PAGE_SIZE - len, "demux%d fe=", l->node);
		if (l->fe >= 0)
			len += scnprintf(buf + len, PAGE_SIZE - len, "%d", l->fe);
		else
			len += scnprintf(buf + len, PAGE_SIZE - len, "-");
		len += scnprintf(buf + len, PAGE_SIZE - len, " sid=");
		len += pl_id(buf + len, PAGE_SIZE - len, l->sid);
		len += scnprintf(buf + len, PAGE_SIZE - len, " tsid=");
		len += pl_id(buf + len, PAGE_SIZE - len, l->tsid);
		len += scnprintf(buf + len, PAGE_SIZE - len, " onid=");
		len += pl_id(buf + len, PAGE_SIZE - len, l->onid);
		len += scnprintf(buf + len, PAGE_SIZE - len, " role=%s dec=",
				 l->reader ? l->role :
				 (l->decs & 1) ? "main" : l->decs ? "pip" : "main");
		if (!l->decs)
			len += scnprintf(buf + len, PAGE_SIZE - len, "-");
		for (j = 0; j < 32; j++)
			if (l->decs & (1U << j))
				len += scnprintf(buf + len, PAGE_SIZE - len, "%s%d",
						 j == first ? "" : ",", j);
		/* the shadow each decoder runs via; readers have none */
		len += scnprintf(buf + len, PAGE_SIZE - len, " shadow=");
		if (!l->decs)
			len += scnprintf(buf + len, PAGE_SIZE - len, "-");
		for (j = 0; j < 32; j++)
			if (l->decs & (1U << j)) {
				if (j != first)
					len += scnprintf(buf + len, PAGE_SIZE - len, ",");
				if (j < 8 && l->dsh[j])
					len += scnprintf(buf + len, PAGE_SIZE - len, "demux%d",
							 l->dsh[j] - 1);
				else
					len += scnprintf(buf + len, PAGE_SIZE - len, "-");
			}
		len += scnprintf(buf + len, PAGE_SIZE - len, " decsid=");
		if (!l->decs)
			len += scnprintf(buf + len, PAGE_SIZE - len, "-");
		for (j = 0; j < 32; j++)
			if (l->decs & (1U << j)) {
				if (j != first)
					len += scnprintf(buf + len, PAGE_SIZE - len, ",");
				len += pl_id(buf + len, PAGE_SIZE - len, j < 8 ? l->dsid[j] : 0);
			}

		/* state: ecm pids, keys, delay, picture, age */
		len += scnprintf(buf + len, PAGE_SIZE - len, " ecm=");
		mark = len;
		if (l->reader)
			len += sid_ecm(buf + len, PAGE_SIZE - len, l->node, l->sid, "/", NULL);
		for (j = 0; j < 32 && !l->reader; j++)
			if (l->decs & (1U << j)) {
				if (j != first)
					len += scnprintf(buf + len, PAGE_SIZE - len, ",");
				if (j < 8)
					len += sid_ecm(buf + len, PAGE_SIZE - len, l->node,
						       l->dsid[j], "/", NULL);
			}
		if (len == mark)
			len += scnprintf(buf + len, PAGE_SIZE - len, "-");
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 " even=%llu odd=%llu key=%s lead=",
				 l->c.cw[0], l->c.cw[1],
				 l->key < 0 ? "-" : l->key ? "odd" : "even");
		if (l->has_lead)
			len += scnprintf(buf + len, PAGE_SIZE - len, "%d", l->lead);
		else
			len += scnprintf(buf + len, PAGE_SIZE - len, "-");
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 " delay=%d auto=%d raised=%llu ahead=%d video=",
				 l->delay, l->automatic, l->raises, l->ahead);
		if (first >= 0)
			len += path_video(buf + len, PAGE_SIZE - len, first, &fps);
		else
			len += scnprintf(buf + len, PAGE_SIZE - len, "-");
		len += scnprintf(buf + len, PAGE_SIZE - len, " fps=%u since=%llu", fps, l->since_ms);

		/* counts since the path came up */
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 " scrambled=%llu descrambled=%llu nokey=%llu pesbad=%llu"
				 " dropped=%llu werrs=%llu bytes=%llu",
				 l->c.scrambled, l->c.descrambled, l->c.nokey, l->c.pes_bad,
				 l->dropped, l->werrs, l->bytes);
		len += scnprintf(buf + len, PAGE_SIZE - len, "\n");
	}
	kfree(ls);
	return len;
}

static struct module_attribute outputs_attr = __ATTR_RO(outputs);

/* the share of one core the threads ran over a span, to a tenth, for a
 * section's heading */
static void seq_cpu(struct seq_file *m, u64 worker_ns, u64 reader_ns, u64 span)
{
	u64 w = span ? div64_u64(worker_ns * 1000, span) : 0;
	u64 r = span ? div64_u64(reader_ns * 1000, span) : 0;
	u64 t = w + r;
	u32 wt, rt, tt;

	t = div_u64_rem(t, 10, &tt);
	w = div_u64_rem(w, 10, &wt);
	r = div_u64_rem(r, 10, &rt);
	seq_printf(m, ", cpu %llu.%u %% of a core (worker %llu.%u, tap reader %llu.%u)",
		   t, tt, w, wt, r, rt);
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

static const char *pes_name(int t, char *b, size_t n)
{
	static const char *const name[] = { "audio", "video", "teletext", "subtitle", "pcr" };

	if (t < 0 || t >= 20)
		return "other";
	if (t < 5)
		return name[t];
	snprintf(b, n, "%s%d", name[t % 5], t / 5);
	return b;
}

/* by chance about one half in 256 passes; a quarter is the softcam */
static bool cw_bent(void)
{
	return st_cw_halves >= 8 && st_cw_sum * 4 >= st_cw_halves;
}

/*
 * The tap, for /proc: a word for its kind, then where it comes from and how
 * it hands over - continuous, or in blocks the pace spreads out again.
 *   recpump    a recpump on the tuner's parser band, see nexus_tap.c
 *   demux      the demux node's tap, the usual way
 *   recording  the same, set up the way a recording sets its own up
 *   paced      either of the two, handing over in blocks
 *   none       no tap
 */
#define TAP_KIND	"%-11s"

static const char *tap_kind_now(void)
{
	if (nx_usable())
		return "recpump";
	if (tap_blocky && pace_on)
		return "paced";
	return tap_as_recording ? "recording" : "demux";
}

/* why a node runs on the driver's tap where the box has recpumps */
static const char *nx_why(int band)
{
	if (!nx_usable())
		return NULL;
	if (band == NX_VTUNER)
		return "from a vtuner";
	if (band == -1)
		return "no parser band";
	if (band >= 0)
		return "recpump refused";
	return NULL;
}

static void show_tap_kind(struct seq_file *m, const struct dpath *dp, bool more)
{
	int band = READ_ONCE(dp->nx_band);
	int gap = READ_ONCE(st_tap_gap);

	if (READ_ONCE(dp->nx)) {
		seq_printf(m, TAP_KIND "parser band %d", "recpump", band);
		if (more)
			seq_printf(m, " (demux%d)", dp->node);
		seq_puts(m, ", continuous");
	} else if (READ_ONCE(dp->tap)) {
		const char *how = dp->tap_rec ? "recording" : "demux";
		const char *why = nx_why(band);

		if (tap_blocky && pace_on) {
			seq_printf(m, TAP_KIND "demux%d (%s)", "paced", dp->node, how);
			if (why)
				seq_printf(m, ", %s", why);
			seq_puts(m, ", blocks");
			if (gap >= 0)
				seq_printf(m, " up to %d ms apart", gap);
			return;
		}
		seq_printf(m, TAP_KIND "demux%d", how, dp->node);
		if (why)
			seq_printf(m, ", %s", why);
		if (dp->tap_rec && tap_why)
			seq_printf(m, ", %s", tap_why);
		if (tap_blocky) {
			seq_puts(m, ", blocks");
			if (gap >= 0)
				seq_printf(m, " up to %d ms apart", gap);
			seq_puts(m, ", not paced (pace=0)");
		} else {
			seq_puts(m, ", continuous");
			if (gap >= 0)
				seq_printf(m, ", gaps up to %d ms", gap);
		}
	} else {
		seq_printf(m, TAP_KIND, "none");
		if (band >= 0)
			seq_printf(m, "recpump on parser band %d refused", band);
		else if (band == -1)
			seq_printf(m, "no parser band for demux%d", dp->node);
		else if (band == NX_VTUNER)
			seq_printf(m, "demux%d runs from a vtuner", dp->node);
		else
			seq_printf(m, "demux%d not set up yet", dp->node);
	}
}

static void show_since_load(struct seq_file *m)
{
	seq_puts(m, "\nsince load: ");
	seq_age(m, now_ns() - load_ns);
	seq_printf(m, ", %llu service%s", st_services, st_services == 1 ? "" : "s");
	seq_cpu(m, threads_ns(worker), threads_ns(reader), now_ns() - load_ns);
	seq_putc(m, '\n');

	label(m, "packets");
	seq_printf(m, "%llu scrambled, %llu descrambled, %llu without key\n",
		   st_scrambled, st_descrambled, st_nokey);
	label(m, "pes starts");
	seq_printf(m, "%llu ok, %llu bad\n", st_pes_ok, st_pes_bad);
	if (st_memo_hit || st_memo_miss) {
		label(m, "two paths");
		seq_printf(m, "%llu packets descrambled first, %llu taken from the other\n",
			   st_memo_miss, st_memo_hit);
	}
	label(m, "words");
	seq_printf(m, "even %llu, odd %llu", st_cw[0], st_cw[1]);
	if (st_cw_halves >= 8)
		seq_puts(m, cw_bent() ? ", crccws ENABLED" : ", crccws disabled (ok)");
	seq_putc(m, '\n');
	label(m, "ca ioctls");
	seq_printf(m, "%llu seen, %llu used, last on ca%d\n", st_ioctl, st_ioctl_known,
		   last_ca_id);
	label(m, "tap");
	seq_printf(m, TAP_KIND "%llu overflows, %llu continuity gaps,\n" CONT
		   "%llu split packets joined, set up again %llu times,\n" CONT
		   "%llu pids on their own", tap_kind_now(), st_tap_ovf, st_tap_cc,
		   st_tap_split, st_tap_again, st_tap_readd);
	if (st_tap_silent)
		seq_printf(m, ", %llu silent ones set up as a recording", st_tap_silent);
	seq_putc(m, '\n');
	if (st_pace_late || st_pace_rebase || st_pace_drop || tap_blocky) {
		label(m, "pace");
		seq_printf(m, "%llu late, %llu close, %llu rebased,\n"
			   CONT "%llu dropped, blocks %u KB\n",
			   st_pace_late, st_pace_close, st_pace_rebase,
			   st_pace_drop, pace_block_size() >> 10);
	}
	label(m, "decoders");
	seq_printf(m, "%llu filters moved, %llu back, %llu passed, started again ",
		   st_moved, st_back, st_carried);
	if (nav)
		seq_printf(m, "%llu,\n", st_restarts);
	else
		seq_puts(m, "never,\n");
	seq_printf(m, CONT "%llu clock queries", st_stc);
	if (n_fcc_fops)
		seq_printf(m, ", %llu fcc picture%s taken over", st_fcc_taken,
			   st_fcc_taken == 1 ? "" : "s");
	seq_putc(m, '\n');
	if (stm_pti_active()) {
		label(m, "pti");
		stm_pti_show(m);
	}
	if (relink) {
		label(m, "relinked");
		seq_printf(m, "%llu pids\n", st_relinks);
	}
	if (st_mosaic_held || st_mosaic_quiet) {
		label(m, "mosaic");
		seq_printf(m, "%llu starts waited for, %llu waits ended with windows missing\n",
			   st_mosaic_held, st_mosaic_quiet);
	}
	label(m, "io");
	seq_printf(m, "%llu reads (%llu MB), %llu writes, %llu write errors",
		   st_reads, st_bytes >> 20, st_writes, st_werrs);
	if (st_werrs)
		seq_printf(m, " (last %ld)", st_werr_last);
	seq_putc(m, '\n');
	if (st_xdrop) {
		label(m, "further");
		seq_printf(m, "%llu KB dropped, their dvr full\n", st_xdrop >> 10);
	}
	if (FEED_STOPS_WITH_OWNER) {
		label(m, "held back");
		seq_printf(m, "%llu KB while the owner stopped its filters\n", st_unfed >> 10);
	}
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
	if (st_rd_fed)
		seq_printf(m, ", %llu KB read along for the decoder", st_rd_fed >> 10);
	seq_putc(m, '\n');
}

/* the slot that carries the most of the service: its key table */
static struct slot *slot_main(void)
{
	struct slot *best = NULL;
	int i;

	for (i = 0; i < MAX_SLOTS; i++)
		if (slots[i].used && slots[i].algo == ALGO_CSA_ALT &&
		    (!best || slots[i].pkts_in > best->pkts_in))
			best = &slots[i];
	return best;
}

/* the pace of the service playing: the lead its decoder's stream runs with;
 * under the lock */
static void show_pace(struct seq_file *m, const struct stats *d)
{
	int i, lead = -1;
	u64 n;

	for (i = 0; i < MAX_PATHS; i++)
		if (paths[i].node >= 0 && paths[i].live && paths[i].live->pace.based) {
			lead = READ_ONCE(paths[i].live->pace.lead_ms);
			break;
		}
	seq_puts(m, "on: lead ");
	if (lead >= 0)
		seq_printf(m, "%d ms", lead);
	else
		seq_puts(m, "not set yet");
	seq_printf(m, ", blocks %u KB,\n", pace_block_size() >> 10);
	n = READ_ONCE(st_blk_span_n);
	if (n)
		seq_printf(m, CONT "a block spans %llu ms of the stream, the longest %u ms,\n",
			   div64_u64(READ_ONCE(st_blk_span_sum), n), READ_ONCE(st_blk_span_max));
	seq_printf(m, CONT "%llu late, %llu close, %llu rebased, %llu dropped\n",
		   d->pace_late, d->pace_close, d->pace_rebase, d->pace_drop);
}

/* under the lock; the picture read before it */
/* a stream or network id as ts_read() keeps it, in a column of its own */
static void show_ts(struct seq_file *m, const char *name, u32 id)
{
	if (id)
		seq_printf(m, "%s 0x%04X  ", name, id & 0xffff);
	else
		seq_printf(m, "%s -       ", name);
}

/* the service of each decoder, its transport stream and the ca system in
 * use; under the lock */
static void show_sids(struct seq_file *m)
{
	bool first = true;
	char ca[PMT_CAS * 10 + 1];
	int i, j, id;

	for (i = 0; i < MAX_PATHS; i++) {
		int node = paths[i].node, pid[8] = { 0 };
		unsigned int ids = 0;

		if (node < 0)
			continue;
		for (j = 0; j < MAX_DEC; j++) {
			id = dec[j].par.pes_type / 5;
			if (dec[j].f && dec[j].node == node && dec[j].par.pes_type % 5 <= 1 &&
			    id < 8 && !(ids & (1U << id))) {
				ids |= 1U << id;
				pid[id] = dec[j].par.pid;
			}
		}
		for (id = 0; id < 8; id++) {
			u16 sid;

			if (ids && !(ids & (1U << id)))
				continue;
			sid = ids ? pid_sid(node, pid[id]) : node_service(node);
			if (!sid && ids)
				sid = node_service(node);
			if (first)
				label(m, "service");
			else
				seq_puts(m, CONT);
			first = false;
			if (ids)
				seq_printf(m, "decoder %d  ", id);
			else
				seq_puts(m, "decoder -  ");
			if (sid)
				seq_printf(m, "0x%04X  ", sid);
			else
				seq_puts(m, "-       ");
			show_ts(m, "tsid", READ_ONCE(nd_tsid[node]));
			show_ts(m, "onid", READ_ONCE(nd_onid[node]));
			sid_ecm(ca, sizeof(ca), node, sid, " ", NULL);
			seq_printf(m, "ca %s\n", ca[0] ? ca : "-");
			if (!ids)
				break;
		}
	}
}

static void show_service(struct seq_file *m, int npaths, const char *video)
{
	struct stats now, d;
	struct slot *s;
	bool more = npaths > 1, first;
	size_t piece = 0;
	u64 age_ms = div_u64(now_ns() - zap_ns, NSEC_PER_MSEC);
	u32 kbit;
	int i;

	stats_take(&now);
	d.reads = now.reads - zap_base.reads;
	d.bytes = now.bytes - zap_base.bytes;
	d.writes = now.writes - zap_base.writes;
	d.werrs = now.werrs - zap_base.werrs;
	d.scrambled = now.scrambled - zap_base.scrambled;
	d.descrambled = now.descrambled - zap_base.descrambled;
	d.nokey = now.nokey - zap_base.nokey;
	d.probes = now.probes - zap_base.probes;
	d.pes_ok = now.pes_ok - zap_base.pes_ok;
	d.pes_bad = now.pes_bad - zap_base.pes_bad;
	d.cw[0] = now.cw[0] - zap_base.cw[0];
	d.cw[1] = now.cw[1] - zap_base.cw[1];
	d.tap_ovf = now.tap_ovf - zap_base.tap_ovf;
	d.tap_cc = now.tap_cc - zap_base.tap_cc;
	d.tap_again = now.tap_again - zap_base.tap_again;
	d.tap_split = now.tap_split - zap_base.tap_split;
	d.pace_late = now.pace_late - zap_base.pace_late;
	d.pace_rebase = now.pace_rebase - zap_base.pace_rebase;
	d.pace_drop = now.pace_drop - zap_base.pace_drop;
	d.pace_close = now.pace_close - zap_base.pace_close;

	seq_puts(m, "\nthis service: ");
	for (i = 0, first = true; i < MAX_PATHS; i++)
		if (paths[i].node >= 0) {
			seq_printf(m, "%sdemux%d -> demux%d", first ? "" : ", ",
				   paths[i].node, paths[i].sh);
			if (first && !READ_ONCE(paths[i].nx))
				piece = paths[i].tap_size;
			first = false;
		}
	seq_puts(m, ", for ");
	seq_age(m, now_ns() - zap_ns);
	seq_cpu(m, now.cpu_worker - zap_base.cpu_worker, now.cpu_reader - zap_base.cpu_reader,
		now_ns() - zap_ns);
	seq_puts(m, more ? " (numbers of all paths)\n" : "\n");

	label(m, "video");
	seq_printf(m, "%s\n", video);
	show_sids(m);
	label(m, "packets");
	seq_printf(m, "%llu scrambled, %llu descrambled, %llu without key\n",
		   d.scrambled, d.descrambled, d.nokey);
	label(m, "pes starts");
	seq_printf(m, "%llu ok, %llu bad\n", d.pes_ok, d.pes_bad);
	label(m, "words");
	seq_printf(m, "even %llu, odd %llu", d.cw[0], d.cw[1]);
	s = slot_main();
	if (s && s->mode_known)
		seq_printf(m, ", table 0x%02X", s->ecm_mode);
	else if (s)
		seq_puts(m, ", table wait");
	seq_printf(m, " (%llu probe%s)\n", d.probes, d.probes == 1 ? "" : "s");
	if (cw_bent()) {
		label(m, "");
		seq_printf(m, "crccws ENABLED - the softcam rewrites them (%llu/%llu halves), csa-alt stays scrambled\n",
			   st_cw_sum, st_cw_halves);
	}

	for (i = 0; i < MAX_NODES; i++) {
		if (!nd[i].paths)
			continue;
		label(m, "delay");
		if (more)
			seq_printf(m, "demux%d: ", i);
		seq_printf(m, "%d ms%s, raised %llu times, last late %d ms\n",
			   nd[i].ms, nd[i].automatic ? " (automatic)" : "",
			   nd[i].raises, nd[i].last_late);
	}
	for (i = 0; i < MAX_PATHS; i++) {
		struct dpath *dp = &paths[i];
		struct pbpath *live = dp->live;

		if (dp->node < 0 || !live || !live->delayed)
			continue;
		label(m, "line");
		if (more)
			seq_printf(m, "demux%d: ", dp->node);
		seq_printf(m, "%zu of %zu KB, %llu dropped%s\n",
			   line_used(&live->line) >> 10, live->line.size >> 10,
			   live->line.dropped,
			   FEED_STOPS_WITH_OWNER && READ_ONCE(dp->feed_held) ?
			   ", held back while the owner stopped its filters" : "");
		if (live->steady && !live->pace.buf && nd[dp->node].ms > EARLY_LAST_MS)
			seq_printf(m, CONT "descrambled ahead, %zu KB ready\n",
				   line_used(&live->out) >> 10);
	}

	label(m, "tap");
	for (i = 0, first = true; i < MAX_PATHS; i++) {
		if (paths[i].node < 0)
			continue;
		if (!first)
			seq_puts(m, CONT);
		show_tap_kind(m, &paths[i], more);
		seq_putc(m, '\n');
		first = false;
	}
	seq_printf(m, CONT "%llu overflows, %llu continuity gaps, %llu split packets joined,\n"
		   CONT "set up again %llu times",
		   d.tap_ovf, d.tap_cc, d.tap_split, d.tap_again);
	if (piece)
		seq_printf(m, ", pieces %zu KB", piece >> 10);
	seq_putc(m, '\n');
	seq_printf(m, CONT "unread at most %u ms, a read took at most %u ms,\n"
		   CONT "up to %zu KB waiting\n",
		   READ_ONCE(st_read_pause_ms), READ_ONCE(st_read_slow_ms),
		   READ_ONCE(st_read_waiting) >> 10);
	if (tap_blocky) {
		label(m, "pace");
		if (!pace_on)
			seq_puts(m, "off (pace=0)\n");
		else
			show_pace(m, &d);
	}
	/* the whole stream of the service, all its pids, since it started */
	kbit = age_ms ? (u32)div64_u64(d.bytes * 8, age_ms) : 0;
	label(m, "io");
	seq_printf(m, "%llu reads (%llu MB, %u.%u Mbit/s), %llu writes, %llu write errors\n",
		   d.reads, d.bytes >> 20, kbit / 1000, kbit % 1000 / 100, d.writes, d.werrs);
	seq_printf(m, CONT "longest pause to the decoder %u ms\n", READ_ONCE(st_out_pause_ms));
}

/* under the lock */
static void show_decoders(struct seq_file *m)
{
	char b[16];
	bool first = true;
	int i;

	seq_puts(m, "\ndecoders\n");
	for (i = 0; i < MAX_DEC; i++) {
		if (!dec[i].f)
			continue;
		if (first)
			label(m, "filters");
		else
			seq_puts(m, CONT);
		first = false;
		snprintf(b, sizeof(b), "demux%d", dec[i].node);
		seq_printf(m, "%-6s  %04X  ", b, dec[i].par.pid);
		seq_printf(m, "%-9s %s", pes_name(dec[i].par.pes_type, b, sizeof(b)),
			   dec[i].running ? "running" : "stopped");
		if (dec[i].sh && path_of(dec[i].node))
			seq_printf(m, "  -> demux%d", dec[i].shn);
		seq_putc(m, '\n');
	}
	if (first) {
		label(m, "filters");
		seq_puts(m, "none\n");
	}
	if (n_fcc_fops) {
		label(m, "fcc");
		seq_printf(m, "%d devices\n", n_fcc_fops);
		/* a look without fcc_mtx: that is taken before the lock we are
		 * under, and whoever holds it may wait for the lock */
		for (i = 0; debug && i < MAX_FCC; i++)
			if (fcc[i].f && fcc[i].vpid > 0)
				seq_printf(m, CONT "tuner %d pid %04X %s\n", fcc[i].fe, fcc[i].vpid,
					   fcc[i].taken ? "taken over" :
					   fcc[i].pending ? "waiting for the decoder" :
					   fcc[i].driving ? "on the decoder" : "kept ready");
	}
	label(m, "in use");
	first = true;
	for (i = 0; i < n_nodes; i++)
		if (node_in_use(i)) {
			seq_printf(m, "%sdemux%d", first ? "" : " ", i);
			first = false;
		}
	seq_puts(m, first ? "none" : " (by others)");
	seq_puts(m, users_lost ? ", more files than followed\n" : "\n");
	if (nav && debug) {
		unsigned int k, n0 = pts_hist_n;

		label(m, "picture");
		seq_puts(m, "ms per second, oldest first:");
		for (k = n0 > PTS_HIST ? n0 - PTS_HIST : 0; k < n0; k++)
			seq_printf(m, " %d", pts_hist[k % PTS_HIST]);
		seq_putc(m, '\n');
	}
}

/* a reader as /proc shows it, taken under the lock */
struct rdrshow {
	struct rdrsnap rs;
	bool path, delayed;
	size_t used_kb, size_kb;
	u64 dropped;
	u64 start_ns;
	bool d0, d0video;		/* decoder 0 on its node, with a picture filter */
	u16 d0pid;			/* a pid of decoder 0 there */
};

/* under the lock */
static int readers_take(struct rdrshow *r)
{
	int i, j, n = 0;

	for (i = 0; i < MAX_RDR; i++) {
		struct pbpath *p = rdr[i].p;

		if (!rdr[i].f)
			continue;
		rdr_snap(i, &r[n].rs);
		r[n].path = p;
		r[n].start_ns = p ? p->start_ns : 0;
		r[n].delayed = p && p->delayed;
		for (j = 0; j < MAX_DEC; j++) {
			const struct dmx_pes_filter_params *f = &dec[j].par;

			if (!dec[j].f || dec[j].node != rdr[i].node || f->pes_type >= 20 ||
			    f->pes_type / 5)
				continue;
			r[n].d0 = true;
			r[n].d0pid = f->pid;
			if (f->pes_type == DMX_PES_VIDEO0)
				r[n].d0video = true;
		}
		if (r[n].delayed) {
			r[n].used_kb = line_used(&p->line) >> 10;
			r[n].size_kb = p->line.size >> 10;
			r[n].dropped = p->line.dropped;
		}
		n++;
	}
	return n;
}

/* what a reader is, in words; the main picture's own tap as rdr_is_main() */
static const char *reader_what(const struct rdrshow *r, const u16 *sid,
			       const char **role, int n, int i)
{
	int j;

	if (!strcmp(role[i], "dvr"))
		return "recording, timeshift or stream";
	if (!strcmp(role[i], "audio"))
		return "sound";
	if (!r[i].d0 || r[i].d0video || !sid[i] || pid_sid(r[i].rs.node, r[i].d0pid) != sid[i])
		return "picture in picture";
	for (j = 0; j < n; j++)
		if (j != i && r[j].rs.node == r[i].rs.node && sid[j] == sid[i] &&
		    !strcmp(role[j], "pip") && r[j].start_ns < r[i].start_ns)
			return "picture in picture";
	return "main picture";
}

static void show_readers(struct seq_file *m, const struct rdrshow *r, int n)
{
	const char *role[MAX_RDR];
	u16 sid[MAX_RDR];
	int i;

	for (i = 0; i < n; i++) {
		role[i] = rdr_role(&r[i].rs);
		sid[i] = rdr_sid(&r[i].rs);
	}
	seq_putc(m, '\n');
	for (i = 0; i < n; i++) {
		if (!i)
			seq_printf(m, "%-14s", "readers");
		else
			seq_puts(m, CONT);
		seq_printf(m, "demux%d%s", r[i].rs.node, r[i].path ? " -> descrambled" : "");
		if (r[i].delayed)
			seq_printf(m, ", line %zu of %zu KB, %llu dropped",
				   r[i].used_kb, r[i].size_kb, r[i].dropped);
		if (sid[i])
			seq_printf(m, ", service 0x%04X", sid[i]);
		seq_printf(m, ", %s\n", reader_what(r, sid, role, n, i));
	}
	if (!n) {
		seq_printf(m, "%-14s", "readers");
		seq_puts(m, "none\n");
	}
}

static void show_slots(struct seq_file *m)
{
	char b[48], pb[MAX_PIDS * 5 + 1];
	int i, j, pidw = 0, pktw = 0;

	for (i = 0; i < MAX_SLOTS; i++) {
		struct slot *s = &slots[i];

		if (!s->used)
			continue;
		pidw = max(pidw, s->npid * 5 - 1);
		pktw = max(pktw, snprintf(b, sizeof(b), "%llu/%llu", s->pkts_done, s->pkts_in));
	}
	if (!pktw) {
		seq_printf(m, "\n%-14s", "slots");
		seq_puts(m, "none\n");
		return;
	}
	seq_puts(m, "\nslots\n");
	for (i = 0; i < MAX_SLOTS; i++) {
		struct slot *s = &slots[i];
		bool alt = s->algo == ALGO_CSA_ALT;
		int len = 0;

		if (!s->used)
			continue;
		snprintf(b, sizeof(b), "ca%d/%u", s->node, s->index);
		label(m, b);
		snprintf(b, sizeof(b), "%s%s%s", s->have_cw[0] ? "even" : "",
			 s->have_cw[0] && s->have_cw[1] ? "+" : "", s->have_cw[1] ? "odd" : "");
		seq_printf(m, "%-8s %-9s ", alt ? "CSA-ALT" : "hardware", b[0] ? b : "none");
		if (!alt)
			seq_puts(m, "table -    ");
		else if (s->mode_known)
			seq_printf(m, "table 0x%02X ", s->ecm_mode);
		else
			seq_puts(m, "table wait ");
		pb[0] = 0;
		for (j = 0; j < s->npid; j++)
			len += snprintf(pb + len, sizeof(pb) - len, j ? " %04X" : "%04X", s->pid[j]);
		seq_printf(m, " %-*s  ", pidw, pb);
		snprintf(b, sizeof(b), "%llu/%llu", s->pkts_done, s->pkts_in);
		seq_printf(m, "%*s\n", pktw, b);
	}
}

static int show(struct seq_file *m, void *v)
{
	struct rdrshow *rs = kcalloc(MAX_RDR, sizeof(*rs), GFP_KERNEL);
	char video[96];
	int i, n = 0, nr = 0;

	seq_printf(m, "dmxcsa %s%s\n", DMXCSA_VERSION, DMXCSA_BUILD);
	/* active: a path runs; enabled: none for now; disabled: switched off,
	 * with the paths the workers have yet to take down */
	label(m, "state");
	mutex_lock(&lock);
	for (i = 0; i < MAX_PATHS; i++)
		if (paths[i].node >= 0)
			n++;
	seq_puts(m, !enabled ? "disabled" : n ? "active" : "enabled, idle");
	for (i = 0; i < MAX_PATHS; i++)
		if (paths[i].node >= 0)
			seq_printf(m, ", demux%d descrambled -> demux%d (dvr%d) -> decoder",
				   paths[i].node, paths[i].sh, paths[i].sh);
	mutex_unlock(&lock);
	seq_putc(m, '\n');
	if (lastmsg[0]) {
		label(m, "last");
		seq_printf(m, "%s (", lastmsg);
		seq_age(m, now_ns() - lastmsg_ns);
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
	if (steady_wanted() && (READ_ONCE(delay) < 0 || READ_ONCE(delay) > EARLY_LAST_MS))
		seq_puts(m, "steady, descrambled ahead");
	else
		seq_printf(m, "%zu KB/%d ms", feed_min(steady_wanted()) >> 10,
			   DMXCSA_FEED_WAIT_MS);
	if (READ_ONCE(prebuffer))
		seq_printf(m, ", prebuffer %d ms", clamp(READ_ONCE(prebuffer), 0, PREBUFFER_MAX_MS));
	seq_puts(m, dvr_by_open ? ", dvr taken by opening it\n" : "\n");
	show_cpufreq(m);
	show_load(m);

	show_since_load(m);

	if (n)
		video_text(video, sizeof(video));
	mutex_lock(&lock);
	if (n)
		show_service(m, n, video);
	show_decoders(m);
	if (rs)
		nr = readers_take(rs);
	mutex_unlock(&lock);
	show_readers(m, rs, nr);
	kfree(rs);

	show_slots(m);
	return 0;
}

static int popen(struct inode *ip, struct file *fp)
{
	return single_open(fp, show, NULL);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
static const struct proc_ops pops = {
	.proc_open = popen,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};
#else
static const struct file_operations pops = {
	.owner = THIS_MODULE,
	.open = popen,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};
#endif

/* ------------------------------------------------------------- setup */

/* whether a device file is there, and its minor if it has an inode */
static bool dev_lookup(const char *name, int *minor)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 28)
	struct path p;

	if (kern_path(name, LOOKUP_FOLLOW, &p))
		return false;
	if (p.dentry->d_inode)
		*minor = iminor(p.dentry->d_inode);
	path_put(&p);
#else
	struct nameidata p;

	if (path_lookup(name, LOOKUP_FOLLOW, &p))
		return false;
	if (p.dentry->d_inode)
		*minor = iminor(p.dentry->d_inode);
	path_release(&p);
#endif
	return true;
}

/*
 * The number userspace knows a device by on our adapter, -1 = none. That is
 * its own number on our adapter. The Edision kernels (dags) give every demux
 * an adapter of its own and file the device of adapter N, the only one of
 * its kind there, as adapter0's <kind>N; such a device counts only when that
 * file is it.
 */
static int dev_node(struct dvb_device *d, const char *kind)
{
	char name[64];
	int minor = -1;

	if (d->adapter->num == adapter)
		return d->id;
	if (adapter || d->id)
		return -1;
	snprintf(name, sizeof(name), "/dev/dvb/adapter0/%s%d", kind, d->adapter->num);
	return dev_lookup(name, &minor) && minor == d->minor ? d->adapter->num : -1;
}

/* the file of a device: under the number userspace knows it by, if any */
static void node_path(char *name, size_t n, struct dvb_device *d, const char *kind)
{
	int node = dev_node(d, kind);

	if (node >= 0)
		snprintf(name, n, "/dev/dvb/adapter%d/%s%d", adapter, kind, node);
	else
		snprintf(name, n, "/dev/dvb/adapter%d/%s%d", d->adapter->num, kind, d->id);
}

/*
 * The minor a node's files show, read from the node itself. Some kernels
 * keep another number in the dvb device than the node has, and then
 * nothing of ours would find its files.
 */
static int node_minor(struct dvb_device *d, const char *kind)
{
	char name[64];
	int minor = d->minor;

	node_path(name, sizeof(name), d, kind);
	dev_lookup(name, &minor);
	if (minor != d->minor)
		pr_info("dmxcsa: %s has minor %d, its device says %d\n", name, minor, d->minor);
	return minor;
}

/* whether the device has its file under /dev */
static bool dev_file(struct dvb_device *d, const char *kind)
{
	char name[64];
	int minor;

	node_path(name, sizeof(name), d, kind);
	return dev_lookup(name, &minor);
}

static struct file *open_dev(const char *kind, int nr, int flags)
{
	char name[64];
	struct file *f;

	snprintf(name, sizeof(name), "/dev/dvb/adapter%d/%s%d", adapter, kind, nr);
	f = filp_open(name, flags, 0);
	if (IS_ERR(f)) {
		say("open %s failed (%ld)", name, PTR_ERR(f));
		return NULL;
	}
	return f;
}

/*
 * The dvr is written without waiting: the worker must never sit in a decoder
 * that takes nothing. Some drivers refuse O_NONBLOCK when the dvr is opened
 * (EINVAL), as userspace opens it without; there it is set afterwards, the
 * way fcntl() sets it, and the driver sees it on each write.
 */
static struct file *open_dvr(int nr, long *err)
{
	char name[64];
	struct file *f;

	snprintf(name, sizeof(name), "/dev/dvb/adapter%d/dvr%d", adapter, nr);
	f = filp_open(name, O_WRONLY | O_NONBLOCK, 0);
	if (IS_ERR(f) && PTR_ERR(f) == -EINVAL) {
		f = filp_open(name, O_WRONLY, 0);
		if (!IS_ERR(f)) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 30)
			spin_lock(&f->f_lock);
			f->f_flags |= O_NONBLOCK;
			spin_unlock(&f->f_lock);
#else
			f->f_flags |= O_NONBLOCK;
#endif
			say("%s opened without O_NONBLOCK, which the driver refuses; set afterwards",
			    name);
		}
	}
	if (IS_ERR(f)) {
		*err = PTR_ERR(f);
		say("open %s failed (%ld)", name, *err);
		return NULL;
	}
	*err = 0;
	return f;
}

static int hook_ca_nodes(void)
{
	struct dvb_adapter *adaps[MAX_ADAPTERS];
	int i, a, n;

	n = find_adapters(adaps);
	if (!n)
		return -ENODEV;

	dvb_lock();
	for (a = 0; a < n; a++) {
		struct dvb_adapter *adap = adaps[a];
		struct dvb_device *d;

		list_for_each_entry(d, &adap->device_list, list_head) {
			bool shared = false;

			if (d->type != DVB_DEVICE_CA || !d->fops)
				continue;
			if (!fops_ioctl(d->fops) || ncah >= MAX_CA)
				continue;

			/* never install twice on one fops - that cost us
			 * four oopses with the demux nodes */
			for (i = 0; i < ncah; i++)
				if (cah[i].fops == d->fops)
					shared = true;
			if (shared)
				continue;

			cah[ncah].fops = (struct file_operations *)d->fops;
			cah[ncah].orig = fops_ioctl(d->fops);
			cah[ncah].minor = node_minor(d, "ca");
			cah[ncah].id = d->id;
			cah[ncah].fops->unlocked_ioctl = ca_hook;
			ncah++;
		}
	}
	dvb_unlock();
	return ncah ? 0 : -ENODEV;
}

static int hook_av_nodes(void)
{
	struct dvb_adapter *adaps[MAX_ADAPTERS];
	int i, a, n;

	n = find_adapters(adaps);
	dvb_lock();
	for (a = 0; a < n; a++) {
		struct dvb_device *d;

		list_for_each_entry(d, &adaps[a]->device_list, list_head) {
			struct file_operations *fo = (struct file_operations *)d->fops;
			struct avdev *same = NULL;
			const char *kind = d->type == DVB_DEVICE_VIDEO ? "video" : "audio";
			int node;

			if ((d->type != DVB_DEVICE_VIDEO && d->type != DVB_DEVICE_AUDIO) ||
			    !fo || !fops_ioctl(fo) || nav >= MAX_AV)
				continue;
			node = dev_node(d, kind);
			if (node < 0)
				continue;
			for (i = 0; i < nav; i++)
				if (av[i].fops == fo)
					same = &av[i];
			av[nav].fops = fo;
			av[nav].orig = same ? same->orig : fops_ioctl(fo);
			av[nav].release_orig = same ? same->release_orig : fo->release;
			av[nav].minor = node_minor(d, kind);
			av[nav].id = node;
			av[nav].video = d->type == DVB_DEVICE_VIDEO;
			nav++;
			/* never install twice on one table */
			if (!same) {
				fo->unlocked_ioctl = av_ioctl_hook;
				fo->release = av_release_hook;
			}
		}
	}
	dvb_unlock();
	return nav ? 0 : -ENODEV;
}

static void unhook_av_nodes(void)
{
	int i, j, waited = 0;

	for (i = 0; i < nav; i++) {
		struct file_operations *fo = av[i].fops;

		for (j = 0; j < i; j++)
			if (av[j].fops == fo)
				break;
		if (j < i)
			continue;
		if (fo->unlocked_ioctl == av_ioctl_hook) {
			fo->unlocked_ioctl = fops_unhooked(av[i].orig);
			fo->release = av[i].release_orig;
		} else {
			pr_err("dmxcsa: decoder hook %d is no longer ours\n", i);
		}
	}
	while (atomic_read(&av_inflight) && waited++ < 100)
		msleep(100);
}

static void unhook_ca_nodes(void)
{
	int i, busy, waited = 0;

	for (i = 0; i < ncah; i++) {
		if (!cah[i].fops)
			continue;
		if (cah[i].fops->unlocked_ioctl == ca_hook)
			cah[i].fops->unlocked_ioctl = fops_unhooked(cah[i].orig);
		else
			pr_err("dmxcsa: ca hook %d is no longer ours\n", i);
	}

	do {
		busy = atomic_read(&ca_inflight);
		if (!busy)
			break;
		msleep(100);
		waited++;
	} while (waited < 100);

	if (busy)
		pr_err("dmxcsa: unloaded with %d ca calls in flight\n", busy);
}

static int __init dmxcsa_init(void)
{
	int i, j, src, ret = -ENOMEM;
	struct file *f;

	load_ns = now_ns();
	ret = ksym_init();
	if (ret) {
		pr_err("dmxcsa: kallsyms_lookup_name not found (%d)\n", ret);
		return ret;
	}
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 36)
	old_long_wq = create_singlethread_workqueue("dmxcsa-wq");
	if (!old_long_wq)
		return -ENOMEM;
#endif
#ifndef HAVE_SET_FS
	ret = uinit();
	if (ret)
		return ret;
#endif
	ret = -ENOMEM;
	if (rebind < 0) {
		rebind = DMXCSA_REBIND;
		if (kallsyms_lookup_name(FCC_IOCTL_SYM))
			rebind |= REBIND_STARTSEQ;
	}
	fput_sync = (void *)kallsyms_lookup_name("__fput_sync");
	own_task = kthread_run(own_fn, NULL, "dmxcsa-own");
	if (IS_ERR(own_task))
		own_task = NULL;
	read_dvr_src_base();
	src = dvr_src_base;
	if (dvr_src_base != DMX_SOURCE_DVR0)
		pr_info("dmxcsa: dvr source base %d\n", dvr_src_base);
	for (i = 0; i < MAX_PATHS; i++) {
		struct dpath *dp = &paths[i];

		dp->idx = i;
		dp->node = dp->sh = -1;
		for (j = 1; j < MAX_XOUT; j++)
			dp->xsh[j] = -1;
		dp->tap_size = TAP_BUFFER;
		/* jiffies start five minutes short of wrapping, which a 32-bit
		 * long sees as before 0 */
		dp->retry_jif = jiffies;
		mutex_init(&dp->rd_lock);
		dp->buf = buf_alloc(BUFSZ);
		dp->obuf = buf_alloc(BUFSZ);
		dp->xbuf = buf_alloc(BUFSZ);
		dp->rdbuf = buf_alloc(BUFSZ);
		if (!dp->buf || !dp->obuf)
			goto fail;
	}
	dmxcsa_csa_init();
	pbuf = dmxcsa_buf_alloc();
	rbuf = vmalloc(RBUFSZ);
	cbuf = vmalloc(RBUFSZ);
	if (!pbuf || !rbuf || !cbuf)
		goto fail;
	for (i = 0; i < MAX_SLOTS; i++) {
		slots[i].ecm_mode = ecm_modes[0];
		slots[i].node = -1;
	}
	shadow_fixed = shadow >= 0;
	for (i = 0; i < MAX_NODES; i++)
		foreign_src[i] = -1;
	ret = hook_dmx();
	if (ret) {
		pr_err("dmxcsa: demux nodes not found or without shared fops (%d)\n", ret);
		goto fail;
	}

	/* the shadow reads from its own dvr, for good. Set once, here, while
	 * nothing is open on it - the only clean moment to set a source. */
	f = open_dev("demux", shadow, O_RDWR | O_NONBLOCK);
	ret = f ? dmx_call(f, DMX_SET_SOURCE, &src) : -ENODEV;
	if (ret == -EINVAL) {
		dvr_by_open = true;
		pr_info("dmxcsa: the driver takes no dvr as source, a dvr takes its demux when opened\n");
		ret = 0;
	}
	/* some drivers keep the source over an unload and answer EBUSY
	 * when it is set to the dvr again */
	if (ret && ret != -EBUSY) {
		pr_err("dmxcsa: demux%d cannot be set to its dvr (%d)\n", shadow, ret);
		if (f)
			filp_close(f, NULL);
		unhook_dmx();
		ret = -ENODEV;
		goto fail;
	}
	filp_close(f, NULL);
	paths[0].sh = shadow;

	ret = hook_ca_nodes();
	if (ret) {
		pr_err("dmxcsa: no ca nodes found\n");
		unhook_dmx();
		goto fail;
	}

	if ((rebind & REBIND_HOOKED) && hook_av_nodes())
		pr_warn("dmxcsa: no decoder nodes found, decoders are not started again\n");
	hook_fcc();

	stm_pti_init();
	nx_init();
	proc_create("dmxcsa", 0444, NULL, &pops);
	if (sysfs_create_file(&THIS_MODULE->mkobj.kobj, &active_attr.attr))
		pr_warn("dmxcsa: /sys/module/dmxcsa/active is missing\n");
	memset(shadows_told, 0xff, sizeof(shadows_told));
	if (sysfs_create_file(&THIS_MODULE->mkobj.kobj, &shadows_attr.attr))
		pr_warn("dmxcsa: /sys/module/dmxcsa/shadows is missing\n");
	if (sysfs_create_file(&THIS_MODULE->mkobj.kobj, &latecw_attr.attr))
		pr_warn("dmxcsa: /sys/module/dmxcsa/latecw is missing\n");
	if (sysfs_create_file(&THIS_MODULE->mkobj.kobj, &badcw_attr.attr))
		pr_warn("dmxcsa: /sys/module/dmxcsa/badcw is missing\n");
	if (sysfs_create_file(&THIS_MODULE->mkobj.kobj, &drops_attr.attr))
		pr_warn("dmxcsa: /sys/module/dmxcsa/drops is missing\n");
	if (sysfs_create_file(&THIS_MODULE->mkobj.kobj, &outputs_attr.attr))
		pr_warn("dmxcsa: /sys/module/dmxcsa/outputs is missing\n");

	find_big_cpus();
	for (i = 0; i < MAX_PATHS; i++) {
		struct task_struct *t = i ? kthread_create(worker_fn, &paths[i], "dmxcsa%d", i) :
					    kthread_create(worker_fn, &paths[i], "dmxcsa");

		if (IS_ERR(t)) {
			ret = PTR_ERR(t);
			break;
		}
		worker[i] = t;
		if (!cpumask_empty(&big_cpus))
			set_cpus_allowed_ptr(t, &big_cpus);
		wake_up_process(t);
	}
	if (!worker[0] || i < MAX_PATHS) {
		for (i = MAX_PATHS - 1; i >= 0; i--)
			if (worker[i]) {
				kthread_stop(worker[i]);
				worker[i] = NULL;
			}
		sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &shadows_attr.attr);
		sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &latecw_attr.attr);
		sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &badcw_attr.attr);
		sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &drops_attr.attr);
		sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &outputs_attr.attr);
		sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &active_attr.attr);
		remove_proc_entry("dmxcsa", NULL);
		unhook_fcc();
		unhook_av_nodes();
		unhook_ca_nodes();
		unhook_dmx();
		goto fail;
	}

	/* without a reader the worker reads its tap itself */
	for (i = 0; i < MAX_PATHS; i++) {
		struct task_struct *t;

		if (!paths[i].rdbuf)
			continue;
		t = kthread_create(reader_fn, &paths[i], "dmxcsa-rd%d", i);
		if (IS_ERR(t)) {
			pr_warn("dmxcsa: no reader for path %d, its worker reads\n", i);
			continue;
		}
		reader_prio(t);
		reader[i] = t;
		wake_up_process(t);
	}

	ahead_start();

	say("ready: %d ca nodes, shadow demux%d", ncah, shadow);
	if (!cpumask_empty(&big_cpus))
		say("workers on the %u big cores", cpumask_weight(&big_cpus));
	return 0;

fail:
	if (own_task)
		kthread_stop(own_task);
	if (pbuf)
		dmxcsa_buf_free(pbuf);
	for (i = 0; i < MAX_PATHS; i++) {
		buf_free(paths[i].obuf);
		buf_free(paths[i].xbuf);
		buf_free(paths[i].buf);
		buf_free(paths[i].rdbuf);
	}
	vfree(rbuf);
	vfree(cbuf);
#ifndef HAVE_SET_FS
	uexit();
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 36)
	destroy_workqueue(old_long_wq);
#endif
	return ret;
}

/*
 * Not part of normal operation - the module is loaded at boot and stays. It
 * still leaves things as it found them: no source is touched, the decoder
 * filters are put back where their owner set them up.
 */
static void __exit dmxcsa_exit(void)
{
	int i;

	WRITE_ONCE(load_stop, true);
	cancel_delayed_work_sync(&load_dwork);
	stm_pti_exit();
	unhook_ca_nodes();
	unhook_fcc();
	ahead_stop();
	for (i = MAX_PATHS - 1; i >= 0; i--)
		if (reader[i])
			kthread_stop(reader[i]);
	for (i = MAX_PATHS - 1; i >= 0; i--)
		if (worker[i])
			kthread_stop(worker[i]);	/* takes its path down */
	unhook_av_nodes();
	unhook_dmx();
	if (own_task)
		kthread_stop(own_task);
	nx_exit();
	sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &shadows_attr.attr);
	sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &latecw_attr.attr);
	sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &badcw_attr.attr);
	sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &drops_attr.attr);
	kfree(tz_buf);
	sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &active_attr.attr);
	remove_proc_entry("dmxcsa", NULL);

	for (i = 0; i < MAX_RDR; i++) {
		path_free(rdr[i].p);
		rdr[i].p = NULL;
	}
	dmxcsa_buf_free(pbuf);
	for (i = 0; i < MAX_PATHS; i++) {
		buf_free(paths[i].obuf);
		buf_free(paths[i].xbuf);
		buf_free(paths[i].buf);
		buf_free(paths[i].rdbuf);
	}
	engine_exit();
	vfree(rbuf);
	vfree(cbuf);
#ifndef HAVE_SET_FS
	uexit();
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 36)
	destroy_workqueue(old_long_wq);
#endif
	pr_info("dmxcsa: unloaded\n");
}

module_init(dmxcsa_init);
module_exit(dmxcsa_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DVB demux support");
MODULE_VERSION(DMXCSA_VERSION);
#ifdef DMXCSA_VFS_NS
MODULE_INFO(import_ns, "VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver");
#endif
#ifdef MODULE_SOFTDEP	/* not yet in 3.4 */
/* the dvb driver module(s) to load first; the build driver sets the exact
 * names per target, the default is just the core demux */
#ifndef DMXCSA_SOFTDEP
#define DMXCSA_SOFTDEP "demux"
#endif
MODULE_SOFTDEP("pre: " DMXCSA_SOFTDEP);
#endif
