# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=wav500
PKG_RELEASE:=17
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
  TITLE:=Phicomm K3C Wi-Fi (wav500, DirectConnect, netifd handler)
  DEPENDS:=@TARGET_intel_mips +kmod-wav500 +wpad-mbedtls +wireless-regdb +iw +wifi-scripts +ucode-mod-socket
endef

define Package/wav500-k3c/description
  Boot service and netifd wireless handler for the K3C radios,
  and the second build of the driver with DirectConnect (the Wi-Fi hardware
  data path). The firmware of the cards is Intel's and not redistributable: it
  is put in if firmware/ holds it, else the router takes it from the vendor
  firmware in its bank B; see README.md.
endef

define Package/wav500-k3c/conffiles
/etc/config/k3c
endef

NOSTDINC_FLAGS := \
	$(KERNEL_NOSTDINC_FLAGS) \
	-I$(STAGING_DIR)/usr/include/mac80211-backport/uapi \
	-I$(STAGING_DIR)/usr/include/mac80211-backport \
	-I$(STAGING_DIR)/usr/include/mac80211/uapi \
	-I$(STAGING_DIR)/usr/include/mac80211 \
	-include backport/autoconf.h \
	-include backport/backport.h

# one source, two modules of the same name: the normal driver (also the
# fallback) and, in dc/, the DirectConnect build, loaded by its path
define Build/Prepare
	$(call Build/Prepare/Default)
	$(INSTALL_DIR) $(PKG_BUILD_DIR)/dc
	$(CP) ./src/. $(PKG_BUILD_DIR)/dc/
endef

define Build/Compile
	+$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" NOSTDINC_FLAGS="$(NOSTDINC_FLAGS)" modules
	+$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)/dc" WAV500_DC=1 NOSTDINC_FLAGS="$(NOSTDINC_FLAGS)" modules
endef

define Package/wav500-k3c/install
	$(INSTALL_DIR) $(1)/etc/init.d $(1)/etc/config $(1)/etc/sysctl.d $(1)/etc/uci-defaults
	$(INSTALL_DIR) $(1)/lib/firmware/wav500 $(1)/usr/lib/k3c-wifi/dc $(1)/usr/share/wav500
	$(INSTALL_DIR) $(1)/usr/share/ucode/k3c
	$(INSTALL_DATA) ./files/wav500.sysctl $(1)/etc/sysctl.d/90-wav500.conf
	$(INSTALL_BIN) ./files/k3c-wifi.init $(1)/etc/init.d/k3c-wifi
	$(INSTALL_CONF) ./files/k3c.config $(1)/etc/config/k3c
	$(INSTALL_BIN) ./files/k3c-wifi.defaults $(1)/etc/uci-defaults/90-k3c-wifi
	$(INSTALL_BIN) ./files/k3c-wifi.dcwatch $(1)/usr/lib/k3c-wifi/dcwatch
	$(INSTALL_BIN) ./files/k3c-wifi.dctimer $(1)/usr/lib/k3c-wifi/dctimer
	$(INSTALL_BIN) ./files/wireless.uc $(1)/usr/share/wav500/wireless.uc
	$(INSTALL_DATA) ./files/uplink-logic.uc $(1)/usr/share/ucode/k3c/uplink.uc
	$(INSTALL_BIN) ./files/uplink.uc $(1)/usr/lib/k3c-wifi/uplink.uc
	$(INSTALL_DATA) ./files/firmware.sha256 $(1)/usr/lib/k3c-wifi/firmware.sha256
# all of the files in the tested versions, or none
ifneq ($(wildcard ./firmware/*.bin),)
	( cd ./firmware && sha256sum -c --quiet ../files/firmware.sha256 )
	$(INSTALL_DATA) ./firmware/*.bin $(1)/lib/firmware/wav500/
endif
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/dc/wav500.ko $(1)/usr/lib/k3c-wifi/dc/wav500.ko
endef

$(eval $(call KernelPackage,wav500))
$(eval $(call BuildPackage,wav500-k3c))
