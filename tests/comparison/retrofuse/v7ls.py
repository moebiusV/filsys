#!/usr/bin/env python3
"""v7ls.py IMAGE INO... - print raw V7 (PDP-11 byte order) inodes and, for
directories, their entries, straight from the image bytes (no filesystem code)."""
import struct, sys
d = open(sys.argv[1], 'rb').read()
def inode(n):
    o = 1024 + (n - 1) * 64
    b = d[o:o + 64]
    mode, nlink = struct.unpack('<Hh', b[:4])
    hi, lo = struct.unpack('<HH', b[8:12])
    addr = [b[12 + 3 * i] << 16 | b[13 + 3 * i] | b[14 + 3 * i] << 8 for i in range(13)]
    return mode, nlink, hi << 16 | lo, addr
for n in map(int, sys.argv[2:]):
    m = inode(n)
    print(n, 'mode', oct(m[0]), 'nlink', m[1], 'size', m[2], 'addr', m[3][:4])
    if m[0] & 0o170000 == 0o40000 and m[3][0]:
        db = d[m[3][0] * 512:m[3][0] * 512 + min(m[2], 512)]
        print('   ', [(struct.unpack('<H', db[i:i + 2])[0], db[i + 2:i + 16].rstrip(b'\0').decode()) for i in range(0, len(db), 16)])
