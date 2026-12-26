#!/usr/bin/env python3
"""Validate the bundled guest image (kernel + initramfs) by booting it in the *host*
qemu-system-aarch64 (x86_64 runner, TCG), over a unix serial socket in the same way
the HarmonyOS app drives QEMU: wait for the BoxCraft banner, run uname/cpuinfo/free,
then power off with `poweroff -f`.

This validates the guest kernel + initramfs pair and the shell interaction protocol.
It does not exercise the cross-compiled OpenHarmony libqemu-system-aarch64-tci.so.
"""
import argparse
import json
import os
import select
import socket
import subprocess
import sys
import time


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--qemu", default="qemu-system-aarch64")
    ap.add_argument("--kernel", required=True)
    ap.add_argument("--initrd", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--log", required=True)
    ap.add_argument("--summary-json", default="")
    ap.add_argument("--timeout", type=int, default=300)
    a = ap.parse_args()

    work = os.path.abspath(a.work)
    os.makedirs(work, exist_ok=True)
    ser = os.path.join(work, "host_serial.sock")
    qmp = os.path.join(work, "host_qmp.sock")
    for p in (ser, qmp):
        if os.path.exists(p):
            os.unlink(p)

    ver = subprocess.run([a.qemu, "--version"], capture_output=True, text=True)
    qemu_version = (ver.stdout or "").strip().splitlines()[0] if ver.stdout else "unknown"
    argv = [
        a.qemu,
        "-machine", "virt,gic-version=max",
        "-cpu", "max",
        "-accel", "tcg,tb-size=256",
        "-smp", "cpus=2,sockets=1,cores=2,threads=1",
        "-m", "256M",
        "-rtc", "base=utc,clock=host",
        "-display", "none",
        "-serial", f"unix:{ser},server,nowait",
        "-qmp", f"unix:{qmp},server,nowait",
        "-kernel", os.path.abspath(a.kernel),
        "-initrd", os.path.abspath(a.initrd),
        "-append", "console=ttyAMA0 rdinit=/init panic=-1 loglevel=4",
        "-no-reboot",
        "-netdev", "user,id=net0",
        "-device", "virtio-net-pci,netdev=net0,romfile=",
    ]
    print("host qemu:", qemu_version)
    print("argv:", " ".join(argv), flush=True)
    proc = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    raw = b""
    t0 = time.time()
    sock = None
    while time.time() - t0 < 30:
        if proc.poll() is not None:
            break
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(5.0)
            s.connect(ser)
            sock = s
            break
        except OSError:
            try:
                s.close()
            except Exception:  # noqa: BLE001
                pass
            time.sleep(0.1)
    if sock is None:
        out = proc.stdout.read().decode(errors="replace") if proc.stdout else ""
        print("could not connect serial socket; qemu rc=", proc.poll(), "output:\n" + out[-4000:])
        if proc.poll() is None:
            proc.kill()
        return 1

    transcript = bytearray()
    sent_cmds = False
    sent_poweroff = False
    poweroff_at = 0.0
    deadline = time.time() + a.timeout
    while time.time() < deadline:
        r, _, _ = select.select([sock], [], [], 0.25)
        if r:
            try:
                data = sock.recv(65536)
            except (BlockingIOError, InterruptedError):
                data = b""
            except OSError as e:
                print(f"serial socket closed: {e}", flush=True)
                break
            if not data:
                break
            transcript += data
            if b"BoxCraft VM" in transcript and not sent_cmds:
                time.sleep(0.5)
                sock.sendall(b"\nuname -a\ncat /proc/cpuinfo | head -3\nfree\n")
                sent_cmds = True
            if sent_cmds and not sent_poweroff and poweroff_at == 0.0:
                if b"Mem:" in transcript and b"processor" in transcript:
                    poweroff_at = time.time() + 1.5
        if poweroff_at and not sent_poweroff and time.time() >= poweroff_at:
            sock.sendall(b"poweroff -f\n")
            sent_poweroff = True
        if proc.poll() is not None:
            # drain whatever the serial socket still holds
            sock.setblocking(False)
            try:
                while True:
                    data = sock.recv(65536)
                    if not data:
                        break
                    transcript += data
            except OSError:
                pass
            break
    try:
        sock.close()
    except OSError:
        pass
    try:
        rc = proc.wait(timeout=15)
    except subprocess.TimeoutExpired:
        proc.kill()
        rc = proc.wait()
    qemu_extra = ""
    try:
        if proc.stdout is not None:
            qemu_extra = proc.stdout.read().decode(errors="replace")
    except Exception:  # noqa: BLE001
        qemu_extra = ""

    text = transcript.decode(errors="replace")
    # strip ANSI CSI sequences for the readable log
    import re
    clean = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", text).replace("\r", "")
    if qemu_extra.strip():
        clean += "\n---- qemu stdout/stderr ----\n" + re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", qemu_extra)
    log_path = os.path.abspath(a.log)
    os.makedirs(os.path.dirname(log_path), exist_ok=True)
    with open(log_path, "w", encoding="utf-8") as f:
        f.write(clean)

    checks = {
        "banner": "BoxCraft VM | Alpine Linux" in clean,
        "uname_aarch64": ("Linux " in clean) and ("aarch64" in clean),
        "cpuinfo": "processor\t: 0" in clean,
        "free_mem": "Mem:" in clean,
        "powered_off": ("reboot: Power down" in clean) or ("Power down" in clean),
        "qemu_rc_zero": rc == 0,
    }
    ok = all(checks.values())
    summary = {
        "host_qemu": qemu_version,
        "note": "host qemu-system-aarch64 boot validation of the guest kernel+initramfs pair; NOT the OpenHarmony QEMU TCI binary",
        "checks": checks,
        "qemu_exit_code": rc,
        "elapsed_sec": round(time.time() - (deadline - a.timeout), 1),
        "ok": ok,
    }
    print(json.dumps(summary, indent=2))
    print("---- transcript tail ----")
    lines = [ln for ln in clean.splitlines() if ln.strip()]
    for ln in lines[-22:]:
        print(ln[:160])
    if not ok:
        print("---- qemu stdout/stderr (tail) ----")
        for ln in qemu_extra.splitlines()[-30:]:
            print(ln[:220])
    if a.summary_json:
        with open(a.summary_json, "w", encoding="utf-8") as f:
            json.dump(summary, f, indent=2)
    print("HOST_GUEST_BOOT_OK" if ok else "HOST_GUEST_BOOT_FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
