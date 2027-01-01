#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Do all kernel patches still apply? A merge without conflicts does not say so.
# Unpacks the files of the kernel that the patches name, adds our files and the
# patches in the order of include/quilt.mk and removes it all again. It does not
# compile anything.
#   k3c/check-patches.sh [linux-x.y.z.tar.xz]   without a file: dl/, or download
set -e
cd "$(dirname "$0")/.."
ver=6.18
t=target/linux
sub=$(sed -n "s/^LINUX_VERSION-$ver = //p" $t/generic/kernel-$ver)
sum=$(sed -n "s/^LINUX_KERNEL_HASH-$ver$sub = //p" $t/generic/kernel-$ver)
[ -n "$sub" ] && [ -n "$sum" ] || { echo "no version or checksum in $t/generic/kernel-$ver"; exit 1; }
work=$(mktemp -d "${TMPDIR:-/tmp}/k3c-patches.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' INT TERM
tar=${1:-dl/linux-$ver$sub.tar.xz}
if [ ! -f "$tar" ]; then
	tar=$work/linux.tar.xz
	wget -nv -O "$tar" "https://cdn.kernel.org/pub/linux/kernel/v${ver%%.*}.x/linux-$ver$sub.tar.xz"
fi
echo "$sum  $tar" | sha256sum -c - || exit 1
mkdir "$work/linux"
dirs="$t/generic/backport-$ver $t/generic/pending-$ver $t/generic/hack-$ver $t/intel-mips/patches-$ver"
# files that only a patch creates are not in the archive: tar complains, fine
cat $(for d in $dirs; do echo "$d/*.patch"; done) |
	sed -n 's/^\(---\|+++\) [^/ 	]*\/\([^ 	]*\).*/\2/p; s/^rename from //p; s/^copy from //p' |
	sort -u | sed "s,^,linux-$ver$sub/," > "$work/list"
xz -T0 -dc "$tar" > "$work/linux.tar"
tar -xf "$work/linux.tar" -C "$work/linux" --strip-components=1 \
	--no-wildcards -T "$work/list" 2>/dev/null || true
rm "$work/linux.tar"
[ -f "$work/linux/Makefile" ] || { echo "the kernel was not unpacked"; exit 1; }
for d in $t/generic/files $t/generic/files-$ver $t/intel-mips/files $t/intel-mips/files-$ver; do
	[ ! -d "$d" ] || cp -a "$d/." "$work/linux/"
done
n=0
for d in $dirs; do
	for p in "$d"/*.patch; do
		[ -f "$p" ] || continue
		if ! patch -f -p1 -d "$work/linux" < "$p" > "$work/log" 2>&1; then
			cat "$work/log"
			echo "FAILED: $p"
			exit 1
		fi
		n=$((n + 1))
		# applied, but the lines around it have changed: worth a look
		if grep -q fuzz "$work/log"; then echo "fuzz: $p"; fi
	done
done
[ $n -gt 0 ] || { echo "no patches found"; exit 1; }
echo "OK: $n patches apply to Linux $ver$sub"
