/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DMXCSA_WORDS_H
#define DMXCSA_WORDS_H

#include <linux/types.h>
#include "dmxcsa.h"

/* words.c: the control words as the ca client writes them, the same for
 * every backend */
extern u64 st_cw[2];			/* words taken in, per parity */
extern u64 st_cw_halves, st_cw_sum;	/* halves checked, halves passing */

/* a new word for a service of ours: counted for the checksum check */
void cw_sum_count(const u8 *cw);
/* most words pass the csa checksum: the softcam bends them */
bool cw_bent(void);
/* under slotlock: a new word, forged or held back when test_cw asks for it,
 * else in force from now on */
void cw_new(struct slot *s, int p, u8 *cw);
/* from the worker: puts a held word in force once its time has come */
void test_cw_tell(void);
/* a word came late on the node: a held one has done its work */
void test_cw_late(int node);

/* the ca descriptors in a pmt's descriptor loop, each pair once */
void pmt_ca(const u8 *d, int len, u32 *ca, int *n);

/* the backend: test_cw may be armed for a service on this node */
bool dmxcsa_test_node(int node);

#endif
