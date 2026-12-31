/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DMXCSA_STATUS_H
#define DMXCSA_STATUS_H

#include <linux/types.h>
#include <linux/version.h>
#include <linux/module.h>
#include <linux/seq_file.h>
#include <linux/math64.h>
#include "dmxcsa.h"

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
/* the same for the service on a node, as the backend knows it */
void dmxcsa_drop(int node, int kind, u64 count, u64 bytes, int a, int b);
/* sends the events dmxcsa_event() noted; from the worker, with no lock held */
void dmxcsa_events_tell(void);
/* the picture of decoder id, as a line of outputs shows it; before the lock */
int dmxcsa_path_video(char *b, size_t n, int id, unsigned int *fps);

/*
 * What every backend gives the shared parts: the service on a demux node, the
 * node an engine descrambles for, how far a node's line is filled (latecw)
 * and the picture of video decoder id (size, interlaced, frame rate in mHz;
 * false for none).
 */
void dmxcsa_who(struct dmxcsa_who *w, int node);
int dmxcsa_eng_node(const struct engine *e);
void dmxcsa_line_fill(int node, int *kb, int *size_kb);
bool dmxcsa_video(int id, unsigned int *x, unsigned int *y, bool *ilace, unsigned int *mhz);
/* wakes whoever waits on the files; from the worker, with no lock held */
void dmxcsa_notes_tell(void);
void dmxcsa_status_exit(void);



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

/* the counters since the module was loaded, as a backend has them */
struct dmxcsa_since {
	u64 age_ns, services, worker_ns, reader_ns;
	u64 scrambled, descrambled, nokey, pes_ok, pes_bad;
	u64 memo_miss, memo_hit;		/* packets shared by two paths */
	u64 cw[2];
	int crccws;				/* -1 too few words yet, else bent */
	u64 ioctl, ioctl_known;
	int last_ca;
	const char *tap_kind;
	u64 tap_ovf, tap_cc, tap_split, tap_again, tap_readd, tap_silent;
	bool pace;				/* the pace line, and its values */
	u64 pace_late, pace_close, pace_rebase, pace_drop;
	u32 pace_block_kb;
	u64 moved, back, carried, restarts, stc;
	bool restarts_known;			/* a decoder we can start again */
	int fcc_devices;
	u64 fcc_taken;
	void (*pti)(struct seq_file *m);	/* a line of the transport processor's */
	u64 relinks, mosaic_held, mosaic_quiet;
	u64 reads, bytes, writes, werrs;
	long werr_last;
	u64 xdrop;
	bool unfed_shown;
	u64 unfed;
	u64 waits[2];				/* for a word: readers, decoders */
	int wait_ms[2];
	u64 rd_reads, rd_bytes, rd_fed;
};

/* a reader of a demux node, a recording or a picture in picture */
struct dmxcsa_reader {
	int node;
	bool descrambled, delayed;
	size_t used_kb, size_kb;		/* its line, if delayed */
	u64 dropped;
	u16 sid;
	const char *what;
};

/* a descrambler slot with words */
struct dmxcsa_slot {
	int node;
	unsigned int index;
	bool alt, even, odd, mode_known;
	u8 ecm_mode;
	int npid;
	u16 pid[MAX_PIDS];
	u64 done, in;
};

/* a path of the service playing: its tap, its line */
#define DMXCSA_TEXT	192

struct dmxcsa_svc_path {
	int node, to;				/* demux node, and the one it goes out on */
	char tap[DMXCSA_TEXT];			/* its tap, after the "tap" label */
	bool delayed, held, ahead;
	size_t used_kb, size_kb, ahead_kb;
	u64 dropped;
};

/* a decoder's service, transport stream and ca systems */
struct dmxcsa_sid {
	int dec;				/* -1: no decoder filter seen */
	u16 sid;
	u32 tsid, onid;
	char ca[PMT_CAS * 10 + 1];
};

struct dmxcsa_delay {
	int node, ms, last_late;
	bool automatic;
	u64 raises;
};

