// SPDX-License-Identifier: GPL-2.0
/*
 * The Nexus api of a driver that hides its names.
 *
 * Some drivers (e4hd, hd51 and their kin) build Nexus into a module of their
 * own with every symbol renamed to a hash, different from build to build,
 * and export none of it. The recpump functions are found by their shape
 * instead, against the same Nexus of a driver that names them (dvb_base.ko,
 * the same chip):
 *  - the recpump implementations lie together, in their source order: 28
 *    functions whose sizes follow the named driver's within a margin, three
 *    tiny ones at their places;
 *  - what they call has to be what the named ones call (seven calls), and
 *    GetDefaultOpenSettings has to fill in the defaults the named one does;
 *  - each public function is the one small caller of its implementation that
 *    takes the api's lock and counts the call, as Nexus builds them;
 *  - PidChannel_Open is the public function whose implementation resolves a
 *    parser band (a number up to 23 or a handle) and calls the one function
 *    besides the playpump's that creates a pid channel; Close is the public
 *    function near it, as the api's functions lie together, whose
 *    implementation hands the object back as the recpump's Close does and
 *    names the class the creating one names; GetDefaultSettings is the one
 *    that fills in the pid channel's defaults.
 * Anything that does not hold leaves the tap to the driver. The module's code
 * is read where it runs, its symbols from its own symbol table; it is held as
 * long as its functions are used.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/ctype.h>
#include <linux/sort.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>
#include <linux/version.h>
#include "dmxcsa.h"

#ifndef READ_ONCE
#define READ_ONCE(x)	ACCESS_ONCE(x)
#endif

/* where a module's code and its constants lie, across the kernels */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
/* each kind of memory a region of its own */
#define MOD_CODE_LO(m)	((unsigned long)(m)->mem[MOD_TEXT].base)
#define MOD_CODE_HI(m)	(MOD_CODE_LO(m) + (m)->mem[MOD_TEXT].size)
#define MOD_RO_LO(m)	((unsigned long)(m)->mem[MOD_RODATA].base)
#define MOD_RO_HI(m)	(MOD_RO_LO(m) + (m)->mem[MOD_RODATA].size)
#else
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 5, 0)
#define MOD_BASE(m)	((unsigned long)(m)->core_layout.base)
#define MOD_TEXT_SIZE(m)	((m)->core_layout.text_size)
#define MOD_RO_SIZE(m)	((m)->core_layout.ro_size)
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 38)
#define MOD_BASE(m)	((unsigned long)(m)->module_core)
#define MOD_TEXT_SIZE(m)	((m)->core_text_size)
#define MOD_RO_SIZE(m)	((m)->core_ro_size)
#else
/* no read-only part of its own yet: the constants lie somewhere after the code */
#define MOD_BASE(m)	((unsigned long)(m)->module_core)
#define MOD_TEXT_SIZE(m)	((m)->core_text_size)
#define MOD_RO_SIZE(m)	((m)->core_size)
#endif
/* one block: the code, then the constants */
#define MOD_CODE_LO(m)	MOD_BASE(m)
#define MOD_CODE_HI(m)	(MOD_BASE(m) + MOD_TEXT_SIZE(m))
#define MOD_RO_LO(m)	MOD_CODE_HI(m)
#define MOD_RO_HI(m)	(MOD_BASE(m) + MOD_RO_SIZE(m))
#endif

#if !defined(CONFIG_KALLSYMS)
/* a kernel without kallsyms keeps no symbols of its modules */
static const Elf_Sym *mod_syms(struct module *m, unsigned int *n, const char **str)
{
	*n = 0;
	*str = NULL;
	return NULL;
}
#elif defined(DMXCSA_MOD_KALLSYMS) || LINUX_VERSION_CODE >= KERNEL_VERSION(4, 6, 0)
static const Elf_Sym *mod_syms(struct module *m, unsigned int *n, const char **str)
{
	struct mod_kallsyms *ks = rcu_dereference_sched(m->kallsyms);

	*n = ks ? ks->num_symtab : 0;
	*str = ks ? ks->strtab : NULL;
	return ks ? ks->symtab : NULL;
}
#else
static const Elf_Sym *mod_syms(struct module *m, unsigned int *n, const char **str)
{
	*n = m->num_symtab;
	*str = m->strtab;
	return m->symtab;
}
#endif

#define F_MIN		200	/* functions a Nexus module has at least */
#define CALLS_MAX	256	/* calls of one function looked at */

#ifndef DMXCSA_RECPUMP
/* the named driver's recpump implementations, in their order, and their sizes */
enum {
	C_GETBUFAPI, C_WRITECOMPLETE, C_START_PART, C_PSTART, C_GETDEFOPEN,
	C_GETDEFSET, C_CLOSE, C_REGUNREG, C_GETSETTINGS, C_SETSETTINGS, C_OPEN,
	C_START, C_STOPDATA, C_STOP, C_GETDEFADDPID, C_ADDPID, C_GETBUF,
	C_GETBUFWRAP, C_READCOMPLETE, C_GETINDEX, C_GETINDEXWRAP, C_INDEXCOMPLETE,
	C_STATUS, C_GETDEFTPIT, C_SETTPIT, C_RMPID, C_RMALL, C_FINALIZER, C_N
};

