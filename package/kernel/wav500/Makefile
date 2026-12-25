# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=wav500
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/wav500
  SUBMENU:=Wireless Drivers
  TITLE:=Lantiq WAV500 (GRX350) FullMAC driver
  DEPENDS:=@TARGET_intel_mips +kmod-cfg80211 +@DRIVER_11N_SUPPORT +@DRIVER_11AC_SUPPORT
  FILES:=$(PKG_BUILD_DIR)/wav500.ko
endef

define Package/wav500-k3c
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Phicomm K3C Wi-Fi bring-up (wav500 + hostapd)
  DEPENDS:=@TARGET_intel_mips +kmod-wav500 +wpad-basic-mbedtls +wireless-regdb
endef

define Package/wav500-k3c/description
  Boot service, UCI configuration and vendor firmware for the K3C radios.
  The firmware blobs in firmware/ come from the device's stock image and are
  not redistributable with this tree; see README.md.
endef

define Package/wav500-k3c/conffiles
/etc/config/wav500
endef

NOSTDINC_FLAGS := \
	$(KERNEL_NOSTDINC_FLAGS) \
	-I$(STAGING_DIR)/usr/include/mac80211-backport/uapi \
	-I$(STAGING_DIR)/usr/include/mac80211-backport \
	-I$(STAGING_DIR)/usr/include/mac80211/uapi \
	-I$(STAGING_DIR)/usr/include/mac80211 \
	-include backport/autoconf.h \
	-include backport/backport.h

define Build/Compile
	+$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" NOSTDINC_FLAGS="$(NOSTDINC_FLAGS)" modules
endef

define Package/wav500-k3c/install
	$(INSTALL_DIR) $(1)/etc/init.d $(1)/etc/config $(1)/etc/sysctl.d $(1)/lib/firmware/wav500
	$(INSTALL_DATA) ./files/wav500.sysctl $(1)/etc/sysctl.d/90-wav500.conf
	$(INSTALL_BIN) ./files/wav500.init $(1)/etc/init.d/wav500
	$(INSTALL_CONF) ./files/wav500.config $(1)/etc/config/wav500
	$(INSTALL_DATA) ./firmware/*.bin $(1)/lib/firmware/wav500/
endef

$(eval $(call KernelPackage,wav500))
$(eval $(call BuildPackage,wav500-k3c))
