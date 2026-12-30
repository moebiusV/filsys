#!/usr/bin/env python3
# SPDX-License-Identifier: ISC
"""format-matrix.py -- derive and cross-check the format, UFS-tell, and
disklabel matrices directly from the C sources:

  - filsys_names.c   (formats[], aliases)
  - filsys_format.c  (filsys_desc_t prototypes and filsys_getformat() overrides)
  - filsys_detect.c  (classes[], extra_arches[])
  - v7fs.h           (SysV magic/state offsets, NICFREE constants)
  - ffsfs.c          (SB_* offsets, ffs_sb_tells[])
  - label.c          (kinds[])

Usage:
    python3 tools/judge/format-matrix.py --diff
    python3 tools/judge/format-matrix.py --verify
    python3 tools/judge/format-matrix.py --diff --verify
"""
import argparse
import collections
import os
import re
import sys


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//.*", "", text)
    return text


def parse_enums(text):
    """Collect simple integer constants from enum { ... } blocks."""
    raw = {}
    for block in re.findall(r"\benum\s*\{([^}]*)\}", text, flags=re.S):
        nxt = 0
        for item in block.split(","):
            item = item.strip()
            if not item:
                continue
            m = re.match(r"^([A-Za-z_]\w*)\s*(?:=\s*(.+))?$", item, flags=re.S)
            if not m:
                continue
            name, expr = m.group(1), m.group(2)
            if expr is None:
                raw[name] = str(nxt)
                nxt += 1
            else:
                raw[name] = expr.strip()
                try:
                    val = eval_c_expr(raw[name], raw)
                    nxt = val + 1
                except Exception:
                    nxt = 0
    vals = {}
    for k in raw:
        try:
            vals[k] = eval_c_expr(raw[k], {**raw, **vals})
        except Exception:
            pass
    return vals


def eval_c_expr(expr, sym, depth=0):
    if depth > 12:
        raise ValueError(expr)
    e = expr.strip()
    e = re.sub(r"\b(0x[0-9a-fA-F]+|\d+)[uUlL]+\b", r"\1", e)
    def repl(m):
        name = m.group(0)
        if name in sym:
            v = sym[name]
            return str(v) if isinstance(v, int) else f"({eval_c_expr(v, sym, depth + 1)})"
        raise KeyError(name)
    e = re.sub(r"\b[A-Za-z_]\w*\b", repl, e)
    e = e.replace("/", "//")
    if not re.fullmatch(r"[\d\s+\-*/()<>|&~xXa-fA-F]+", e):
        raise ValueError(e)
    return int(eval(e, {"__builtins__": {}}, {}))


def parse_names(root):
    src = strip_comments(open(os.path.join(root, "filsys_names.c")).read())
    aliases = {}
    for m in re.finditer(r"static const char \*const\s+(\w+)\[\]\s*=\s*\{([^}]*)\}", src):
        aliases[m.group(1)] = re.findall(r'"([^"]+)"', m.group(2))
    rows = []
    block = re.search(r"static const filsys_format_t formats\[\]\s*=\s*\{(.*?)\};", src, flags=re.S)
    if not block:
        raise RuntimeError("formats[] not found in filsys_names.c")
    for m in re.finditer(r'\{\s*(FILSYS_\w+)\s*,\s*"([^"]+)"\s*,\s*(\w+)\s*\}', block.group(1)):
        ed, name, al = m.groups()
        rows.append({"edition": ed, "name": name, "aliases": aliases.get(al, [])})
    return rows


def parse_desc_inits(body, syms):
    d = {}
    for m in re.finditer(r"\.(\w+)\s*=\s*([^,}]+)", body):
        k, v = m.group(1), m.group(2).strip()
        if v.startswith('"') and v.endswith('"'):
            d[k] = v[1:-1]
        elif v.startswith("&"):
            d[k] = v[1:]
        else:
            try:
                d[k] = eval_c_expr(v, syms)
            except Exception:
                d[k] = v
    return d