static const u16 csize[C_N] = {
	168, 180, 2520, 80, 92, 92, 68, 52, 28, 344, 2196, 80, 288, 80,
	96, 804, 28, 8, 8, 60, 68, 8, 512, 32, 516, 364, 40, 780,
};

/* calls a recpump of this shape makes, as the named driver's do */
static const u8 cedge[][2] = {
	{ C_ADDPID, C_GETDEFADDPID }, { C_STOP, C_STOPDATA },
	{ C_RMALL, C_RMPID }, { C_RMPID, C_SETTPIT },
	{ C_OPEN, C_GETDEFSET }, { C_OPEN, C_SETSETTINGS }, { C_OPEN, C_CLOSE },
};

/* the public functions, in the order of enum nx_fn */
static const s8 cpublic[NXF_N] = {
	[NXF_GETDEFOPEN] = C_GETDEFOPEN, [NXF_OPEN] = C_OPEN,
	[NXF_GETSETTINGS] = C_GETSETTINGS, [NXF_SETSETTINGS] = C_SETSETTINGS,
	[NXF_PCGETDEF] = -1, [NXF_PCOPEN] = -1, [NXF_PCCLOSE] = -1,
	[NXF_ADDPC] = C_ADDPID, [NXF_RMPC] = C_RMPID, [NXF_START] = C_START,
	[NXF_STOP] = C_STOP, [NXF_REMOVEALL] = C_RMALL, [NXF_CLOSE] = C_CLOSE,
	[NXF_GETBUF] = C_GETBUF, [NXF_READCOMPLETE] = C_READCOMPLETE,
};

/* their names, for the log */
static const char *const nxf_name[NXF_N] = {
	[NXF_GETDEFOPEN] = "Recpump_GetDefaultOpenSettings", [NXF_OPEN] = "Recpump_Open",
	[NXF_GETSETTINGS] = "Recpump_GetSettings", [NXF_SETSETTINGS] = "Recpump_SetSettings",
	[NXF_PCGETDEF] = "PidChannel_GetDefaultSettings", [NXF_PCOPEN] = "PidChannel_Open",
	[NXF_PCCLOSE] = "PidChannel_Close", [NXF_ADDPC] = "Recpump_AddPidChannel",
	[NXF_RMPC] = "Recpump_RemovePidChannel", [NXF_START] = "Recpump_Start",
	[NXF_STOP] = "Recpump_Stop", [NXF_REMOVEALL] = "Recpump_RemoveAllPidChannels",
	[NXF_CLOSE] = "Recpump_Close", [NXF_GETBUF] = "Recpump_GetDataBuffer",
	[NXF_READCOMPLETE] = "Recpump_DataReadComplete",
};

/* what GetDefaultOpenSettings fills in: the data buffer's alignment, its
 * dataReadyThreshold (the word the tap sets) and atom size */
static const u32 open_defaults[][2] = { { 0x0c, 12 }, { 0x10, 0x2f000 }, { 0x14, 0x1000 } };
/* and NEXUS_PidChannel_GetDefaultSettings */
static const u32 pc_defaults[][2] = { { 0x04, 0xffffffff }, { 0x0c, 1 }, { 0x0d, 1 }, { 0x14, 1 } };

#define WRAP_MAX	160	/* the size of a public function, at most */
#else
/*
 * The mips drivers (et9x00 and its kin) carry an older Nexus within the driver
 * module: the same functions without a lock or a count around them, so there
 * is no public one apart from its implementation. Twenty lie together in their
 * source order.
 */
enum {
	C_GETDEFOPEN, C_GETDEFSET, C_GETSETTINGS, C_SETSETTINGS, C_START,
	C_STOPDATA, C_STOP, C_GETDEFADDPID, C_ADDPID, C_GETBUF, C_READCOMPLETE,
	C_GETINDEX, C_INDEXCOMPLETE, C_STATUS, C_GETDEFTPIT, C_SETTPIT, C_RMPID,
	C_RMALL, C_CLOSE, C_OPEN, C_N
};

static const u16 csize[C_N] = {
	116, 108, 48, 156, 100, 216, 72, 68, 804, 16, 16, 16, 16, 268, 60, 540,
	348, 72, 376, 1164,
};

static const u8 cedge[][2] = {
	{ C_STOP, C_STOPDATA }, { C_ADDPID, C_GETDEFADDPID },
	{ C_RMALL, C_RMPID }, { C_RMPID, C_SETTPIT }, { C_CLOSE, C_STOP },
	{ C_CLOSE, C_RMALL }, { C_OPEN, C_GETDEFOPEN },
	{ C_OPEN, C_GETDEFSET }, { C_OPEN, C_SETSETTINGS }, { C_OPEN, C_CLOSE },
};

