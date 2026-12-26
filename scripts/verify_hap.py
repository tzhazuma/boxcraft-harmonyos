#!/usr/bin/env python3
"""Verify the signed BoxCraft-QEMU OpenHarmony HAP end-to-end.

Checks:
  * optional hap-sign-tool.jar verify-app (signature + profile)
  * zip layout: ets/modules.abc, all expected libs under libs/arm64-v8a, guest kernel +
    initramfs + QEMU firmware under resources/rawfile
  * every packaged .so is ELF64 / AArch64 (llvm-readelf -h)
  * DT_NEEDED closure over packaged libs + OHOS NDK sysroot stub libs (0 missing)
  * dlopen entry points exported: qemu_system_entry (libqemu-system-aarch64-tci.so),
    qemu_img_entry (libqemu-img.so), RegisterBoxcraftQemuModule + box_* (libboxcraft_qemu.so)
  * undefined-symbol closure via scripts/verify_ohos_artifacts.py (sysroot + libc++_shared)
  * libc++_shared.so is byte-identical to the stock NDK STL
  * sha256 of the .hap (and optional expected digest)

Exit 0 only when every check passes. Writes a markdown report with --report.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

EXPECTED_LIBS = [
    "libboxcraft_qemu.so",
    "libqemu-system-aarch64-tci.so",
    "libqemu-img.so",
    "libslirp.so.0",
    "libc++_shared.so",
]
AUDITED_LIBS = [
    "libqemu-system-aarch64-tci.so",
    "libqemu-img.so",
    "libslirp.so.0",
    "libboxcraft_qemu.so",
]
KNOWN_SYSTEM_LIBS = {
    "libc.so", "libm.so", "libdl.so", "libpthread.so", "librt.so", "libunwind.so",
    "libz.so", "libEGL.so", "libGLESv2.so", "libnative_window.so", "libnative_vsync.so",
    "libace_ndk.z.so", "libace_napi.z.so", "libhilog_ndk.z.so", "libc++_shared.so",
    "libc++.so", "libvulkan.so", "libutils.z.so", "libwindow_ndk.z.so",
}
EXPECTED_RAWFILES = [
    ("resources/rawfile/vm/kernel_aarch64", 9_000_000),
    ("resources/rawfile/vm/initramfs.cpio.gz", 3_000_000),
    ("resources/rawfile/qemu/efi-virtio.rom", 1_000),
]


def run(cmd, timeout=300):
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    return p.returncode, (p.stdout or "") + (p.stderr or "")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for blk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(blk)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--hap", required=True)
    ap.add_argument("--ndk", required=True, help="path to <sdk>/12/native")
    ap.add_argument("--jar", default="", help="optional hap-sign-tool.jar for verify-app")
    ap.add_argument("--work", required=True)
    ap.add_argument("--report", default="")
    ap.add_argument("--expect-sha256", default="")
    ap.add_argument("--require-symbols", default="qemu_system_entry,qemu_img_entry,RegisterBoxcraftQemuModule,box_version,box_evaluate,box_free_string")
    ap.add_argument("--skip-elf-audit", action="store_true")
    a = ap.parse_args()

    hap = Path(a.hap).resolve()
    ndk = Path(a.ndk).resolve()
    work = Path(a.work).resolve()
    work.mkdir(parents=True, exist_ok=True)
    readelf = str(ndk / "llvm" / "bin" / "llvm-readelf")
    nm = str(ndk / "llvm" / "bin" / "llvm-nm")
    sysroot_lib_dir = ndk / "sysroot" / "usr" / "lib" / "aarch64-linux-ohos"
    sysroot_lib_names = {p.name for p in sysroot_lib_dir.glob("*.so*")} if sysroot_lib_dir.is_dir() else set()
    stock_libcxx = ndk / "llvm" / "lib" / "aarch64-linux-ohos" / "libc++_shared.so"
    sysroot_real_names = set()
    for n in sysroot_lib_names:
        sysroot_real_names.add(n)
        m = re.match(r"^(.*\.so)(\.\d+)+$", n)
        if m:
            sysroot_real_names.add(m.group(1))

    lines = []
    problems = []

    def log(msg):
        print(msg, flush=True)
        lines.append(msg)

    log("# BoxCraft-QEMU OpenHarmony HAP verification")
    log("")
    log(f"- HAP: `{hap}`")
    log(f"- size: {hap.stat().st_size} bytes")
    hap_sha = sha256_file(hap)
    log(f"- sha256: `{hap_sha}`")
    if a.expect_sha256 and a.expect_sha256.lower() != hap_sha:
        problems.append(f"sha256 mismatch: expected {a.expect_sha256}, got {hap_sha}")
        log(f"- EXPECTED sha256: `{a.expect_sha256}` -> MISMATCH")
    log("")

    # 1. signature verification
    if a.jar:
        chain = work / "verify-chain.cer"
        prof = work / "verify-profile-out.p7b"
        rc, out = run(["java", "-jar", a.jar, "verify-app", "-inFile", str(hap),
                       "-outCertChain", str(chain), "-outProfile", str(prof)], timeout=180)
        ok = rc == 0 and "verify-app success" in out and "Verify success" in out
        log(f"- signature: hap-sign-tool verify-app rc={rc} -> {'OK' if ok else 'FAIL'}")
        for ln in out.splitlines():
            if "Digest verify result" in ln or "verify-app" in ln or "Verify success" in ln:
                log(f"  - `{ln.strip()}`")
        if not ok:
            problems.append("hap-sign-tool verify-app failed")
    else:
        log("- signature: skipped (no --jar)")
    log("")

    # 2. extract
    extract = work / "extract"
    if extract.exists():
        shutil.rmtree(extract)
    extract.mkdir(parents=True)
    with zipfile.ZipFile(hap) as z:
        names = z.namelist()
        z.extractall(extract)
    log(f"- zip entries: {len(names)}")

    modules_abc = extract / "ets" / "modules.abc"
    if modules_abc.is_file() and modules_abc.stat().st_size > 0:
        log(f"- ets/modules.abc: present ({modules_abc.stat().st_size} bytes) OK")
    else:
        problems.append("ets/modules.abc missing")
        log("- ets/modules.abc: MISSING")

    mod_json = extract / "module.json"
    if mod_json.is_file():
        try:
            mj = json.loads(mod_json.read_text(encoding="utf-8"))
            app = mj.get("app", {})
            bundle = app.get("bundleName", "")
            ver = app.get("versionName", "")
            log(f"- module.json: bundleName=`{bundle}` versionName=`{ver}`")
            if bundle != "org.tzhazuma.boxcraft.ohos":
                problems.append(f"unexpected bundleName: {bundle}")
        except Exception as e:  # noqa: BLE001
            problems.append(f"module.json unreadable: {e}")
    else:
        problems.append("module.json missing in HAP")

    for rf, min_size in EXPECTED_RAWFILES:
        p = extract / rf
        if p.is_file() and p.stat().st_size >= min_size:
            log(f"- {rf}: present ({p.stat().st_size} bytes) OK")
        else:
            problems.append(f"missing or too small rawfile: {rf}")
            log(f"- {rf}: MISSING/TOO SMALL")

    libdir = extract / "libs" / "arm64-v8a"
    present = sorted(p.name for p in libdir.iterdir()) if libdir.is_dir() else []
    log(f"- libs/arm64-v8a: {', '.join('`' + n + '`' for n in present)}")
    for want in EXPECTED_LIBS:
        if want not in present:
            problems.append(f"missing packaged library: {want}")
            log(f"  - MISSING: `{want}`")

    # 3. ELF headers + NEEDED closure
    for name in present:
        p = libdir / name
        rc_h, out_h = run([readelf, "-h", str(p)])
        is_elf64 = "ELF64" in out_h
        is_aarch64 = "AArch64" in out_h
        rc_d, dyn = run([readelf, "-d", str(p)])
        needed = re.findall(r"\(NEEDED\).*\[(.*?)\]", dyn)
        soname = re.findall(r"\(SONAME\).*\[(.*?)\]", dyn)
        missing = []
        for n in needed:
            if n in present or n in sysroot_real_names or n in KNOWN_SYSTEM_LIBS:
                continue
            missing.append(n)
        status = "OK" if (is_elf64 and is_aarch64 and not missing) else "FAIL"
        log(f"  - `{name}`: ELF64={is_elf64} AArch64={is_aarch64} soname={soname} "
            f"NEEDED=[{', '.join(needed)}] unpackaged-non-system={missing or 'none'} -> {status}")
        if not (is_elf64 and is_aarch64):
            problems.append(f"{name}: not ELF64 AArch64")
        if missing:
            problems.append(f"{name}: unpackaged non-system NEEDED: {missing}")

    # 4. exported symbols (dlsym targets + Rust bridge C ABI)
    defined_all = set()
    undefined_all = set()
    for name in present:
        p = libdir / name
        rc, defout = run([nm, "-D", "--defined-only", str(p)])
        defined_all |= set(re.findall(r" [TtDdBbRrWw] (\S+)$", defout, re.M))
        rc, undefout = run([nm, "-D", "-u", str(p)])
        undefined_all |= set(re.findall(r" U (\S+)$", undefout, re.M))
    required = [s.strip() for s in a.require_symbols.split(",") if s.strip()]
    for sym in required:
        if sym in defined_all:
            log(f"- exported symbol `{sym}`: present OK")
        else:
            problems.append(f"required exported symbol missing: {sym}")
            log(f"- exported symbol `{sym}`: MISSING")
    box_undef = sorted(s for s in undefined_all if s.startswith("box_"))
    if box_undef:
        problems.append(f"unresolved boxcraft-model bridge symbols: {box_undef}")
        log(f"- unresolved box_* symbols: {box_undef}")
    else:
        log("- boxcraft-model bridge symbols (box_*): all defined inside libboxcraft_qemu.so OK")
    log(f"- exported dynamic symbols (union of packaged libs): {len(defined_all)}")

    # 5. undefined-symbol closure audit
    audit_script = Path(__file__).resolve().parent / "verify_ohos_artifacts.py"
    if not a.skip_elf_audit and audit_script.is_file():
        audit_report = work / "elf-audit.md"
        targets = [str(libdir / n) for n in AUDITED_LIBS if (libdir / n).is_file()]
        rc, out = run([sys.executable, str(audit_script), "--ndk", str(ndk),
                       "--artifacts", *targets, "--report", str(audit_report)], timeout=300)
        for ln in out.splitlines():
            if ln.startswith("[") or "unresolved" in ln or "missing" in ln:
                log(f"  - {ln[:400]}")
        log(f"- undefined-symbol audit (verify_ohos_artifacts.py) rc={rc} -> {'OK' if rc == 0 else 'FAIL'}")
        if rc != 0:
            problems.append("verify_ohos_artifacts.py reported problems")
    else:
        log("- undefined-symbol audit: skipped")
    log("")

    # 6. libc++_shared.so must be the stock NDK STL
    lcxx = libdir / "libc++_shared.so"
    if lcxx.is_file() and stock_libcxx.is_file():
        s1, s2 = sha256_file(lcxx), sha256_file(stock_libcxx)
        ok = s1 == s2
        log(f"- libc++_shared.so == stock NDK STL: {'OK' if ok else 'DIFFERENT'} (`{s1}`)")
        if not ok:
            problems.append("libc++_shared.so differs from stock NDK libc++_shared.so")
        log("")

    log(f"## Result: {'PASS' if not problems else 'FAIL'}")
    for p in problems:
        log(f"- PROBLEM: {p}")

    if a.report:
        Path(a.report).write_text("\n".join(lines) + "\n", encoding="utf-8")
        print(f"report written to {a.report}")
    print(json.dumps({"hap": str(hap), "size": hap.stat().st_size, "sha256": hap_sha,
                      "libs": present, "result": "PASS" if not problems else "FAIL",
                      "problems": problems}))
    return 0 if not problems else 1


if __name__ == "__main__":
    sys.exit(main())