def parse_formats(root, v7_syms, ffs_syms):
    src = strip_comments(open(os.path.join(root, "filsys_format.c")).read())
    syms = {**v7_syms, **ffs_syms, **parse_enums(src)}
    # Add known magic constants referenced by filsys_format.c
    for h in ("v1fs.h", "pdp7fs.h", "ffs.h", "v7fs.h"):
        hp = os.path.join(root, h)
        if os.path.exists(hp):
            syms.update(parse_enums(strip_comments(open(hp).read())))
    bases = {}
    for m in re.finditer(r"static const filsys_desc_t\s+(\w+)\s*=\s*\{(.*?)\};", src, flags=re.S):
        bases[m.group(1)] = parse_desc_inits(m.group(2), syms)
    fn = re.search(r"filsys_desc_t filsys_getformat\(int edition\)\s*\{(.*?)\n\}", src, flags=re.S)
    if not fn:
        raise RuntimeError("filsys_getformat() not found in filsys_format.c")
    descs = {}
    for m in re.finditer(r"case\s+(FILSYS_\w+)\s*:\s*(.*?)(?=case\s+FILSYS_|default:)", fn.group(1), flags=re.S):
        ed, body = m.group(1), m.group(2)
        rm = re.search(r"return\s+(\w+)\s*;", body)
        cp = re.search(r"memcpy\s*\(\s*&f\s*,\s*&(\w+)", body)
        if rm and rm.group(1) in bases:
            d = dict(bases[rm.group(1)])
        elif cp and cp.group(1) in bases:
            d = dict(bases[cp.group(1)])
            for am in re.finditer(r"\bf\.(\w+)\s*=\s*([^;]+);", body):
                k, v = am.group(1), am.group(2).strip()
                if v.startswith('"') and v.endswith('"'):
                    d[k] = v[1:-1]
                elif v.startswith("&"):
                    d[k] = v[1:]
                else:
                    try:
                        d[k] = eval_c_expr(v, syms)
                    except Exception:
                        d[k] = v
        else:
            continue
        descs[ed] = d
    return descs


def parse_detect(root):
    src = strip_comments(open(os.path.join(root, "filsys_detect.c")).read())
    classes = {}
    cb = re.search(r"classes\[FILSYS_CLASSES\]\s*=\s*\{(.*?)\n\};", src, flags=re.S)
    if not cb:
        raise RuntimeError("classes[] not found in filsys_detect.c")
    for m in re.finditer(
        r'\[\s*(FILSYS_CLASS_\w+)\s*\]\s*=\s*\{\s*"([^"]+)"\s*,\s*\{\s*([^}]+)\}\s*,\s*([^,]+),\s*([^,]+),\s*([^}]+)\}',
        cb.group(1),
    ):
        cid, name, eds, bsz, fm, how = m.groups()
        ed_list = [e.strip() for e in eds.split(",") if e.strip() != "-1"]
        classes[cid] = {
            "name": name,
            "editions": ed_list,
            "blocksize": bsz.strip(),
            "freemap": fm.strip(),
            "how": how.strip(),
        }
    extra = []
    eb = re.search(r"extra_arches\[\]\s*=\s*\{(.*?)\n\};", src, flags=re.S)
    if eb:
        for m in re.finditer(r'\{\s*(FILSYS_\w+)\s*,\s*"([^"]+)"\s*\}', eb.group(1)):
            extra.append((m.group(1), m.group(2)))
    return classes, extra


