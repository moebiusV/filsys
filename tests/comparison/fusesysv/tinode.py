#!/usr/bin/env python3
"""tinode.py - reproducer for a stale s_tinode left by mount.filsys.

Usage: python3 -I tinode.py FILSYS_TREE WORKDIR MOUNTPOINT [SEQ...]

Each SEQ is a comma-separated list of steps run in the root of a fresh
8000-block image made by mkfs.filsys (edition $ED, default sysvr2 with
$MKFSOPT, default "-a 3b1 -B 1024"):
  cN   create empty files f1..fN (continuing the numbering)
  uA-B unlink fA..fB
After the steps the image is unmounted, the daemon is waited for (so its
final flush is complete), and fsck.filsys -n is printed.
Default sequences bracket the 100-entry in-core free-inode cache.
"""
import os
import subprocess
import sys
import time

F, W, M = sys.argv[1:4]
seqs = sys.argv[4:] or ["c100,u1-100", "c101,u1-101", "c120,u1-120",
                        "c120", "c120,u1-20"]
os.makedirs(W, exist_ok=True)


def daemon_pid():
    r = subprocess.run(["pgrep", "-f", " " + M + "$"], capture_output=True, text=True)
    return [int(p) for p in r.stdout.split()]


def run(seq, k):
    img = os.path.join(W, "tinode-%d.img" % k)
    if os.path.exists(img):
        os.unlink(img)
    ed = os.environ.get("ED", "sysvr2")
    extra = os.environ.get("MKFSOPT", "-a 3b1 -B 1024" if ed == "sysvr2" else "").split()
    subprocess.run([os.path.join(F, "mkfs.filsys"), "-v", ed] + extra + [img, "8000"],
                   check=True, capture_output=True)
    subprocess.run([os.path.join(F, "mount.filsys"), img, M], check=True)
    pids = daemon_pid()
    n = 0
    try:
        for step in seq.split(","):
            if step[0] == "c":
                for _ in range(int(step[1:])):
                    n += 1
                    open(os.path.join(M, "f%d" % n), "wb").close()
            elif step[0] == "u":
                a, b = map(int, step[1:].split("-"))
                for i in range(a, b + 1):
                    os.unlink(os.path.join(M, "f%d" % i))
    finally:
        subprocess.run(["fusermount3", "-u", M], check=True)
        for p in pids:
            for _ in range(300):
                try:
                    os.kill(p, 0)
                except ProcessLookupError:
                    break
                time.sleep(0.1)
    r = subprocess.run([os.path.join(F, "fsck.filsys"), "-n", img],
                       capture_output=True, text=True)
    out = [l for l in r.stdout.splitlines() if not l.endswith(":")]
    print("%-28s %s" % (seq, " | ".join(out)))


for k, s in enumerate(seqs):
    run(s, k)
