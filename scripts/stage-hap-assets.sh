#!/usr/bin/env bash
# Stage built QEMU libraries, guest kernel/initramfs and QEMU firmware into the HAP project.
#   WORK/out/{libqemu-system-aarch64-tci.so,libqemu-img.so,libslirp.so.0,bios/...}
#   GUEST/{kernel_aarch64,initramfs.cpio.gz}
#   harmony/entry/libs/arm64-v8a/ already holds libboxcraft_qemu.so + libc++_shared.so (build-napi.sh)
set -euo pipefail

REPO_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
WORK=${WORK:?set WORK to the build dir containing out/ and buildroot/}
GUEST=${GUEST:?set GUEST to the guest-out dir}
SDK_DIR=${SDK_DIR:?set SDK_DIR}
OUT="$WORK/out"
BUILDROOT="$WORK/buildroot"
LIBDIR="$REPO_DIR/harmony/entry/libs/arm64-v8a"
RAWFILE="$REPO_DIR/harmony/entry/src/main/resources/rawfile"
BIN="$SDK_DIR/12/native/llvm/bin"
READELF="$BIN/llvm-readelf"

[ -f "$OUT/libqemu-system-aarch64-tci.so" ] || { echo "missing $OUT/libqemu-system-aarch64-tci.so"; exit 1; }
[ -f "$OUT/libqemu-img.so" ] || { echo "missing $OUT/libqemu-img.so"; exit 1; }
[ -f "$OUT/libslirp.so.0" ] || { echo "missing $OUT/libslirp.so.0"; exit 1; }
[ -f "$LIBDIR/libboxcraft_qemu.so" ] || { echo "missing $LIBDIR/libboxcraft_qemu.so (run build-napi.sh first)"; exit 1; }

mkdir -p "$LIBDIR" "$RAWFILE/vm" "$RAWFILE/qemu/keymaps"
cp -f "$OUT/libqemu-system-aarch64-tci.so" "$LIBDIR/libqemu-system-aarch64-tci.so"
cp -f "$OUT/libqemu-img.so" "$LIBDIR/libqemu-img.so"
cp -f "$OUT/libslirp.so.0" "$LIBDIR/libslirp.so.0"

# Bundle any non-system DT_NEEDED library the QEMU .so files ask for (expected: none beyond
# libslirp.so.0 and musl libc). Search buildroot/lib and out/ for a matching file name.
for so in "$LIBDIR/libqemu-system-aarch64-tci.so" "$LIBDIR/libqemu-img.so" "$LIBDIR/libslirp.so.0"; do
  "$READELF" -d "$so" | sed -n 's/.*(NEEDED).*\[\(.*\)\].*/\1/p' | while read -r need; do
    case "$need" in
      libc.so|libm.so|libdl.so|libpthread.so|librt.so|libslirp.so.0|libz.so|libz.so.1|libc++_shared.so) ;;
      *)
        if [ ! -f "$LIBDIR/$need" ]; then
          found=""
          for cand in "$BUILDROOT/lib/$need" "$OUT/$need" "$BUILDROOT/lib/${need%.so*}.so" "$OUT/${need%.so*}"; do
            if [ -f "$cand" ]; then found="$cand"; break; fi
          done
          if [ -n "$found" ]; then
            echo "bundling extra NEEDED dependency: $need <- $found"
            cp -fL "$found" "$LIBDIR/$need"
          else
            echo "WARNING: NEEDED '$need' of $(basename "$so") not found in buildroot/out; verify_hap will fail if it is not a system lib"
          fi
        fi
        ;;
    esac
  done
done

cp -f "$GUEST/kernel_aarch64" "$RAWFILE/vm/kernel_aarch64"
cp -f "$GUEST/initramfs.cpio.gz" "$RAWFILE/vm/initramfs.cpio.gz"
cp -f "$OUT/bios/efi-virtio.rom" "$RAWFILE/qemu/efi-virtio.rom"
cp -f "$OUT/bios/keymaps/en-us" "$RAWFILE/qemu/keymaps/en-us"

echo "== staged libs/arm64-v8a:"
ls -l "$LIBDIR"
echo "== staged rawfile:"
ls -l "$RAWFILE/vm" "$RAWFILE/qemu" "$RAWFILE/qemu/keymaps"
echo "STAGE_ASSETS_OK"
