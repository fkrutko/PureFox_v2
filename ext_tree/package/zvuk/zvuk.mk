################################################################################
#
# zvuk
#
################################################################################

ZVUK_VERSION = 1.0
ZVUK_SITE_METHOD = local
ZVUK_SITE = $(BR2_EXTERNAL_ext_tree_PATH)/package/zvuk
ZVUK_LICENSE = GPL-2.0+, MIT (cJSON)
ZVUK_DEPENDENCIES = libcurl openssl alsa-lib flac libmad libsoxr

# the player is shared with ymusicd and read from the tree, not from the copy in output/build
ZVUK_CORE = $(BR2_EXTERNAL_ext_tree_PATH)/package/stream-core

define ZVUK_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -Wall -O2 -s -I$(ZVUK_CORE) \
		-o $(@D)/zvukd $(@D)/zvukd.c $(ZVUK_CORE)/cJSON.c -lcurl -lcrypto -lasound -lFLAC -lmad -lsoxr -lm -lpthread
endef

define ZVUK_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/zvukd $(TARGET_DIR)/usr/bin/zvukd
endef

$(eval $(generic-package))
