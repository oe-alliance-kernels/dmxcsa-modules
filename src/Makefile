# SPDX-License-Identifier: GPL-2.0-or-later
# Build against your target's kernel tree, out-of-tree:
#
#   make -C <kernel-source> O=<kernel-build-artifacts> \
#        M=$PWD ARCH=<arch> CROSS_COMPILE=<cross-prefix> modules
#
# If it stops at "./scripts/recordmcount: No such file or directory", build the
# host tools once, with the same -C and O:   ... scripts
# (a full kernel or firmware build in that tree wipes them again)

# Dual-mode: the kernel build includes this file with KERNELRELEASE set and
# uses the kbuild part below. Invoked standalone (make modules) it recurses
# into the kernel tree at KERNELDIR with M=$(CURDIR) - which is how oe's
# module.bbclass drives an out-of-tree module.
ifneq ($(KERNELRELEASE),)

# Pick the bitslice backend from what the kernel can do, not from the arch:
# kernel-mode NEON needs CONFIG_KERNEL_MODE_NEON (arm64 and NEON-enabled arm);
# without it (e.g. mips) fall back to the plain 32-bit word. On 32-bit arm it
# is an option of the kernel, and kernels of one version come with and without
# it: an ARMv7 build carries both and picks one at load (dual, csa_dual.c).
# An explicit DMXCSA_SIMD on the command line still wins.
ifeq ($(DMXCSA_SIMD),)
  ifeq ($(ARCH)$(CONFIG_CPU_V7),army)
    DMXCSA_SIMD := dual
  else ifeq ($(CONFIG_KERNEL_MODE_NEON),y)
    DMXCSA_SIMD := neon
  else
    DMXCSA_SIMD := uint32
  endif
endif

# rebind/relink defaults follow the DVB driver family, read from the kernel
# config. Precedence: DMXCSA_REBIND/DMXCSA_RELINK on the command line, then a
# per-box exception (DMXCSA_BOX = the box name, else DMXCSA_MACHINE = the
# machine it is built for, which several boxes may share), then the family.
ifneq ($(CONFIG_AMLOGIC_DRIVER),)
  family-rebind := 64
  family-relink := 0
  family-feed-big := y
else ifneq ($(filter CONFIG_DREAMBOX%,$(.VARIABLES)),)
  family-rebind := 17
  family-relink := 1
else ifneq ($(filter CONFIG_ARCH_HI3% CONFIG_ARCH_S40,$(.VARIABLES)),)
  family-rebind := 55
  family-relink := 0
  family-feed-big := y
  # the sound comes about 100 ms ahead of its time on some services; what
  # has come due goes out within 20 ms, not once 64 KB are there
  family-feed-wait := 20
else ifneq ($(CONFIG_BRCMSTB)$(CONFIG_ARCH_BRCMSTB)$(CONFIG_BMIPS_GENERIC),)
  family-rebind := 23
  family-relink := 0
else ifneq ($(CONFIG_ARCH_KRONOS),)
  # Coolstream HD2 (cnxt/cnxt.c): the tap takes what neutrino's own recordings take
  family-tap-kb := 3008
endif

