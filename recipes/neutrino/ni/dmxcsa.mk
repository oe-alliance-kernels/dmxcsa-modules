################################################################################
#
# dmxcsa - in-kernel CSA-ALT descrambler
#
# Goes to package/dmxcsa/ of ni-buildsystem; patches/ next to it are applied
# to the source as usual. Built by: make dmxcsa
#
################################################################################

# the newest of master, as AUTOREV takes it in the openATV recipe
DMXCSA_VERSION = master
DMXCSA_DIR = dmxcsa-modules.git
DMXCSA_SOURCE = dmxcsa-modules.git
DMXCSA_SITE = https://github.com/oe-alliance-kernels
DMXCSA_SITE_METHOD = git
# a branch or a tag may move: never an older module from the package cache
DMXCSA_CACHE = NO

# the download's master follows the remote's, even where its pull failed
define DMXCSA_FETCH_TAGS
	git -C $(DL_DIR)/$(DMXCSA_SOURCE) fetch -q --tags --force origin
	git -C $(DL_DIR)/$(DMXCSA_SOURCE) checkout -q -B master origin/master
endef
DMXCSA_POST_DOWNLOAD_HOOKS += DMXCSA_FETCH_TAGS

# libdvbcsa is a submodule, which the download leaves out
define DMXCSA_SUBMODULES
	git -C $(PKG_BUILD_DIR) submodule -q update --init
endef
DMXCSA_POST_EXTRACT_HOOKS += DMXCSA_SUBMODULES

# a gcc from 15 on speaks C23 by default, which old kernels trip over; the
# gcc 4.9 of the Coolstream boxes does not know gnu17 yet
DMXCSA_STD = $(shell $(TARGET_CC) -std=gnu17 -E -x c /dev/null > /dev/null 2>&1 && echo -std=gnu17)

DMXCSA_MAKE_OPTS = \
	-C src \
	KERNELDIR=$(BUILD_DIR)/$(KERNEL_DIR) \
	DMXCSA_BOX=$(BOXMODEL) \
	DMXCSA_NEUTRINO=1 \
	$(if $(DMXCSA_STD),KCFLAGS=$(DMXCSA_STD)) \
	modules

# strip as the openATV recipe does
define DMXCSA_INSTALL_CMDS
	$(TARGET_STRIP) --strip-debug -R .comment -R .note.GNU-stack $(PKG_BUILD_DIR)/src/dmxcsa.ko
	$(INSTALL_DATA) -D $(PKG_BUILD_DIR)/src/dmxcsa.ko $(TARGET_modulesdir)/extra/dmxcsa.ko
endef

dmxcsa: | $(TARGET_DIR)
	$(call kernel-module)
