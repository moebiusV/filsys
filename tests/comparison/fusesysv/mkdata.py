#!/usr/bin/env python3
"""mkdata.py - make the input files ops.sh writes (fixed seed, so every run
and every program gets the same bytes).

Usage: python3 -I mkdata.py DATADIR
"""
import os
import random
import sys

SIZES = [1, 511, 512, 1023, 1024, 5120, 5121, 10240, 10241, 136192, 272384,
         272385, 1048576, 3145728]


def main():
    d = sys.argv[1]
    os.makedirs(d, exist_ok=True)
    rnd = random.Random(1987)
    for n in SIZES:
        with open(os.path.join(d, "r%d" % n), "wb") as f:
            f.write(bytes(rnd.getrandbits(8) for _ in range(n)))


if __name__ == "__main__":
    main()
