# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=k3c-qos
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/k3c-qos
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Phicomm K3C: hardware QoS and offload switches
  DEPENDS:=@TARGET_intel_mips +nftables
  PKGARCH:=all
endef

define Package/k3c-qos/description
  Sets the rate limits and classes of the switch (three queues for each port:
  urgent, normal, bulk) and turns the kinds of hardware offload on or off.
endef

define Package/k3c-qos/conffiles
/etc/config/k3c-qos
endef

define Build/Compile
endef

define Package/k3c-qos/install
	$(INSTALL_DIR) $(1)/etc/config $(1)/etc/init.d $(1)/usr/share/k3c-qos
	$(INSTALL_CONF) ./files/k3c-qos.config $(1)/etc/config/k3c-qos
	$(INSTALL_BIN) ./files/k3c-qos.init $(1)/etc/init.d/k3c-qos
	$(INSTALL_DATA) ./files/classes.nft $(1)/usr/share/k3c-qos/classes.nft
endef

$(eval $(call BuildPackage,k3c-qos))