/* they take a pid channel's defaults for no settings, so that one is not
 * looked for */
static const s8 cpublic[NXF_N] = {
	[NXF_GETDEFOPEN] = C_GETDEFOPEN, [NXF_OPEN] = C_OPEN,
	[NXF_GETSETTINGS] = C_GETSETTINGS, [NXF_SETSETTINGS] = C_SETSETTINGS,
	[NXF_PCGETDEF] = -1, [NXF_PCOPEN] = -1, [NXF_PCCLOSE] = -1,
	[NXF_ADDPC] = C_ADDPID, [NXF_RMPC] = C_RMPID, [NXF_START] = C_START,
	[NXF_STOP] = C_STOP, [NXF_REMOVEALL] = C_RMALL, [NXF_CLOSE] = C_CLOSE,
	[NXF_GETBUF] = C_GETBUF, [NXF_READCOMPLETE] = C_READCOMPLETE,
};

/* alignment, dataReadyThreshold and atom size, one word earlier than later on */
static const u32 open_defaults[][2] = { { 0x04, 12 }, { 0x08, 0x2f000 }, { 0x0c, 0x1000 } };
#endif

struct nfn {
	unsigned long a;
	u32 size;
	const char *name;
};

struct nscan {
	struct nfn *f;
	int n;
	int *cs_off, *cs;	/* the functions each one calls */
	int *cr_off, *cr;	/* and its callers */
	int lock, stats;	/* arm only */
	unsigned long ro_lo, ro_hi;	/* the module's constants */
	int c[C_N];		/* the cluster */
	const char *why;	/* none: nothing of Nexus in it, nothing to say */
	char missing[320];	/* the public functions not found, arm only */
};

/* a name as these drivers hash them: __ and six hex digits */
static bool hashed(const char *n)
{
	int i;

	if (n[0] != '_' || n[1] != '_')
		return false;
	for (i = 2; i < 8; i++)
		if (!isxdigit(n[i]))
			return false;
	return !n[8];
}

/* most of its functions named so: a driver that hides its names */
static bool hides_names(const struct nscan *s)
{
	int i, h = 0;

	for (i = 0; i < s->n; i++)
		h += hashed(s->f[i].name);
	return h > s->n / 2;
}

static int nfn_cmp(const void *a, const void *b)
{
	const struct nfn *x = a, *y = b;

	return x->a < y->a ? -1 : x->a > y->a;
}

