#!/usr/bin/env python3
"""propsum.py OUT ED - summarise rfcmp's property log: per program, the first
operation in each seed whose result differs from the host model, grouped."""
import re, sys, collections
out, ed = sys.argv[1], sys.argv[2]
first = {}
fsck = collections.defaultdict(list)
trees = collections.defaultdict(list)
for l in open("%s/property-%s.txt" % (out, ed)):
    m = re.match(r"(\d+) (\w+) line (\d+) (.*) host (\S+) \w+ (\S+)$", l.rstrip())
    if m:
        seed, who = int(m.group(1)), m.group(2)
        if (seed, who) not in first:
            first[(seed, who)] = (int(m.group(3)), m.group(4), m.group(5), m.group(6))
        continue
    m = re.match(r"(\d+) (\w+) fsck (.*)", l)
    if m:
        fsck[m.group(2)].append((int(m.group(1)), m.group(3)[:160]))
    m = re.match(r"(\d+) (\w+) tree differs from host: (.*)", l)
    if m:
        trees[m.group(2)].append((int(m.group(1)), m.group(3)[:200]))
for who in ("rf", "fs", "fuse"):
    seeds = sorted(s for s, w in first if w == who)
    print("%s: seeds with a result different from the host: %d" % (who, len(seeds)))
    kinds = collections.Counter()
    for s in seeds:
        n, text, h, x = first[(s, who)]
        kinds[(text.split()[0], h, x)] += 1
    for k, v in kinds.most_common():
        ex = [s for s in seeds if (first[(s, who)][1].split()[0], first[(s, who)][2], first[(s, who)][3]) == k][:3]
        print("   first difference %-8s host=%-9s %s=%-9s x%d  e.g. seed %s line %d: %s" % (
            k[0], k[1], who, k[2], v, ex[0], first[(ex[0], who)][0], first[(ex[0], who)][1]))
    print("   tree differs at end: %d seeds; fsck not clean: %d seeds %s" % (
        len(trees[who]), len(fsck[who]), [s for s, _ in fsck[who]][:10]))
