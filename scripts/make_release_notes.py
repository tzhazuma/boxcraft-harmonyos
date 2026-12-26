#!/usr/bin/env python3
"""Generate GitHub Release notes for boxcraft-qemu-v0.1.0-ohos from real CI outputs."""
import argparse
import hashlib
import json
import os
import pathlib


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dist", required=True)
    ap.add_argument("--host-boot-dir", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--qemu-commit", default=os.environ.get("QEMU_COMMIT", "50ce7096eb6b338bee88a0960c543f93f1b16959"))
    a = ap.parse_args()

    dist = pathlib.Path(a.dist)
    hap = dist / "boxcraft-0.1.0-qemu-openharmony-arm64.hap"
    size = hap.stat().st_size
    sha = hashlib.sha256(hap.read_bytes()).hexdigest()
    sums = (dist / "SHA256SUMS.txt").read_text().strip()

    boot_dir = pathlib.Path(a.host_boot_dir)
    host = json.loads((boot_dir / "summary.json").read_text())
    boot = (boot_dir / "host-boot.log").read_text(errors="replace")
    keep = []
    for ln in boot.splitlines():
        ln = ln.strip()
        if not ln:
            continue
        if ("BoxCraft VM" in ln or ln.startswith("Linux ") or "processor" in ln
                or ln.startswith("Mem:") or "Power down" in ln or " kernel " in ln
                or "Commands:" in ln or "Alpine Linux" in ln):
            keep.append(ln[:150])
    excerpt = "\n".join(keep[:12])

    checks = host.get("checks", {})
    lines = [
        "BoxCraft VM for OpenHarmony / HarmonyOS (arm64-v8a, signed `.hap`)",
        "",
        "**Real QEMU inside the HarmonyOS app process.** ArkUI workbench + upstream BoxCraft model",
        "validation + embedded QEMU (`libqemu-system-aarch64-tci.so`, QEMU 10.2.0, TCG interpreter mode)",
        "loaded with `dlopen`/`dlsym(\"qemu_system_entry\")` and run on a native worker thread - no external `exec`.",
        "",
        "- Upstream model: `storytold/boxcraft` `boxcraft-model` @ `e6a3e069dc78a352d3585b8d2c355f715f72a204`",
        "  (vendored by `scripts/ci_vendor.py`, host `cargo test` passes, cross-compiled for `aarch64-unknown-linux-ohos`)",
        f"- QEMU source: `harmoninux/qemu` branch `hish-libqemu` @ `{a.qemu_commit}` (build recipe from `harmoninux/HiSH` `deps/`),",
        "  configured with `--enable-tcg --enable-tcg-interpreter` (TCI) for phones without JIT, `--enable-lto`,",
        "  `--enable-slirp --enable-virtfs --enable-pixman --enable-vnc --enable-tools` and static zlib/zstd/pcre2/glib/pixman",
        "- Guest: Alpine Linux 3.22 netboot `vmlinuz-virt` (6.12.115-0-virt) + Alpine 3.22.1 minirootfs packed into",
        "  `initramfs.cpio.gz` with a `/init` shell launcher; booted with `-machine virt -cpu max -accel tcg -kernel -initrd -append \"console=ttyAMA0 rdinit=/init panic=-1\"`",
        "- Console: QEMU `-serial unix:<filesDir>/vm/serial_socket,server,nowait` read/written by `libboxcraft_qemu.so`",
        "  (ANSI/UTF-8 sanitizer, interactive ArkUI terminal); QMP control on `vm/qmp_socket`; `qemu-img create -f qcow2` via",
        "  `libqemu-img.so` (`qemu_img_entry` in a forked child)",
        "- Built on GitHub Actions (OpenHarmony 5.0.0 / API 12 NDK + hvigor 5.0.11.100), signed offline with public",
        "  OpenHarmony debug materials; `hap-sign-tool verify-app` passes inside `scripts/ohos_sign.py`;",
        "  all packaged `.so` are ELF64 AArch64 with complete DT_NEEDED closure (0 missing) and exported",
        "  `qemu_system_entry`, `qemu_img_entry`, `RegisterBoxcraftQemuModule`, `box_*` symbols",
        "- **Not run on a physical HarmonyOS / OpenHarmony device yet** (no device available in CI).",
        "  The guest image boot was validated in *host* x86_64 `qemu-system-aarch64` (separate from the cross-compiled",
        f"  OpenHarmony QEMU binary): host qemu `{host.get('host_qemu', '')}`, checks `{checks}`",
        "",
        f"Asset: `boxcraft-0.1.0-qemu-openharmony-arm64.hap` ({size} bytes)",
        f"SHA256: `{sha}`",
        "",
        "```",
        sums,
        "```",
        "",
        "Host QEMU boot validation of the bundled guest image (NOT the on-device TCI binary):",
        "",
        "```",
        excerpt,
        "```",
        "",
        "License: QEMU and the combined `.hap` are distributed under GPL-2.0 (see `LICENSE-GPL-2.0.txt` and `README.md`;",
        "sources: https://github.com/harmoninux/qemu/tree/hish-libqemu, https://github.com/harmoninux/HiSH, this repository's scripts).",
        "",
    ]
    pathlib.Path(a.out).write_text("\n".join(lines), encoding="utf-8")
    print(f"release notes written: {a.out} ({size} bytes hap, sha256 {sha})")


if __name__ == "__main__":
    main()
