// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The parameters every backend has, under /sys/module/dmxcsa/parameters: the
 * same names, defaults and meanings everywhere; where a backend has nothing
 * to do with one, it says so where it would be used. Defaults a box needs
 * other than these come from the Makefile.
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include "params.h"

int adapter;
module_param(adapter, int, 0444);

int enabled = 1;
module_param(enabled, int, 0644);
MODULE_PARM_DESC(enabled, "0 = off");

int debug;
module_param(debug, int, 0644);
MODULE_PARM_DESC(debug, "0-3");

/* The playback delay, as a userspace software descrambler has it. -1
 * automatic: starts small, a value starts there; both grow by what a late
 * control word measured, 0 holds nothing back. Read when a service starts. */
int delay = -1;
module_param(delay, int, 0644);
MODULE_PARM_DESC(delay, "ms: -1 auto, 0 off, 1-6000");

/* Some drivers take a pid back only from the one pid channel they
 * last saw for it; a channel freed before that keeps the old service's keys
 * and descrambles whatever pid gets it next. There every filter start on a
 * node with csa-alt pids puts their channels back on the clear path. */
#ifndef DMXCSA_RELINK
#define DMXCSA_RELINK	0
#endif
int relink = DMXCSA_RELINK;
module_param(relink, int, 0644);
MODULE_PARM_DESC(relink, "0/1");

/* Behind a tap that hands over in blocks the decoder's stream is paced by its
 * pcr, see pace_out(). The decoder of the et9x00 ran dry on it and repeated
 * frames; fed what has come due at once it plays clean. */
#ifndef DMXCSA_PACE
#define DMXCSA_PACE	1
#endif

int pace_on = DMXCSA_PACE;
module_param_named(pace, pace_on, int, 0644);
MODULE_PARM_DESC(pace, "0/1");

/* The decoder's stream starts with this much buffered: the line holds the
 * first packets of a service that much longer and then lets all that is due
 * go at once, the rest comes on as before. The decoder keeps it in hand for
 * good, as behind a playback buffer that fills before it plays; the channel
 * change takes that much longer. Read when a service starts. */
int prebuffer;
module_param(prebuffer, int, 0644);
MODULE_PARM_DESC(prebuffer, "ms: 0 off, 1-2000");

/* The decoder's stream is descrambled ahead of its time and goes out in many
 * small pieces, see live_early(). -1: where the decoder needs it. Read when a
 * service starts. */
int feed_steady = -1;
module_param(feed_steady, int, 0644);
MODULE_PARM_DESC(feed_steady, "-1 auto, 0/1");

/* The tap's buffer. Most drivers hand the tap over whatever their own buffer
 * holds and need room for it; the Vu+ driver fills its buffer up to 376 KB and
 * hands over no more than the tap has room for, so a smaller one gives it
 * shorter blocks, see DMXCSA_TAP_KB in the Makefile. */
#ifndef DMXCSA_TAP_KB
#define DMXCSA_TAP_KB	2048
#endif
int tap_kb = DMXCSA_TAP_KB;
module_param(tap_kb, int, 0644);
MODULE_PARM_DESC(tap_kb, "KB, 64-8192");

/* -1: the build target's value, and the full start sequence on drivers with
 * fast channel change devices - once a player has paused a decoder there, it
 * plays on only when let go explicitly */
int rebind = -1;
module_param(rebind, int, 0644);
MODULE_PARM_DESC(rebind, "bitmask; -1 = per target");
