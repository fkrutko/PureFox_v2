################################################################################
#
# ymusic
#
################################################################################

YMUSIC_VERSION = 2.0
YMUSIC_SITE_METHOD = local
YMUSIC_SITE = $(BR2_EXTERNAL_ext_tree_PATH)/package/ymusic
YMUSIC_LICENSE = GPL-2.0+, MIT (cJSON)
YMUSIC_DEPENDENCIES = libcurl openssl alsa-lib flac libmad libsoxr

# the player is shared with zvukd and read from the tree, not from the copy in output/build
YMUSIC_CORE = $(BR2_EXTERNAL_ext_tree_PATH)/package/stream-core

define YMUSIC_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -Wall -O2 -s -I$(YMUSIC_CORE) \
		-o $(@D)/ymusicd $(@D)/ymusicd.c $(YMUSIC_CORE)/cJSON.c -lcurl -lcrypto -lasound -lFLAC -lmad -lsoxr -lm -lpthread
endef

define YMUSIC_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/ymusicd $(TARGET_DIR)/usr/bin/ymusicd
endef

$(eval $(generic-package))
