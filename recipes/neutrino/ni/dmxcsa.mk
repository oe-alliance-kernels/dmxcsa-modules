################################################################################
#
# dmxcsa - in-kernel CSA-ALT descrambler
#
# Built against the NI kernel tree and its exact Module.symvers. This is
# deliberately a source build; do not strip the __versions section.
#
################################################################################

DMXCSA_VERSION = master
DMXCSA_DIR = dmxcsa-modules.git
DMXCSA_SOURCE = dmxcsa-modules.git
DMXCSA_SITE = https://github.com/thc08
DMXCSA_SITE_METHOD = git

define DMXCSA_FETCH_TAGS
	git -C $(DL_DIR)/$(DMXCSA_SOURCE) fetch -q --tags --force origin
	git -C $(DL_DIR)/$(DMXCSA_SOURCE) checkout -q -B master origin/master
endef
DMXCSA_POST_DOWNLOAD_HOOKS += DMXCSA_FETCH_TAGS

define DMXCSA_SUBMODULES
	git -C $(PKG_BUILD_DIR) submodule -q update --init
endef
DMXCSA_POST_EXTRACT_HOOKS += DMXCSA_SUBMODULES

DMXCSA_STD = $(shell $(TARGET_CC) -std=gnu17 -E -x c /dev/null > /dev/null 2>&1 && echo -std=gnu17)

DMXCSA_MAKE_OPTS = \
	-C src \
	KERNELDIR=$(BUILD_DIR)/$(KERNEL_DIR) \
	DMXCSA_BOX=$(BOXMODEL) \
	$(if $(DMXCSA_STD),KCFLAGS=$(DMXCSA_STD)) \
	modules

define DMXCSA_INSTALL_CMDS
	$(TARGET_STRIP) --strip-debug -R .comment -R .note.GNU-stack $(PKG_BUILD_DIR)/src/dmxcsa.ko
	$(INSTALL_DATA) -D $(PKG_BUILD_DIR)/src/dmxcsa.ko $(TARGET_modulesdir)/extra/dmxcsa.ko
endef

dmxcsa: kernel.do_compile | $(TARGET_DIR)
	$(call kernel-module)
