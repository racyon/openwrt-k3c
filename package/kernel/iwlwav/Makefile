# SPDX-License-Identifier: GPL-2.0-only
#
# Intel/Lantiq iwlwav WLAN driver (WAVE500/WAVE600) as a backports package.
# Local source tree: patched ugw-8.4.1 backport (see /root/k3c/NOTES-iwlwav-6.18.md)

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=iwlwav-driver
PKG_VERSION:=8.4.1
PKG_RELEASE:=1
PKG_BUILD_DIR:=$(BUILD_DIR)/$(PKG_NAME)-$(PKG_VERSION)
IWLWAV_SRC:=/root/k3c/src/iwlwav-841-618-pkg

include $(INCLUDE_DIR)/package.mk

define KernelPackage/iwlwav-driver
  SUBMENU:=Wireless Drivers
  TITLE:=Intel/Lantiq iwlwav WLAN driver (WAVE500/600)
  DEPENDS:=@TARGET_intel_mips
  KCONFIG:=CONFIG_WIRELESS_EXT=y CONFIG_WEXT_PRIV=y
  FILES:= \
	$(PKG_BUILD_DIR)/compat/compat.ko \
	$(PKG_BUILD_DIR)/net/wireless/cfg80211.ko \
	$(PKG_BUILD_DIR)/net/mac80211/mac80211.ko \
	$(PKG_BUILD_DIR)/drivers/net/wireless/intel/iwlwav/mtlk.ko \
	$(PKG_BUILD_DIR)/drivers/net/wireless/intel/iwlwav/tools/mtlkroot/mtlkroot.ko
  AUTOLOAD:=$(call AutoLoad,60,compat cfg80211 mac80211 mtlkroot mtlk)
endef

define KernelPackage/iwlwav-driver/description
  Intel/Lantiq iwlwav (WAVE500B/WAVE600) wireless driver, built as a
  backports package against the OpenWrt kernel. Provides compat,
  cfg80211, mac80211, mtlkroot and mtlk kernel modules.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) $(IWLWAV_SRC)/. $(PKG_BUILD_DIR)/
	$(RM) -rf $(PKG_BUILD_DIR)/.git
endef

define Build/Compile
	$(SED) '1s/.*/BACKPORTS_VERSION="v$(LINUX_VERSION)"/' $(PKG_BUILD_DIR)/versions
	$(MAKE) -C $(PKG_BUILD_DIR) CFLAGS="" defconfig-iwlwav KLIB_BUILD=$(LINUX_DIR) KLIB=$(TARGET_DIR)/$(TARGET_MODULES_DIR)
	+env ARCH=$(LINUX_KARCH) CROSS_COMPILE=$(KERNEL_CROSS) KCFLAGS="-Wno-error" $(MAKE) -C $(PKG_BUILD_DIR) CFLAGS="" KLIB_BUILD=$(LINUX_DIR) KLIB=$(TARGET_DIR)/$(TARGET_MODULES_DIR) UGW_DRIVER_VERSION="$(PKG_VERSION)" -j$(shell nproc) modules
endef

$(eval $(call KernelPackage,iwlwav-driver))
