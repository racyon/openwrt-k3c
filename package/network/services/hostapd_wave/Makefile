# SPDX-License-Identifier: GPL-2.0-only
#
# Lantiq/Intel WAVE hostapd 2.8 (paldier/iwlwav-hostap ugw-8.4.1-cleanup).
# The iwlwav (mtlk) driver requires the LTQ nl80211 vendor commands and the
# mtlk genl/rtlogger support that are only in this hostapd tree.

include $(TOPDIR)/rules.mk

PKG_NAME:=hostapd_wave
PKG_VERSION:=2.8
PKG_RELEASE:=1
PKG_BUILD_DIR:=$(BUILD_DIR)/hostapd_wave-$(PKG_VERSION)

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/paldier/iwlwav-hostap.git
PKG_SOURCE_DATE:=2020-06-29
PKG_SOURCE_VERSION:=abfec1e5724d6216310e4190ee4c04561ed5c572
PKG_MIRROR_HASH:=238fcea71dfb2dbde685f422b22d0a1d582ad0889cf7c7481f166dfcd8151e56

include $(INCLUDE_DIR)/package.mk

define Package/hostapd_wave
  SECTION:=net
  CATEGORY:=Network
  TITLE:=hostapd for Lantiq/Intel WAVE (LTQ vendor commands)
  DEPENDS:=+libnl-tiny +iw
endef

define Package/hostapd_wave/description
  hostapd 2.8 built from the iwlwav-hostap tree for the iwlwav (mtlk)
  driver. Includes the LTQ vendor commands and mtlk genl/rtlogger.
endef

define Build/Configure
	cp ./files/hostapd_wave.config $(PKG_BUILD_DIR)/hostapd/.config
	# hostapd Makefile hardcodes libnl3 for hostapd_cli; use libnl-tiny
	$(SED) "s/LIBS_c += -lnl-genl-3 -lnl-3/LIBS_c += -lnl-tiny/" $(PKG_BUILD_DIR)/hostapd/Makefile
endef

TARGET_CPPFLAGS := \
	-I$(STAGING_DIR)/usr/include/libnl-tiny \
	$(TARGET_CPPFLAGS) \
	-DCONFIG_LIBNL20 \
	-D_GNU_SOURCE

define Build/Compile
	+CFLAGS="$(TARGET_CPPFLAGS) $(TARGET_CFLAGS) -Wno-error -fcommon" \
	LDFLAGS="$(TARGET_LDFLAGS)" \
	LIBS="$(TARGET_LDFLAGS) -lm -lnl-tiny" \
	$(MAKE) $(PKG_JOBS) -C $(PKG_BUILD_DIR)/hostapd \
		CC="$(TARGET_CC)" \
		AR="$(TARGET_CROSS)gcc-ar" \
		CONFIG_LIBNL_TINY=1 \
		V=1 \
		hostapd hostapd_cli
endef

define Package/hostapd_wave/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/hostapd/hostapd $(1)/usr/sbin/hostapd_wave
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/hostapd/hostapd_cli $(1)/usr/sbin/hostapd_wave_cli
	$(INSTALL_DIR) $(1)/etc/hostapd_wave
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/hostapd/hostapd.eap_user $(1)/etc/hostapd_wave/hostapd.eap_user
	$(INSTALL_DATA) ./files/wlan0.conf $(1)/etc/hostapd_wave/wlan0.conf
	$(INSTALL_DATA) ./files/wlan2.conf $(1)/etc/hostapd_wave/wlan2.conf
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/wave.init $(1)/etc/init.d/wave
endef

$(eval $(call BuildPackage,hostapd_wave))