# per-box exceptions, by box or by machine: rebind-<box> := N, relink-<box> := N, pace-<box> := 0|1,
# shadow-<box> := last, tap-rec-<box> := 1, tap-kb-<box> := N, playpump-lock-<box> := 1,
# recpump-<box> := 1
# Xtrend et9x00: its decoder runs dry on the pace and repeats frames; et5x00
# and et6x00 run drivers of the same Xtrend release on the same kernel
pace-et5x00 := 0
pace-et6x00 := 0
pace-et9x00 := 0
# their playback pump loses count where a write meets its scheduler, and then
# stands still for good: it is fed with both locks held, see dvb/playpump.c
playpump-lock-et5x00 := 1
playpump-lock-et6x00 := 1
playpump-lock-et9x00 := 1
# the tap is a recpump of our own, looked for in the older Nexus within their
# driver, see dvb/nexus_find.c; the other families need no entry
recpump-et5x00 := 1
recpump-et6x00 := 1
recpump-et9x00 := 1
# Dreambox bcm7405: its tap comes in blocks too late too often, every late one
# moves the pace back for good until it drops; the other bcm7405 Dreamboxes run
# the same driver
pace-dm500hd := 0
pace-dm500hdv2 := 0
pace-dm7020hd := 0
pace-dm7020hdv2 := 0
pace-dm800se := 0
pace-dm800sev2 := 0
# Vu+ on kernel 3.9.6 (Duo, Solo, Uno, Ultimo): one driver module per chip and
# no recpump, its tap comes in blocks longer than the pace's lead; the decoder
# ran dry again and again and stopped taking anything after 5-20 minutes
pace-vuduo := 0
pace-vusolo := 0
pace-vuuno := 0
pace-vuultimo := 0
# Xcore osmini: only the last demux node leads to the decoder, where
# userspace plays back too; osminiplus has the same chip and driver release
shadow-osmini := last
shadow-osminiplus := last
# u57 (protek4kx2 and the other boxes made from that machine): the usual tap
# is taken and stays silent, a recording's gets the stream
tap-rec-u57 := 1

per-box = $(or $($(1)-$(DMXCSA_BOX)),$($(1)-$(DMXCSA_MACHINE)))
DMXCSA_REBIND ?= $(or $(call per-box,rebind),$(family-rebind))
DMXCSA_RELINK ?= $(or $(call per-box,relink),$(family-relink))
ifneq ($(DMXCSA_REBIND),)
  ccflags-y += -DDMXCSA_REBIND=$(DMXCSA_REBIND)
endif
ifneq ($(DMXCSA_RELINK),)
  ccflags-y += -DDMXCSA_RELINK=$(DMXCSA_RELINK)
endif
DMXCSA_PACE ?= $(call per-box,pace)
ifneq ($(DMXCSA_PACE),)
  ccflags-y += -DDMXCSA_PACE=$(DMXCSA_PACE)
endif
DMXCSA_TAP_KB ?= $(or $(call per-box,tap-kb),$(family-tap-kb))
ifneq ($(DMXCSA_TAP_KB),)
  ccflags-y += -DDMXCSA_TAP_KB=$(DMXCSA_TAP_KB)
endif
ifeq ($(call per-box,tap-rec),1)
  ccflags-y += -DDMXCSA_TAP_RECORDING
endif
ifeq ($(call per-box,playpump-lock),1)
  ccflags-y += -DDMXCSA_PLAYPUMP_LOCK
  playpump-objs := dvb/playpump.o
endif
ifeq ($(call per-box,recpump),1)
  ccflags-y += -DDMXCSA_RECPUMP
endif
ifeq ($(call per-box,shadow),last)
  ccflags-y += -DDMXCSA_SHADOW_LAST
endif
# decoders that take large writes, see FEED_MIN in dvb/dvb.c
ifneq ($(family-feed-big),)
  ccflags-y += -DDMXCSA_FEED_BIG
endif
ifneq ($(family-feed-wait),)
  ccflags-y += -DDMXCSA_FEED_WAIT_MS=$(family-feed-wait)
endif
# Neutrino builds the psi itself and records without the pat, so every reader
# is a recording there, never a self-decoding pip or audio tap, see rdr_role().
# The Neutrino recipes pass this; the openATV/enigma2 build leaves it unset.
ifeq ($(DMXCSA_NEUTRINO),1)
  ccflags-y += -DDMXCSA_NEUTRINO
endif

