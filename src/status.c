// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * What every backend shows alike: the words that came late or opened
 * nothing and where the stream to the decoder lost data, in
 * /sys/module/dmxcsa/latecw, badcw and drops. A backend only says which
 * service an event belongs to (struct dmxcsa_who); the lines are made here.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/hrtimer.h>
#include <linux/sysfs.h>
#include <linux/math64.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include "dmxcsa.h"
#include "params.h"
#include "status.h"
#include "delay.h"
#include "words.h"

/* what the build was made from, after the version on the status page only */
#ifndef DMXCSA_BUILD
#define DMXCSA_BUILD	""
#endif

/* what fits after "active": every path's line */
#define PATHS_TEXT	256

static const struct dmxcsa_backend *be;

/* from 5.10 on, set_fs() goes away arch by arch */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0) || defined(CONFIG_SET_FS)
#define HAVE_SET_FS
#endif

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
static unsigned long cwlog_new;		/* bit 0 latecw, bit 1 badcw, bit 2 drops */
static DEFINE_SPINLOCK(cwlock);

static void cwlog_fill(struct cwlog *c, const struct dmxcsa_who *w, const u8 *cw)
{
	memset(c, 0, sizeof(*c));
	c->real_ns = ktime_to_ns(ktime_get_real());
	memcpy(c->cw, cw, 8);
	c->node = w->node;
	c->sid = w->sid;
	c->vpid = w->vpid;
	c->apid = w->apid;
}

/* under the lock */
void dmxcsa_note_late(const struct dmxcsa_who *w, const u8 *cw, int late, int from, int to,
		      int result, int buf_kb, int buf_size_kb)
{
	struct cwlog c;
	unsigned long flags;

	cwlog_fill(&c, w, cw);
	c.late = late;
	c.from = from;
	c.to = to;
	c.result = result;
	c.buf_kb = buf_kb;
	c.buf_size_kb = buf_size_kb;
	spin_lock_irqsave(&cwlock, flags);
	late_log[late_n++ % CWLOG_N] = c;
	spin_unlock_irqrestore(&cwlock, flags);
	set_bit(0, &cwlog_new);
}

