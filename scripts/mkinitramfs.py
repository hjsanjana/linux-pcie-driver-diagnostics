#!/usr/bin/env python3
"""Build the test initramfs (newc cpio + gzip) without root privileges.

Device nodes (/dev/console, /dev/ttyS0, /dev/null) are written straight into
the cpio stream, so no mknod is needed - the kernel needs /dev/console to give
/init a stdout before devtmpfs is mounted.

  mkinitramfs.py OUT.cpio.gz --init guest/init --file /bin/busybox=/usr/bin/busybox ...
"""
import argparse
import gzip
import os
import stat

ino = 1000


def entry(name: str, mode: int, data: bytes = b"", rdev=(0, 0), nlink=1) -> bytes:
    global ino
    ino += 1
    name_b = name.encode() + b"\0"
    fields = [ino, mode, 0, 0, nlink, 0, len(data), 0, 0, rdev[0], rdev[1], len(name_b), 0]
    hdr = b"070701" + b"".join(f"{f:08X}".encode() for f in fields)
    out = hdr + name_b
    out += b"\0" * ((4 - len(out) % 4) % 4)
    out += data
    out += b"\0" * ((4 - len(data) % 4) % 4)
    return out


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--init", required=True)
    ap.add_argument("--file", action="append", default=[], help="DEST=SRC")
    a = ap.parse_args()

    blob = b""
    for d in ["bin", "dev", "proc", "sys", "lib", "tmp", "root"]:
        blob += entry(d, stat.S_IFDIR | 0o755, nlink=2)
    for name, (maj, mnr) in {"dev/console": (5, 1), "dev/ttyS0": (4, 64), "dev/null": (1, 3)}.items():
        blob += entry(name, stat.S_IFCHR | 0o600, rdev=(maj, mnr))
    blob += entry("init", stat.S_IFREG | 0o755, open(a.init, "rb").read())
    for spec in a.file:
        dest, src = spec.split("=", 1)
        mode = 0o755 if os.access(src, os.X_OK) else 0o644
        blob += entry(dest.lstrip("/"), stat.S_IFREG | mode, open(src, "rb").read())
    blob += entry("TRAILER!!!", 0, nlink=1)
    with gzip.open(a.out, "wb", compresslevel=6) as f:
        f.write(blob)
    print(f"initramfs {a.out}: {len(blob) // 1024} KiB uncompressed, {os.path.getsize(a.out) // 1024} KiB gzip")


if __name__ == "__main__":
    main()
