# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=luci-app-k3c
PKG_RELEASE:=8
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/luci-app-k3c
  SECTION:=luci
  CATEGORY:=LuCI
  SUBMENU:=3. Applications
  TITLE:=Phicomm K3C: acceleration switches, temperatures, wireless extension
  DEPENDS:=@TARGET_intel_mips +luci-base +wav500-k3c +k3c-qos +jshn +relayd
  PKGARCH:=all
endef

define Build/Compile
endef

define Package/luci-app-k3c/install
	$(INSTALL_DIR) $(1)/www/luci-static/resources/view/k3c \
		$(1)/usr/share/luci/menu.d $(1)/usr/share/rpcd/acl.d $(1)/usr/libexec
	$(INSTALL_DATA) ./files/status.js $(1)/www/luci-static/resources/view/k3c/status.js
	$(INSTALL_DATA) ./files/uplink.js $(1)/www/luci-static/resources/view/k3c/uplink.js
	$(INSTALL_DATA) ./files/menu.json $(1)/usr/share/luci/menu.d/luci-app-k3c.json
	$(INSTALL_DATA) ./files/acl.json $(1)/usr/share/rpcd/acl.d/luci-app-k3c.json
	$(INSTALL_BIN) ./files/k3c-status $(1)/usr/libexec/k3c-status
	$(INSTALL_BIN) ./files/k3c-action $(1)/usr/libexec/k3c-action
	$(INSTALL_BIN) ./files/k3c-uplink $(1)/usr/libexec/k3c-uplink
endef

$(eval $(call BuildPackage,luci-app-k3c))
