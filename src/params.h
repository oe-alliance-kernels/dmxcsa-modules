/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DMXCSA_PARAMS_H
#define DMXCSA_PARAMS_H

/* params.c */
#define MAX_DELAY_MS		6000
#define PREBUFFER_MAX_MS	2000

extern int adapter, enabled, debug, delay, relink, pace_on, prebuffer, feed_steady, tap_kb, rebind;

#endif
