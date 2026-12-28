# SPDX-License-Identifier: GPL-2.0-only
#
# Target level, which is also the only level that would work: package/kernel/
# linux/Makefile builds its list by globbing target/linux/* exactly one level
# deep, so a modules.mk under a subtarget directory would never be read at all.
# DEPENDS keeps these packages off other targets; which board carries which is
# decided per device in image/seale.mk.

define KernelPackage/leds-lgm-sso
  SUBMENU:=$(LEDS_MENU)
  TITLE:=Intel SSO LED controller support
  KCONFIG:=CONFIG_LEDS_LGM
  FILES:=$(LINUX_DIR)/drivers/leds/blink/leds-lgm-sso.ko
  DEPENDS:=@TARGET_intel_mips
  #
  # The trailing 1 is the boot flag: it puts the module in
  # /etc/modules-boot.d rather than /etc/modules.d, so preinit loads it
  # instead of the normal modules stage. That matters here because the
  # boot-progress and failsafe states are set during preinit, and a missing
  # LED is silent -- led_set_attr() in lib/functions/leds.sh tests for the
  # sysfs file and skips the write when it is absent, so a late module means
  # a dark panel and no diagnostic. The DT carries default-state = "on" for
  # the power lamp to cover the window before even this load happens.
  #
  AUTOLOAD:=$(call AutoLoad,60,leds-lgm-sso,1)
endef

define KernelPackage/leds-lgm-sso/description
  Kernel support for the Serial Shift Output LED controller in the GSWIP
  block of Intel MIPS SoCs. Drives the FRITZ!Box 7590's front panel, whose
  lamps hang off a shift register rather than off SoC GPIOs.
endef

$(eval $(call KernelPackage,leds-lgm-sso))

define KernelPackage/dsa-lantiq-gswip-xrx500
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=Lantiq/Intel GSWIP 3.0 switch support
  KCONFIG:= \
	CONFIG_NET_DSA_LANTIQ_GSWIP_XRX500 \
	CONFIG_NET_DSA_LANTIQ_GSWIP_XRX500_RT
  FILES:= \
	$(LINUX_DIR)/drivers/net/dsa/lantiq/lantiq_gswip_common.ko \
	$(LINUX_DIR)/drivers/net/dsa/lantiq/lantiq_gswip_xrx500_rt.ko \
	$(LINUX_DIR)/drivers/net/dsa/lantiq/lantiq_gswip_xrx500.ko
  # xrx500-phy11g-firmware is not a dependency: a board whose flash has the
  # firmware in a partition "gphyfirmware" can do without the package.
  DEPENDS:=@TARGET_intel_mips
  #
  # The trailing 1 is the boot flag: /etc/modules-boot.d rather than
  # /etc/modules.d, so preinit loads it. The integrated PHYs stay in ROM
  # mode until their firmware is read out of the root filesystem, so the
  # driver cannot be built in -- and it has to run before the network
  # comes up, because until the switch registers there are no ports at
  # all and failsafe has no LAN jack.
  #
  # The modules are named in link order. The last depends on the others,
  # which are libraries rather than drivers of their own.
  #
  AUTOLOAD:=$(call AutoLoad,41,lantiq_gswip_common lantiq_gswip_xrx500_rt lantiq_gswip_xrx500,1)
endef

define KernelPackage/dsa-lantiq-gswip-xrx500/description
  Distributed Switch Architecture driver for the two GSWIP 3.0 switch
  macros of the Intel xRX500 SoC family, the four-port LAN macro every
  board has and the WAN macro of the GRX550 die. It brings up the
  integrated Gigabit PHYs from firmware in the root filesystem or in the
  flash partition of the vendor, so without this package no front-panel
  port comes up.
endef

$(eval $(call KernelPackage,dsa-lantiq-gswip-xrx500))

define KernelPackage/crypto-hw-eip97-grx350
  SUBMENU:=$(CRYPTO_MENU)
  TITLE:=Inside Secure EIP-97 crypto engine of the GRX350
  KCONFIG:= \
	CONFIG_CRYPTO_HW=y \
	CONFIG_CRYPTO_DEV_SAFEXCEL
  FILES:=$(LINUX_DIR)/drivers/crypto/inside-secure/crypto_safexcel.ko
  DEPENDS:=@TARGET_intel_mips +kmod-crypto-authenc +kmod-crypto-cbc \
	+kmod-crypto-des +kmod-crypto-md5 +kmod-crypto-hmac +kmod-crypto-sha1 \
	+kmod-crypto-sha256 +kmod-crypto-sha512 +kmod-crypto-sha3 \
	+kmod-crypto-chacha20poly1305
  #
  # No AUTOLOAD on purpose: /etc/init.d/k3c-crypto loads it, with an off
  # switch and a guard against a load that takes the box down.
  #
  $(call AddDepends/crypto)
endef

define KernelPackage/crypto-hw-eip97-grx350/description
  The mainline safexcel driver, patched for this big-endian engine without
  64-bit addressing. Accelerates AES (CBC, CTR, GCM, authenc) for IPsec
  and OpenVPN DCO.
endef

$(eval $(call KernelPackage,crypto-hw-eip97-grx350))
