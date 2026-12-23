#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Flatten the kernel modules of a vendor ramdisk (newc cpio, stdin -> stdout).

Kleaf's initramfs installs modules as /lib/modules/<uname -r>/{kernel,extra}/...
AOSP first-stage init only loads modules in parallel
(androidboot.load_modules_parallel=true) from the flat /lib/modules layout,
which is what stock Pixel vendor_kernel_boot ramdisks use:

  /lib/modules/<name>.ko
  /lib/modules/modules.dep      "/lib/modules/a.ko: /lib/modules/b.ko ..."
  /lib/modules/modules.load     "<name>.ko" per line
  /lib/modules/modules.{alias,softdep,options}

depmod's binary indexes and other metadata are dropped (libmodprobe reads only
the files above).
"""

import os
import sys

MODULES = "lib/modules/"
KEEP_META = ("modules.dep", "modules.load", "modules.alias", "modules.softdep",
             "modules.options", "modules.blocklist")


def read_cpio(data):
    off = 0
    entries = []
    while True:
        hdr = data[off:off + 110]
        if hdr[:6] != b"070701":
            raise SystemExit("bad cpio magic at %d" % off)
        f = [int(hdr[6 + 8 * i:14 + 8 * i], 16) for i in range(13)]
        namesize, filesize = f[11], f[6]
        name = data[off + 110:off + 110 + namesize - 1].decode()
        off = (off + 110 + namesize + 3) & ~3
        body = data[off:off + filesize]
        off = (off + filesize + 3) & ~3
        if name == "TRAILER!!!":
            return entries
        entries.append({"name": name, "mode": f[1], "uid": f[2], "gid": f[3],
                        "mtime": f[5], "devmajor": f[7], "devminor": f[8],
                        "rdevmajor": f[9], "rdevminor": f[10], "data": body})


def write_cpio(entries, out):
    def emit(ino, e):
        name = e["name"].encode() + b"\0"
        nlink = 2 if (e["mode"] & 0o170000) == 0o040000 else 1
        fields = [ino, e["mode"], e["uid"], e["gid"], nlink, e["mtime"],
                  len(e["data"]), e["devmajor"], e["devminor"],
                  e["rdevmajor"], e["rdevminor"], len(name), 0]
        buf = b"070701" + b"".join(b"%08X" % v for v in fields) + name
        buf += b"\0" * (-len(buf) % 4)
        buf += e["data"] + b"\0" * (-len(e["data"]) % 4)
        out.write(buf)
        return len(buf)

    pos = 0
    for ino, e in enumerate(entries, 1):
        pos += emit(ino, e)
    trailer = {"name": "TRAILER!!!", "mode": 0, "uid": 0, "gid": 0, "mtime": 0,
               "devmajor": 0, "devminor": 0, "rdevmajor": 0, "rdevminor": 0,
               "data": b""}
    pos += emit(0, trailer)
    out.write(b"\0" * (-pos % 512))


def main():
    entries = read_cpio(sys.stdin.buffer.read())

    versions = {e["name"][len(MODULES):].split("/")[0] for e in entries
                if e["name"].startswith(MODULES) and
                "/" in e["name"][len(MODULES):]}
    if len(versions) != 1:
        raise SystemExit("expected one /lib/modules/<version>, got %s" % sorted(versions))
    vdir = MODULES + versions.pop() + "/"

    out, seen, meta = [], set(), {}
    for e in entries:
        name = e["name"]
        if name + "/" == vdir or not name.startswith(vdir):
            if name + "/" != vdir:
                out.append(e)
            continue
        rel = name[len(vdir):]
        if (e["mode"] & 0o170000) == 0o040000:
            continue  # subdirectories of the version dir
        base = os.path.basename(rel)
        if rel.endswith(".ko"):
            if base in seen:
                raise SystemExit("duplicate module name %s" % base)
            seen.add(base)
            out.append(dict(e, name=MODULES + base))
        elif rel in KEEP_META:
            meta[rel] = e

    def flat(path):
        return os.path.basename(path)

    for rel, e in meta.items():
        text = e["data"].decode()
        if rel == "modules.dep":
            lines = []
            for line in text.splitlines():
                if not line.strip():
                    continue
                mod, _, deps = line.partition(":")
                lines.append("/lib/modules/%s:%s" % (flat(mod), "".join(
                    " /lib/modules/" + flat(d) for d in deps.split())))
            text = "\n".join(lines) + "\n"
        elif rel == "modules.load":
            text = "".join(flat(l.strip()) + "\n" for l in text.splitlines() if l.strip())
        out.append(dict(e, name=MODULES + rel, data=text.encode()))

    if "modules.dep" not in meta or "modules.load" not in meta:
        raise SystemExit("modules.dep/modules.load missing in %s" % vdir)
    write_cpio(out, sys.stdout.buffer)
    print("flatten_vendor_ramdisk: %d modules flattened from %s" % (len(seen), vdir),
          file=sys.stderr)


if __name__ == "__main__":
    main()
