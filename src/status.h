/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DMXCSA_STATUS_H
#define DMXCSA_STATUS_H

#include <linux/types.h>
#include <linux/version.h>
#include <linux/module.h>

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

#endif