def parse_ffs(root):
    src = strip_comments(open(os.path.join(root, "ffsfs.c")).read())
    ffs_h = strip_comments(open(os.path.join(root, "ffs.h")).read())
    syms = parse_enums(ffs_h + "\n" + src)     # SB_MAGIC is made from ffs.h
    sb_offsets = {k: v for k, v in syms.items() if k.startswith("SB_")}
    tells = []
    for table in ("ffs_sb_early", "ffs_sb_tells"):
        tb = re.search(r"static const struct ffs_sb_tell %s\[\]\s*=\s*\{(.*?)\n\};" % table,
                       src, flags=re.S)
        if not tb:
            raise RuntimeError(f"{table}[] not found in ffsfs.c")
        for m in re.finditer(
            r'\{\s*(SB_\w+)\s*,\s*(\d+)\s*,\s*(T_\w+)\s*,\s*(T_\w+)\s*,\s*(\d+)\s*,\s*([^,]+),\s*([^,]+),\s*"([^"]+)"\s*\}',
            tb.group(1),
        ):
            off_sym, wid, scope, op, is_fmt, allow, val, name = m.groups()
            tells.append({
                "off_sym": off_sym,
                "off": sb_offsets.get(off_sym),
                "width": int(wid),
                "scope": scope,
                "op": op,
                "is_format": int(is_fmt),
                "allow": allow.strip(),
                "val": val.strip(),
                "name": name,
            })
    return syms, sb_offsets, tells


def parse_labels(root):
    src = strip_comments(open(os.path.join(root, "label.c")).read())
    kb = re.search(r"static const struct label_kind\s*\{.*?\}\s*kinds\[\]\s*=\s*\{(.*?)\n\};", src, flags=re.S)
    if not kb:
        raise RuntimeError("kinds[] not found in label.c")
    rows = []
    for m in re.finditer(
        r'\{\s*"([^"]+)"\s*,\s*(\w+)\s*,\s*(\w+)\s*,\s*(\w+)\s*,\s*(\w+)\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*(0x[0-9a-fA-F]+|\d+)\s*,\s*(\d+)\s*\}',
        kb.group(1),
    ):
        name, table, slices, bind, write, active, fstype, mbr, mbr_slice = m.groups()
        rows.append({
            "name": name,
            "table": table,
            "slices": slices,
            "bind": bind,
            "write": write,
            "has_active": int(active),
            "bsd_fstype": int(fstype),
            "mbr_type": int(mbr, 0),
            "mbr_slice_type": int(mbr_slice),
        })
    return rows


def s5_sb_offsets(pack4, nicfree, has_dinfo=False, has_state=False, magic_off=None, state_off=500):
    fsize = 4 if pack4 else 2
    nfree = 8 if pack4 else 6
    free = 12 if pack4 else 8
    ninode = free + 4 * nicfree
    inode = ninode + 2
    time_off = inode + 200 + 4 + (2 if pack4 else 0)
    tfree = time_off + 4 + (8 if has_dinfo else 0)
    fields = {
        "s_isize": (0, 2), "s_fsize": (fsize, 4), "s_nfree": (nfree, 2),
        "s_free": (free, 4 * nicfree), "s_ninode": (ninode, 2), "s_inode": (inode, 200),
        "s_fmod": (time_off - 2, 1), "s_time": (time_off, 4),
        "s_tfree": (tfree, 4), "s_tinode": (tfree + 4, 2),
    }
    if has_dinfo:
        fields["s_dinfo"] = (time_off + 4, 8)
    if has_state:
        fields["s_state"] = (state_off, 4)
    if magic_off is not None:
        fields["s_magic"] = (magic_off, 4)
        fields["s_type"] = (magic_off + 4, 4)
    return fields


def bo_label(bo):
    return {"bo_le": "le", "bo_be": "be", "bo_me": "me"}.get(str(bo), str(bo))


def fmt_sb_off(d):
    if d.get("name") == "pdp7" or d.get("name") == "v1":
        return 0
    if d.get("name") == "ufs2":
        return 65536
    if d.get("name") == "ufs1":
        return 8192
    if d.get("dyn_bsize"):
        return 512
    return int(d.get("bsize", 512))


def fmt_magic_off(d):
    if not d.get("magic"):
        return None
    if d.get("name") in ("ufs1", "ufs2"):
        return 1372
    return int(d.get("magic_off", 0))


