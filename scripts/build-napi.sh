#!/usr/bin/env bash
# Cross-compile the NAPI bridge libboxcraft_qemu.so (C++ NAPI + vendored boxcraft-model
# Rust staticlib) into harmony/entry/libs/arm64-v8a and stage the stock NDK libc++_shared.so.
#
# Environment:
#   SDK_DIR  OpenHarmony SDK root (containing 12/native)
#   BRIDGE   path to libboxcraft_ohos_bridge.a (default rust/boxcraft/target/aarch64-unknown-linux-ohos/release/)
#   LIBDIR   output libs dir (default harmony/entry/libs/arm64-v8a)
set -euo pipefail

SDK_DIR=${SDK_DIR:?set SDK_DIR to the OpenHarmony SDK root}
REPO_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
NDK="$SDK_DIR/12/native"
BIN="$NDK/llvm/bin"
CXX="$BIN/aarch64-unknown-linux-ohos-clang++"
BRIDGE=${BRIDGE:-"$REPO_DIR/rust/boxcraft/target/aarch64-unknown-linux-ohos/release/libboxcraft_ohos_bridge.a"}
LIBDIR=${LIBDIR:-"$REPO_DIR/harmony/entry/libs/arm64-v8a"}
LCXX_SHARED="$NDK/llvm/lib/aarch64-linux-ohos/libc++_shared.so"
SRC="$REPO_DIR/harmony/entry/src/main/cpp/boxcraft_qemu.cpp"

[ -x "$CXX" ] || { echo "missing compiler: $CXX"; exit 1; }
[ -f "$BRIDGE" ] || { echo "missing Rust staticlib: $BRIDGE"; exit 1; }
[ -f "$LCXX_SHARED" ] || { echo "missing NDK libc++_shared.so: $LCXX_SHARED"; exit 1; }
mkdir -p "$LIBDIR"

"$CXX" --target=aarch64-linux-ohos --sysroot="$NDK/sysroot" \
  -std=c++17 -O2 -DNDEBUG -fPIC -fno-lto -pthread \
  -funwind-tables -fstack-protector-strong -D__MUSL__ \
  -I"$NDK/sysroot/usr/include" \
  -shared -o "$LIBDIR/libboxcraft_qemu.so" "$SRC" "$BRIDGE" \
  -L"$NDK/sysroot/usr/lib/aarch64-linux-ohos" -L"$NDK/llvm/lib/aarch64-linux-ohos" \
  -lace_napi.z -lhilog_ndk.z -ldl -lm \
  -Wl,-rpath,'$ORIGIN' -Wl,-soname,libboxcraft_qemu.so -Wl,--build-id=sha1 -Wl,-z,noexecstack
"$BIN/llvm-strip" --strip-debug "$LIBDIR/libboxcraft_qemu.so"
cp -f "$LCXX_SHARED" "$LIBDIR/libc++_shared.so"

echo "== libboxcraft_qemu.so NEEDED:"
"$BIN/llvm-readelf" -d "$LIBDIR/libboxcraft_qemu.so" | grep -E "NEEDED|SONAME|RUNPATH|RPATH"
echo "== exported symbols (Bridge / boxcraft):"
"$BIN/llvm-nm" -D --defined-only "$LIBDIR/libboxcraft_qemu.so" | grep -E " T (RegisterBoxcraftQemuModule|box_)" | head -12
ls -l "$LIBDIR/libboxcraft_qemu.so" "$LIBDIR/libc++_shared.so"
echo "NAPI_BUILD_OK"
