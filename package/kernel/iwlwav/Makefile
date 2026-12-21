# SPDX-License-Identifier: GPL-2.0-only
#
# Intel/Lantiq iwlwav WLAN driver (WAVE500/WAVE600) as a backports package.
# Upstream ugw-8.4.1 backport plus the Linux 6.18 port in patches/.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=iwlwav-driver
PKG_VERSION:=8.4.1
PKG_RELEASE:=1
PKG_BUILD_DIR:=$(KERNEL_BUILD_DIR)/$(PKG_NAME)-$(PKG_VERSION)

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://gitlab.com/prpl-foundation/intel/iwlwav-dev.git
PKG_SOURCE_DATE:=2020-06-18
PKG_SOURCE_VERSION:=66bfe5a6fe15f217c1fe57394a6a80f7f182e0bb
PKG_MIRROR_HASH:=0ea207b37895d073eba64eb1c0d6a256251bc895d9627d41855a1fde7cfca1a0

include $(INCLUDE_DIR)/package.mk

define KernelPackage/iwlwav-driver
  SUBMENU:=Wireless Drivers
  TITLE:=Intel/Lantiq iwlwav WLAN driver (WAVE500/600)
  DEPENDS:=@TARGET_intel_mips +wireless-regdb \
	+kmod-crypto-cmac +kmod-crypto-ccm +kmod-crypto-gcm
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

define Build/Compile
	$(SED) '1s/.*/BACKPORTS_VERSION="v$(LINUX_VERSION)"/' $(PKG_BUILD_DIR)/versions
	$(MAKE) -C $(PKG_BUILD_DIR) CFLAGS="" defconfig-iwlwav KLIB_BUILD=$(LINUX_DIR) KLIB=$(TARGET_DIR)/$(TARGET_MODULES_DIR)
	+env ARCH=$(LINUX_KARCH) CROSS_COMPILE=$(KERNEL_CROSS) KCFLAGS="-Wno-error" $(MAKE) -C $(PKG_BUILD_DIR) CFLAGS="" KLIB_BUILD=$(LINUX_DIR) KLIB=$(TARGET_DIR)/$(TARGET_MODULES_DIR) UGW_DRIVER_VERSION="$(PKG_VERSION)" $(PKG_JOBS) modules
endef

$(eval $(call KernelPackage,iwlwav-driver))
