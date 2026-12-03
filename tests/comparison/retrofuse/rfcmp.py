#!/usr/bin/env python3
"""rfcmp.py - grade retro-fuse (through its C API) against filsys.

usage: python3 -I rfcmp.py BIN FILSYS OUT TEST EDITION...

  BIN     directory holding rfdrv-<ed> and fsdrv (build.sh)
  FILSYS  a built filsys tree (fsck.filsys, mount.filsys)
  OUT     work and results directory (created)
  TEST    wave1 | crash | rfault | semantics | property | all
  EDITION v6 v7 bsd29 bsd211

Every image is made by retro-fuse's own mkfs (rfdrv mkfs) and copied before
each run.  "fsck" means filsys's fsck.filsys -n.  "rf" is retro-fuse, "fs" is
the filsys library (fsdrv) or the filsys FUSE mount (mount.filsys), "host" is
the same script on a host directory (the POSIX model).  Results go to
OUT/<test>-<ed>.txt, and a summary to stdout.
"""
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = FILSYS = OUT = None

# filesystem size in the edition's blocks, and its block-map boundaries in
# bytes: the last byte the direct blocks hold, the single-indirect ceiling.
EDS = {
    "v6": dict(blocks=8000, edges=[4096, 917504]),        # small/large file, 7*256 blocks
    "v7": dict(blocks=8000, edges=[5120, 70656]),         # 10 direct, +128 (4-byte addresses)
    "bsd29": dict(blocks=4000, edges=[4096, 266240]),     # UCB_NKB: 4 direct 1K, +256
    "bsd211": dict(blocks=4000, edges=[4096, 266240]),    # 4 direct 1K, +256
}


def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, errors="replace", **kw)


def base(ed):
    p = os.path.join(OUT, "base-%s.img" % ed)
    if not os.path.exists(p):
        r = sh([os.path.join(BIN, "rfdrv-" + ed), "mkfs", p, str(EDS[ed]["blocks"]), "0"])
        if r.returncode:
            sys.exit("mkfs %s failed: %s %s" % (ed, r.stdout, r.stderr))
    return p


def fresh(src, name):
    p = os.path.join(OUT, name)
    shutil.copyfile(src, p)
    return p


def wscript(text, name="script.s"):
    p = os.path.join(OUT, name)
    with open(p, "w") as f:
        f.write(text)
    return p


def rf(ed, img, script, mode=None, n=None):
    cmd = [os.path.join(BIN, "rfdrv-" + ed), "run", img, script]
    if mode is not None:
        cmd += [str(mode), str(n)]
    return sh(cmd)


def fs(ed, img, script, mode=None, n=None):
    cmd = [os.path.join(BIN, "fsdrv"), ed, "run", img, script]
    if mode is not None:
        cmd += [str(mode), str(n)]
    return sh(cmd)


def posix(root, script):
    return sh([sys.executable, "-I", os.path.join(HERE, "rfposix.py"), root, script])


def host(script):
    d = tempfile.mkdtemp(dir=OUT, prefix="host-")
    try:
        return posix(d, script)
    finally:
        shutil.rmtree(d, ignore_errors=True)