def ufs_collisions(sb_offsets, tells):
    # Known flavor-specific overlaps from ffsfs.c enum + ffs_sb_tells[]
    owners = collections.defaultdict(list)
    def claim(off, width, owner, name):
        for b in range(off, off + width):
            owners[b].append((owner, name))
    for k, off in sb_offsets.items():
        if k in ("SB_MAGIC", "SB_SBLOCKLOC", "SB_CSTOTAL64", "SB_TIME64", "SB_SNAPINUM", "SB_MINFREE_"):
            continue
        w = 8 if k in ("SB_SBLOCKACTUALLOC", "SB_PROVIDERSIZE", "SB_FSID") else 1 if k in ("SB_FMOD", "SB_CLEAN", "SB_OLDFLAGS", "SB_JOURNAL_VERSION", "SB_JOURNAL_LOCATION") else 4
        owner = ("freebsd" if "FBSD" in k or k in ("SB_METACKHASH", "SB_SBLOCKACTUALLOC", "SB_PROVIDERSIZE")
                 else "openbsd" if "OBSD" in k
                 else "netbsd" if "JOURNAL" in k
                 else "solaris" if "SUN" in k
                 else "bsd" if k == "SB_FLAGS_BSD"
                 else "common")
        claim(off, w, owner, k)
    seen = set()
    rows = []
    for b in sorted(owners):
        entries = tuple(sorted(set(owners[b])))
        if len({o for o, _ in entries}) > 1 and entries not in seen:
            seen.add(entries)
            rows.append((b, entries))
    return rows


def sysv_collisions(v7_syms):
    m4 = v7_syms.get("V7_SYSV_MAGIC_OFF", 504)
    m2 = v7_syms.get("V7_SYSV_MAGIC_OFF2", 496)
    st = v7_syms.get("V7_SYSV_STATE_OFF", 500)
    nf = v7_syms.get("V7_NICFREE", 50)
    r2 = s5_sb_offsets(False, nf, has_dinfo=True, magic_off=m2)
    r4 = s5_sb_offsets(True, nf, has_dinfo=True, has_state=True, magic_off=m4, state_off=st)
    hits = []
    for k2, (o2, s2) in r2.items():
        for k4, (o4, s4) in r4.items():
            if k2 != k4 and o2 < o4 + s4 and o4 < o2 + s2 and o2 >= m2:
                hits.append((max(o2, o4), f"svr2-p2:{k2}@{o2}+{s2}", f"svr4-p4:{k4}@{o4}+{s4}"))
    return hits


def build_buckets(names, descs, extra_arches):
    buckets = collections.defaultdict(list)
    for row in names:
        ed = row["edition"]
        d = descs.get(ed)
        if not d:
            continue
        sb_off = fmt_sb_off(d)
        bsz = 0 if row["name"] in ("ufs1", "ufs2") else ("dyn" if d.get("dyn_bsize") else int(d.get("bsize", 0)))
        bo = bo_label(d.get("bo", "?"))
        magic = d.get("magic") or 0
        moff = fmt_magic_off(d)
        fm = "ffs-cg" if row["name"] in ("ufs1", "ufs2") else ("v8-sb" if d.get("sb_decode") else ("bitmap" if row["name"] == "v1" else ("pdp7-list" if row["name"] == "pdp7" else "list")))
        label = f"{row['name']}({bo})"
        buckets[(sb_off, str(bsz), magic, moff, fm)].append(label)
        for ea_ed, ea_arch in extra_arches:
            if ea_ed == ed:
                buckets[(sb_off, str(bsz), magic, moff, fm)].append(f"{row['name']}-{ea_arch}")
    return buckets


