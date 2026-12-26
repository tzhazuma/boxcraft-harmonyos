#!/usr/bin/env bash
# Cross-build the OpenHarmony arm64 static dependency stack and harmoninux/qemu
# (branch hish-libqemu, QEMU 10.2.0) with QEMU's TCG interpreter (TCI) using the
# recipe from HiSH's deps/ tree (https://github.com/harmoninux/HiSH, deps/zlib,
# deps/zstd, deps/pcre2, deps/libglib, deps/pixman, deps/libqemu).
#
# Differences from HiSH:
#   * buildroot prefix is the real scratch directory (no /data/app/... DESTDIR dance)
#   * zlib / zstd / pcre2 / glib are built static-only so the QEMU .so only needs
#     libslirp.so.0 + libc.so at runtime (HiSH linked zlib dynamically)
#   * QEMU is built with --enable-tcg-interpreter (TCI) for phones without JIT
#
# Environment: SDK_DIR (contains 12/native), WORK (build dir), JOBS (default 4)
set -euo pipefail

SDK_DIR=${SDK_DIR:?set SDK_DIR to the OpenHarmony SDK root containing 12/native}
WORK=${WORK:?set WORK to the scratch build directory}
JOBS=${JOBS:-4}
QEMU_REPO=${QEMU_REPO:-https://github.com/harmoninux/qemu}
QEMU_COMMIT=${QEMU_COMMIT:-50ce7096eb6b338bee88a0960c543f93f1b16959}
REPO_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)

NDK="$SDK_DIR/12/native"
BIN="$NDK/llvm/bin"
CC="$BIN/aarch64-unknown-linux-ohos-clang"
CXX="$BIN/aarch64-unknown-linux-ohos-clang++"
AR="$BIN/llvm-ar"
RANLIB="$BIN/llvm-ranlib"
LD="$BIN/ld.lld"
STRIP="$BIN/llvm-strip"
BUILDROOT="$WORK/buildroot"
QEMU_SRC="$WORK/qemu-src"
OUT="$WORK/out"

mkdir -p "$WORK/dl" "$WORK/src" "$BUILDROOT/lib/pkgconfig" "$WORK/stage" "$OUT"

for t in "$CC" "$CXX" "$AR" "$RANLIB" "$LD" "$STRIP"; do
  [ -x "$t" ] || { echo "missing toolchain binary: $t"; exit 1; }
done

log() { echo "=== [build-qemu-ohos] $*"; }

fetch() {
  local url="$1" dest="$2"
  if [ -s "$dest" ]; then return 0; fi
  curl -fL --retry 5 --retry-delay 3 --connect-timeout 20 --max-time 900 -o "$dest.part" "$url"
  mv "$dest.part" "$dest"
}

ARCH_FLAGS="-march=armv8.5-a+crc+crypto+lse+sve+fp16+rcpc+dotprod+sm4+sha3+bf16+i8mm"
OPT_FLAGS="-O3 -funroll-loops -fno-semantic-interposition -fno-plt -fno-math-errno -falign-functions=64 -falign-loops=32 -fno-common -fno-stack-protector -fno-asynchronous-unwind-tables"
COMMON_FLAGS="-I$BUILDROOT/include $OPT_FLAGS $ARCH_FLAGS"

export PKG_CONFIG_PATH=""
export PKG_CONFIG_LIBDIR="$BUILDROOT/lib/pkgconfig:$BUILDROOT/share/pkgconfig"
export PATH="$HOME/.local/bin:/usr/local/bin:$PATH"

# ---------------------------------------------------------------------------
# 1. buildroot static dependencies
# ---------------------------------------------------------------------------

# --- zlib 1.3.1 (static libz.a) ---
if [ ! -f "$BUILDROOT/lib/libz.a" ]; then
  log "zlib 1.3.1"
  fetch "https://zlib.net/fossils/zlib-1.3.1.tar.gz" "$WORK/dl/zlib-1.3.1.tar.gz"
  rm -rf "$WORK/src/zlib-1.3.1"
  tar -xzf "$WORK/dl/zlib-1.3.1.tar.gz" -C "$WORK/src"
  (
    cd "$WORK/src/zlib-1.3.1"
    export uname=Linux
    CC="$CC" AR="$AR" RANLIB="$RANLIB" CFLAGS="$COMMON_FLAGS -fPIC" \
      ./configure --prefix="$BUILDROOT"
    make -j"$JOBS" libz.a
    make install
  )
  # keep only the static libz.a so QEMU / glib link zlib statically (no libz.so NEEDED)
  rm -f "$BUILDROOT"/lib/libz.so*
  [ -f "$BUILDROOT/lib/libz.a" ] || { echo "zlib build failed"; exit 1; }
  if [ ! -f "$BUILDROOT/lib/pkgconfig/zlib.pc" ]; then
    cat > "$BUILDROOT/lib/pkgconfig/zlib.pc" <<EOF
