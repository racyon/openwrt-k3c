# SPDX-License-Identifier: GPL-2.0-only
#
# Lantiq/Intel iwlwav patched iw (LTQ vendor commands) for WAVE500/600.
# Source: paldier/iwlwav-iw ugw-8.4.1.

include $(TOPDIR)/rules.mk

PKG_NAME:=iw_wave
PKG_VERSION:=4.14
PKG_RELEASE:=1
PKG_BUILD_DIR:=$(BUILD_DIR)/iw_wave-$(PKG_VERSION)

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/paldier/iwlwav-iw.git
PKG_SOURCE_DATE:=2020-04-30
PKG_SOURCE_VERSION:=0a047668b65441a79ad8ce8c98e15aba5ace3221
PKG_MIRROR_HASH:=b606a416dd65af7bf48d1249c6530681bbf0bc99e86920987be53cfb3b47af6e

include $(INCLUDE_DIR)/package.mk

define Package/iw_wave
  SECTION:=net
  CATEGORY:=Network
  TITLE:=iw for Lantiq/Intel WAVE (vendor commands)
  DEPENDS:=+libnl-tiny
endef

define Package/iw_wave/description
  iw built from the iwlwav tree, including the iwlwav vendor command
  section used with the iwlwav (mtlk) driver.
endef

define Build/Configure
	echo "const char iw_version[] = \"$(PKG_VERSION)\";" > $(PKG_BUILD_DIR)/version.c
	printf "#!/bin/sh\nexit 0\n" > $(PKG_BUILD_DIR)/version.sh
	chmod +x $(PKG_BUILD_DIR)/version.sh
endef

TARGET_CPPFLAGS := \
	-I$(STAGING_DIR)/usr/include/libnl-tiny \
	$(TARGET_CPPFLAGS) \
	-DCONFIG_LIBNL20 \
	-D_GNU_SOURCE

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
		CC="$(TARGET_CC)" \
		CFLAGS="$(TARGET_CPPFLAGS) $(TARGET_CFLAGS)" \
		LDFLAGS="$(TARGET_LDFLAGS)" \
		NL1FOUND="" NL2FOUND=Y \
		NLLIBNAME="libnl-tiny" \
		LIBS="-lm -lnl-tiny" \
		V=1
endef

define Package/iw_wave/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/iw $(1)/usr/sbin/iw_wave
endef

$(eval $(call BuildPackage,iw_wave))