/* a new word that does not open its period; under the lock */
void dmxcsa_note_bad(const struct dmxcsa_who *w, const u8 *cw)
{
	struct cwlog c;
	unsigned long flags;

	cwlog_fill(&c, w, cw);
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

static ssize_t tz_read(struct file *f, char *b, size_t n)
{
	loff_t pos = 0;
#ifdef HAVE_SET_FS
	mm_segment_t old = get_fs();
	ssize_t r;

	set_fs(KERNEL_DS);
	r = vfs_read(f, (char __user *)b, n, &pos);
	set_fs(old);
	return r;
#else
	return kernel_read(f, b, n, &pos);
#endif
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
			n = tz_read(f, (char *)tz_buf, TZ_MAX);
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

static struct module_attribute latecw_attr = __ATTR(latecw, 0444, latecw_show, NULL);
static struct module_attribute badcw_attr = __ATTR(badcw, 0444, badcw_show, NULL);

/* from the worker, with no lock held */
void dmxcsa_notes_tell(void)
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

/* under the lock or from the worker */
void dmxcsa_note_drop(const struct dmxcsa_who *w, int kind, u64 count, u64 bytes, int a, int b)
{
	u64 real = ktime_to_ns(ktime_get_real());
	u64 sec = div_u64(real, NSEC_PER_SEC);
	struct droplog *l = NULL;
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&cwlock, flags);
	/* this second's line of the kind and path, among the last ones */
	for (i = drop_n; i > 0 && i + CWLOG_N > drop_n && i + 8 > drop_n; i--) {
		struct droplog *c = &drop_log[(i - 1) % CWLOG_N];

		if (c->sec != sec)
			break;
		if (c->kind == kind && c->node == w->node && c->sid == w->sid) {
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
		l->vpid = w->vpid;
		l->apid = w->apid;
		l->node = w->node;
		l->sid = w->sid;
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

static struct module_attribute drops_attr = __ATTR(drops, 0444, drops_show, NULL);

/* a place the stream lost data, of the service on the node */
void dmxcsa_drop(int node, int kind, u64 count, u64 bytes, int a, int b)
{
	struct dmxcsa_who w;

	dmxcsa_who(&w, node);
	dmxcsa_note_drop(&w, kind, count, bytes, a, b);
}

/* ------------------------------------------------------------- events */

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

void dmxcsa_events_tell(void)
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

/* ------------------------------------------------------------ picture */

/* the picture the service sends, for /proc/dmxcsa; before the lock */
static void dmxcsa_video_text(char *out, size_t size)
{
	unsigned int x, y, fr;
	bool il;
	int len;

	if (!dmxcsa_video(0, &x, &y, &il, &fr)) {
		snprintf(out, size, "none");
		return;
	}
	len = scnprintf(out, size, "%ux%u %s", x, y, il ? "interlaced" : "progressive");
	if (fr % 1000)
		len += scnprintf(out + len, size - len, ", %u.%03u fps", fr / 1000, fr % 1000);
	else if (fr)
		scnprintf(out + len, size - len, ", %u fps", fr / 1000);
}

/* the picture of decoder id for a line of outputs, read without the lock */
int dmxcsa_path_video(char *b, size_t n, int id, unsigned int *fps)
{
	unsigned int x, y, fr;
	bool il;

	*fps = 0;
	if (!dmxcsa_video(id, &x, &y, &il, &fr))
		return scnprintf(b, n, "-");
	*fps = fr / 1000;
	return scnprintf(b, n, "%ux%u%c", x, y, il ? 'i' : 'p');
}

void dmxcsa_status_exit(void)
{
	kfree(tz_buf);
	tz_buf = NULL;
}

/* --------------------------------------------------------- /proc/dmxcsa */

static char lastmsg[160];
static u64 lastmsg_ns;		/* when it was said */

void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(lastmsg, sizeof(lastmsg), fmt, ap);
	va_end(ap);
	lastmsg_ns = ktime_get_ns();
	pr_info("dmxcsa: %s\n", lastmsg);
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
	if (!n) {
		unsigned int khz = be->fixed_khz ? be->fixed_khz() : 0;

		if (khz)
			seq_printf(m, "%u MHz (no scaling)", khz / 1000);
		else
			seq_puts(m, "no cpu frequency scaling");
	}
	seq_puts(m, "\n");
}

/*
 * Descrambling a reader does in its own read (see engine_descramble()), in
 * tenths of a percent of all cores: taken anew once a second has gone by
 * since the last time, the value of then shown in between.
 */
static u32 foreign_load(void)
{
	static DEFINE_SPINLOCK(fl_lock);
	static u64 at, ns;
	static u32 load;
	u64 now = ktime_get_ns(), f = READ_ONCE(st_foreign_ns);
	u32 ret;

	spin_lock(&fl_lock);
	if (at && now - at >= NSEC_PER_SEC)
		load = (u32)div64_u64((f - ns) * 1000, (now - at) * num_online_cpus());
	if (!at || now - at >= NSEC_PER_SEC) {
		at = now;
		ns = f;
	}
	ret = load;
	spin_unlock(&fl_lock);
	return ret;
}

static void show_load(struct seq_file *m)
{
	u32 w = 0, r = 0, f, t;
	unsigned int cores = num_online_cpus();

	be->load(&w, &r);
	/* a reader's descrambling is the worker's work done elsewhere */
	f = foreign_load();
	if (w || r)
		w += f;
	t = w + r;
	label(m, "load");
	seq_printf(m, "%u.%u %% of %u core%s (worker %u.%u, tap reader %u.%u)\n",
		   t / 10, t % 10, cores, cores == 1 ? "" : "s", w / 10, w % 10, r / 10, r % 10);
}

static void show_since(struct seq_file *m, const struct dmxcsa_since *s)
{
	seq_puts(m, "\nsince load: ");
	seq_age(m, s->age_ns);
	seq_printf(m, ", %llu service%s", s->services, s->services == 1 ? "" : "s");
	/* readers descramble in their reads in every backend: counted here, once */
	seq_cpu(m, s->worker_ns + READ_ONCE(st_foreign_ns), s->reader_ns, s->age_ns);
	seq_putc(m, '\n');

	label(m, "packets");
	seq_printf(m, "%llu scrambled, %llu descrambled, %llu without key\n",
		   s->scrambled, s->descrambled, s->nokey);
	label(m, "pes starts");
	seq_printf(m, "%llu ok, %llu bad\n", s->pes_ok, s->pes_bad);
	if (s->memo_hit || s->memo_miss) {
		label(m, "two paths");
		seq_printf(m, "%llu packets descrambled first, %llu taken from the other\n",
			   s->memo_miss, s->memo_hit);
	}
	label(m, "words");
	seq_printf(m, "even %llu, odd %llu", s->cw[0], s->cw[1]);
	if (s->crccws >= 0)
		seq_puts(m, s->crccws ? ", crccws ENABLED" : ", crccws disabled (ok)");
	seq_putc(m, '\n');
	label(m, "ca ioctls");
	seq_printf(m, "%llu seen, %llu used, last on ca%d\n", s->ioctl, s->ioctl_known,
		   s->last_ca);
	label(m, "tap");
	seq_printf(m, TAP_KIND "%llu overflows, %llu continuity gaps,\n" CONT
		   "%llu split packets joined, set up again %llu times,\n" CONT
		   "%llu pids on their own", s->tap_kind, s->tap_ovf, s->tap_cc,
		   s->tap_split, s->tap_again, s->tap_readd);
	if (s->tap_silent)
		seq_printf(m, ", %llu silent ones set up as a recording", s->tap_silent);
	seq_putc(m, '\n');
	if (s->pace) {
		label(m, "pace");
		seq_printf(m, "%llu late, %llu close, %llu rebased,\n"
			   CONT "%llu dropped, blocks %u KB\n",
			   s->pace_late, s->pace_close, s->pace_rebase,
			   s->pace_drop, s->pace_block_kb);
	}
	label(m, "decoders");
	seq_printf(m, "%llu filters moved, %llu back, %llu passed, started again ",
		   s->moved, s->back, s->carried);
	if (s->restarts_known)
		seq_printf(m, "%llu,\n", s->restarts);
	else
		seq_puts(m, "never,\n");
	seq_printf(m, CONT "%llu clock queries", s->stc);
	if (s->fcc_devices)
		seq_printf(m, ", %llu fcc picture%s taken over", s->fcc_taken,
			   s->fcc_taken == 1 ? "" : "s");
	seq_putc(m, '\n');
	if (s->pti) {
		label(m, "pti");
		s->pti(m);
	}
	if (relink) {
		label(m, "relinked");
		seq_printf(m, "%llu pids\n", s->relinks);
	}
	if (s->mosaic_held || s->mosaic_quiet) {
		label(m, "mosaic");
		seq_printf(m, "%llu starts waited for, %llu waits ended with windows missing\n",
			   s->mosaic_held, s->mosaic_quiet);
	}
	label(m, "io");
	seq_printf(m, "%llu reads (%llu MB), %llu writes, %llu write errors",
		   s->reads, s->bytes >> 20, s->writes, s->werrs);
	if (s->werrs)
		seq_printf(m, " (last %ld)", s->werr_last);
	seq_putc(m, '\n');
	if (s->xdrop) {
		label(m, "further");
		seq_printf(m, "%llu KB dropped, their dvr full\n", s->xdrop >> 10);
	}
	if (s->unfed_shown) {
		label(m, "held back");
		seq_printf(m, "%llu KB while the owner stopped its filters\n", s->unfed >> 10);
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
	if (s->waits[1]) {
		label(m, "waited");
		seq_printf(m, "%llu times for a word of the decoder's, %d ms at most\n",
			   s->waits[1], s->wait_ms[1]);
	}
	label(m, "readers");
	seq_printf(m, "%llu reads, %llu bytes", s->rd_reads, s->rd_bytes);
	if (s->waits[0])
		seq_printf(m, ", waited %llu times for a word, %d ms at most",
			   s->waits[0], s->wait_ms[0]);
	if (s->rd_fed)
		seq_printf(m, ", %llu KB read along for the decoder", s->rd_fed >> 10);
	seq_putc(m, '\n');
}

static void show_service(struct seq_file *m, const struct dmxcsa_service *v)
{
	bool more = v->npaths > 1;
	u64 age_ms = div_u64(v->age_ns, NSEC_PER_MSEC);
	u32 kbit;
	int i;

	seq_puts(m, "\nthis service: ");
	for (i = 0; i < v->npaths; i++)
		seq_printf(m, "%sdemux%d -> demux%d", i ? ", " : "", v->path[i].node,
			   v->path[i].to);
	seq_puts(m, ", for ");
	seq_age(m, v->age_ns);
	seq_cpu(m, v->worker_ns, v->reader_ns, v->age_ns);
	seq_puts(m, more ? " (numbers of all paths)\n" : "\n");

	label(m, "video");
	seq_printf(m, "%s\n", v->video);
	for (i = 0; i < v->nsid; i++) {
		const struct dmxcsa_sid *s = &v->sid[i];

		if (!i)
			label(m, "service");
		else
			seq_puts(m, CONT);
		if (s->dec >= 0)
			seq_printf(m, "decoder %d  ", s->dec);
		else
			seq_puts(m, "decoder -  ");
		if (s->sid)
			seq_printf(m, "0x%04X  ", s->sid);
		else
			seq_puts(m, "-       ");
		show_ts(m, "tsid", s->tsid);
		show_ts(m, "onid", s->onid);
		seq_printf(m, "ca %s\n", s->ca[0] ? s->ca : "-");
	}
	label(m, "packets");
	seq_printf(m, "%llu scrambled, %llu descrambled, %llu without key\n",
		   v->scrambled, v->descrambled, v->nokey);
	label(m, "pes starts");
	seq_printf(m, "%llu ok, %llu bad\n", v->pes_ok, v->pes_bad);
	label(m, "words");
	seq_printf(m, "even %llu, odd %llu", v->cw[0], v->cw[1]);
	if (v->table >= 0)
		seq_printf(m, ", table 0x%02X", v->table);
	else if (v->table == -1)
		seq_puts(m, ", table wait");
	seq_printf(m, " (%llu probe%s)\n", v->probes, v->probes == 1 ? "" : "s");
	if (v->bent) {
		label(m, "");
		seq_printf(m, "crccws ENABLED - the softcam rewrites them (%llu/%llu halves), csa-alt stays scrambled\n",
			   v->cw_sum, v->cw_halves);
	}

	for (i = 0; i < v->ndelay; i++) {
		const struct dmxcsa_delay *d = &v->delay[i];

		label(m, "delay");
		if (more)
			seq_printf(m, "demux%d: ", d->node);
		seq_printf(m, "%d ms%s, raised %llu times, last late %d ms\n",
			   d->ms, d->automatic ? " (automatic)" : "", d->raises, d->last_late);
	}
	for (i = 0; i < v->npaths; i++) {
		const struct dmxcsa_svc_path *p = &v->path[i];

		if (!p->delayed)
			continue;
		label(m, "line");
		if (more)
			seq_printf(m, "demux%d: ", p->node);
		seq_printf(m, "%zu of %zu KB, %llu dropped%s\n", p->used_kb, p->size_kb,
			   p->dropped,
			   p->held ? ", held back while the owner stopped its filters" : "");
		if (p->ahead)
			seq_printf(m, CONT "descrambled ahead, %zu KB ready\n", p->ahead_kb);
	}

	label(m, "tap");
	for (i = 0; i < v->npaths; i++) {
		if (i)
			seq_puts(m, CONT);
		seq_puts(m, v->path[i].tap);
		seq_putc(m, '\n');
	}
	seq_printf(m, CONT "%llu overflows, %llu continuity gaps, %llu split packets joined,\n"
		   CONT "set up again %llu times",
		   v->tap_ovf, v->tap_cc, v->tap_split, v->tap_again);
	if (v->piece)
		seq_printf(m, ", pieces %zu KB", v->piece >> 10);
	seq_putc(m, '\n');
	seq_printf(m, CONT "unread at most %u ms, a read took at most %u ms,\n"
		   CONT "up to %zu KB waiting\n",
		   v->read_pause_ms, v->read_slow_ms, v->read_waiting >> 10);
	if (v->pace_shown) {
		label(m, "pace");
		seq_puts(m, v->pace);
	}
	/* the whole stream of the service, all its pids, since it started */
	kbit = age_ms ? (u32)div64_u64(v->bytes * 8, age_ms) : 0;
	label(m, "io");
	seq_printf(m, "%llu reads (%llu MB, %u.%u Mbit/s), %llu writes, %llu write errors\n",
		   v->reads, v->bytes >> 20, kbit / 1000, kbit % 1000 / 100, v->writes, v->werrs);
	seq_printf(m, CONT "longest pause to the decoder %u ms\n", v->out_pause_ms);
}

static void show_decoders(struct seq_file *m, const struct dmxcsa_decoders *v)
{
	char b[16];
	bool first = true;
	int i;

	seq_puts(m, "\ndecoders\n");
	for (i = 0; i < v->nfilter; i++) {
		const struct dmxcsa_filter *f = &v->f[i];

		if (!i)
			label(m, "filters");
		else
			seq_puts(m, CONT);
		snprintf(b, sizeof(b), "demux%d", f->node);
		seq_printf(m, "%-6s  %04X  ", b, f->pid);
		seq_printf(m, "%-9s %s", f->kind, f->running ? "running" : "stopped");
		if (f->to >= 0)
			seq_printf(m, "  -> demux%d", f->to);
		seq_putc(m, '\n');
	}
	if (!v->nfilter) {
		label(m, "filters");
		seq_puts(m, "none\n");
	}
	if (v->fcc_devices) {
		label(m, "fcc");
		seq_printf(m, "%d devices\n", v->fcc_devices);
		for (i = 0; i < v->nfcc; i++)
			seq_printf(m, CONT "tuner %d pid %04X %s\n", v->fcc[i].fe, v->fcc[i].pid,
				   v->fcc[i].state);
	}
	label(m, "in use");
	for (i = 0; i < 32; i++)
		if (v->in_use & (1U << i)) {
			seq_printf(m, "%sdemux%d", first ? "" : " ", i);
			first = false;
		}
	seq_puts(m, first ? "none" : " (by others)");
	seq_puts(m, v->users_lost ? ", more files than followed\n" : "\n");
	if (v->picture) {
		label(m, "picture");
		seq_puts(m, "ms per second, oldest first:");
		for (i = 0; i < v->npic; i++)
			seq_printf(m, " %d", v->pic[i]);
		seq_putc(m, '\n');
	}
}

static void show_readers(struct seq_file *m, const struct dmxcsa_reader *r, int n)
{
	char b[16];
	int i;

	if (!n) {
		seq_printf(m, "\n%-14s", "readers");
		seq_puts(m, "none\n");
		return;
	}
	seq_puts(m, "\nreaders\n");
	for (i = 0; i < n; i++) {
		snprintf(b, sizeof(b), "demux%d", r[i].node);
		label(m, b);
		if (r[i].descrambled)
			seq_puts(m, "descrambled, ");
		if (r[i].sid)
			seq_printf(m, "service 0x%04X, ", r[i].sid);
		if (r[i].delayed)
			seq_printf(m, "line %zu of %zu KB, %llu dropped, ",
				   r[i].used_kb, r[i].size_kb, r[i].dropped);
		seq_printf(m, "%s\n", r[i].what);
	}
}

static void show_slots(struct seq_file *m, const struct dmxcsa_slot *s, int n)
{
	char b[48], pb[MAX_PIDS * 5 + 1];
	int i, j, pidw = 0, pktw = 0;

	for (i = 0; i < n; i++) {
		pidw = max(pidw, s[i].npid * 5 - 1);
		pktw = max(pktw, snprintf(b, sizeof(b), "%llu/%llu", s[i].done, s[i].in));
	}
	if (!n) {
		seq_printf(m, "\n%-14s", "slots");
		seq_puts(m, "none\n");
		return;
	}
	seq_puts(m, "\nslots\n");
	for (i = 0; i < n; i++) {
		int len = 0;

		snprintf(b, sizeof(b), "ca%d/%u", s[i].node, s[i].index);
		label(m, b);
		snprintf(b, sizeof(b), "%s%s%s", s[i].even ? "even" : "",
			 s[i].even && s[i].odd ? "+" : "", s[i].odd ? "odd" : "");
		seq_printf(m, "%-8s %-9s ", s[i].alt ? "CSA-ALT" : "hardware", b[0] ? b : "none");
		if (!s[i].alt)
			seq_puts(m, "table -    ");
		else if (s[i].mode_known)
			seq_printf(m, "table 0x%02X ", s[i].ecm_mode);
		else
			seq_puts(m, "table wait ");
		pb[0] = 0;
		for (j = 0; j < s[i].npid; j++)
			len += snprintf(pb + len, sizeof(pb) - len, j ? " %04X" : "%04X", s[i].pid[j]);
		seq_printf(m, " %-*s  ", pidw, pb);
		snprintf(b, sizeof(b), "%llu/%llu", s[i].done, s[i].in);
		seq_printf(m, "%*s\n", pktw, b);
	}
}

static int show(struct seq_file *m, void *v)
{
	struct dmxcsa_page *p = kzalloc(sizeof(*p), GFP_KERNEL);
	char paths[PATHS_TEXT] = "";
	int n;

	if (!p)
		return -ENOMEM;

	seq_printf(m, "dmxcsa %s%s\n", DMXCSA_VERSION, DMXCSA_BUILD);
	/* active: a path runs; enabled: none for now; disabled: switched off,
	 * with the paths the workers have yet to take down */
	label(m, "state");
	n = be->paths(paths, sizeof(paths));
	seq_puts(m, !enabled ? "disabled" : n ? "active" : "enabled, idle");
	seq_puts(m, paths);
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
	be->feed(m);
	if (READ_ONCE(prebuffer))
		seq_printf(m, ", prebuffer %d ms", clamp(READ_ONCE(prebuffer), 0, PREBUFFER_MAX_MS));
	if (be->settings)
		be->settings(m);
	seq_putc(m, '\n');
	show_cpufreq(m);
	show_load(m);

	/* the picture first: its driver takes its own lock on the way */
	if (n)
		dmxcsa_video_text(p->svc.video, sizeof(p->svc.video));
	be->fill(p, n);
	/* what the shared parts count themselves */
	p->since.crccws = st_cw_halves >= 8 ? cw_bent() : -1;
	p->since.waits[0] = delay_waits[0];
	p->since.waits[1] = delay_waits[1];
	p->since.wait_ms[0] = delay_wait_ms[0];
	p->since.wait_ms[1] = delay_wait_ms[1];
	p->svc.bent = cw_bent();
	p->svc.cw_sum = st_cw_sum;
	p->svc.cw_halves = st_cw_halves;
	show_since(m, &p->since);
	if (p->svc.npaths)
		show_service(m, &p->svc);
	show_decoders(m, &p->dec);
	show_readers(m, p->rdr, p->nrdr);
	show_slots(m, p->slot, p->nslot);
	kfree(p);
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

/* ------------------------------------------- /sys/module/dmxcsa/outputs */

/* a service, stream or network id: 0x10000 | id for the stream ones, 0 = not
 * known, which is "-" */
static int pl_id(char *b, size_t n, u32 id)
{
	return id ? scnprintf(b, n, "0x%04X", id & 0xffff) : scnprintf(b, n, "-");
}

static ssize_t outputs_show(MODATTR_CONST struct module_attribute *a, MODATTR_OWNER *k,
			    char *buf)
{
	const struct dmxcsa_backend *b = READ_ONCE(be);
	struct dmxcsa_outline *ls;
	int i, j, n, len = 0;

	if (!b)
		return 0;
	ls = kcalloc(DMXCSA_OUTLINES, sizeof(*ls), GFP_KERNEL);
	if (!ls)
		return -ENOMEM;
	n = b->outputs(ls, DMXCSA_OUTLINES);
	for (i = 0; i < n; i++) {
		const struct dmxcsa_outline *l = &ls[i];
		int first = l->decs ? __ffs(l->decs) : -1;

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
		len += scnprintf(buf + len, PAGE_SIZE - len, " role=%s dec=", l->role);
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
		len += scnprintf(buf + len, PAGE_SIZE - len, " ecm=%s", l->ecm[0] ? l->ecm : "-");
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 " even=%llu odd=%llu key=%s lead=",
				 l->even, l->odd, l->key < 0 ? "-" : l->key ? "odd" : "even");
		if (l->has_lead)
			len += scnprintf(buf + len, PAGE_SIZE - len, "%d", l->lead);
		else
			len += scnprintf(buf + len, PAGE_SIZE - len, "-");
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 " delay=%d auto=%d raised=%llu ahead=%d video=%s",
				 l->delay, l->automatic, l->raises, l->ahead,
				 l->video[0] ? l->video : "-");
		len += scnprintf(buf + len, PAGE_SIZE - len, " fps=%u since=%llu", l->fps, l->since_ms);

		/* counts since the path came up */
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 " scrambled=%llu descrambled=%llu nokey=%llu pesbad=%llu"
				 " dropped=%llu werrs=%llu bytes=%llu",
				 l->scrambled, l->descrambled, l->nokey, l->pes_bad,
				 l->dropped, l->werrs, l->bytes);
		len += scnprintf(buf + len, PAGE_SIZE - len, "\n");
	}
	kfree(ls);
	return len;
}

static struct module_attribute outputs_attr = __ATTR(outputs, 0444, outputs_show, NULL);

/* -------------------------------------- /sys/module/dmxcsa/active, shadows */

/*
 * active: the demux nodes that carry a csa-alt service, one number each, for
 * whoever wants to show that we are at work. shadows: for each node whose
 * decoder runs on a shadow, "<node>:<shadow>", so that readers of the clear
 * stream find it - only the path's own decoder, further decoders' shadows are
 * not listed. A change of either wakes those waiting on the file.
 */
static u32 active_told;
static int shadows_told[MAX_PATHS][2] = { [0 ... MAX_PATHS - 1] = { -1, -1 } };

static u32 active_now(void)
{
	const struct dmxcsa_backend *b = READ_ONCE(be);

	return b && enabled ? b->active() : 0;
}

static void shadows_now(int s[MAX_PATHS][2])
{
	const struct dmxcsa_backend *b = READ_ONCE(be);

	memset(s, 0xff, sizeof(int) * MAX_PATHS * 2);
	if (b)
		b->shadows(s);
}

static ssize_t active_show(MODATTR_CONST struct module_attribute *a, MODATTR_OWNER *k,
			   char *buf)
{
	u32 m = active_now();
	int i, n = 0;

	for (i = 0; i < 32; i++)
		if (m & (1u << i))
			n += scnprintf(buf + n, PAGE_SIZE - n, "%s%d", n ? " " : "", i);
	n += scnprintf(buf + n, PAGE_SIZE - n, "\n");
	return n;
}

static ssize_t shadows_show(MODATTR_CONST struct module_attribute *a, MODATTR_OWNER *k,
			    char *buf)
{
	int s[MAX_PATHS][2];
	int i, n = 0;

	shadows_now(s);
	for (i = 0; i < MAX_PATHS; i++)
		if (s[i][0] >= 0 && s[i][1] >= 0)
			n += scnprintf(buf + n, PAGE_SIZE - n, "%s%d:%d", n ? " " : "",
				       s[i][0], s[i][1]);
	n += scnprintf(buf + n, PAGE_SIZE - n, "\n");
	return n;
}

static struct module_attribute active_attr = __ATTR(active, 0444, active_show, NULL);
static struct module_attribute shadows_attr = __ATTR(shadows, 0444, shadows_show, NULL);

void dmxcsa_paths_tell(void)
{
	u32 m = active_now();
	int s[MAX_PATHS][2];

	if (m != active_told) {
		active_told = m;
		sysfs_notify(&THIS_MODULE->mkobj.kobj, NULL, "active");
	}
	shadows_now(s);
	if (memcmp(s, shadows_told, sizeof(s))) {
		memcpy(shadows_told, s, sizeof(s));
		sysfs_notify(&THIS_MODULE->mkobj.kobj, NULL, "shadows");
	}
}

/* ------------------------------------------------------------ the files */

static struct module_attribute *const files[] = {
	&active_attr, &shadows_attr, &latecw_attr,
	&badcw_attr, &drops_attr, &outputs_attr,
};

void dmxcsa_files_init(const struct dmxcsa_backend *b)
{
	int i;

	be = b;
	proc_create("dmxcsa", 0444, NULL, &pops);
	for (i = 0; i < ARRAY_SIZE(files); i++)
		if (sysfs_create_file(&THIS_MODULE->mkobj.kobj, &files[i]->attr))
			pr_warn("dmxcsa: /sys/module/dmxcsa/%s is missing\n", files[i]->attr.name);
}

void dmxcsa_files_exit(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(files); i++)
		sysfs_remove_file(&THIS_MODULE->mkobj.kobj, &files[i]->attr);
	remove_proc_entry("dmxcsa", NULL);
}