prefix=$BUILDROOT
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: zlib
Description: zlib compression library
Version: 1.3.1
Libs: -L\${libdir} -lz
Cflags: -I\${includedir}
EOF
  fi
  log "zlib OK: $(ls -l "$BUILDROOT/lib/libz.a")"
fi

# --- zstd 1.5.7 (static libzstd.a, HiSH qsort_r patch for musl) ---
if [ ! -f "$BUILDROOT/lib/libzstd.a" ]; then
  log "zstd 1.5.7"
  fetch "https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz" "$WORK/dl/zstd-1.5.7.tar.gz"
  rm -rf "$WORK/src/zstd-1.5.7"
  tar -xzf "$WORK/dl/zstd-1.5.7.tar.gz" -C "$WORK/src"
  (cd "$WORK/src/zstd-1.5.7" && patch -Np1 < "$REPO_DIR/scripts/patches/zstd-0001-qsort.diff")
  rm -rf "$WORK/src/zstd-1.5.7/build-cross"
  cmake -S "$WORK/src/zstd-1.5.7/build/cmake" -B "$WORK/src/zstd-1.5.7/build-cross" \
    -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
    -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" -DCMAKE_AR="$AR" -DCMAKE_RANLIB="$RANLIB" \
    -DCMAKE_C_FLAGS="$COMMON_FLAGS -fPIC" -DCMAKE_CXX_FLAGS="$COMMON_FLAGS -fPIC" \
    -DCMAKE_INSTALL_PREFIX="$BUILDROOT" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DZSTD_BUILD_STATIC=ON -DZSTD_BUILD_SHARED=OFF -DZSTD_BUILD_PROGRAMS=OFF \
    -DZSTD_BUILD_TESTS=OFF -DZSTD_BUILD_CONTRIB=OFF
  cmake --build "$WORK/src/zstd-1.5.7/build-cross" -j"$JOBS"
  cmake --install "$WORK/src/zstd-1.5.7/build-cross"
  [ -f "$BUILDROOT/lib/libzstd.a" ] || { echo "zstd install failed"; exit 1; }
  log "zstd OK: $(ls -l "$BUILDROOT/lib/libzstd.a")"
fi

# --- pcre2 10.45 (static libpcre2-8.a + libpcre2-32.a) ---
if [ ! -f "$BUILDROOT/lib/libpcre2-8.a" ]; then
  log "pcre2 10.45"
  fetch "https://github.com/PCRE2Project/pcre2/releases/download/pcre2-10.45/pcre2-10.45.tar.gz" "$WORK/dl/pcre2-10.45.tar.gz"
  rm -rf "$WORK/src/pcre2-10.45"
  tar -xzf "$WORK/dl/pcre2-10.45.tar.gz" -C "$WORK/src"
  rm -rf "$WORK/src/pcre2-10.45/build-cross"
  cmake -S "$WORK/src/pcre2-10.45" -B "$WORK/src/pcre2-10.45/build-cross" \
    -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
    -DCMAKE_C_COMPILER="$CC" -DCMAKE_AR="$AR" -DCMAKE_RANLIB="$RANLIB" \
    -DCMAKE_C_FLAGS="$COMMON_FLAGS -fPIC" -DCMAKE_INSTALL_PREFIX="$BUILDROOT" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DPCRE2_BUILD_PCRE2_8=ON -DPCRE2_BUILD_PCRE2_16=OFF -DPCRE2_BUILD_PCRE2_32=ON \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON \
    -DPCRE2_BUILD_TESTS=OFF -DPCRE2_BUILD_PCRE2GREP=OFF -DPCRE2_SUPPORT_JIT=OFF
  cmake --build "$WORK/src/pcre2-10.45/build-cross" -j"$JOBS"
  cmake --install "$WORK/src/pcre2-10.45/build-cross"
  [ -f "$BUILDROOT/lib/libpcre2-8.a" ] || { echo "pcre2 install failed"; exit 1; }
  log "pcre2 OK: $(ls -l "$BUILDROOT/lib/libpcre2-8.a")"
fi

