# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=usb-tether
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/usb-tether
  SECTION:=net
  CATEGORY:=Network
  TITLE:=A phone on the USB port as a spare way to the internet
  DEPENDS:=+kmod-usb-net-ipheth +kmod-usb-net-rndis +kmod-usb-net-cdc-ncm +usbmuxd
  PKGARCH:=all
endef

define Package/usb-tether/description
  A phone that shares its connection by USB becomes the interface "tether" in
  the firewall zone "wan". Its default route has a high metric: it is used only
  while there is no other one.
endef

define Build/Compile
endef

define Package/usb-tether/install
	$(INSTALL_DIR) $(1)/etc/hotplug.d/net $(1)/etc/init.d
	$(INSTALL_DATA) ./files/usb-tether.hotplug $(1)/etc/hotplug.d/net/30-usb-tether
	$(INSTALL_BIN) ./files/usb-tether.init $(1)/etc/init.d/usb-tether
endef

$(eval $(call BuildPackage,usb-tether))