def fuse(ed, img, script):
    """Run SCRIPT through a filsys FUSE mount of IMG.  mount.filsys runs in
    the foreground as our child, so that after the unmount we can wait for
    it to exit: fusermount returns before the daemon has written its last
    blocks, and an fsck run before then reads a half-written image."""
    mnt = tempfile.mkdtemp(dir=OUT, prefix="mnt-")
    d = subprocess.Popen([os.path.join(FILSYS, "mount.filsys"), "-f", "-v", ed, img, mnt],
                         stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    real = os.path.realpath(mnt)
    for _ in range(200):
        with open("/proc/mounts") as f:
            if any(l.split()[1] == real for l in f):
                break
        if d.poll() is not None:
            os.rmdir(mnt)
            raise RuntimeError("mount.filsys: " + d.stderr.read().decode(errors="replace"))
        time.sleep(0.05)
    try:
        return posix(mnt, script)
    finally:
        for _ in range(50):
            if sh(["fusermount3", "-u", mnt]).returncode == 0:
                break
            time.sleep(0.1)
        d.wait()
        os.rmdir(mnt)


SUMMARY = re.compile(r"used blocks=(\d+)\s+free blocks=(\d+)\s+missing=(\d+)\s+dup=(\d+)\s+inodes=\S+ used\s+errors=(\d+)")


def fsck(ed, img):
    r = sh([os.path.join(FILSYS, "fsck.filsys"), "-v", ed, "-n", img])
    out = r.stdout + r.stderr
    m = SUMMARY.search(out)
    msgs = [l for l in out.splitlines() if l.strip() and not SUMMARY.search(l)
            and not l.endswith(":") and "warning" not in l]
    summ = [l for l in msgs if "in superblock" in l]
    struct_ = [l for l in msgs if "in superblock" not in l]
    if not m:
        return dict(ok=False, used=-1, free=-1, missing=-1, dup=-1, errors=-1,
                    struct=len(struct_) or 1, msgs=msgs, raw=out)
    used, free, missing, dup, errors = map(int, m.groups())
    # errors counts every complaint; struct counts those that are not stale
    # superblock totals (s_tfree/s_tinode), which the V6/V7 kernels never kept
    # struct leaves out the leaks too (fsck counts each missing block as an error)
    return dict(ok=True, used=used, free=free, missing=missing, dup=dup,
                errors=errors, struct=max(0, errors - len(summ) - missing), msgs=msgs, raw=out)


def ops(out):
    return [(int(m.group(1)), m.group(2), m.group(3))
            for m in re.finditer(r"^op (\d+) (.*) = (\S+)$", out, re.M)]


def counts(out):
    m = re.search(r"counts writes=(\d+) reads=(\d+) faults=(\d+)", out)
    return tuple(map(int, m.groups())) if m else (-1, -1, -1)


def dump(out, keep_dirsize=False):
    d = {}
    if "\ndump\n" not in out:
        return None
    for l in out.split("\ndump\n", 1)[1].splitlines():
        f = l.split()
        if len(f) != 6 or f[0].startswith("/lost+found"):
            continue
        p, t, perm, nl, size, h = f
        if t == "d" and not keep_dirsize:
            size = "-"
        d[p] = (t, perm, nl, size, h)
    return d


def ddiff(a, b):
    """lines describing how dump b differs from dump a"""
    if a is None or b is None:
        return ["no dump"]
    out = []
    for p in sorted(set(a) | set(b)):
        if p not in a:
            out.append("extra %s %s" % (p, b[p]))
        elif p not in b:
            out.append("missing %s %s" % (p, a[p]))
        elif a[p] != b[p]:
            out.append("%s %s vs %s" % (p, a[p], b[p]))
    return out


class Log:
    def __init__(self, name):
        self.f = open(os.path.join(OUT, name), "w")

    def __call__(self, *a):
        s = " ".join(str(x) for x in a)
        self.f.write(s + "\n")
        self.f.flush()


def fsck_str(c):
    return "dup=%d missing=%d struct=%d errors=%d" % (c["dup"], c["missing"], c["struct"], c["errors"])


# ---------------------------------------------------------------- wave 1
def wave1(ed):
    L = Log("wave1-%s.txt" % ed)
    b = base(ed)
    c0 = fsck(ed, b)
    L("base image (retro-fuse mkfs):", fsck_str(c0), "free", c0["free"], c0["msgs"])
    res = {}
    # boundary writes and holes
    e1, e2 = EDS[ed]["edges"]
    sizes = sorted(set([1, 511, 512, 513, e1, e1 + 1, e2, e2 + 1, 5120, 5121, 136192, 200000, 1048576]))
    bad = []
    for s in sizes:
        sc = wscript("create /f 644\nwrite /f 0 %d 3\nverify /f 0 %d 3\ncreate /h 644\nwrite /h %d 1 4\nverify /h %d 1 4\n"
                     % (s, s, s - 1, s - 1))
        a = rf(ed, fresh(b, "w.img"), sc)
        ca = fsck(ed, os.path.join(OUT, "w.img"))
        f = fs(ed, fresh(b, "f.img"), sc)
        cf = fsck(ed, os.path.join(OUT, "f.img"))
        h = host(sc)
        ra = [o[2] for o in ops(a.stdout)]
        dd = ddiff(dump(h.stdout), dump(a.stdout))
        df = ddiff(dump(h.stdout), dump(f.stdout))
        L("size", s, "rf ops", ra, "rf fsck", fsck_str(ca), "rf-vs-host", dd,
          "| fs ops", [o[2] for o in ops(f.stdout)], "fs fsck", fsck_str(cf), "fs-vs-host", df)
        if set(ra) != {"0"} or ca["dup"] or ca["missing"] or ca["struct"] or dd:
            bad.append(("rf", s))
        if set(o[2] for o in ops(f.stdout)) != {"0"} or cf["dup"] or cf["missing"] or cf["struct"] or df:
            bad.append(("fs", s))
    res["boundary"] = "sizes %s; failures %s" % (sizes, bad or "none")
    # allocator integrity
    sc = wscript("create /f 644\nwrite /f 0 1048576 5\nunlink /f\nmkdir /d 755\ncreate /d/g 644\nwrite /d/g 0 300000 6\nunlink /d/g\nrmdir /d\n")
    for who, fn in (("rf", rf), ("fs", fs)):
        img = fresh(b, "a.img")
        r = fn(ed, img, sc)
        c = fsck(ed, img)
        L("alloc", who, [o[2] for o in ops(r.stdout)], fsck_str(c), "free before", c0["free"], "after", c["free"], c["msgs"])
        res["alloc-" + who] = "%s, free %d -> %d" % (fsck_str(c), c0["free"], c["free"])
    # truncate
    sc = wscript("create /t 644\nwrite /t 0 300000 1\ntrunc /t 5\nverify /t 0 5 1\ntrunc /t 300000\ntrunc /t 0\n"
                 "create /u 644\nwrite /u 0 70000 2\ntrunc /u 0\n")
    outs = {}
    for who, fn in (("rf", rf), ("fs", fs)):
        img = fresh(b, "t.img")
        r = fn(ed, img, sc)
        c = fsck(ed, img)
        outs[who] = [o[2] for o in ops(r.stdout)]
        L("truncate", who, ops(r.stdout), fsck_str(c), c["msgs"])
        res["trunc-" + who] = "%s; %s" % (" ".join(outs[who]), fsck_str(c))
    h = host(sc)
    L("truncate host", ops(h.stdout))
    res["trunc-host"] = " ".join(o[2] for o in ops(h.stdout))
    # open(O_CREAT)
    sc = wscript("ocreat /new 644\n")
    img = fresh(b, "o.img")
    r = rf(ed, img, sc)
    L("ocreat rf returncode", r.returncode, "stdout", r.stdout.strip().splitlines()[:3], "stderr", r.stderr.strip()[:200])
    res["ocreat-rf"] = ("signal %d" % -r.returncode) if r.returncode < 0 else ("rc %d: %s" % (r.returncode, [o[2] for o in ops(r.stdout)]))
    # single write-fault injection
    res.update(faults(ed, b, L))
    return res


def faults(ed, b, L):
    res = {}
    sc = wscript("create /f 644\nwrite /f 0 200000 5\nmkdir /d 755\ncreate /d/g 644\nwrite /d/g 0 6000 6\n", "fault.s")
    for who, fn in (("rf", rf), ("fs", fs)):
        clean = fn(ed, fresh(b, "c.img"), sc)
        W = counts(clean.stdout)[0]
        cd = dump(clean.stdout)
        reported = silent = 0
        dupbad = []
        structbad = 0
        missing = 0
        for n in range(1, W + 1):
            img = fresh(b, "x.img")
            r = fn(ed, img, sc, 1, n)
            results = [o[2] for o in ops(r.stdout)]
            sd = re.search(r"^shutdown = (\S+)", r.stdout, re.M)
            err = any(x != "0" for x in results) or (sd and sd.group(1) != "0")
            c = fsck(ed, img)
            if err:
                reported += 1
            elif ddiff(cd, dump(r.stdout)):
                silent += 1
            if c["dup"]:
                dupbad.append(n)
            if c["struct"]:
                structbad += 1
            if c["missing"]:
                missing += 1
            L("fault", who, n, "results", results, "shutdown", sd.group(1) if sd else "?", fsck_str(c),
              "dumpdiff", ddiff(cd, dump(r.stdout))[:3])
        res["fault-" + who] = ("W=%d: error reported at %d, silent data loss (reported success, tree differs) at %d, "
                               "dup>0 at %s, struct errors at %d, leaks at %d"
                               % (W, reported, silent, dupbad or "none", structbad, missing))
    return res


# ---------------------------------------------------------------- crash prefix
CRASH = """mkdir /d 755
create /d/a 644
write /d/a 0 200000 1
create /b 644
write /b 0 6000 2
link /d/a /c
rename /b /d/b2
unlink /c
mkdir /e 755
create /e/x 644
rename /e /d/e
rename /d/b2 /d/e/x
rmdir /d/e
unlink /d/e/x
rmdir /d/e
trunc /d/a 0
unlink /d/a
"""


def crash(ed):
    L = Log("crash-%s.txt" % ed)
    b = base(ed)
    sc = wscript(CRASH, "crash.s")
    res = {}
    for who, fn in (("rf", rf), ("fs", fs)):
        clean = fn(ed, fresh(b, "c.img"), sc)
        W = counts(clean.stdout)[0]
        cc = fsck(ed, os.path.join(OUT, "c.img"))
        L(who, "clean run", [o[2] for o in ops(clean.stdout)], "W", W, fsck_str(cc), cc["msgs"])
        dup = []
        struct_ = []
        leaks = 0
        kinds = {}
        for k in range(0, W + 1):
            img = fresh(b, "k.img")
            r = fn(ed, img, sc, 3, k)
            c = fsck(ed, img)
            if c["dup"]:
                dup.append(k)
            if c["struct"]:
                struct_.append(k)
            if c["missing"]:
                leaks += 1
            for m in c["msgs"]:
                key = re.sub(r"\d+", "N", m)
                kinds[key] = kinds.get(key, 0) + 1
            L(who, "k", k, "exit", r.returncode, fsck_str(c), c["msgs"][:6])
        res["crash-" + who] = ("W=%d prefixes=%d: dup>0 at %d (%s), structural errors at %d, leaks at %d; clean run %s"
                               % (W, W + 1, len(dup), dup[:12] or "none", len(struct_), leaks, fsck_str(cc)))
        L(who, "message kinds:")
        for kk, v in sorted(kinds.items(), key=lambda x: -x[1]):
            L("   ", v, kk)
        res["crash-" + who + "-kinds"] = sorted(kinds.items(), key=lambda x: -x[1])[:8]
    return res


# ---------------------------------------------------------------- read faults
def rfault(ed):
    L = Log("rfault-%s.txt" % ed)
    b = base(ed)
    setup = wscript("mkdir /d 755\nmkdir /d/s 755\ncreate /d/s/g 644\nwrite /d/s/g 0 7000 4\ncreate /f 644\nwrite /f 0 200000 9\n", "rsetup.s")
    p = fresh(b, "rbase.img")
    r = rf(ed, p, setup)
    L("setup", ops(r.stdout), fsck_str(fsck(ed, p)))
    sc = wscript("verify /d/s/g 0 7000 4\nverify /f 0 200000 9\n", "rtest.s")
    res = {}
    for who, fn in (("rf", rf), ("fs", fs)):
        clean = fn(ed, fresh(p, "c.img"), sc)
        R = counts(clean.stdout)[1]
        L(who, "clean", ops(clean.stdout), "R", R)
        tally = {}
        for n in range(1, R + 1):
            img = fresh(p, "x.img")
            r = fn(ed, img, sc, 2, n)
            results = tuple(o[2] for o in ops(r.stdout))
            c = fsck(ed, img)
            tally[results] = tally.get(results, 0) + 1
            L(who, "n", n, results, fsck_str(c))
            if c["dup"] or c["struct"]:
                L(who, "  image damaged by a read fault:", c["msgs"][:4])
        res["rfault-" + who] = "R=%d: %s" % (R, "; ".join("%s x%d" % ("/".join(k), v) for k, v in sorted(tally.items(), key=lambda x: -x[1])))
    return res


# ---------------------------------------------------------------- semantics
SEM = [
    ("rename file, new name", "create /a 644\nrename /a /b\n"),
    ("rename file over file", "create /a 644\nwrite /a 0 10 1\ncreate /b 644\nrename /a /b\n"),
    ("rename file over dir", "create /a 644\nmkdir /d 755\nrename /a /d\n"),
    ("rename dir over file", "mkdir /d 755\ncreate /a 644\nrename /d /a\n"),
    ("rename dir over empty dir", "mkdir /d 755\ncreate /d/x 644\nmkdir /e 755\nrename /d /e\n"),
    ("rename dir over non-empty dir", "mkdir /d 755\nmkdir /e 755\ncreate /e/x 644\nrename /d /e\n"),
    ("rename dir into own subdir", "mkdir /d 755\nmkdir /d/s 755\nrename /d /d/s/t\n"),
    ("rename dir to other parent (.. and nlinks)", "mkdir /p 755\nmkdir /q 755\nmkdir /p/d 755\nrename /p/d /q/d\nmkdir /q/d/z 755\nrename /q/d/z /p/z\n"),
    ("rename to itself", "create /a 644\nrename /a /a\n"),
    ("rename between two links of one file", "create /a 644\nlink /a /b\nrename /a /b\n"),
    ("rename missing source", "rename /nx /b\n"),
    ("rename, destination parent missing", "create /a 644\nrename /a /nx/b\n"),
    ("rename, destination parent is a file", "create /a 644\ncreate /f 644\nrename /a /f/b\n"),
    ("rename '.' and '..'", "mkdir /d 755\nrename /d/. /e\nrename /d/.. /e\nrename /d /d/..\n"),
    ("rename root", "mkdir /d 755\nrename / /d/r\n"),
    ("rmdir non-empty", "mkdir /d 755\ncreate /d/x 644\nrmdir /d\n"),
    ("rmdir a file", "create /a 644\nrmdir /a\n"),
    ("rmdir root, '.', '..'", "mkdir /d 755\nrmdir /\nrmdir /d/.\nrmdir /d/..\n"),
    ("rmdir missing", "rmdir /nx\n"),
    ("rmdir empty (parent nlink)", "mkdir /d 755\nmkdir /d/e 755\nrmdir /d/e\n"),
    ("mkdir existing", "mkdir /d 755\nmkdir /d 755\ncreate /a 644\nmkdir /a 755\n"),
    ("mkdir parent missing / parent a file", "mkdir /nx/d 755\ncreate /a 644\nmkdir /a/d 755\n"),
    ("mkdir modes", "mkdir /d1 777\nmkdir /d2 1777\nmkdir /d3 2755\nmkdir /d4 0\n"),
    ("link to a directory", "mkdir /d 755\nlink /d /e\n"),
    ("link onto existing name", "create /a 644\ncreate /b 644\nlink /a /b\n"),
    ("link nlink count", "create /a 644\nlink /a /b\nlink /a /c\nunlink /b\n"),
    ("link missing source / into missing dir", "link /nx /b\ncreate /a 644\nlink /a /nx/b\n"),
    ("chmod bits", "create /a 644\nchmod /a 4755\ncreate /b 644\nchmod /b 2755\ncreate /c 644\nchmod /c 1777\ncreate /e 644\nchmod /e 7777\nmkdir /d 755\nchmod /d 1777\n"),
    ("chmod missing", "chmod /nx 644\n"),
    ("unlink a directory", "mkdir /d 755\nunlink /d\n"),
    ("create existing", "create /a 644\ncreate /a 644\n"),
    ("long names (14 / 15 / 30 chars)", "create /abcdefghijklmn 644\ncreate /abcdefghijklmno 644\ncreate /abcdefghijklmnopqrstuvwxyz0123 644\n"),
    ("trailing slash on a file", "create /a 644\nrename /a/ /b\nunlink /a/\n"),
    ("empty path component", "mkdir /d 755\ncreate /d//x 644\n"),
]


def semantics(ed):
    """Each case on a fresh copy of the base image: retro-fuse as root and as
    an ordinary user (RF_UID, as its FUSE front end sets per request), the
    filsys library (fsdrv), the filsys FUSE mount, and a host directory."""
    L = Log("semantics-%s.txt" % ed)
    b = base(ed)
    rows = []
    for name, text in SEM:
        sc = wscript(text, "sem.s")
        cols = {}
        for col in ("rf-root", "rf-user", "fslib", "fuse"):
            img = fresh(b, "s-%s.img" % col)
            if col.startswith("rf"):
                env = dict(os.environ)
                if col == "rf-user":
                    env["RF_UID"] = "100:10"
                r = sh([os.path.join(BIN, "rfdrv-" + ed), "run", img, sc], env=env)
                o = r.stdout + ("\nop 99 SIGNAL = SIG%d" % -r.returncode if r.returncode < 0 else "")
            elif col == "fslib":
                o = fs(ed, img, sc).stdout
            else:
                try:
                    o = fuse(ed, img, sc).stdout
                except RuntimeError as e:
                    o = "op 0 mount = %s" % e
            cols[col] = ([x[2] for x in ops(o)], dump(o), fsck(ed, img))
        h = host(sc)
        cols["host"] = ([x[2] for x in ops(h.stdout)], dump(h.stdout), None)
        L("==", name)
        L("   script:", text.strip().replace("\n", "; "))
        for col, (res, d, c) in cols.items():
            L("   %-7s:" % col, res, fsck_str(c) if c else "", "tree-vs-host:", ddiff(cols["host"][1], d) if col != "host" else "")
        rows.append((name, cols))
    return rows


# ---------------------------------------------------------------- property
def gen(seed, nops, bigtrunc):
    R = random.Random(seed)
    dirs = ["", "/d1", "/d2", "/d1/e"]
    names = ["a", "b", "c", "dd", "e", "d1", "d2"]
    path = lambda: R.choice(dirs) + "/" + R.choice(names)
    offs = [0, 1, 511, 512, 4095, 4096, 5119, 5120, 70000, 70656, 266240]
    out = ["mkdir /d1 755", "mkdir /d2 755", "mkdir /d1/e 755"]
    for _ in range(nops):
        k = R.random()
        if k < .18:
            out.append("create %s 644" % path())
        elif k < .38:
            out.append("write %s %d %d %d" % (path(), R.choice(offs), R.choice([1, 100, 512, 4097, 9000, 70000]), R.randrange(100)))
        elif k < .44:
            out.append("trunc %s %d" % (path(), R.choice([0, 0, 1, 600, 5000, 80000]) if bigtrunc else 0))
        elif k < .54:
            out.append("unlink %s" % path())
        elif k < .62:
            out.append("mkdir %s 755" % path())
        elif k < .68:
            out.append("rmdir %s" % path())
        elif k < .82:
            out.append("rename %s %s" % (path(), path()))
        elif k < .90:
            out.append("link %s %s" % (path(), path()))
        elif k < .94:
            out.append("chmod %s %o" % (path(), R.choice([0o644, 0o600, 0o755, 0o4755, 0o1777])))
        else:
            p = path()
            out.append("verify %s 0 1 0" % p)
    return "\n".join(out) + "\n"


def property_(ed, seeds=range(1, 41), nops=150):
    L = Log("property-%s.txt" % ed)
    b = base(ed)
    os.environ["RF_UID"] = "100:10"   # retro-fuse as an ordinary user, as through FUSE
    tally = {}
    dumps_bad = {"rf": 0, "fs": 0, "fuse": 0}
    fsck_bad = {"rf": [], "fs": [], "fuse": []}
    for seed in seeds:
        sc = wscript(gen(seed, nops, ed == "bsd211"), "prop-%s-%d.s" % (ed, seed))
        h = host(sc)
        hops = ops(h.stdout)
        hd = dump(h.stdout)
        for who, fn in (("rf", rf), ("fs", fs), ("fuse", fuse)):
            img = fresh(b, "p-%s.img" % who)
            r = fn(ed, img, sc)
            c = fsck(ed, img)
            o = ops(r.stdout)
            if r.returncode != 0:
                L(seed, who, "exit", r.returncode, r.stderr[-300:])
            for (n, text, res_h), (_, _, res_x) in zip(hops, o):
                if res_h != res_x:
                    key = (who, text.split()[0], res_h, res_x)
                    tally[key] = tally.get(key, 0) + 1
                    L(seed, who, "line", n, text, "host", res_h, who, res_x)
            if len(o) != len(hops):
                L(seed, who, "ran", len(o), "of", len(hops), "ops")
                tally[(who, "aborted", "", "")] = tally.get((who, "aborted", "", ""), 0) + 1
            dd = ddiff(hd, dump(r.stdout))
            if dd:
                dumps_bad[who] += 1
                L(seed, who, "tree differs from host:", dd[:8])
            if c["dup"] or c["struct"] or c["missing"]:
                fsck_bad[who].append(seed)
                L(seed, who, "fsck", fsck_str(c), c["msgs"][:6])
    return dict(seeds=len(seeds), nops=nops, tally=tally, dumps_bad=dumps_bad, fsck_bad=fsck_bad)


def property_ok(ed, seeds=range(1, 41), nops=150):
    """The property scripts with every operation the host model refuses taken
    out, so that only operations which succeed on a POSIX filesystem remain
    (through FUSE the kernel refuses most of the others before the filesystem
    sees them).  Every program should then succeed at every step, end with
    the host's tree, and leave an fsck-clean image."""
    L = Log("propok-%s.txt" % ed)
    b = base(ed)
    os.environ["RF_UID"] = "100:10"
    res = {w: dict(fail=0, tree=0, fsck=[]) for w in ("rf", "fs", "fuse")}
    for seed in seeds:
        full = wscript(gen(seed, nops, ed == "bsd211"), "pfull-%s-%d.s" % (ed, seed))
        h = host(full)
        keep = [t for (_, t, r) in ops(h.stdout) if r == "0"]
        sc = wscript("\n".join(keep) + "\n", "pok-%s-%d.s" % (ed, seed))
        h = host(sc)
        hd = dump(h.stdout)
        for who, fn in (("rf", rf), ("fs", fs), ("fuse", fuse)):
            img = fresh(b, "q-%s.img" % who)
            r = fn(ed, img, sc)
            c = fsck(ed, img)
            bad = [(n, t, x) for (n, t, x) in ops(r.stdout) if x != "0"]
            if bad or len(ops(r.stdout)) != len(keep):
                res[who]["fail"] += 1
                L(seed, who, "failed ops:", bad[:5], "ran", len(ops(r.stdout)), "of", len(keep))
            dd = ddiff(hd, dump(r.stdout))
            if dd:
                res[who]["tree"] += 1
                L(seed, who, "tree differs from host:", dd[:6])
            if c["dup"] or c["struct"] or c["missing"]:
                res[who]["fsck"].append(seed)
                L(seed, who, "fsck", fsck_str(c), c["msgs"][:6])
    return {w: "seeds with a failed op %d, tree differs %d, fsck not clean %s" % (v["fail"], v["tree"], v["fsck"] or "none")
            for w, v in res.items()}


def main():
    global BIN, FILSYS, OUT
    BIN, FILSYS, OUT = map(os.path.abspath, sys.argv[1:4])
    os.makedirs(OUT, exist_ok=True)
    test, eds = sys.argv[4], sys.argv[5:]
    tests = ["wave1", "crash", "rfault", "semantics", "property"] if test == "all" else [test]
    for ed in eds:
        for t in tests:
            fn = {"wave1": wave1, "crash": crash, "rfault": rfault,
                  "semantics": semantics, "property": property_,
                  "propok": property_ok}[t]
            r = fn(ed)
            print("=====", t, ed)
            if isinstance(r, dict):
                for k, v in r.items():
                    if isinstance(v, dict):
                        for k2, v2 in sorted(v.items(), key=lambda x: str(x[0])):
                            print("  %s %s: %s" % (k, k2, v2))
                    else:
                        print("  %s: %s" % (k, v))
            else:
                for name, cols in r:
                    res = {k: ",".join(v[0]) for k, v in cols.items()}
                    same = len(set(res.values())) == 1 and not any(
                        ddiff(cols["host"][1], v[1]) for k, v in cols.items() if k != "host")
                    print("  %-44s %s%s" % (name, " ".join("%s=%s" % kv for kv in res.items()), "" if same else "  <--"))
                    for k, v in cols.items():
                        if k == "host":
                            continue
                        dd = ddiff(cols["host"][1], v[1])
                        if dd:
                            print("      %s tree vs host: %s" % (k, dd[:4]))
                        c = v[2]
                        if c and (c["dup"] or c["struct"] or c["missing"]):
                            print("      %s fsck: %s %s" % (k, fsck_str(c), c["msgs"][:3]))
            sys.stdout.flush()


if __name__ == "__main__":
    main()