# --- glib 2.82.0 (static, meson cross-file like HiSH deps/libglib) ---
if [ ! -f "$BUILDROOT/lib/libglib-2.0.a" ]; then
  log "glib 2.82.0"
  if [ ! -d "$WORK/src/glib/.git" ]; then
    rm -rf "$WORK/src/glib"
    for attempt in 1 2 3 4; do
      git clone --depth 1 -b 2.82.0 https://gitlab.gnome.org/GNOME/glib.git "$WORK/src/glib" && break
      echo "glib clone attempt $attempt failed; retrying"
      rm -rf "$WORK/src/glib"
      sleep 5
    done
  fi
  [ -d "$WORK/src/glib" ] || { echo "glib clone failed"; exit 1; }
  # libffi wrap (glib gobject needs it; no aarch64 libffi in the OHOS sysroot)
  if [ ! -f "$WORK/src/glib/subprojects/libffi/meson.build" ]; then
    rm -rf "$WORK/src/glib/subprojects/libffi"
    for attempt in 1 2 3; do
      git clone --depth 1 -b meson https://gitlab.freedesktop.org/gstreamer/meson-ports/libffi.git "$WORK/src/glib/subprojects/libffi" && break
      echo "libffi wrap clone attempt $attempt failed; retrying (meson wrap may still fetch it)"
      rm -rf "$WORK/src/glib/subprojects/libffi"
      sleep 5
    done
  fi
  cat > "$WORK/src/glib/cross-ohos.txt" <<EOF
[binaries]
c = '$CC'
cpp = '$CXX'
ar = '$AR'
ld = '$LD'
strip = '$STRIP'
pkgconfig = 'pkg-config'

