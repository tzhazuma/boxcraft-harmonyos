#!/usr/bin/env bash
# Fetch the pinned ARM64 guest kernel + Alpine minirootfs and pack initramfs.cpio.gz.
#   kernel  : Alpine Linux 3.22 netboot vmlinuz-virt (6.12.115-0-virt, gzip-compressed arm64 Image)
#   rootfs  : Alpine Linux 3.22.1 aarch64 minirootfs (busybox userland)
#   initramfs: minirootfs + /init (busybox sh on ttyAMA0) + synthetic /dev nodes
set -euo pipefail

OUT=${1:-"$(pwd)/guest-out"}
WORK=${2:-"$(pwd)/build/guest-work"}
REPO_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)

KERNEL_URL="https://dl-cdn.alpinelinux.org/alpine/v3.22/releases/aarch64/netboot/vmlinuz-virt"
KERNEL_SHA256="ebf299aa6829b15166008db24b076ac0a8b3e778c72ed66be488742aaf05d741"
ROOTFS_URL="https://dl-cdn.alpinelinux.org/alpine/v3.22/releases/aarch64/alpine-minirootfs-3.22.1-aarch64.tar.gz"
ROOTFS_SHA256="188416d41f9f0c9a6e9427b75149e43ccf3a89587b2d27c9ad506e7ffca78d1c"

mkdir -p "$OUT" "$WORK"
OUT=$(cd "$OUT" && pwd)

fetch() {
  local url="$1" dest="$2"
  curl -fL --retry 5 --retry-delay 3 --connect-timeout 20 --max-time 300 -o "$dest.part" "$url"
  mv "$dest.part" "$dest"
}

check_sha() {
  local file="$1" want="$2"
  echo "$want  $file" | sha256sum -c -
}

if [ ! -f "$OUT/kernel_aarch64" ] || ! check_sha "$OUT/kernel_aarch64" "$KERNEL_SHA256" >/dev/null 2>&1; then
  echo "downloading guest kernel: $KERNEL_URL"
  fetch "$KERNEL_URL" "$OUT/kernel_aarch64"
fi
check_sha "$OUT/kernel_aarch64" "$KERNEL_SHA256"

ROOTFS_TAR="$WORK/alpine-minirootfs-3.22.1-aarch64.tar.gz"
if [ ! -f "$ROOTFS_TAR" ] || ! check_sha "$ROOTFS_TAR" "$ROOTFS_SHA256" >/dev/null 2>&1; then
  echo "downloading Alpine minirootfs: $ROOTFS_URL"
  fetch "$ROOTFS_URL" "$ROOTFS_TAR"
fi
check_sha "$ROOTFS_TAR" "$ROOTFS_SHA256"

rm -rf "$WORK/rootfs"
mkdir -p "$WORK/rootfs"
tar -xzf "$ROOTFS_TAR" -C "$WORK/rootfs"
python3 "$REPO_DIR/scripts/make_initramfs.py" --rootfs "$WORK/rootfs" --out "$OUT/initramfs.cpio.gz"

ls -l "$OUT"
sha256sum "$OUT/kernel_aarch64" "$OUT/initramfs.cpio.gz"
echo "GUEST_IMAGE_OK"
