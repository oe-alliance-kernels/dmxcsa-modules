/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DMXCSA_STATUS_H
#define DMXCSA_STATUS_H

#include <linux/types.h>
#include <linux/version.h>
#include <linux/module.h>
#include <linux/seq_file.h>
#include <linux/math64.h>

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

/* the service an event belongs to, as far as the backend knows it: the demux
 * node of its path (the line of /sys/module/dmxcsa/outputs), its service id
 * and the pids its decoders take, -1 for none */
struct dmxcsa_who {
	int node;
	u16 sid;
	int vpid, apid;
};

/* where the stream to the decoder lost data or ran late, for
 * /sys/module/dmxcsa/drops */
enum { DROP_TAP_OVF, DROP_TAP_GAP, DROP_LINE_FULL, DROP_LINE_SKIP, DROP_PACE_FULL,
       DROP_PACE_LATE, DROP_WRITE, DROP_FURTHER, DROP_UNFED, DROP_N };

void dmxcsa_note_late(const struct dmxcsa_who *w, const u8 *cw, int late, int from, int to,
		      int result, int buf_kb, int buf_size_kb);
void dmxcsa_note_bad(const struct dmxcsa_who *w, const u8 *cw);
void dmxcsa_note_drop(const struct dmxcsa_who *w, int kind, u64 count, u64 bytes, int a, int b);
/* wakes whoever waits on the files; from the worker, with no lock held */
void dmxcsa_notes_tell(void);
void dmxcsa_status_exit(void);

extern struct module_attribute dmxcsa_latecw_attr, dmxcsa_badcw_attr, dmxcsa_drops_attr;


/* the status page's columns */
#define LABEL	"  %-12s"
#define CONT	"              "	/* a value going on in the next line */
#define TAP_KIND	"%-11s"

static inline void label(struct seq_file *m, const char *l)
{
	seq_printf(m, LABEL, l);
}

/* a stream or network id as ts_read() keeps it, in a column of its own */
static inline void show_ts(struct seq_file *m, const char *name, u32 id)
{
	if (id)
		seq_printf(m, "%s 0x%04X  ", name, id & 0xffff);
	else
		seq_printf(m, "%s -       ", name);
}

static inline void seq_age(struct seq_file *m, u64 ns)
{
	unsigned long s = (unsigned long)div_u64(ns, NSEC_PER_SEC);

	if (s >= 3600)
		seq_printf(m, "%luh %lum", s / 3600, (s / 60) % 60);
	else if (s >= 60)
		seq_printf(m, "%lum %lus", s / 60, s % 60);
	else
		seq_printf(m, "%lus", s);
}

/* the share of one core the threads ran over a span, to a tenth, for a
 * section's heading */
static inline void seq_cpu(struct seq_file *m, u64 worker_ns, u64 reader_ns, u64 span)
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

/* what a backend runs, for /proc/dmxcsa: status.c writes the head - version,
 * state, last message, settings, clock, load - and the backend the rest */
struct dmxcsa_backend {
	/* the paths running; after "active" into b what each runs through */
	int (*paths)(char *b, size_t size);
	/* after "feed ": how the decoder's stream goes out */
	void (*feed)(struct seq_file *m);
	/* the end of the settings line, what only this backend has; or NULL */
	void (*settings)(struct seq_file *m);
	/* the cores' rate in kHz where nothing scales them, 0 unknown; or NULL */
	unsigned int (*fixed_khz)(void);
	/* the last second's worker and tap reader, tenths of a percent of all cores */
	void (*load)(u32 *worker, u32 *reader);
	/* the rest of the page, for as many paths as paths() found */
	void (*body)(struct seq_file *m, int paths);
};

void dmxcsa_proc_init(const struct dmxcsa_backend *b);
void dmxcsa_proc_exit(void);

#endif
