#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Build the Phicomm K3C image, also from a fresh checkout: k3c/build.sh [make arguments]
#   k3c.diffconfig  what goes into the image
#   feeds.conf      the versions of the package feeds
#   feeds-patches/  fixes to packages of the feeds, named <feed>-<what>.patch
#   packages.txt    more packages for the package repository, with K3C_PACKAGES=1
# PREPARE_ONLY=1 stops before the build.
# K3C_REPO=<address> is where the router will look for packages: the folder that
# holds targets/ and packages/ of bin/. The official packages do not run on a K3C
# (see packages.txt), so without it the image gets an address that leads nowhere.
# K3C_CI=1 saves disk space and uses ccache, for the builds on GitHub.
# Files of your own (say files/etc/dropbear/authorized_keys) go into files/ at
# the top of the tree; git ignores that folder.
# The result is in bin/k3c-public or bin/k3c-own; the rest of bin/ may hold
# packages of other builds.
#
# Two kinds of image, told by package/kernel/wav500/firmware/ (never in git, see
# package/kernel/wav500/README.md):
#   the 11 files are there  they and the firmware of the wired ports go into the
#                           image. For your own router, not to be passed on.
#   no files                neither is in the image. The router takes both from its
#                           own flash.
set -e
cd "$(dirname "$0")/.."
feed_patches() { # apply or remove; what is done already is left alone
	for p in k3c/feeds-patches/*.patch; do
		f=feeds/$(basename "$p" | cut -d- -f1)
		[ -d "$f" ] || continue
		if git -C "$f" apply -R --check "$PWD/$p" 2>/dev/null; then
			[ "$1" = apply ] || git -C "$f" apply -R "$PWD/$p"
		elif [ "$1" = apply ]; then
			git -C "$f" apply "$PWD/$p" || { echo "$p does not fit $f any more"; exit 1; }
		fi
	done
}
# the copy in feeds/ says that these feeds were installed to the end
if ! cmp -s k3c/feeds.conf feeds.conf || ! cmp -s k3c/feeds.conf feeds/.k3c-installed; then
	feed_patches remove # an update wants the feeds as they came
	cp k3c/feeds.conf feeds.conf
	./scripts/feeds update -a
	./scripts/feeds install -a
	cp k3c/feeds.conf feeds/.k3c-installed
fi
feed_patches apply
cp k3c/k3c.diffconfig .config
if ls package/kernel/wav500/firmware/*.bin >/dev/null 2>&1; then
	echo "CONFIG_PACKAGE_xrx500-phy11g-firmware=y" >> .config
	out=bin/k3c-own
	kind="with the firmware of the chip maker: for your own router only"
else
	out=bin/k3c-public
	kind="without the firmware of the chip maker: the router takes it from its flash"
fi
cat >> .config <<EOF
CONFIG_IMAGEOPT=y
CONFIG_VERSIONOPT=y
CONFIG_VERSION_REPO="${K3C_REPO:-https://k3c.invalid}"
# nothing is built from these, so the repository has no lists of them
# CONFIG_FEED_routing is not set
# CONFIG_FEED_telephony is not set
# CONFIG_FEED_video is not set
EOF
[ -z "$K3C_CI" ] || cat >> .config <<EOF
CONFIG_DEVEL=y
CONFIG_CCACHE=y
# DEVEL would otherwise build all of LLVM
CONFIG_BPF_TOOLCHAIN_HOST=y
EOF
extra=
[ -z "$K3C_PACKAGES" ] || extra=$(sed 's/#.*//' k3c/packages.txt)
for p in $extra; do
	grep -q "^CONFIG_PACKAGE_$p=y" .config || echo "CONFIG_PACKAGE_$p=m" >> .config
done
make defconfig
# defconfig drops what it does not know without a word
for p in $extra; do
	grep -q "^CONFIG_PACKAGE_$p=[ym]" .config || { echo "packages.txt: $p cannot be built"; exit 1; }
done
echo "K3C image $kind"
[ -z "$PREPARE_ONLY" ] || exit 0
make -j"$(nproc)" download
rm -rf "$out"
make -j"$(nproc)" "$@"
mkdir -p "$out"
cp bin/targets/intel-mips/xrx500/*-phicomm_k3c-a1-squashfs-sysupgrade.bin \
	bin/targets/intel-mips/xrx500/*-phicomm_k3c-a1.manifest "$out/"
# the RAM-boot image, for a first install over UART (docs/INSTALL.md)
cp bin/targets/intel-mips/xrx500/*-phicomm_k3c-a1-initramfs-kernel.bin "$out/" 2>/dev/null || \
	echo "note: no initramfs image built (CONFIG_TARGET_ROOTFS_INITRAMFS)"
(cd "$out" && sha256sum -- * > SHA256SUMS)
echo "K3C image $kind: $out"
