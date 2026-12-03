#!/usr/bin/env python3
"""rfposix.py ROOT SCRIPT - run an rfdrv script on a mounted directory.

ROOT is a directory: a filsys FUSE mount (mount.filsys), or a plain host
directory used as the POSIX reference.  Script paths are taken relative to
ROOT.  Output has rfdrv's format: "op N TEXT = RESULT" per operation, then
"dump" and one line per entry (PATH TYPE PERM NLINK SIZE HASH).  Run it with
python3 -I.
"""
import errno
import os
import stat
import sys


def pat(x, seed):
    return (((x + 1) * (seed * 2 + 1) * 0x9E3779B1) & 0xFFFFFFFF) >> 24


def patbytes(off, n, seed):
    return bytes(pat(off + i, seed) for i in range(n))


def fnv(h, data):
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def run_op(root, a):
    P = lambda p: os.path.join(root, p.lstrip("/"))
    op = a[0]
    if op in ("create", "ocreat"):
        fl = os.O_CREAT | os.O_WRONLY | (os.O_EXCL if op == "create" else 0)
        os.close(os.open(P(a[1]), fl, int(a[2], 8)))
    elif op == "write":
        off, ln, seed = int(a[2]), int(a[3]), int(a[4])
        fd = os.open(P(a[1]), os.O_RDWR)
        try:
            done = 0
            while done < ln:
                n = min(4096, ln - done)
                w = os.pwrite(fd, patbytes(off + done, n, seed), off + done)
                if w != n:
                    raise OSError(errno.ENOSPC, "short")
                done += n
        finally:
            os.close(fd)
    elif op == "verify":
        off, ln, seed = int(a[2]), int(a[3]), int(a[4])
        fd = os.open(P(a[1]), os.O_RDONLY)
        try:
            done = 0
            while done < ln:
                n = min(4096, ln - done)
                b = os.pread(fd, n, off + done)
                if b != patbytes(off + done, n, seed):
                    return "EBADDATA"
                done += n
        finally:
            os.close(fd)
    elif op == "trunc":
        os.truncate(P(a[1]), int(a[2]))
    elif op == "unlink":
        os.unlink(P(a[1]))
    elif op == "mkdir":
        os.mkdir(P(a[1]), int(a[2], 8))
    elif op == "rmdir":
        os.rmdir(P(a[1]))
    elif op == "rename":
        os.rename(P(a[1]), P(a[2]))
    elif op == "link":
        os.link(P(a[1]), P(a[2]))
    elif op == "chmod":
        os.chmod(P(a[1]), int(a[2], 8))
    elif op == "symlink":
        os.symlink(a[1], P(a[2]))
    elif op == "sync":
        os.sync()
    else:
        return "ENOSYS"
    return "0"


def dump(root, rel=""):
    d = os.path.join(root, rel.lstrip("/")) if rel else root
    for name in sorted(os.listdir(d)):
        p = rel + "/" + name
        full = os.path.join(d, name)
        st = os.lstat(full)
        h = "-"
        if stat.S_ISREG(st.st_mode):
            t = "f"
            hv = 0xCBF29CE484222325
            try:
                with open(full, "rb") as f:
                    while True:
                        b = f.read(65536)
                        if not b:
                            break
                        hv = fnv(hv, b)
                h = "%016x" % hv
            except OSError as e:
                h = "open:" + errno.errorcode.get(e.errno, str(e.errno))
        elif stat.S_ISDIR(st.st_mode):
            t = "d"
        elif stat.S_ISLNK(st.st_mode):
            t = "l"
            h = "%016x" % fnv(0xCBF29CE484222325, os.fsencode(os.readlink(full)))
        elif stat.S_ISCHR(st.st_mode):
            t = "c"
        elif stat.S_ISBLK(st.st_mode):
            t = "b"
        else:
            t = "p"
        print("%s %s %o %d %d %s" % (p, t, st.st_mode & 0o7777, st.st_nlink, st.st_size, h))
        if t == "d":
            dump(root, p)


def main():
    root, script = sys.argv[1], sys.argv[2]
    os.umask(0)
    with open(script) as f:
        for n, line in enumerate(f, 1):
            line = line.rstrip("\n")
            a = line.split()
            if not a or a[0].startswith("#"):
                continue
            try:
                r = run_op(root, a)
            except OSError as e:
                r = errno.errorcode.get(e.errno, "E%d" % e.errno)
            print("op %d %s = %s" % (n, line, r), flush=True)
    print("dump")
    dump(root)


if __name__ == "__main__":
    main()