/* the function starting at a, -1 = none */
static int fn_idx(const struct nscan *s, unsigned long a)
{
	int lo = 0, hi = s->n - 1;

	while (lo <= hi) {
		int mid = (lo + hi) / 2;

		if (s->f[mid].a == a)
			return mid;
		if (s->f[mid].a < a)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return -1;
}

/* t among the n functions at out, once */
static int fn_add(int *out, int n, int t)
{
	int j;

	for (j = 0; j < n; j++)
		if (out[j] == t)
			return n;
	if (n < CALLS_MAX)
		out[n++] = t;
	return n;
}

#ifdef DMXCSA_RECPUMP
#define MI_OP(x)	((x) >> 26)
#define MI_RS(x)	(((x) >> 21) & 31)
#define MI_RT(x)	(((x) >> 16) & 31)
#define MI_RD(x)	(((x) >> 11) & 31)
#define MI_IMM(x)	((long)(s16)(x))
enum { OP_J = 2, OP_JAL, OP_ADDIU = 9, OP_ANDI = 12, OP_ORI, OP_LUI = 15, OP_SW = 43 };

/* the functions i names, each once: a module calls them by their whole
 * address, made of a lui and an addiu, or by a jump */
static int fn_calls(const struct nscan *s, int i, int *out)
{
	const struct nfn *f = &s->f[i];
	const u32 *w = (const u32 *)f->a;
	u32 hi[32] = { 0 }, known = 0, k;
	int n = 0, t;

	for (k = 0; k < f->size / 4; k++) {
		u32 x = w[k], op = MI_OP(x);
		unsigned long to = 0;

		if (op == OP_LUI) {
			hi[MI_RT(x)] = x << 16;
			known |= 1u << MI_RT(x);
			continue;
		}
		if (op == OP_ADDIU && (known & (1u << MI_RS(x))))
			to = (u32)(hi[MI_RS(x)] + MI_IMM(x));
		else if (op == OP_J || op == OP_JAL)
			to = ((f->a + k * 4 + 4) & 0xf0000000) | ((x & 0x3ffffff) << 2);
		t = to ? fn_idx(s, to) : -1;
		if (t >= 0 && t != i)
			n = fn_add(out, n, t);
		/* what is written to no longer holds the upper half */
		if (!op)
			known &= ~(1u << MI_RD(x));
		else if ((op >= 8 && op < 16) || (op >= 32 && op < 40))
			known &= ~(1u << MI_RT(x));
	}
	return n;
}
#else
/* the functions i branches to, each once: bl and b to another one's start */
static int fn_calls(const struct nscan *s, int i, int *out)
{
	const struct nfn *f = &s->f[i];
	const u32 *w = (const u32 *)f->a;
	u32 k, nw = f->size / 4;
	int n = 0, t;

	for (k = 0; k < nw; k++) {
		u32 insn = w[k];
		unsigned long to;

		if ((insn & 0x0e000000) != 0x0a000000 || (insn >> 28) == 0xf)
			continue;
		to = f->a + k * 4 + 8 + ((unsigned long)((s32)(insn << 8) >> 6));
		if (to >= f->a && to < f->a + f->size)
			continue;
		t = fn_idx(s, to);
		if (t < 0 || t == i)
			continue;
		n = fn_add(out, n, t);
	}
	return n;
}
#endif

static bool calls(const struct nscan *s, int i, int t)
{
	int k;

	for (k = s->cs_off[i]; k < s->cs_off[i + 1]; k++)
		if (s->cs[k] == t)
			return true;
	return false;
}

#ifndef DMXCSA_RECPUMP
static int ncallers(const struct nscan *s, int i)
{
	return s->cr_off[i + 1] - s->cr_off[i];
}

#endif

/* the values a function stores at offsets of what it is handed, as far as a
 * straight read of its moves and stores tells */
#ifdef DMXCSA_RECPUMP
static bool stores_hold(const struct nfn *f, const u32 (*want)[2], int nwant)
{
	const u32 *w = (const u32 *)f->a;
	u32 reg[32] = { 0 }, known = 1, k;	/* register 0 is always 0 */
	u32 have = 0;
	int i;

	for (k = 0; k < f->size / 4; k++) {
		u32 x = w[k], op = MI_OP(x), rs = MI_RS(x), rt = MI_RT(x);

		if (op == OP_LUI) {
			reg[rt] = x << 16;
			known |= 1u << rt;
		} else if ((op == OP_ADDIU || op == OP_ORI) && (known & (1u << rs))) {
			reg[rt] = op == OP_ORI ? reg[rs] | (x & 0xffff) :
						 (u32)(reg[rs] + MI_IMM(x));
			known |= 1u << rt;
		} else if (op == OP_SW && rs != 29 && (known & (1u << rt))) {
			for (i = 0; i < nwant; i++)
				if (want[i][0] == (u32)MI_IMM(x) && want[i][1] == reg[rt])
					have |= 1u << i;
		} else if (!op) {
			known &= ~(1u << MI_RD(x));
		} else if ((op >= 8 && op < 16) || (op >= 32 && op < 40)) {
			known &= ~(1u << rt);
		}
		known |= 1;
		reg[0] = 0;
	}
	return have == (1u << nwant) - 1;
}
#else
static bool stores_hold(const struct nfn *f, const u32 (*want)[2], int nwant)
{
	const u32 *w = (const u32 *)f->a;
	u32 reg[16] = { 0 }, known = 0, k;
	int found = 0, i;
	u32 got[8] = { 0 }, have = 0;

	for (k = 0; k < f->size / 4; k++) {
		u32 x = w[k], rd = (x >> 12) & 0xf;
		long off = -1;
		u32 v;

		if (((x >> 26) & 3) == 0 && ((x >> 25) & 1)) {
			u32 op = (x >> 21) & 0xf, rot = 2 * ((x >> 8) & 0xf), imm = x & 0xff;

			imm = rot ? (imm >> rot) | (imm << (32 - rot)) : imm;
			if (op == 0xd) {
				reg[rd] = imm;
				known |= 1 << rd;
			} else if (op == 0xf) {
				reg[rd] = ~imm;
				known |= 1 << rd;
			}
			continue;
		}
		if ((x & 0x0ff00000) == 0x03000000) {		/* movw */
			reg[rd] = ((x >> 4) & 0xf000) | (x & 0xfff);
			known |= 1 << rd;
			continue;
		}
		if ((x & 0x0ff00000) == 0x03400000) {		/* movt */
			reg[rd] = (reg[rd] & 0xffff) | ((((x >> 4) & 0xf000) | (x & 0xfff)) << 16);
			continue;
		}
		if (((x >> 26) & 3) == 1 && !((x >> 25) & 1) && !((x >> 20) & 1)) {
			off = (x >> 23) & 1 ? (long)(x & 0xfff) : -1;	/* str, strb */
			v = reg[rd];
		} else if ((x & 0x0e5000f0) == 0x004000b0 && !((x >> 20) & 1)) {
			u32 im = (((x >> 8) & 0xf) << 4) | (x & 0xf);	/* strh */

			off = (x >> 23) & 1 ? (long)im : -1;
			v = reg[rd] & 0xffff;
		}
		if (off < 0 || !(known & (1 << rd)))
			continue;
		for (i = 0; i < nwant && i < 8; i++)
			if (want[i][0] == off) {
				got[i] = v;
				have |= 1 << i;
			}
	}
	for (i = 0; i < nwant && i < 8; i++)
		if ((have & (1 << i)) && got[i] == want[i][1])
			found++;
	return found == nwant;
}
#endif

/* the module's functions, by address */
static bool scan_symbols(struct nscan *s, struct module *mod)
{
	const Elf_Sym *sym;
	const char *str;
	unsigned long lo = MOD_CODE_LO(mod);
	unsigned long hi = MOD_CODE_HI(mod);
	unsigned int i, nsym;
	int n = 0;

	s->ro_lo = MOD_RO_LO(mod);
	s->ro_hi = MOD_RO_HI(mod);
	preempt_disable();
	sym = mod_syms(mod, &nsym, &str);
	for (i = 0; i < nsym; i++) {
		const Elf_Sym *e = &sym[i];

		if (e->st_size && e->st_value >= lo && e->st_value + e->st_size <= hi)
			n++;
	}
	preempt_enable();
	if (n < F_MIN)
		return false;
	s->f = vmalloc(sizeof(*s->f) * n);
	if (!s->f)
		return false;
	preempt_disable();
	sym = mod_syms(mod, &nsym, &str);
	for (i = 0, s->n = 0; i < nsym && s->n < n; i++) {
		const Elf_Sym *e = &sym[i];

		if (!e->st_size || e->st_value < lo || e->st_value + e->st_size > hi)
			continue;
		s->f[s->n].a = e->st_value;
		s->f[s->n].size = e->st_size;
		s->f[s->n].name = str + e->st_name;
		s->n++;
	}
	preempt_enable();
	sort(s->f, s->n, sizeof(*s->f), nfn_cmp, NULL);
	/* one entry per address */
	for (i = 1, n = 1; i < s->n; i++)
		if (s->f[i].a != s->f[n - 1].a)
			s->f[n++] = s->f[i];
	s->n = n;
	return true;
}

/* who calls whom, both ways */
static bool scan_calls(struct nscan *s)
{
	int *tmp = kmalloc_array(CALLS_MAX, sizeof(int), GFP_KERNEL);
	int i, k, m, total = 0;

	if (!tmp)
		return false;
	s->cs_off = vzalloc(sizeof(int) * (s->n + 1));
	s->cr_off = vzalloc(sizeof(int) * (s->n + 2));
	if (!s->cs_off || !s->cr_off)
		goto fail;
	for (i = 0; i < s->n; i++) {
		s->cs_off[i] = total;
		total += fn_calls(s, i, tmp);
	}
	s->cs_off[s->n] = total;
	s->cs = vmalloc(sizeof(int) * (total + 1));
	s->cr = vmalloc(sizeof(int) * (total + 1));
	if (!s->cs || !s->cr)
		goto fail;
	for (i = 0; i < s->n; i++) {
		m = fn_calls(s, i, tmp);
		if (m != s->cs_off[i + 1] - s->cs_off[i])
			goto fail;
		for (k = 0; k < m; k++) {
			s->cs[s->cs_off[i] + k] = tmp[k];
			s->cr_off[tmp[k] + 2]++;
		}
	}
	for (i = 0; i < s->n; i++)
		s->cr_off[i + 2] += s->cr_off[i + 1];
	for (i = 0; i < s->n; i++)
		for (k = s->cs_off[i]; k < s->cs_off[i + 1]; k++)
			s->cr[s->cr_off[s->cs[k] + 1]++] = i;
	kfree(tmp);
	return true;
fail:
	kfree(tmp);
	return false;
}

#ifndef DMXCSA_RECPUMP
/*
 * The api's lock and unlock: what the small callers of the recpump's
 * implementations call most, the public functions as Nexus builds them. One
 * pair for the whole build here, one per Nexus module in a named driver.
 */
static bool find_lock(struct nscan *s)
{
	int *cnt = vzalloc(sizeof(int) * s->n);
	int k, i, j, a = -1, b = -1, nimpl = 0;

	if (!cnt)
		return false;
	for (k = 0; k < NXF_N; k++) {
		int im;

		if (cpublic[k] < 0)
			continue;
		im = s->c[cpublic[k]];
		nimpl++;
		for (i = s->cr_off[im]; i < s->cr_off[im + 1]; i++) {
			int c = s->cr[i];

			if (s->f[c].size > WRAP_MAX)
				continue;
			for (j = s->cs_off[c]; j < s->cs_off[c + 1]; j++)
				if (s->cs[j] != im)
					cnt[s->cs[j]]++;
		}
	}
	for (i = 0; i < s->n; i++) {
		if (!cnt[i])
			continue;
		if (a < 0 || cnt[i] > cnt[a]) {
			b = a;
			a = i;
		} else if (b < 0 || cnt[i] > cnt[b]) {
			b = i;
		}
	}
	s->lock = a;
	s->stats = b;
	/* both called from nearly every public function */
	k = a >= 0 && b >= 0 && cnt[b] * 4 >= nimpl * 3;
	vfree(cnt);
	return k;
}

static bool is_wrapper(const struct nscan *s, int c)
{
	return s->f[c].size <= WRAP_MAX && calls(s, c, s->lock) && calls(s, c, s->stats);
}

/* the public function of an implementation: its one small caller with the
 * lock and the count, -1 = none or more than one */
static int wrapper_of(const struct nscan *s, int im)
{
	int k, w = -1;

	for (k = s->cr_off[im]; k < s->cr_off[im + 1]; k++) {
		int c = s->cr[k];

		if (!is_wrapper(s, c))
			continue;
		if (w >= 0)
			return -1;
		w = c;
	}
	return w;
}

#endif

/* the recpump implementations: the one place their sizes line up */
static bool find_cluster(struct nscan *s)
{
	u64 best = ~0ULL;
	int w, k, at = -1, ties = 0;

	for (w = 0; w + C_N < s->n; w++) {
		u64 cost = 0;
		bool ok = true;

#ifdef DMXCSA_RECPUMP
		if (s->f[w + C_GETBUF].size > 16 || s->f[w + C_GETINDEX].size > 16)
			continue;
#else
		if (s->f[w + C_GETBUFWRAP].size > 16)
			continue;
#endif
		if (s->f[w + C_READCOMPLETE].size > 16 || s->f[w + C_INDEXCOMPLETE].size > 16)
			continue;
		for (k = 0; k < C_N && ok; k++) {
			u32 t = csize[k], sz = s->f[w + k].size;
			u32 d = sz > t ? sz - t : t - sz;

			if (t >= 500 && d * 100 > 45 * t)
				ok = false;
			else if (d * 100 > max_t(u32, 4000, 35 * t))
				cost += d;
		}
		if (!ok)
			continue;
		if (cost < best) {
			best = cost;
			at = w;
			ties = 1;
		} else if (cost == best) {
			ties++;
		}
	}
	if (at < 0)
		return false;
	if (ties > 1) {
		s->why = "more than one place looks like the recpump";
		return false;
	}
	for (k = 0; k < C_N; k++)
		s->c[k] = at + k;
	for (k = 0; k < ARRAY_SIZE(cedge); k++)
		if (!calls(s, s->c[cedge[k][0]], s->c[cedge[k][1]])) {
			s->why = "the recpump does not call what it should";
			return false;
		}
	if (!stores_hold(&s->f[s->c[C_GETDEFOPEN]], open_defaults, ARRAY_SIZE(open_defaults))) {
		s->why = "other recpump defaults";
		return false;
	}
	return true;
}

#ifdef DMXCSA_RECPUMP
/*
 * NEXUS_PidChannel_Open and _Close. Open(band, pid, settings) only hands on to
 * the one that takes a channel number as well, with -1 for any: nothing else
 * does just that. Close follows it, as in the api, and works on what the other
 * one does.
 */
static bool find_pidchannel(struct nscan *s, int *open, int *close)
{
	int i, k, im, shared, hit = -1;

	for (i = 0; i < s->n; i++) {
		const u32 *w = (const u32 *)s->f[i].a;
		int have = 0;

		if (s->f[i].size != 24 || s->cs_off[i + 1] - s->cs_off[i] != 1)
			continue;
		for (k = 0; k < 6; k++)
			if (w[k] == 0x30a6ffff)			/* andi a2, a1, 0xffff */
				have |= 1;
			else if (w[k] == 0x2405ffff)		/* li a1, -1 */
				have |= 2;
			else if (w[k] == 0x00c03821 || w[k] == 0x00c03825)
				have |= 4;			/* move a3, a2 */
		if (have != 7)
			continue;
		if (hit >= 0) {
			s->why = "more than one pid channel open";
			return false;
		}
		hit = i;
	}
	if (hit < 0 || hit + 1 >= s->n) {
		s->why = "no pid channel open";
		return false;
	}
	im = s->cs[s->cs_off[hit]];
	for (k = s->cs_off[hit + 1], shared = 0; k < s->cs_off[hit + 2]; k++)
		shared += calls(s, im, s->cs[k]);
	if (!shared || s->f[hit + 1].size < 100 || s->f[hit + 1].size > 400) {
		s->why = "no pid channel close";
		return false;
	}
	*open = hit;
	*close = hit + 1;
	return true;
}
#else
#define CONSTS_MAX	64
#define API_NEAR	16	/* functions between Open and Close, at most */

/* the constants a function loads that lie among the module's read-only data:
 * from its literal pool or a movw/movt pair */
static int fn_consts(const struct nscan *s, int i, u32 *out)
{
	const struct nfn *f = &s->f[i];
	const u32 *w = (const u32 *)f->a;
	u32 reg[16] = { 0 }, k;
	int n = 0;

	for (k = 0; k < f->size / 4 && n < CONSTS_MAX; k++) {
		u32 x = w[k], rd = (x >> 12) & 0xf, v;

		if ((x >> 28) == 0xf)
			continue;
		if ((x & 0x0f7f0000) == 0x051f0000) {		/* ldr rd, [pc, #imm] */
			unsigned long at = f->a + k * 4 + 8;

			at = (x >> 23) & 1 ? at + (x & 0xfff) : at - (x & 0xfff);
			if (at < f->a || at + 4 > f->a + f->size)
				continue;
			v = *(const u32 *)at;
		} else if ((x & 0x0ff00000) == 0x03000000) {	/* movw */
			reg[rd] = ((x >> 4) & 0xf000) | (x & 0xfff);
			continue;
		} else if ((x & 0x0ff00000) == 0x03400000) {	/* movt */
			v = (reg[rd] & 0xffff) | ((((x >> 4) & 0xf000) | (x & 0xfff)) << 16);
		} else {
			continue;
		}
		if (v >= s->ro_lo && v < s->ro_hi)
			out[n++] = v;
	}
	return n;
}

static bool shares_const(const struct nscan *s, int a, int b)
{
	u32 *ca = kmalloc_array(2 * CONSTS_MAX, sizeof(u32), GFP_KERNEL), *cb;
	int na, nb, i, j;
	bool hit = false;

	if (!ca)
		return false;
	cb = ca + CONSTS_MAX;
	na = fn_consts(s, a, ca);
	nb = fn_consts(s, b, cb);
	for (i = 0; i < na && !hit; i++)
		for (j = 0; j < nb && !hit; j++)
			hit = ca[i] == cb[j];
	kfree(ca);
	return hit;
}

/* cmp rn, #23: the last parser band a number names */
static bool has_cmp23(const struct nscan *s, int i)
{
	const u32 *w = (const u32 *)s->f[i].a;
	u32 k;

	for (k = 0; k < s->f[i].size / 4; k++)
		if ((w[k] & 0x0ff0ffff) == 0x03500017 && (w[k] >> 28) != 0xf)
			return true;
	return false;
}

/* i, or what it hands on to, resolves a parser band */
static bool resolves_band(const struct nscan *s, int i)
{
	int k;

	if (has_cmp23(s, i))
		return true;
	for (k = s->cs_off[i]; k < s->cs_off[i + 1]; k++)
		if (has_cmp23(s, s->cs[k]))
			return true;
	return false;
}

/* a function both call, other than the lock and the count */
static bool share_callee(const struct nscan *s, int a, int b)
{
	int k;

	for (k = s->cs_off[a]; k < s->cs_off[a + 1]; k++)
		if (s->cs[k] != s->lock && s->cs[k] != s->stats && calls(s, b, s->cs[k]))
			return true;
	return false;
}

/* the public function whose implementation names the class made names and
 * hands the object back as the recpump's Close does */
static int closer_of(const struct nscan *s, int made, int open)
{
	int i, k, w = -1;

	for (i = 0; i < s->n; i++) {
		if (i == open || !is_wrapper(s, i))
			continue;
		for (k = s->cs_off[i]; k < s->cs_off[i + 1]; k++) {
			int im = s->cs[k];

			if (im == s->lock || im == s->stats || im == made || calls(s, im, made))
				continue;
			/* the public functions of one interface lie together */
			if (abs(i - open) > API_NEAR)
				continue;
			if (!share_callee(s, im, s->c[C_CLOSE]) || !shares_const(s, im, made))
				continue;
			if (w >= 0 && w != i)
				w = -3;
			else if (w != -3)
				w = i;
		}
	}
	return w == -3 ? -2 : w;
}

/*
 * NEXUS_PidChannel_Open and _Close. Two functions make a pid channel, for the
 * playpump and for Open's implementation: the one of the two whose caller
 * resolves a parser band, and that sets up its object as the recpump's Open
 * does. Close is the one other public function near Open whose
 * implementation names the class the making one does and hands it back as
 * the recpump's does.
 */
static bool find_pidchannel(struct nscan *s, int *open, int *close)
{
	int p, k, n = 0;

	*open = *close = -1;
	for (p = 0; p < s->n; p++) {
		if (ncallers(s, p) != 2 || s->f[p].size > 256 || !share_callee(s, p, s->c[C_OPEN]))
			continue;
		for (k = s->cr_off[p]; k < s->cr_off[p + 1]; k++) {
			int im = s->cr[k], j, w, c;
			bool band = false;

			for (j = s->cs_off[im]; j < s->cs_off[im + 1] && !band; j++)
				band = s->cs[j] != p && resolves_band(s, s->cs[j]);
			if (!band)
				continue;
			w = wrapper_of(s, im);
			if (w < 0)
				continue;
			c = closer_of(s, p, w);
			if (c < 0)
				continue;
			if (n++ && (*open != w || *close != c)) {
				s->why = "more than one pid channel open";
				return false;
			}
			*open = w;
			*close = c;
		}
	}
	if (!n)
		s->why = "no pid channel open";
	return n > 0;
}

/* NEXUS_PidChannel_GetDefaultSettings: the one small function that fills in
 * its defaults, and its public caller */
static int find_pcgetdef(const struct nscan *s)
{
	int i, hit = -1;

	for (i = 0; i < s->n; i++) {
		if (s->f[i].size < 16 || s->f[i].size > 120)
			continue;
		if (!stores_hold(&s->f[i], pc_defaults, ARRAY_SIZE(pc_defaults)))
			continue;
		if (hit >= 0)
			return -1;
		hit = i;
	}
	return hit < 0 ? -1 : wrapper_of(s, hit);
}

#endif

static void nscan_free(struct nscan *s)
{
	vfree(s->f);
	vfree(s->cs_off);
	vfree(s->cs);
	vfree(s->cr_off);
	vfree(s->cr);
	memset(s, 0, sizeof(*s));
}

/*
 * The api in mod, held: true with fn[] filled in. Why not is told when tell;
 * a driver that hides its names but has no recpump of the shape only marks
 * shapeless, as its kin modules have none either.
 */
static bool find_in(struct module *mod, unsigned long *fn, bool tell,
		    bool *said, bool *shapeless)
{
	struct nscan s = { 0 };
	int idx[NXF_N], k;
	bool ok = false;

	if (!scan_symbols(&s, mod))
		goto out;
	if (!scan_calls(&s)) {
		s.why = "out of memory";
		goto out;
	}
	if (!find_cluster(&s)) {
		if (!s.why && hides_names(&s))
			*shapeless = true;
		goto out;
	}
#ifdef DMXCSA_RECPUMP
	for (k = 0; k < NXF_N; k++)
		idx[k] = cpublic[k] >= 0 ? s.c[cpublic[k]] : -1;
	if (!find_pidchannel(&s, &idx[NXF_PCOPEN], &idx[NXF_PCCLOSE]))
		goto out;
#else
	if (!find_lock(&s)) {
		s.why = "no api lock";
		goto out;
	}
	for (k = 0; k < NXF_N; k++)
		idx[k] = cpublic[k] >= 0 ? wrapper_of(&s, s.c[cpublic[k]]) : -1;
	idx[NXF_PCGETDEF] = find_pcgetdef(&s);
	if (idx[NXF_PCGETDEF] < 0) {
		s.why = "no pid channel defaults";
		goto out;
	}
	if (!find_pidchannel(&s, &idx[NXF_PCOPEN], &idx[NXF_PCCLOSE]))
		goto out;
	for (k = 0; k < NXF_N; k++)
		if (idx[k] < 0) {
			int l = strlen(s.missing);

			snprintf(s.missing + l, sizeof(s.missing) - l, "%s%s",
				 l ? ", " : "", nxf_name[k]);
		}
	if (s.missing[0]) {
		s.why = s.missing;
		goto out;
	}
#endif
	for (k = 0; k < NXF_N; k++)
		fn[k] = idx[k] >= 0 ? s.f[idx[k]].a : 0;
	ok = true;
out:
	if (!ok && s.why && tell) {
		pr_info("dmxcsa: %s: no recpump api (%s%s), the tap stays the driver's\n",
			mod->name, s.why, s.why == s.missing ? " not found" : "");
		*said = true;
	}
	nscan_free(&s);
	return ok;
}

/*
 * Each module that has the functions a Nexus build has, until one holds the
 * api. The list of modules is walked from our own entry; the list's head is
 * the one entry that is no module's.
 */
struct module *nx_find(unsigned long *fn, bool tell)
{
	struct list_head *pos;
	struct module *cand[16], *found = NULL;
	char shapeless[MODULE_NAME_LEN] = "";
	bool said = false;
	int n = 0, i;

	preempt_disable();
	for (pos = READ_ONCE(THIS_MODULE->list.next); pos != &THIS_MODULE->list;
	     pos = READ_ONCE(pos->next)) {
		struct module *mod = list_entry(pos, struct module, list);
		const char *str;
		unsigned int nsym;

		if (dmxcsa_module_at((unsigned long)mod) != mod || mod == THIS_MODULE)
			continue;
		if (mod->state != MODULE_STATE_LIVE)
			continue;
		if (!mod_syms(mod, &nsym, &str) || nsym < F_MIN || n == ARRAY_SIZE(cand))
			continue;
		if (try_module_get(mod))
			cand[n++] = mod;
	}
	preempt_enable();
	for (i = 0; i < n; i++) {
		bool sl = false;

		if (!found && find_in(cand[i], fn, tell, &said, &sl)) {
			found = cand[i];
			continue;
		}
		if (sl && !shapeless[0])
			snprintf(shapeless, sizeof(shapeless), "%s", cand[i]->name);
		module_put(cand[i]);
	}
	if (!found && !said && shapeless[0] && tell)
		pr_info("dmxcsa: %s: no recpump api (no recpump of its shape), the tap stays the driver's\n",
			shapeless);
	return found;
}