[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'

[properties]
needs_exe_wrapper = true
EOF
  rm -rf "$WORK/src/glib/build-ohos"
  (
    cd "$WORK/src/glib"
    PKG_CONFIG=$(command -v pkg-config) \
    PKG_CONFIG_PATH="" \
    PKG_CONFIG_LIBDIR="$BUILDROOT/lib/pkgconfig:$BUILDROOT/share/pkgconfig" \
    meson setup build-ohos --cross-file cross-ohos.txt --prefix="$BUILDROOT" \
      -Dselinux=disabled -Dinstalled_tests=false -Ddtrace=disabled -Dsystemtap=disabled \
      -Dlibelf=disabled -Dlibmount=disabled -Ddefault_library=static -Dsysprof=disabled \
      -Dtests=false -Dnls=disabled -Dintrospection=disabled -Dman-pages=disabled -Dxattr=false
    PKG_CONFIG=$(command -v pkg-config) \
    PKG_CONFIG_PATH="" \
    PKG_CONFIG_LIBDIR="$BUILDROOT/lib/pkgconfig:$BUILDROOT/share/pkgconfig" \
    meson compile -C build-ohos -j "$JOBS"
    meson install -C build-ohos
  )
  [ -f "$BUILDROOT/lib/libglib-2.0.a" ] || { echo "glib install failed"; exit 1; }
  log "glib OK: $(ls -l "$BUILDROOT/lib/libglib-2.0.a")"
fi

# --- pixman 0.42.2 (static, autotools like HiSH deps/pixman) ---
if [ ! -f "$BUILDROOT/lib/libpixman-1.a" ]; then
  log "pixman 0.42.2"
  fetch "https://cairographics.org/releases/pixman-0.42.2.tar.gz" "$WORK/dl/pixman-0.42.2.tar.gz"
  rm -rf "$WORK/src/pixman-0.42.2"
  tar -xzf "$WORK/dl/pixman-0.42.2.tar.gz" -C "$WORK/src"
  (
    cd "$WORK/src/pixman-0.42.2"
    CC="$CC" AR="$AR" RANLIB="$RANLIB" CFLAGS="$COMMON_FLAGS -fPIC" LDFLAGS="-L$BUILDROOT/lib" \
      ./configure --host=aarch64-linux --prefix="$BUILDROOT" \
        --enable-static --disable-shared --disable-gtk --disable-libpng \
        --disable-arm-neon --disable-arm-a64-neon
    make -j"$JOBS"
    make install
  )
  [ -f "$BUILDROOT/lib/libpixman-1.a" ] || { echo "pixman install failed"; exit 1; }
  log "pixman OK: $(ls -l "$BUILDROOT/lib/libpixman-1.a")"
fi

log "buildroot libraries:"
ls -l "$BUILDROOT/lib/"*.a

# verify the static archives are AArch64 objects
for a in libz.a libzstd.a libpcre2-8.a libglib-2.0.a libpixman-1.a; do
  first=$("$AR" t "$BUILDROOT/lib/$a" | head -1)
  tmpd=$(mktemp -d)
  (cd "$tmpd" && "$AR" x "$BUILDROOT/lib/$a" "$first")
  mach=$("$BIN/llvm-readelf" -h "$tmpd/$first" | grep -m1 "Machine:" | sed 's/^ *//')
  rm -rf "$tmpd"
  echo "  $a: first member $first -> $mach"
  echo "$mach" | grep -q "AArch64" || { echo "archive $a is not AArch64"; exit 1; }
done

# ---------------------------------------------------------------------------
# 2. QEMU 10.2.0 (hish-libqemu @ pinned commit) with TCG interpreter, shared lib targets
# ---------------------------------------------------------------------------
if [ ! -f "$QEMU_SRC/build/libqemu-system-aarch64.so" ] || [ ! -f "$QEMU_SRC/build/libqemu-img.so" ]; then
  log "clone QEMU hish-libqemu @ $QEMU_COMMIT"
  if [ ! -d "$QEMU_SRC/.git" ]; then
    rm -rf "$QEMU_SRC"
    mkdir -p "$QEMU_SRC"
    (
      cd "$QEMU_SRC"
      git init -q
      git remote add origin "$QEMU_REPO"
      if ! git fetch -q --depth 1 origin "$QEMU_COMMIT"; then
        git fetch -q --depth 1 origin hish-libqemu
      fi
      git checkout -q FETCH_HEAD
    )
  fi
  got=$(git -C "$QEMU_SRC" rev-parse HEAD)
  log "QEMU source commit: $got"
  [ "$got" = "$QEMU_COMMIT" ] || { echo "QEMU commit mismatch: got $got want $QEMU_COMMIT"; exit 1; }

  LSE_FLAGS="-D__ARM_LSE_ATOMIC_INLINES"
  QEMU_CFLAGS="$LSE_FLAGS -D_UAPI_LINUX_VIRTIO_VSOCK_H -D_UAPI_LINUX_VIRTIO_TYPES_H -D_UAPI_LINUX_VIRTIO_RING_H -D_UAPI_LINUX_VIRTIO_PMEM_H -D_UAPI_LINUX_VIRTIO_NET_H -D_UAPI_LINUX_VIRTIO_IOMMU_H -D_UAPI_LINUX_VIRTIO_FS_H -D_UAPI_LINUX_VIRTIO_CONSOLE_H -D_UAPI_LINUX_VIRTIO_CONFIG_H -D_LINUX_SYSINFO_H -UHAVE_OPENAT2_H -D__user= -D__force= -Wno-unused-command-line-argument -I$BUILDROOT/include/glib-2.0 -I$BUILDROOT/lib/glib-2.0/include -I$BUILDROOT/include/pixman-1 -L$BUILDROOT/lib"

  if [ ! -f "$QEMU_SRC/build/build.ninja" ]; then
    log "QEMU configure (TCI, --enable-tcg-interpreter)"
    (
      cd "$QEMU_SRC"
      PKG_CONFIG=$(command -v pkg-config) \
      PKG_CONFIG_PATH="" \
      PKG_CONFIG_LIBDIR="$BUILDROOT/lib/pkgconfig:$BUILDROOT/share/pkgconfig" \
      PKG_CONFIG_buildroot_DIR="$BUILDROOT" \
      CC="$CC" CXX="$CXX" AR="$AR" RANLIB="$RANLIB" LD="$LD" CFLAGS="$QEMU_CFLAGS" \
      ./configure --target-list=aarch64-softmmu --cross-prefix= --host-cc=cc \
        --disable-kvm --disable-xen --disable-rust --disable-docs --disable-werror \
        --enable-tcg --enable-tcg-interpreter --enable-lto --enable-strip \
        --with-coroutine=sigaltstack --enable-trace-backends=nop --disable-qom-cast-debug \
        --disable-stack-protector --disable-bsd-user --disable-guest-agent --disable-gcrypt \
        --disable-debug-info --disable-debug-tcg --enable-attr --disable-brlapi \
        --disable-linux-aio --disable-bzip2 --disable-cap-ng --disable-curl \
        --disable-glusterfs --disable-gnutls --disable-nettle --disable-gtk --disable-rdma \
        --disable-libiscsi --disable-vnc-jpeg --disable-lzo --disable-curses --disable-libnfs \
        --disable-numa --disable-opengl --disable-rbd --disable-vnc-sasl --disable-sdl \
        --disable-seccomp --disable-smartcard --disable-snappy --disable-spice --disable-libusb \
        --disable-usb-redir --disable-vde --disable-vhost-net --disable-virglrenderer \
        --disable-vte --disable-xen-pci-passthrough --enable-tools --disable-libudev \
        --disable-passt --enable-pixman --enable-vnc --enable-slirp --enable-virtfs
    )
  fi

  log "QEMU make libqemu-system-aarch64.so -j$JOBS"
  make -C "$QEMU_SRC" libqemu-system-aarch64.so -j"$JOBS"
  log "QEMU make libqemu-img.so -j$JOBS"
  make -C "$QEMU_SRC" libqemu-img.so -j"$JOBS"
fi

test -f "$QEMU_SRC/build/libqemu-system-aarch64.so"
test -f "$QEMU_SRC/build/libqemu-img.so"

# --- collect outputs ---
log "collecting outputs into $OUT"
rm -f "$OUT"/libqemu-system-aarch64-tci.so "$OUT"/libqemu-img.so "$OUT"/libslirp.so.0
cp -f "$QEMU_SRC/build/libqemu-system-aarch64.so" "$OUT/libqemu-system-aarch64-tci.so"
cp -f "$QEMU_SRC/build/libqemu-img.so" "$OUT/libqemu-img.so"

slirp_src=""
for cand in "$QEMU_SRC/build/subprojects/slirp/libslirp.so.0" "$QEMU_SRC"/build/subprojects/slirp/libslirp.so.0.*; do
  if [ -f "$cand" ] && [ ! -L "$cand" ]; then slirp_src="$cand"; break; fi
done
[ -n "$slirp_src" ] || { echo "libslirp.so.0 not found under $QEMU_SRC/build/subprojects/slirp"; ls -l "$QEMU_SRC/build/subprojects/slirp" 2>/dev/null || true; exit 1; }
cp -f "$slirp_src" "$OUT/libslirp.so.0"
soname=$("$BIN/llvm-readelf" -d "$OUT/libslirp.so.0" | grep -m1 SONAME | sed -E 's/.*\[(.*)\].*/\1/')
if [ "$soname" != "libslirp.so.0" ]; then
  log "patching libslirp SONAME '$soname' -> libslirp.so.0"
  patchelf --set-soname libslirp.so.0 "$OUT/libslirp.so.0"
fi

mkdir -p "$OUT/bios/keymaps"
cp -f "$QEMU_SRC/pc-bios/efi-virtio.rom" "$OUT/bios/efi-virtio.rom"
cp -f "$QEMU_SRC/pc-bios/keymaps/en-us" "$OUT/bios/keymaps/en-us"

# strip debug info only: keep .dynsym (qemu_system_entry / qemu_img_entry) intact
"$STRIP" --strip-debug "$OUT/libqemu-system-aarch64-tci.so"
"$STRIP" --strip-debug "$OUT/libqemu-img.so"
"$STRIP" --strip-debug "$OUT/libslirp.so.0"

log "outputs:"
ls -l "$OUT" "$OUT/bios" "$OUT/bios/keymaps"

"$BIN/llvm-readelf" -d "$OUT/libqemu-system-aarch64-tci.so" > "$OUT/needed-qemu.txt"
"$BIN/llvm-readelf" -d "$OUT/libqemu-img.so" > "$OUT/needed-img.txt"
"$BIN/llvm-readelf" -d "$OUT/libslirp.so.0" > "$OUT/needed-slirp.txt"
log "NEEDED libqemu-system-aarch64-tci.so:"
grep -E "NEEDED|RUNPATH|RPATH|SONAME" "$OUT/needed-qemu.txt" || true
log "NEEDED libqemu-img.so:"
grep -E "NEEDED|RUNPATH|RPATH|SONAME" "$OUT/needed-img.txt" || true
log "NEEDED libslirp.so.0:"
grep -E "NEEDED|SONAME" "$OUT/needed-slirp.txt" || true
log "exported entry points:"
"$BIN/llvm-nm" -D --defined-only "$OUT/libqemu-system-aarch64-tci.so" | grep -E " T (qemu_system_entry|qemu_init|qemu_main_loop)$" || true
"$BIN/llvm-nm" -D --defined-only "$OUT/libqemu-img.so" | grep -E " T qemu_img_entry$" || true
log "QEMU_OHOS_BUILD_OK"
