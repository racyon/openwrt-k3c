# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

LUCI_TITLE:=Phicomm K3C: acceleration switches, temperatures, wireless extension
LUCI_DEPENDS:=@TARGET_intel_mips +luci-base +wav500-k3c +k3c-qos +jshn +relayd
LUCI_PKGARCH:=all
PKG_LICENSE:=GPL-2.0-only

# htdocs/, root/ and po/ as in the LuCI feed: po/<language>/k3c.po becomes the
# package luci-i18n-k3c-<language>. The version is taken from git.
include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
