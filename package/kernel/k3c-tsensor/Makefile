# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=k3c-tsensor
PKG_RELEASE:=2
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/k3c-tsensor
  SUBMENU:=Hardware Monitoring Support
  TITLE:=GRX350 on-chip temperature sensors (Phicomm K3C)
  DEPENDS:=@TARGET_intel_mips
  FILES:=$(PKG_BUILD_DIR)/k3c_tsensor.ko
  AUTOLOAD:=$(call AutoProbe,k3c_tsensor)
endef

define KernelPackage/k3c-tsensor/description
  hwmon readings of the two temperature sensors of the GRX350 SoC. No thermal
  zone and no action: the limit of the chip is not known.
endef

define Build/Compile
	+$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,k3c-tsensor))
