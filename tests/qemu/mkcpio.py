#!/usr/bin/env python3
"""Pack a directory tree into an uncompressed newc cpio archive (initramfs).

usage: mkcpio.py <root-dir> <output.cpio>
"""
import os
import stat
import sys


def emit(out, name, mode, data=b"", rdev=0, ino=0, nlink=1):
    fields = [ino & 0xFFFFFFFF, mode, 0, 0, nlink, 0, len(data),
              0, 0, (rdev >> 8) & 0xFFF, (rdev & 0xFF) | ((rdev >> 12) & 0xFFF00),
              len(name) + 1, 0]
    out.write(b"070701" + b"".join(b"%08X" % f for f in fields))
    out.write(name.encode() + b"\0")
    pad = (-(len(name) + 1 + 110)) % 4
    out.write(b"\0" * pad)
    if data:
        out.write(data)
        out.write(b"\0" * ((-len(data)) % 4))


def main():
    root, dst = sys.argv[1], sys.argv[2]
    entries = []
    for base, dirs, files in os.walk(root):
        dirs.sort()
        files.sort()
        rel = os.path.relpath(base, root)
        entries.append((base, rel, True))
        for f in files:
            entries.append((os.path.join(base, f), os.path.join(rel, f), False))
    entries.sort(key=lambda e: e[1])

    ino = 1
    with open(dst, "wb") as out:
        for path, rel, is_dir in entries:
            name = "." if rel == "." else os.path.normpath(rel)
            st = os.lstat(path)
            if stat.S_ISLNK(st.st_mode):
                target = os.readlink(path).encode()
                emit(out, name, 0o120777, target, ino=ino)
            elif is_dir:
                emit(out, name, 0o040755 | (st.st_mode & 0o7777), ino=ino, nlink=2)
            else:
                with open(path, "rb") as fh:
                    data = fh.read()
                emit(out, name, 0o100000 | (st.st_mode & 0o7777), data,
                     rdev=st.st_rdev, ino=ino)
            ino += 1
        # trailer
        emit(out, "TRAILER!!!", 0, ino=0)


if __name__ == "__main__":
    main()