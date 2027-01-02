# SPDX-License-Identifier: GPL-2.0-only
#
# Phicomm K3C A1 (GRX350 / xRX500), 256 MiB DRAM, 128 MiB NAND.
#
# Flash layout is the vendor UGW one, not AVM's: a raw U-Boot, a raw
# Bootcore partition and one UBI container (vendor name "system_sw",
# labelled "ubi" in our DTS) with kernelA and rootfs volumes. sysupgrade writes through nand_do_upgrade (see
# base-files/lib/upgrade/platform.sh).
#
# Firmware that may not be passed on is not in the list: xrx500-phy11g-firmware
# (wired ports; without it the driver takes the copy in the "gphyfirmware"
# partition) and the files of the Wi-Fi cards (package/kernel/wav500/README.md).
# k3c/build.sh puts both into an image for one's own router.

# Files on a USB drive for the network: ksmbd (SMB in the kernel, small), users
# and passwords on its LuCI page. It listens on "lan" only and shares nothing
# until a folder is chosen. ksmbd-hotplug is left out on purpose: it shares every
# drive that is plugged in, without a password.

# umdns answers to the host name on "lan", so http://k3c.local opens LuCI.
# ttyd (terminal in LuCI) listens on "lan" only and asks for the password; the
# Wi-Fi schedule is off until it is set up.

define Device/phicomm_k3c-a1
  DEVICE_VENDOR := Phicomm
  DEVICE_MODEL := K3C A1
  DEVICE_DTS := phicomm_k3c_a1
  DEVICE_PACKAGES := kmod-dsa-lantiq-gswip-xrx500 \
	kmod-wav500 kmod-leds-gpio \
	wav500-k3c \
	kmod-usb-storage kmod-usb-storage-uas kmod-fs-ext4 kmod-fs-vfat \
	kmod-fs-exfat kmod-fs-ntfs3 ksmbd-server luci-app-ksmbd \
	e2fsprogs dosfstools exfat-mkfs exfat-fsck ntfs-3g-utils fdisk lsblk \
	hd-idle luci-app-hd-idle usb-tether \
	block-mount iw pciutils usbutils uboot-envtools \
	mtd-utils ubi-utils \
	tcpdump igmpproxy miniupnpd-nftables luci-app-upnp \
	sqm-scripts luci-app-sqm \
	luci luci-app-k3c k3c-qos kmod-k3c-tsensor ds-lite \
	wireguard-tools kmod-wireguard luci-proto-wireguard \
	openvpn-mbedtls luci-proto-openvpn kmod-ovpn-backports \
	strongswan strongswan-minimal strongswan-swanctl luci-app-strongswan-swanctl \
	strongswan-mod-kdf strongswan-mod-sha2 strongswan-mod-gcm \
	strongswan-mod-pem strongswan-mod-pkcs1 strongswan-mod-constraints \
	strongswan-mod-curve25519 strongswan-mod-attr strongswan-mod-md5 \
	strongswan-mod-md4 strongswan-mod-eap-identity \
	strongswan-mod-eap-mschapv2 \
	kmod-crypto-gcm kmod-crypto-sha256 kmod-crypto-sha512 kmod-crypto-seqiv \
	kmod-crypto-hw-eip97-grx350 \
	ddns-scripts ddns-scripts-services luci-app-ddns \
	nlbwmon luci-app-nlbwmon etherwake luci-app-wol \
	watchcat luci-app-watchcat zram-swap \
	openssh-sftp-server vim htop iperf3 umdns \
	luci-app-ttyd luci-app-wifischedule
  SUPPORTED_DEVICES := phicomm,k3c-a1

  FILESYSTEMS := squashfs ubifs
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  SUBPAGESIZE := 2048
  MKUBIFS_OPTS := -m 2048 -e 124KiB -c 4096
  UBINIZE_OPTS := -E 5

  KERNEL_LOADADDR := 0x80500000
  KERNEL_ENTRY := 0x80500000
  IMAGES := sysupgrade.bin
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
  IMAGE_SIZE := 110592k
endef
TARGET_DEVICES += phicomm_k3c-a1