# What the build was made from, after the version on the status page only:
# the commits past the tag and the last one, -dirty with changes on top, nothing
# where the module is that of the tag; DMXCSA_LABEL names a test build. The
# module version, and with it the packages, stays the bare version. The recipe
# patches the tables of the libdvbcsa submodule, so that alone is no change.
# Only asked of the dmxcsa repo itself: sources copied into another repo would
# show that one's commits.
git-top := $(realpath $(shell git -C $(src) rev-parse --show-toplevel 2>/dev/null))
git-ours := $(and $(git-top),$(filter $(git-top),$(realpath $(src)/..)))
git-tag := $(if $(git-ours),$(shell git -C $(src) describe --tags --abbrev=0 2>/dev/null))
# only what the module is made of: a commit to the plugin or the docs is none
git-in := -- . ':!*.md'
git-count := $(if $(git-tag),$(shell git -C $(src) rev-list --count $(git-tag)..HEAD $(git-in) 2>/dev/null))
git-last := $(if $(filter-out 0,$(git-count)),$(shell git -C $(src) log -1 --format=%h $(git-in) 2>/dev/null))
git-past := $(if $(git-last),-$(git-count)-g$(git-last))
git-dirty := $(if $(git-tag),$(shell git -C $(src) diff --quiet --ignore-submodules=all HEAD $(git-in) || echo -dirty))
DMXCSA_BUILD ?= $(git-past)$(git-dirty)$(if $(DMXCSA_LABEL),-$(DMXCSA_LABEL))
CFLAGS_status.o += -DDMXCSA_BUILD='"$(DMXCSA_BUILD)"'

# the module is dmxcsa, so the main source must NOT be dmxcsa.c -
# kbuild would then silently drop it from the link
obj-m += dmxcsa.o

# libdvbcsa's dvbcsa_bs_algo.c is deliberately absent: it keeps a 12 KB packet
# buffer on the stack, which a kernel cannot afford. csa_kernel.c replaces it.
# dvbcsa_bs_block.c and dvbcsa_bs_stream.c are absent for the same reason, the
# working set their batch functions keep on the stack: csa_kernel.c compiles
# the first in and stands in for the second.
# dvbcsa_block/dvbcsa_key are needed even for the bitslice path - it borrows
# the sbox and the key schedule (including the _ecm variant) from there.
# a 32-bit word has its own stream transpose, as libdvbcsa's TRANSPOSE_32
ifeq ($(DMXCSA_SIMD),uint32)
  TRANSPOSE_STREAM := dvbcsa_bs_transpose_stream32.o
else
  TRANSPOSE_STREAM := dvbcsa_bs_transpose_stream.o
endif

# Coolstream HD2 (kronos) has no Linux DVB demux: the cnxt driver is driven
# directly, see cnxt/cnxt.c, which takes the place of dvb/dvb.c; the engine
# and the delay line are the same, and status.c writes what both show
ifneq ($(CONFIG_ARCH_KRONOS),)
  dmxcsa-cnxt := y
  dmxcsa-objs := cnxt/cnxt.o engine.o line.o delay.o words.o status.o params.o files.o
else
  dmxcsa-objs := dvb/dvb.o engine.o line.o delay.o words.o status.o params.o files.o
endif
dmxcsa-objs += csa_neon.o \
	libdvbcsa/src/dvbcsa_block.o \
	libdvbcsa/src/dvbcsa_key.o
# the dual build compiles csa_kernel.c and the bitslice sources into each half
ifeq ($(DMXCSA_SIMD),dual)
  dmxcsa-objs += csa_dual.o csa_neon_part.o csa_uint32_part.o
else
  dmxcsa-objs += csa_kernel.o \
	libdvbcsa/src/dvbcsa_bs_key.o \
	libdvbcsa/src/dvbcsa_bs_transpose_block.o \
	libdvbcsa/src/$(TRANSPOSE_STREAM)
endif
ifeq ($(ARCH),sh)
  dmxcsa-objs += dvb/stm_pti.o
else ifeq ($(dmxcsa-cnxt),)
  dmxcsa-objs += dvb/nexus_tap.o dvb/nexus_find.o $(playpump-objs)
endif

ccflags-y += -I$(src) -I$(src)/libdvbcsa/src \
	     -I$(srctree)/drivers/media/dvb-core \
	     -I$(srctree)/drivers/media/dvb/dvb-core \
	     -I$(srctree)/include/media \
	     -include $(src)/kcompat.h

# Android kernels keep the file calls we make behind a symbol namespace
ifneq ($(shell grep -qs VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver $(objtree)/Module.symvers && echo y),)
  ccflags-y += -DDMXCSA_VFS_NS
endif

# file_open_root() comes in three forms, see files.c: dentry and vfsmount
# (3.x), the same with a mode (4.x), a struct path (5.12 on)
ifneq ($(shell grep -qs "file_open_root.const struct path" $(srctree)/include/linux/fs.h && echo y),)
  ccflags-y += -DDMXCSA_OPEN_ROOT_PATH