def verify_all(names, descs, classes, tells, labels):
    errors = []
    class_eds = {e for c in classes.values() for e in c["editions"]}
    for row in names:
        ed = row["edition"]
        if ed not in descs:
            errors.append(f"edition {ed} ({row['name']}) missing from filsys_getformat() in filsys_format.c")
        if ed not in class_eds:
            errors.append(f"edition {ed} ({row['name']}) missing from classes[] in filsys_detect.c")
    for t in tells:
        if t["off"] is None:
            errors.append(f"ffs_sb_tells[] symbol {t['off_sym']} unresolved in ffsfs.c")
    for k in labels:
        if k["table"] == "NULL":
            errors.append(f"label kind '{k['name']}' has NULL .table in label.c")
        if k["write"] == "NULL":
            errors.append(f"label kind '{k['name']}' has NULL .write in label.c")
    return errors


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", default=os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..")))
    ap.add_argument("--diff", action="store_true", help="Print collisions, signature buckets, labels, and ties")
    ap.add_argument("--verify", action="store_true", help="Fail if any C table is missing entries or unresolved")
    args = ap.parse_args()
    if not args.diff and not args.verify:
        args.diff = True

    root = args.root
    v7_syms = parse_enums(strip_comments(open(os.path.join(root, "v7fs.h")).read()))
    ffs_syms, sb_offsets, tells = parse_ffs(root)
    names = parse_names(root)
    descs = parse_formats(root, v7_syms, ffs_syms)
    classes, extra_arches = parse_detect(root)
    labels = parse_labels(root)

    if args.diff:
        print("=== 1. UFS field-offset collisions & ffs_sb_tells[] (from ffsfs.c) ===")
        for b, entries in ufs_collisions(sb_offsets, tells):
            print(f"  byte {b:4d}: " + ", ".join(f"{o}.{f}" for o, f in entries))
        print(f"  declarative ffs_sb_early[] + ffs_sb_tells[]: {len(tells)} entries")

        print("\n=== 2. SysV R2 (pack2) vs R4 (pack4) tail collisions (from v7fs.h) ===")
        for b, a, c in sysv_collisions(v7_syms):
            print(f"  byte {b:4d}: {a}  <-->  {c}")

        print("\n=== 3. Edition signature buckets (from filsys_format.c + filsys_detect.c) ===")
        buckets = build_buckets(names, descs, extra_arches)
        for (sb_off, bsz, magic, moff, fm), members in sorted(buckets.items()):
            ms = f"0x{magic:x}@{moff}" if magic else "no-magic"
            print(f"  [{sb_off:5d} bs={bsz:>4s} {ms:<16s} {fm:<9s}] {', '.join(members)}")

        print("\n=== 4. Disk labels (from label.c kinds[]) ===")
        for k in labels:
            mbr = f"0x{k['mbr_type']:02x}" if k["mbr_type"] else "-"
            print(f"  {k['name']:<10s} active={k['has_active']} bsd_fstype={k['bsd_fstype']} mbr={mbr:<4s} mbr_slice={k['mbr_slice_type']} write={k['write']}")

        print("\n=== 5. Known irreducible tie classes ===")
        print("  v7|sysiii    : stale totals, no broken_name, no FIFO/mux inode, no label (TIE_SUPER: ro ok, rw refused)")
        print("  v7|coherent  : s_nfree <= 50, s_free[50] == 0, stale totals, no 0-count chain end")
        print("  v8|v9|v10    : VAX LE 1K list or 4K bitmap: TIE_MODES (bit 01000 ISVTX vs ICONC)")
        print("  bsd29|bsd211 : shared superblock; ambiguous only if root dir and walk show neither")
        print("  ufs1|ufs2    : flavour tells absent/conflicting (format=FLM_ALL; MBR type or -o system= picks)")

    if args.verify:
        errors = verify_all(names, descs, classes, tells, labels)
        if errors:
            print("\nVERIFY FAILED:", file=sys.stderr)
            for e in errors:
                print(f"  - {e}", file=sys.stderr)
            return 1
        print(f"\nVERIFY OK: {len(names)} editions, {len(classes)} classes, {len(tells)} UFS SB tells, {len(labels)} label kinds.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
