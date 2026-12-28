#!/bin/sh
# Build the Phicomm K3C image, also from a fresh checkout: k3c/build.sh [make arguments]
#   k3c.diffconfig  what goes into the image
#   feeds.conf      the versions of the package feeds
# PREPARE_ONLY=1 stops before the build.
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
# the copy in feeds/ says that these feeds were installed to the end
if ! cmp -s k3c/feeds.conf feeds.conf || ! cmp -s k3c/feeds.conf feeds/.k3c-installed; then
	cp k3c/feeds.conf feeds.conf
	./scripts/feeds update -a
	./scripts/feeds install -a
	cp k3c/feeds.conf feeds/.k3c-installed
fi
cp k3c/k3c.diffconfig .config
if ls package/kernel/wav500/firmware/*.bin >/dev/null 2>&1; then
	echo "CONFIG_PACKAGE_xrx500-phy11g-firmware=y" >> .config
	out=bin/k3c-own
	kind="with the firmware of the chip maker: for your own router only"
else
	out=bin/k3c-public
	kind="without the firmware of the chip maker: the router takes it from its flash"
fi
make defconfig
echo "K3C image $kind"
[ -z "$PREPARE_ONLY" ] || exit 0
make -j"$(nproc)" download
rm -rf "$out"
make -j"$(nproc)" "$@"
mkdir -p "$out"
cp bin/targets/intel-mips/xrx500/*-phicomm_k3c-a1-squashfs-sysupgrade.bin \
	bin/targets/intel-mips/xrx500/*-phicomm_k3c-a1.manifest "$out/"
(cd "$out" && sha256sum -- * > SHA256SUMS)
echo "K3C image $kind: $out"