else ifneq ($(shell grep -s -A1 "file_open_root.struct dentry" $(srctree)/include/linux/fs.h | grep -qs umode_t && echo y),)
  ccflags-y += -DDMXCSA_OPEN_ROOT_MODE
endif

# __module_address is no longer exported on newer kernels (5.15); there it
# is looked up by kallsyms
ifneq ($(shell grep -qsw __module_address $(objtree)/Module.symvers && echo y),)
  ccflags-y += -DDMXCSA_MODULE_ADDRESS
endif

# a module's symbols moved into struct mod_kallsyms in 4.6; some older
# kernels (the Dreambox 3.14) carry that change too
ifneq ($(shell grep -qs "struct mod_kallsyms" $(srctree)/include/linux/module.h && echo y),)
  ccflags-y += -DDMXCSA_MOD_KALLSYMS
endif

# newer arm64 kernels (7.3 has it) make kernel mode NEON preemptible; then
# kernel_neon_begin() takes a buffer of the caller's for the registers
ifneq ($(shell grep -qs "kernel_neon_begin.struct user_fpsimd_state" $(srctree)/arch/arm64/include/asm/neon.h && echo y),)
  ccflags-y += -DDMXCSA_NEON_STATE
endif

# libdvbcsa is userspace C99 and declares variables mid-block. The kernel
# turns that into an error; the sources stay untouched instead.
ccflags-y += -Wno-declaration-after-statement

# usleep_range came with 2.6.36 and kmalloc_array with 3.4, some older
# kernels carry them anyway (the STLinux 2.6.32 has usleep_range)
ifeq ($(shell grep -qsw usleep_range $(srctree)/include/linux/delay.h && echo y),)
  ccflags-y += -DDMXCSA_NO_USLEEP_RANGE
endif
ifeq ($(shell grep -qsw kmalloc_array $(srctree)/include/linux/slab.h && echo y),)
  ccflags-y += -DDMXCSA_NO_KMALLOC_ARRAY
endif

# A compiler that builds position independent code by default (crosstool-ng's
# of buildsystem-ddt) leaves the module needing _GLOBAL_OFFSET_TABLE_, which
# no kernel has. Kernels turn it off themselves only from 4.9 and the stable
# releases that took that over (4.1.45, not 4.1.20 or 3.14).
ccflags-y += $(call cc-option,-fno-PIE)

# kbuild before 2.6.24 (the dm800) knows only EXTRA_CFLAGS
ifeq ($(VERSION).$(PATCHLEVEL),2.6)
  ifeq ($(shell [ $(SUBLEVEL) -lt 24 ] && echo y),y)
    EXTRA_CFLAGS += $(ccflags-y)
  endif
endif

# Drop the compiler's .comment/ident string from our objects; the .comment
# section itself is dropped at strip time.
ccflags-y += -fno-ident

# Bitslice backend, chosen per arch the same way the libdvbcsa build
# configuration does: neon/simd/aarch64 -> neon, mips64 -> uint64, else uint32.
# The build driver passes DMXCSA_SIMD; with nothing passed config.h keeps the
# generic 64-bit word.
#
# NEON needs two things a userspace build does not. First the kernel's
# -mgeneral-regs-only has to come off the objects that touch the SIMD word -
# the bitslice sources and csa_kernel.o - but NOT main/engine/line, which must
# stay general-registers only so nothing emits FP outside kernel_neon_begin().
# ccflags-remove-y would be global and only exists from 5.4, so it is per
# object here (4.9/4.4 have CFLAGS_REMOVE_<obj>.o). Second the batch and the
# key schedule run inside kernel_neon_begin()/end() - see csa_kernel.c.
NEON_OBJS := csa_kernel.o \
	libdvbcsa/src/dvbcsa_bs_key.o \
	libdvbcsa/src/dvbcsa_bs_transpose_block.o \
	libdvbcsa/src/dvbcsa_bs_transpose_stream.o

# per-object flags are keyed by the file name on older kernels, by the path
# below the module on newer ones (5.15 already); both are set
neon-var = $(sort $(notdir $(o)) $(o))

