#!/usr/bin/env python3
"""treedump.py - dump every entry of a mounted tree, one line each, sorted.

Usage: python3 -I treedump.py [--ino] [--atime] MOUNTPOINT > out.txt

Each line holds, tab-separated: relative path, type (f d l c b p s),
permission bits (octal, including setuid/setgid/sticky), size, link count,
uid, gid, rdev as major,minor (devices only), mtime (integer seconds),
symlink target (links) and SHA-256 of the content (regular files).
--ino adds the inode number; --atime adds atime and ctime.
Errors (EIO on read, etc.) are recorded in the line as ERR:<errno name>,
so a read failure shows up in the diff rather than stopping the walk.
"""
import errno
import hashlib
import os
import stat
import sys


def kind(m):
    for test, k in ((stat.S_ISREG, "f"), (stat.S_ISDIR, "d"), (stat.S_ISLNK, "l"),
                    (stat.S_ISCHR, "c"), (stat.S_ISBLK, "b"), (stat.S_ISFIFO, "p"),
                    (stat.S_ISSOCK, "s")):
        if test(m):
            return k
    return "?"


def digest(path):
    h = hashlib.sha256()
    try:
        with open(path, "rb") as f:
            while True:
                b = f.read(1 << 20)
                if not b:
                    break
                h.update(b)
    except OSError as e:
        return "ERR:" + errno.errorcode.get(e.errno, str(e.errno))
    return h.hexdigest()


def line(root, rel, ino, times):
    p = os.path.join(root, rel) if rel != "." else root
    try:
        st = os.lstat(p)
    except OSError as e:
        return "%s\tERR:%s" % (rel, errno.errorcode.get(e.errno, str(e.errno)))
    k = kind(st.st_mode)
    f = [rel, k, "%04o" % stat.S_IMODE(st.st_mode), str(st.st_size),
         str(st.st_nlink), str(st.st_uid), str(st.st_gid)]
    f.append("%d,%d" % (os.major(st.st_rdev), os.minor(st.st_rdev))
             if k in "cb" else "-")
    f.append(str(int(st.st_mtime)))
    if k == "l":
        try:
            f.append(os.readlink(p))
        except OSError as e:
            f.append("ERR:" + errno.errorcode.get(e.errno, str(e.errno)))
    elif k == "f":
        f.append(digest(p))
    else:
        f.append("-")
    if ino:
        f.append("ino=%d" % st.st_ino)
    if times:
        f.append("a=%d c=%d" % (int(st.st_atime), int(st.st_ctime)))
    return "\t".join(f)


def main():
    args = sys.argv[1:]
    ino = "--ino" in args
    times = "--atime" in args
    args = [a for a in args if not a.startswith("--")]
    if len(args) != 1:
        sys.exit(__doc__)
    root = args[0]
    out = [line(root, ".", ino, times)]
    errs = []

    def onerr(e):
        errs.append("%s\tWALKERR:%s" % (os.path.relpath(e.filename, root),
                                         errno.errorcode.get(e.errno, str(e.errno))))
    for d, dirs, files in os.walk(root, onerror=onerr):
        for n in dirs + files:
            rel = os.path.relpath(os.path.join(d, n), root)
            out.append(line(root, rel, ino, times))
    out.extend(errs)
    out.sort()
    sys.stdout.write("\n".join(out) + "\n")


if __name__ == "__main__":
    main()
