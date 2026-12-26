#!/usr/bin/env python3
"""Pack an Alpine aarch64 rootfs into a gzip-compressed newc cpio initramfs for BoxCraft VM.

Adds a small /init script (busybox sh) that mounts pseudo filesystems and starts an
interactive shell on the PL011 serial console (/dev/ttyAMA0), and synthesizes the
/dev/console, /dev/null and /dev/ttyAMA0 device nodes so the kernel has a console
before devtmpfs is mounted. Runs without root: device nodes are written directly into
the cpio stream.
"""
import argparse
import gzip
import os
import stat
import struct
import sys
from pathlib import Path

INIT_SCRIPT = b"""#!/bin/sh
export PATH=/sbin:/bin:/usr/sbin:/usr/bin
export HOME=/root
export TERM=linux
mount -t proc proc /proc 2>/dev/null
mount -t sysfs sysfs /sys 2>/dev/null
mount -t devtmpfs devtmpfs /dev 2>/dev/null
mount -t tmpfs tmpfs /tmp 2>/dev/null
mkdir -p /dev/pts /dev/shm 2>/dev/null
echo "=============================================================="
echo " BoxCraft VM | Alpine Linux $(cat /etc/alpine-release 2>/dev/null) | $(uname -m)"
echo " kernel $(uname -r) | QEMU virt + TCG/TCI (software emulation)"
echo " Commands: uname -a | cat /proc/cpuinfo | free | df -h | poweroff -f"
echo "=============================================================="
exec sh -i
"""

# Synthetic device nodes (path -> (mode, rdev))
DEV_NODES = {
    "dev/console": (stat.S_IFCHR | 0o600, os.makedev(5, 1)),
    "dev/null": (stat.S_IFCHR | 0o666, os.makedev(1, 3)),
    "dev/ttyAMA0": (stat.S_IFCHR | 0o600, os.makedev(204, 64)),
}

IMPLICIT_DIRS = ["dev", "proc", "sys", "tmp", "mnt", "root"]


def write_entry(out, name, mode, data, ino, nlink=1, rdev=0):
    name_b = name.encode("utf-8") + b"\0"
    fields = [
        ino, mode, 0, 0, nlink, 0, len(data),
        0, 0, os.major(rdev), os.minor(rdev), len(name_b), 0,
    ]
    hdr = b"070701" + b"".join(f"{v:08x}".encode("ascii") for v in fields)
    out.write(hdr)
    out.write(name_b)
    pad = (4 - ((110 + len(name_b)) % 4)) % 4
    out.write(b"\0" * pad)
    out.write(data)
    out.write(b"\0" * ((4 - (len(data) % 4)) % 4))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rootfs", required=True, help="extracted Alpine minirootfs directory")
    ap.add_argument("--out", required=True, help="output initramfs.cpio.gz")
    a = ap.parse_args()
    root = Path(a.rootfs).resolve()
    if not (root / "bin" / "busybox").is_file():
        raise SystemExit(f"not an Alpine minirootfs (missing bin/busybox): {root}")

    entries = []  # (name, mode, data, rdev)
    for dirpath, dirnames, filenames in os.walk(root, followlinks=False):
        rel_dir = os.path.relpath(dirpath, root)
        if rel_dir == ".":
            rel_dir = ""
        # include directory itself
        full = Path(dirpath)
        st = os.lstat(full)
        name = rel_dir if rel_dir else "."
        entries.append((name, stat.S_IFDIR | (st.st_mode & 0o7777), b"", 0))
        for d in sorted(dirnames):
            p = full / d
            if p.is_symlink():
                target = os.readlink(p).encode("utf-8")
                rel = f"{rel_dir}/{d}" if rel_dir else d
                entries.append((rel, stat.S_IFLNK | 0o777, target, 0))
        for f in sorted(filenames):
            p = full / f
            rel = f"{rel_dir}/{f}" if rel_dir else f
            st = os.lstat(p)
            if stat.S_ISLNK(st.st_mode):
                entries.append((rel, stat.S_IFLNK | 0o777, os.readlink(p).encode("utf-8"), 0))
            elif stat.S_ISREG(st.st_mode):
                entries.append((rel, stat.S_IFREG | (st.st_mode & 0o7777), p.read_bytes(), 0))

    names = {e[0] for e in entries}
    # Ensure mount points exist as plain directories
    for d in IMPLICIT_DIRS:
        if d not in names:
            entries.append((d, stat.S_IFDIR | 0o755, b"", 0))
            names.add(d)
    # Our /init replaces any rootfs /init
    entries = [e for e in entries if e[0] != "init"]
    entries.append(("init", stat.S_IFREG | 0o755, INIT_SCRIPT, 0))
    # Synthetic device nodes
    for path, (mode, rdev) in DEV_NODES.items():
        entries = [e for e in entries if e[0] != path]
        entries.append((path, mode, b"", rdev))

    # deterministic order: root first, then lexicographic
    entries.sort(key=lambda e: (e[0] != ".", e[0]))

    out_path = Path(a.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    with open(str(out_path) + ".tmp", "wb") as raw:
        with gzip.GzipFile(fileobj=raw, mode="wb", compresslevel=9, mtime=0) as gz:
            ino = 1
            for name, mode, data, rdev in entries:
                if name == ".":
                    name = "."
                write_entry(gz, name, mode, data, ino, rdev=rdev)
                ino += 1
            write_entry(gz, "TRAILER!!!", 0, b"", 0, nlink=1)
    os.replace(str(out_path) + ".tmp", out_path)
    print(f"initramfs written: {out_path} ({out_path.stat().st_size} bytes, {len(entries)} entries)")


if __name__ == "__main__":
    sys.exit(main())