# The 32-bit arm kernel builds soft-float as a rule, a few (Coolstream on
# 3.10) hard-float; the NEON objects take the kernel's way of passing floats,
# or they do not link with the rest
ifeq ($(ARCH),arm)
  neon-abi := $(if $(shell echo | $(CC) $(KBUILD_CPPFLAGS) $(KBUILD_CFLAGS) -dM -E -x c - 2>/dev/null | grep -w __ARM_PCS_VFP),hard,softfp)
endif

ifeq ($(DMXCSA_SIMD),dual)
  # each half its word, and the NEON half the flags of the neon build below
  ccflags-y += -DDMXCSA_DUAL
  CFLAGS_csa_neon_part.o += -DDVBCSA_USE_NEON -mfpu=neon -mfloat-abi=$(neon-abi) $(CC_FLAGS_FPU)
  CFLAGS_csa_uint32_part.o += -DDVBCSA_USE_UINT32
else ifeq ($(DMXCSA_SIMD),neon)
  ccflags-y += -DDVBCSA_USE_NEON
  $(foreach o,$(NEON_OBJS),$(foreach v,$(neon-var),$(eval CFLAGS_REMOVE_$(v) += -mgeneral-regs-only)))
  ifeq ($(ARCH),arm)
    # The 32-bit kernel builds soft-float; NEON intrinsics refuse that ABI.
    # softfp keeps the soft-float calling convention (fp values in core regs,
    # ABI-compatible with the kernel) but lets these objects emit NEON inside
    # kernel_neon_begin()/end(). The per-object flag wins over the kernel's.
    $(foreach o,$(NEON_OBJS),$(foreach v,$(neon-var),$(eval CFLAGS_$(v) += -mfpu=neon -mfloat-abi=$(neon-abi))))
    # From 5.16 on the kernel no longer has the compiler's own headers in the
    # path; it hands them over for NEON code as CC_FLAGS_FPU (empty before).
    $(foreach o,$(NEON_OBJS),$(foreach v,$(neon-var),$(eval CFLAGS_$(v) += $(CC_FLAGS_FPU))))
  else ifneq ($(shell [ $(VERSION) -gt 5 -o \( $(VERSION) -eq 5 -a $(PATCHLEVEL) -ge 16 \) ] && echo y),)
    # arm64 from 5.16 the same, but CC_FLAGS_FPU only comes with 6.10; in
    # between the compiler's headers are fetched like lib/raid6 does
    neon-fpu := $(if $(CC_FLAGS_FPU),$(CC_FLAGS_FPU),-ffreestanding -isystem $(shell $(CC) -print-file-name=include))
    $(foreach o,$(NEON_OBJS),$(foreach v,$(neon-var),$(eval CFLAGS_$(v) += $(neon-fpu))))
  endif
else ifeq ($(DMXCSA_SIMD),uint32)
  ccflags-y += -DDVBCSA_USE_UINT32
  ifeq ($(ARCH),mips)
    # the stream cipher gains about 13% from this on the MIPS boxes
    CFLAGS_csa_kernel.o += -O3 -funroll-loops
  endif
  ifeq ($(ARCH),sh)
    # SH4: STx7105 measured 17100 against 11687 packets/s at the kernel's -O2
    # (the register block decrypt above does most of it)
    CFLAGS_csa_kernel.o += -O3 -funroll-loops
  endif
else ifeq ($(DMXCSA_SIMD),uint64)
  ccflags-y += -DDVBCSA_USE_UINT64
endif

else   # KERNELRELEASE not set: standalone out-of-tree build

# KERNELDIR is the prepared kernel tree; the oe recipe passes STAGING_KERNEL_DIR.
# DMXCSA_SIMD / DMXCSA_REBIND / DMXCSA_RELINK / DMXCSA_BOX / DMXCSA_MACHINE given
# on the command line reach the kbuild part above as make overrides.
KERNELDIR ?= /lib/modules/$(shell uname -r)/build
modules modules_install clean help:
	$(MAKE) -C $(KERNELDIR) M=$(CURDIR) $@
.PHONY: modules modules_install clean help

endif