/* the service playing, since it started; no paths: none */
struct dmxcsa_service {
	char video[96];
	int npaths;
	struct dmxcsa_svc_path path[MAX_PATHS];
	u64 age_ns, worker_ns, reader_ns;
	int nsid;
	struct dmxcsa_sid sid[MAX_PATHS * 8];
	u64 scrambled, descrambled, nokey, pes_ok, pes_bad, cw[2], probes;
	int table;				/* ecm mode; -1 waiting for it, -2 no slot */
	bool bent;
	u64 cw_sum, cw_halves;
	int ndelay;
	struct dmxcsa_delay delay[MAX_PATHS];
	u64 tap_ovf, tap_cc, tap_split, tap_again;
	size_t piece;
	u32 read_pause_ms, read_slow_ms;
	size_t read_waiting;
	bool pace_shown;
	char pace[2 * DMXCSA_TEXT];		/* its lines, after the "pace" label */
	u64 reads, bytes, writes, werrs;
	u32 out_pause_ms;
};

/* a decoder filter, and the node it moved to; -1 stays */
struct dmxcsa_filter {
	int node, to;
	u16 pid;
	bool running;
	char kind[16];
};

#define DMXCSA_FCC	8
#define DMXCSA_PICTURE	12

struct dmxcsa_decoders {
	int nfilter;
	struct dmxcsa_filter f[MAX_DEC];
	int fcc_devices, nfcc;			/* the fcc lines are for debug */
	struct {
		int fe, pid;
		const char *state;
	} fcc[DMXCSA_FCC];
	u32 in_use;				/* demux nodes others have open */
	bool users_lost;
	bool picture;				/* the picture's ms per second, for debug */
	int npic, pic[DMXCSA_PICTURE];
};

/* what a backend fills in for /proc/dmxcsa */
struct dmxcsa_page {
	struct dmxcsa_since since;
	struct dmxcsa_service svc;
	struct dmxcsa_decoders dec;
	struct dmxcsa_reader rdr[MAX_RDR];
	int nrdr;
	struct dmxcsa_slot slot[MAX_SLOTS];
	int nslot;
};


/* a line of /sys/module/dmxcsa/outputs: a path to a decoder or a reader */
struct dmxcsa_outline {
	int node, fe;				/* fe -1: no tuner known */
	u32 sid, tsid, onid;			/* 0: not known */
	const char *role;
	u32 decs;				/* bits: the decoders it feeds */
	u8 dsh[8];				/* each one's shadow plus one, 0 = none */
	u16 dsid[8];				/* each one's service, 0 = not known */
	char ecm[256];				/* "" = none known */
	u64 even, odd;
	int key;				/* parity of the output, -1 = none */
	bool has_lead;
	int lead;
	int delay, automatic, ahead;
	u64 raises;
	char video[24];				/* "" = none */
	unsigned int fps;
	u64 since_ms;
	u64 scrambled, descrambled, nokey, pes_bad, dropped, werrs, bytes;
};

#define DMXCSA_OUTLINES	(MAX_PATHS + MAX_RDR)


/* what a backend runs, for /proc/dmxcsa: status.c writes the page, from what
 * these tell and the page the backend fills in */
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
	/* the rest of the page, for as many paths as paths() found; p comes
	 * zeroed */
	void (*fill)(struct dmxcsa_page *p, int paths);
	/* the lines of /sys/module/dmxcsa/outputs, at most max; they come zeroed */
	int (*outputs)(struct dmxcsa_outline *l, int max);
	/* bits: the demux nodes that carry a csa-alt service of ours */
	u32 (*active)(void);
	/* each node whose decoder runs on a shadow and that shadow; -1 = none */
	void (*shadows)(int s[MAX_PATHS][2]);
};

/* /proc/dmxcsa and the files in /sys/module/dmxcsa, for b */
void dmxcsa_files_init(const struct dmxcsa_backend *b);
void dmxcsa_files_exit(void);
/* wakes those waiting on active and shadows if they changed; from the
 * worker, with no lock held */
void dmxcsa_paths_tell(void);

#endif
