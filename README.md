# BoxCraft VM for HarmonyOS / OpenHarmony

A native OpenHarmony (`arm64-v8a`, API 12) `.hap` that runs a **real QEMU system emulator
(`libqemu-system-aarch64-tci.so`, QEMU 10.2.0) inside the HarmonyOS app process**: the ArkUI
workbench validates the VM spec through the real upstream **BoxCraft model** (`boxcraft-model`),
creates real `qcow2` disks with **QEMU's own `libqemu-img.so`**, then `dlopen`s the QEMU library,
looks up `qemu_system_entry` with `dlsym`, runs it on a native worker thread (no external `exec`)
and boots **Alpine Linux (arm64) to an interactive shell on the serial console** shown in the ArkUI
terminal.

> Status: cross-compiled, packaged, signed in GitHub Actions (run 51911635565), published as
> `boxcraft-qemu-v0.1.0-ohos`, and re-verified after downloading the release asset back (sha256,
> local `verify-app`, ELF/NEEDED/symbol audit all pass).
> **Not run on a physical HarmonyOS/OpenHarmony device yet** (no device available in CI). The
> bundled guest kernel+initramfs was boot-validated in *host* x86_64 `qemu-system-aarch64`
> (see [Verification](#verification)); that is separate from the cross-compiled OpenHarmony TCI binary.

## Release

Release tag **`boxcraft-qemu-v0.1.0-ohos`** on `tzhazuma/boxcraft-harmonyos`:
<https://github.com/tzhazuma/boxcraft-harmonyos/releases/tag/boxcraft-qemu-v0.1.0-ohos>
(workflow run: <https://github.com/tzhazuma/boxcraft-harmonyos/actions/runs/51911635565>)

- asset `boxcraft-0.1.0-qemu-openharmony-arm64.hap` — **62,658,795 bytes**, SHA-256
  `61910d570827d26632ec133a47e471bfa0b85e01eab7ed5382833b6d3147f017`
- `SHA256SUMS.txt` — `61910d570827d26632ec133a47e471bfa0b85e01eab7ed5382833b6d3147f017  boxcraft-0.1.0-qemu-openharmony-arm64.hap`
- `verify-report.md` (layout / ELF / NEEDED closure / exported symbol audit — `## Result: PASS`)

Packaged `libs/arm64-v8a/` (all ELF64 AArch64, NEEDED closure complete):

| file | size (bytes) | SONAME | DT_NEEDED |
|---|---:|---|---|
| `libqemu-system-aarch64-tci.so` | 39,924,680 | `libqemu-system-aarch64.so` | `libslirp.so.0`, `libc.so` |
| `libqemu-img.so` | 4,004,616 | `libqemu-img.so` | `libc.so` |
| `libboxcraft_qemu.so` | 2,238,832 | `libboxcraft_qemu.so` | `libace_napi.z.so`, `libhilog_ndk.z.so`, `libc++_shared.so`, `libc.so` |
| `libc++_shared.so` | 1,262,104 | `libc++_shared.so` | `libc.so` (byte-identical to stock NDK STL) |
| `libslirp.so.0` | 846,584 | `libslirp.so.0` | `libc.so` |

## What is inside

| Component | Source | Notes |
|---|---|---|
| VM model & validation | [`storytold/boxcraft`](https://github.com/storytold/boxcraft) `crates/model` (`boxcraft-model`), commit `e6a3e069dc78a352d3585b8d2c355f715f72a204` | vendored in CI by `scripts/ci_vendor.py` + `scripts/vendor_crates.py` (`apps.json`), host `cargo test --release` runs in CI, cross-compiled for `aarch64-unknown-linux-ohos` into `libboxcraft_ohos_bridge.a` (`rust/boxcraft`, C ABI: `box_evaluate`, `box_version`, `box_choices`, …) |
| QEMU emulator | [`harmoninux/qemu`](https://github.com/harmoninux/qemu) branch **`hish-libqemu`** @ `50ce7096eb6b338bee88a0960c543f93f1b16959` (QEMU 10.2.0, `hish-libqemu` fork of HiSH) | builds shared-library targets `libqemu-system-aarch64.so` (exporting `qemu_system_entry`) and `libqemu-img.so` (exporting `qemu_img_entry`); configured with `--enable-tcg --enable-tcg-interpreter` (**TCI**) so it runs on phones without JIT/W^X; packaged as `libqemu-system-aarch64-tci.so` |
| Static deps | zlib 1.3.1, zstd 1.5.7 (+ HiSH `qsort_r` musl patch), pcre2 10.45, glib 2.82.0 (+ libffi meson wrap), pixman 0.42.2 | built static with the OpenHarmony 5.0.0 NDK clang 15 (`aarch64-unknown-linux-ohos-clang`), recipe adapted from [`harmoninux/HiSH` `deps/`](https://github.com/harmoninux/HiSH/tree/master/deps) |
| SLiRP | QEMU meson subproject `libslirp` (wrap pinned by the fork, revision `26be815b`) | packaged as `libslirp.so.0` (SONAME patched to `libslirp.so.0` if needed), `-netdev user` NAT |
| NAPI bridge | `harmony/entry/src/main/cpp/boxcraft_qemu.cpp` | `dlopen(dir + "/libslirp.so.0", RTLD_NOW\|RTLD_GLOBAL)` → `dlopen(dir + "/libqemu-system-aarch64-tci.so", RTLD_LAZY\|RTLD_GLOBAL)` → `dlsym("qemu_system_entry")`; own directory from `dladdr`; serial (`-serial unix:…,server,nowait`) reader/writer with ANSI/UTF-8 sanitizer; QMP (`-qmp unix:…`) `quit`/`query-status`; `qemu-img create -f qcow2` via `libqemu-img.so` in a forked child (HiSH's fork+pipe pattern) |
| Guest OS | Alpine Linux 3.22 netboot `vmlinuz-virt` (`6.12.115-0-virt`, sha256 `ebf299aa…d741`) + `alpine-minirootfs-3.22.1-aarch64.tar.gz` (sha256 `188416d4…8d1c`) | packed into `initramfs.cpio.gz` by `scripts/make_initramfs.py` (pure-Python newc cpio writer; adds `/init` busybox-sh launcher and synthetic `/dev/console`, `/dev/null`, `/dev/ttyAMA0` nodes) |
| UI | `harmony/entry/src/main/ets/pages/Index.ets` | CPU/RAM sliders, disk size, BoxCraft model validation button, qcow2 disk creation button, start button, interactive serial terminal (`setInterval` 250 ms polling `readSerial()`), command input + 发送, `poweroff -f` / QMP quit buttons |

### Note on the HiSH kernel

HiSH's own `kernel_aarch64` (from `harmoninux/linux-config`, built from its `arm64_virt` config) has
`# CONFIG_BLK_DEV_INITRD is not set` and can only boot from a root disk. For a small out-of-the-box
initramfs boot this project uses Alpine's official `linux-virt` netboot kernel (`vmlinuz-virt`,
6.12.115-0-virt) together with the Alpine 3.22.1 minirootfs; `scripts/build-guest-image.sh` pins both
by SHA-256.

## How the app boots a VM

1. `initBridge(filesDir)` calls `dlopen` on `libslirp.so.0`, `libqemu-system-aarch64-tci.so`, `libqemu-img.so`
   from the library's own directory (`dladdr`), resolves `qemu_system_entry` / `qemu_img_entry`, and returns
   the upstream `boxcraft-model` version info.
2. "启动虚拟机 (QEMU TCI)": ArkTS extracts `rawfile/vm/kernel_aarch64` and `rawfile/vm/initramfs.cpio.gz`
   into `<filesDir>/vm/` (and `rawfile/qemu/*` into `<filesDir>/qemu/`), then calls `startVm(spec)`.
3. `startVm` validates the spec (`cpus`, `memory_mib`, `disk_gib`, `aarch64`, `firmware: auto`, `network: nat`)
   through `box_evaluate` → real `boxcraft_model::Definition::validate` + `check_firmware`; the validated
   `cpus` / `memory_mib` drive `-smp` / `-m`. Then it builds argv and starts `qemu_system_entry` on a
   `std::thread`.
4. QEMU argv (TCI build, no KVM, no JIT):

```
qemu-system-aarch64
  -machine virt,acpi=on,gic-version=max,iommu=none,its=off,usb=off,virtualization=off,
           memory-backend=mem0,compact-highmem=on,dump-guest-core=off,mem-merge=off,hmat=off
  -overcommit cpu-pm=off
  -cpu max,pauth-impdef=on,sve=off,pmu=off
  -accel tcg,tb-size=256                      # single-thread TCG interpreter (TCI)
  -object memory-backend-ram,id=mem0,size=<mem>M,merge=off,prealloc=off
  -smp cpus=<cpus>,sockets=1,cores=<cpus>,threads=1
  -m <mem>M
  -rtc base=utc,clock=host
  -display none
  -serial unix:<filesDir>/vm/serial_socket,server,nowait
  -qmp unix:<filesDir>/vm/qmp_socket,server,nowait
  -L <filesDir>/qemu                        # efi-virtio.rom + keymaps/en-us extracted from rawfile
  -kernel <filesDir>/vm/kernel_aarch64
  -initrd <filesDir>/vm/initramfs.cpio.gz
  -append "console=ttyAMA0 rdinit=/init panic=-1 loglevel=4"
  -no-reboot
  -netdev user,id=net0 -device virtio-net-pci,netdev=net0,romfile=
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0
  [-drive if=none,id=hd0,format=qcow2,file=<filesDir>/vm/disk.qcow2 -device virtio-blk-pci,drive=hd0,romfile=]
```

5. A reader thread connects to `serial_socket`, strips ANSI/CSI escape sequences, validates UTF-8, and
   appends text to a mutex-protected buffer; ArkTS polls `readSerial()` every 250 ms, appends to the
   terminal and keeps the view scrolled to the bottom. `writeSerial("uname -a\n")` sends shell input;
   `stopVm()` / `sendMonitor(cmd)` talk QMP (`quit`, `query-status`, …). `poweroff -f` in the guest
   powers down the VM (PSCI SYSTEM_OFF) and `qemu_system_entry` returns; the UI shows the exit code.
6. `createDisk({path, size_mb})` forks, calls `qemu_img_entry({"qemu-img","create","-f","qcow2",path,"<N>M"})`
   in the child, and returns exit code / file size / output (HiSH's fork+pipe approach, keeping
   `qemu-img`'s one-shot `main()` state out of the app process).

**Single VM per app process**: `qemu_system_entry` uses QEMU's global state which is not re-entrant.
After the VM exits, `startVm` returns a clear message asking the user to restart the app; the UI disables
the start button. (Also noted in the in-app text.)

**Performance**: TCI interprets TCG bytecode in software (no JIT, no KVM). First boot to the Alpine shell
can take tens of seconds to several minutes on a phone; typing commands works the same way.

## Build pipeline (`.github/workflows/build-qemu-hap.yml`)

Manual dispatch (`workflow_dispatch`, `publish` default true, `skip_cache` optional), `ubuntu-latest`,
`timeout-minutes: 240`, `permissions: contents: write`:

1. apt: build-essential, cmake, ninja-build, pkg-config, patchelf, autoconf/automake/libtool, gettext,
   bison/flex, `qemu-system-arm` (host qemu for guest boot validation); pip: `meson>=1.5`, `ninja`.
2. Rust stable + `aarch64-unknown-linux-ohos` target via `dtolnay/rust-toolchain@stable`.
3. OpenHarmony 5.0.0 (API 12) SDK + command-line-tools 5.0.11.100 via `scripts/setup_ohos_toolchain.py`
   (cached with `actions/cache`).
4. `scripts/build-guest-image.sh`: pinned Alpine kernel + minirootfs → `initramfs.cpio.gz`.
5. `scripts/host_boot_check.py`: boots the guest image in host `qemu-system-aarch64` over a unix serial
   socket, runs `uname -a` / `/proc/cpuinfo` / `free`, checks `poweroff -f` → exit code 0.
6. `scripts/build-qemu-ohos.sh`: builds buildroot static deps and QEMU (cached: `build/buildroot`,
   `build/qemu-src` incl. `build/` + `build/out`). QEMU configure flags (HiSH `deps/libqemu/Makefile`
   recipe + TCI):

```
--target-list=aarch64-softmmu --cross-prefix= --host-cc=cc
--disable-kvm --disable-xen --disable-rust --disable-docs --disable-werror
--enable-tcg --enable-tcg-interpreter --enable-lto --enable-strip
--with-coroutine=sigaltstack --enable-trace-backends=nop --disable-qom-cast-debug
--disable-stack-protector --disable-bsd-user --disable-guest-agent --disable-gcrypt
--disable-debug-info --disable-debug-tcg --enable-attr --disable-brlapi --disable-linux-aio
--disable-bzip2 --disable-cap-ng --disable-curl --disable-glusterfs --disable-gnutls
--disable-nettle --disable-gtk --disable-rdma --disable-libiscsi --disable-vnc-jpeg
--disable-lzo --disable-curses --disable-libnfs --disable-numa --disable-opengl --disable-rbd
--disable-vnc-sasl --disable-sdl --disable-seccomp --disable-smartcard --disable-snappy
--disable-spice --disable-libusb --disable-usb-redir --disable-vde --disable-vhost-net
--disable-virglrenderer --disable-vte --disable-xen-pci-passthrough --enable-tools
--disable-libudev --disable-passt --enable-pixman --enable-vnc --enable-slirp --enable-virtfs
```

   with HiSH's `CFLAGS` (kernel-header guards `-D_UAPI_LINUX_VIRTIO_*_H -UHAVE_OPENAT2_H -D__user= -D__force=`,
   `-D__ARM_LSE_ATOMIC_INLINES`, `-I<buildroot>/include/glib-2.0 -I<buildroot>/lib/glib-2.0/include
   -I<buildroot>/include/pixman-1 -L<buildroot>/lib`) and `PKG_CONFIG_LIBDIR=<buildroot>/lib/pkgconfig`
   only (no host libraries leak in). Then `make libqemu-system-aarch64.so` and `make libqemu-img.so`.
7. `scripts/ci_vendor.py` (upstream tarball `codeload.github.com/storytold/boxcraft/tar.gz/e6a3e069…`) →
   `cargo test --release` (host) → `cargo build --release --target aarch64-unknown-linux-ohos`.
8. `scripts/build-napi.sh`: cross-compiles `libboxcraft_qemu.so` with OHOS clang++ against the Rust
   staticlib and NDK sysroot; stages stock NDK `libc++_shared.so`.
9. `scripts/stage-hap-assets.sh`: copies `libqemu-system-aarch64-tci.so`, `libqemu-img.so`, `libslirp.so.0`
   into `harmony/entry/libs/arm64-v8a/` (bundling any unexpected non-system `DT_NEEDED`), guest files into
   `harmony/entry/src/main/resources/rawfile/{vm,qemu}/`.
10. `hvigorw assembleHap` (no CMake `externalNativeBuild`; hvigor packages `entry/libs/arm64-v8a/*.so`
    directly). The workflow asserts every expected `.so` + rawfile entry is in the unsigned HAP.
11. `scripts/ohos_sign.py` (offline sign with public OpenHarmony debug materials in `signing/`, Java 21,
    `--min-api 12`) → `verify-app`.
12. `scripts/verify_hap.py`: `verify-app`, zip layout, ELF64/AArch64 check of every `.so`, `DT_NEEDED`
    closure against packaged libs + NDK sysroot stub libs (0 missing), exported symbols
    (`qemu_system_entry`, `qemu_img_entry`, `RegisterBoxcraftQemuModule`, `box_*`), undefined-symbol audit
    (`scripts/verify_ohos_artifacts.py`), stock `libc++_shared.so`, sha256.
13. Publish Release `boxcraft-qemu-v0.1.0-ohos` with absolute asset paths
    (`<workspace>/dist/boxcraft-0.1.0-qemu-openharmony-arm64.hap`, `SHA256SUMS.txt`, `verify-report.md`),
    plus workflow artifacts.

### Differences from HiSH's build recipe (all deliberate)

- buildroot prefix is the real scratch directory (HiSH installs with `DESTDIR` into `/data/app/...` and
  adds `-I` flags by hand); glib is built **static only** (`-Ddefault_library=static`);
- zlib/zstd/pcre2/pixman are static only; the shared `libz.so*` that zlib's `make install` drops is removed
  so QEMU links zlib statically and the packaged `.so` only needs `libslirp.so.0` + `libc.so`
  (HiSH's QEMU `.so` also needed `libz.so` and bundled it);
- glib 2.82's meson options are typed features: `-Dselinux=disabled -Dinstalled_tests=false -Ddtrace=disabled
  -Dsystemtap=disabled -Dlibelf=disabled -Dlibmount=disabled -Ddefault_library=static -Dsysprof=disabled
  -Dtests=false -Dnls=disabled -Dintrospection=disabled -Dman-pages=disabled -Dxattr=false`
  (HiSH's line passes `-Dselinux=false`, which current meson rejects);
- glib's libffi fallback (`subprojects/libffi.wrap`) is pre-cloned from
  `https://gitlab.freedesktop.org/gstreamer/meson-ports/libffi.git` (`meson` branch) for reliability;
- QEMU uses TCI (`--enable-tcg-interpreter`) — HiSH's `aarch64-tci` output, named
  `libqemu-system-aarch64-tci.so`; `-accel tcg,tb-size=256` without `thread=multi`;
- the guest is an Alpine `initramfs` boot (HiSH boots an ext4/qcow2 root disk with its own kernel);
  `-serial unix:…` + QMP + `libqemu-img.so` fork pattern are copied from HiSH.

## Repository layout

```
.github/workflows/build-qemu-hap.yml   CI: build, sign, verify, publish release
scripts/setup_ohos_toolchain.py        download/layout OpenHarmony 5.0.0 SDK + command-line-tools
scripts/build-guest-image.sh           pinned Alpine kernel/minirootfs -> guest-out/
scripts/make_initramfs.py              pure-Python newc cpio initramfs writer (+ /init, /dev nodes)
scripts/host_boot_check.py             host qemu-system-aarch64 boot validation of guest image
scripts/build-qemu-ohos.sh             buildroot static deps + QEMU 10.2.0 hish-libqemu TCI
scripts/patches/zstd-0001-qsort.diff   HiSH's musl qsort_r patch for zstd 1.5.7
scripts/ci_vendor.py, vendor_crates.py vendor upstream boxcraft-model crate on the CI runner
scripts/build-napi.sh                  cross-compile libboxcraft_qemu.so + stage libc++_shared.so
scripts/stage-hap-assets.sh            stage QEMU libs + guest rawfiles into harmony/
scripts/ohos_sign.py                   offline HAP signing + verify-app (Java 21)
scripts/verify_hap.py                  HAP layout / ELF / NEEDED closure / symbols / audit
scripts/verify_ohos_artifacts.py       undefined-symbol closure audit against sysroot + libc++_shared
scripts/make_release_notes.py          release notes from CI outputs
apps.json                              upstream pin for ci_vendor.py
rust/boxcraft/                         boxcraft-ohos-bridge C ABI over vendored boxcraft-model
harmony/                               OpenHarmony stage-model HAP project (ArkTS + NAPI C++)
signing/                               public OpenHarmony debug signing materials
```

## Local reproduction

Everything heavy runs on GitHub Actions (the QEMU build is ~20–35 min on a 4-core runner and the source
tree + build dir are multiple GB). To reproduce locally on Ubuntu/WSL2:

```bash
python3 scripts/setup_ohos_toolchain.py --root "$PWD/.ohos-toolchain" --workers 16
export SDK_DIR="$PWD/.ohos-toolchain/ohos-sdk" CLT_DIR="$PWD/.ohos-toolchain/command-line-tools"
bash scripts/build-guest-image.sh "$PWD/guest-out" "$PWD/build/guest-work"
python3 scripts/host_boot_check.py --qemu qemu-system-aarch64 --kernel guest-out/kernel_aarch64 \
  --initrd guest-out/initramfs.cpio.gz --work build/host-boot --log build/host-boot/host-boot.log
SDK_DIR=$SDK_DIR WORK=$PWD/build JOBS=$(nproc) bash scripts/build-qemu-ohos.sh
python3 scripts/ci_vendor.py --app boxcraft --apps-json apps.json --work /tmp/vendor-src --out rust/boxcraft/vendor
(cd rust/boxcraft && cargo build --release --target aarch64-unknown-linux-ohos)   # needs rustup target
SDK_DIR=$SDK_DIR bash scripts/build-napi.sh
SDK_DIR=$SDK_DIR WORK=$PWD/build GUEST=$PWD/guest-out bash scripts/stage-hap-assets.sh
# hvigorw assembleHap, ohos_sign.py, verify_hap.py — see the workflow steps
```

## Verification

Passed in CI (run 51911635565) and re-verified after downloading the published release asset back
into a fresh directory (`dist/verify-report.md` and the `verify-report.md` attached to the release):

- release asset download: size 62,658,795 bytes, local sha256 == `SHA256SUMS.txt` == GitHub API asset
  digest `sha256:61910d570827d26632ec133a47e471bfa0b85e01eab7ed5382833b6d3147f017`
- local `hap-sign-tool.jar verify-app` (Java 21): `Digest verify result: true`, `verify-app success`
- `ets/modules.abc`, `libs/arm64-v8a/{libboxcraft_qemu.so, libqemu-system-aarch64-tci.so, libqemu-img.so,
  libslirp.so.0, libc++_shared.so}`, `resources/rawfile/vm/{kernel_aarch64, initramfs.cpio.gz}`,
  `resources/rawfile/qemu/efi-virtio.rom` all present in the signed HAP
- every packaged `.so` is ELF64 / AArch64; `DT_NEEDED` closure 0 missing against packaged libs + NDK
  sysroot stub libs; undefined dynamic symbols resolve against sysroot + `libc++_shared.so` (0 unresolved
  non-weak symbols, 0 glibc-only symbols); `libc++_shared.so` byte-identical to the stock NDK file
- exported dynamic symbols present: `qemu_system_entry` (`libqemu-system-aarch64-tci.so`),
  `qemu_img_entry` (`libqemu-img.so`), `RegisterBoxcraftQemuModule`, `box_version`, `box_evaluate`,
  `box_free_string` (`libboxcraft_qemu.so`, all `box_*` resolved inside the Rust staticlib link)
- the QEMU `.so` contains the TCI interpreter (`tci_clz32`, `tci_compare32`, `tci_qemu_st_rrr`,
  `print_insn_tci`), while glib/pixman/pcre2/zstd/zlib are linked statically into it
- host `cargo test --release` on the vendored `boxcraft-model` bridge passes
- host `qemu-system-aarch64` (QEMU 10.2.1 on the runner) boot of the bundled guest image: banner,
  `uname -a` (aarch64), `/proc/cpuinfo`, `free`, `poweroff -f` → QEMU exit code 0 (host log excerpt in
  the release notes)

One issue found and fixed during CI bring-up: `virtio-net-pci` initially aborted on the runner because
Ubuntu's host `qemu-system-arm` package lacks `efi-virtio.rom`; the app now passes `romfile=` (empty) on
`virtio-net-pci` and `virtio-blk-pci` so no option ROM is required for direct kernel boot (the bundled
`efi-virtio.rom` + `-L <filesDir>/qemu` is still shipped for compatibility), and the host boot check
mirrors the app's device arguments.

**Untested on a physical HarmonyOS/OpenHarmony device.** In particular the TCI interpreter speed and
the HarmonyOS sandbox's `fork`/`dlopen` behaviour for the cross-built QEMU library could only be matched
against HiSH's published recipe (`deps/libqemu/Makefile`, `napi_init.cpp`, `startVm.ets`) and static
checks, not executed on hardware.

## License

The packaged QEMU shared libraries (`libqemu-system-aarch64-tci.so`, `libqemu-img.so`) and the combined
`.hap` are distributed under the **GNU General Public License, version 2** (QEMU's license); a copy is in
`LICENSE-GPL-2.0.txt`. Corresponding source:

- QEMU fork: <https://github.com/harmoninux/qemu> branch `hish-libqemu` (commit
  `50ce7096eb6b338bee88a0960c543f93f1b16959`), build recipe from
  <https://github.com/harmoninux/HiSH> (`deps/`), this repository's `scripts/build-qemu-ohos.sh` and
  `scripts/patches/zstd-0001-qsort.diff`; QEMU's bundled subprojects (slirp, libffi) are fetched by meson
  as configured by the QEMU tree.
- NAPI bridge, ArkTS app, build/sign scripts: this repository (GPL-2.0 to match the combined work).
- `boxcraft-model`: <https://github.com/storytold/boxcraft> (its own license; vendored unmodified by CI).

## Credits

- [HiSH](https://github.com/harmoninux/HiSH) by harmoninux — the QEMU-for-OpenHarmony library build
  recipe (`deps/libqemu/Makefile`, `deps/libglib`, `deps/zlib`, `deps/zstd`, `deps/pcre2`, `deps/pixman`,
  `deps/utils/Makefrag`), the `dlopen`/`dlsym("qemu_system_entry")` launch pattern (`napi_init.cpp`),
  the QEMU machine/CPU/device argv (`startVm.ets`) and the `libqemu-img.so` fork+pipe pattern.
- [harmoninux/qemu](https://github.com/harmoninux/qemu) `hish-libqemu` — QEMU 10.2.0 fork with shared
  library targets and `qemu_system_entry` / `qemu_img_entry`.
- [BoxCraft](https://github.com/storytold/boxcraft) — the upstream VM definition/validation model.
- Alpine Linux — `vmlinuz-virt` netboot kernel and `alpine-minirootfs-3.22.1-aarch64`.
