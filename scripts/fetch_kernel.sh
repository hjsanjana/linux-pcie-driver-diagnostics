#!/usr/bin/env bash
# Fetch the current Ubuntu "generic" kernel image + modules + headers *without*
# installing them (no bootloader, no initramfs hooks), and unpack them under
# $DEST. The driver is built against these headers and booted in QEMU, so the
# module's vermagic always matches the kernel it runs on.
#
#   scripts/fetch_kernel.sh [DEST]          (default: build/kernel)
set -euo pipefail
DEST="${1:-$(cd "$(dirname "$0")/.." && pwd)/build/kernel}"
mkdir -p "$DEST/debs"
# linux-image-generic depends on the concrete versioned image package
PKG=$(apt-cache depends linux-image-generic | sed -n 's/.*Depends: \(linux-image-[0-9].*-generic\)$/\1/p' | head -1)
KVER=${PKG#linux-image-}
if [ -f "$DEST/vmlinuz" ] && [ "$(cat "$DEST/version" 2>/dev/null)" = "$KVER" ]; then
  echo "kernel $KVER already in $DEST"; exit 0
fi
BASE=${KVER%-generic}
cd "$DEST/debs"
apt-get download -q "linux-image-unsigned-$KVER" "linux-modules-$KVER" \
                    "linux-headers-$KVER" "linux-headers-$BASE" >/dev/null 2>&1 || \
apt-get download -q "linux-image-$KVER" "linux-modules-$KVER" \
                    "linux-headers-$KVER" "linux-headers-$BASE"
rm -rf "$DEST/root" && mkdir -p "$DEST/root"
for d in *.deb; do dpkg-deb -x "$d" "$DEST/root"; done
cp "$DEST/root/boot/vmlinuz-$KVER" "$DEST/vmlinuz"
echo "$KVER" > "$DEST/version"
# headers' build dir symlink points to /usr/src/...; make it relative to DEST
echo "kernel $KVER -> $DEST (headers: $DEST/root/usr/src/linux-headers-$KVER)"
