#
# dmxcsa - in-kernel CSA-ALT descrambler
#
# Goes to make/dmxcsa.mk of buildsystem-ddt, with "include make/dmxcsa.mk"
# after the other includes of the Makefile. Patches in patches/dmxcsa/ are
# applied to the source. Built by: make dmxcsa
#
# the newest of master, as AUTOREV takes it in the openATV recipe
DMXCSA_VER = master
DMXCSA_URL = https://github.com/oe-alliance-kernels/dmxcsa-modules.git
DMXCSA_DIR = $(BUILD_TMP)/dmxcsa

# the kernel's own name for the arch, and its release string for the folder
DMXCSA_ARCH = $(if $(filter sh4,$(BOXARCH)),sh,$(BOXARCH))
DMXCSA_KREL = $(shell cat $(KERNEL_DIR)/include/config/kernel.release 2>/dev/null)
# gcc 15 and later default to C23, which older kernels do not build with
DMXCSA_KCFLAGS = $(if $(filter 15.% 16.%,$(BS_GCC_VER)),KCFLAGS=-std=gnu17)

dmxcsa: $(D)/dmxcsa
$(D)/dmxcsa: $(D)/kernel.do_compile
	$(START_BUILD)
	rm -rf $(DMXCSA_DIR)
	$(GET-GIT-SOURCE) $(DMXCSA_URL) $(ARCHIVE)/dmxcsa-modules.git
	# the archive's master follows the remote's, even where its pull failed
	git -C $(ARCHIVE)/dmxcsa-modules.git fetch -q --tags --force origin
	git -C $(ARCHIVE)/dmxcsa-modules.git checkout -q -B master origin/master
	git clone -q $(ARCHIVE)/dmxcsa-modules.git $(DMXCSA_DIR)
	git -C $(DMXCSA_DIR) checkout -q $(DMXCSA_VER)
	git -C $(DMXCSA_DIR) submodule -q update --init
	set -e; cd $(DMXCSA_DIR); \
		$(call apply_patches, $(PATCHES)/dmxcsa)
	$(MAKE) -C $(DMXCSA_DIR)/src \
		ARCH=$(DMXCSA_ARCH) \
		CROSS_COMPILE=$(TARGET)- \
		KERNELDIR=$(KERNEL_DIR) \
		DMXCSA_BOX=$(BOXTYPE) \
		DMXCSA_NEUTRINO=1 \
		$(DMXCSA_KCFLAGS) \
		modules
	# strip as the openATV recipe does
	$(TARGET)-strip --strip-debug -R .comment -R .note.GNU-stack $(DMXCSA_DIR)/src/dmxcsa.ko
	install -D -m 644 $(DMXCSA_DIR)/src/dmxcsa.ko $(TARGET_DIR)/lib/modules/$(DMXCSA_KREL)/extra/dmxcsa.ko
	$(TOUCH)
