# SPDX-License-Identifier: GPL-2.0-only
#
# Phicomm K3C A1 (GRX350 / xRX500), 256 MiB DRAM, 128 MiB NAND.
#
# Flash layout is the vendor UGW one, not AVM's: a raw U-Boot, a raw
# Bootcore partition and one UBI container (vendor name "system_sw",
# labelled "ubi" in our DTS) with kernelA and rootfs volumes. sysupgrade writes through nand_do_upgrade (see
# base-files/lib/upgrade/platform.sh).

define Device/phicomm_k3c-a1
  DEVICE_VENDOR := Phicomm
  DEVICE_MODEL := K3C A1
  DEVICE_DTS := phicomm_k3c_a1
  DEVICE_PACKAGES := kmod-dsa-lantiq-gswip-xrx500 xrx500-phy11g-firmware \
	kmod-iwlwav-driver kmod-leds-gpio \
	wav500-firmware iw_wave hostapd_wave \
	kmod-usb-storage kmod-usb-storage-uas kmod-fs-ext4 kmod-fs-vfat \
	block-mount iw pciutils usbutils uboot-envtools \
	tcpdump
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
