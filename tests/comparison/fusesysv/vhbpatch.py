#!/usr/bin/env python3
"""vhbpatch.py - craft AT&T UNIX PC volume variants for the label tests.

Usage: python3 -I vhbpatch.py IMAGE SCENARIO

IMAGE is a volume made by disklabel.filsys -t unixpc (60/4/17, slice 2 from
track 2) with a sysvr2 filesystem in slice 2 holding the file /data, whose
512-byte sectors each begin "TAG data NNNNNN" (see mkbase.sh).  The image is
changed in place.  Every scenario writes a bad-block table where the 3.51
driver and filsys look for it: resmap[1] (VHB bytes 96..101) names logical
block 1 (physical sectors 2 and 3 of track 0), a second table block, when
used, is logical block 2 (sectors 4 and 5).  A "bad" sector has its content
moved to the spare sector (sector 16) of its alternate track and is then
overwritten with the bytes "BAD!", so a reader that does not remap it reads
"BAD!" and one that remaps it reads the original.

Cell layout (8 bytes, big-endian): cyl, sector-in-cylinder, alternate
track, nxtind.  Cell 0: a 32-bit checksum word making the 1024-byte block
sum to 0xffffffff, then (bytes 4-5) the next table block, 0 for none.

Scenarios:
  none        resmap[1] length 0: no table
  empty       a table with no entries (cell 0 = ffff ffff 0 0, as on the
              real disks)
  one         one bad sector of /data on cylinder >= 1
  cyl0        one bad sector on cylinder 0 (filesystem block 2, the first
              inode block, physical sector 38)
  many        64 entries for free-space sectors (cells 1-64), then the bad
              /data sector in cell 65 (past the first 512 bytes)
  chain       126 entries and one duplicate fill the first block, which
              links to a second block holding the bad /data sector
  chain128    127 entries fill the first block, which links to a second
              block naming a /data sector the driver never remapped
              (data left in place, junk in the spare)
  nxtcycle    two entries whose nxtind fields point at each other
  loop        OB-3: a block with no end cell, every cell naming one sector,
              linking to itself
  shared      OB-4: two bad /data sectors sent to one alternate track
  altbad      OB-5: a bad sector whose replacement is itself listed bad
  bbtsum      a bad sector with a wrong table checksum
  vhbsum      the VHB checksum off by one (no table)
  vhb512      the VHB checksummed over 512 bytes only, with non-zero
              bytes in its second sector (OB-6)
  vhb1024     non-zero bytes in the VHB's second sector, checksummed over
              1024 bytes as the driver does (as on the 3.51 floppies)
  oldstyle    the partition table in the old form (flag 0x08 clear,
              16-bit start track and 16-bit block count per slot)
  gap         slices 1 and 3 present, slot 2 empty, filesystem in slice 3
              (made by mkbase.sh gap; this scenario only reports)
"""
import struct
import sys

SPT = 17


def be16(b, o):
    return struct.unpack_from(">H", b, o)[0]


def put16(b, o, v):
    struct.pack_into(">H", b, o, v & 0xffff)


def put32(b, o, v):
    struct.pack_into(">I", b, o, v & 0xffffffff)


def finish(block, n=1024, at=0):
    """Make the 32-bit big-endian words of block[0:n] sum to 0xffffffff by
    setting the word at offset `at`."""
    put32(block, at, 0)
    s = sum(struct.unpack_from(">%dI" % (n // 4), block, 0)) & 0xffffffff
    put32(block, at, (0xffffffff - s) & 0xffffffff)


class Vol:
    def __init__(self, path):
        self.path = path
        self.d = bytearray(open(path, "rb").read())
        v = self.d
        self.cyls, self.heads, self.psectrk, self.pseccyl = struct.unpack_from(">4H", v, 14)
        assert self.psectrk == SPT

    def save(self):
        tmp = self.path + ".tmp"
        with open(tmp, "wb") as f:
            f.write(self.d)
        import os
        os.replace(tmp, self.path)

    def sector(self, p):
        return self.d[p * 512:(p + 1) * 512]

    def setsector(self, p, data):
        assert len(data) == 512
        self.d[p * 512:(p + 1) * 512] = data

    def find_tag(self, n):
        tag = b"TAG data %06d" % n
        i = self.d.find(tag)
        assert i >= 0 and i % 512 == 0, (n, i)
        return i // 512

    def make_bad(self, p, alt_track):
        """Move sector p to the spare of alt_track, overwrite p, return cell."""
        spare = alt_track * SPT + SPT - 1
        self.setsector(spare, bytes(self.sector(p)))
        self.setsector(p, b"BAD!" * 128)
        return (p // self.pseccyl, p % self.pseccyl, alt_track)

    def write_bbt(self, blocks):
        """blocks: list of cell lists; block k goes to logical block 1+k
        (physical sectors 2+2k, 3+2k on track 0)."""
        for k, cells in enumerate(blocks):
            b = bytearray(1024)
            nxt = 2 + k if k + 1 < len(blocks) else 0
            put16(b, 4, nxt)
            for i, c in enumerate(cells, start=1):
                for j, x in enumerate(c):
                    put16(b, 8 * i + 2 * j, x)
            finish(b)
            self.d[(2 + 2 * k) * 512:(4 + 2 * k) * 512] = b
        self.set_resmap(1, len(blocks))

    def set_resmap(self, blk, n):
        put32(self.d, 96, blk)
        put16(self.d, 100, n)
        self.finish_vhb()

    def finish_vhb(self):
        b = bytearray(self.d[0:1024])
        finish(b, 1024, 4)
        self.d[0:1024] = b


def fillers(v, n):
    """n sectors in the free space of slice 2 (sectors 1-5 of the first
    track of cylinders 30-59), used as extra bad sectors whose content is
    moved to their spares, so that a reader that remaps them and one that
    does not both read the free space they hold, and only /data decides."""
    out = []
    for sec in range(1, 6):
        for cyl in range(30, 60):
            out.append(cyl * v.pseccyl + sec)
    return out[:n]


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    v = Vol(sys.argv[1])
    sc = sys.argv[2]
    # Alternate tracks: the last tracks of the disk, beyond the filesystem's
    # data (mkbase.sh fills only the start of slice 2).
    last = v.cyls * v.heads - 1
    if sc == "none":
        v.set_resmap(0, 0)
    elif sc == "empty":
        v.write_bbt([[]])
    elif sc == "one":
        p = v.find_tag(150)
        assert p // v.pseccyl >= 1
        v.write_bbt([[v.make_bad(p, last)]])
    elif sc == "cyl0":
        p = 2 * SPT + 4             # slice 2 starts at track 2: block 2 = sectors 38, 39
        assert p // v.pseccyl == 0
        v.write_bbt([[v.make_bad(p, last)]])
    elif sc == "many":
        cells = [v.make_bad(s, last - 1 - i) for i, s in enumerate(fillers(v, 64))]
        p = v.find_tag(150)
        cells.append(v.make_bad(p, last))
        v.write_bbt([cells])
    elif sc == "chain128":
        # 127 entries fill the first block (no end cell), which links to a
        # second block holding a 128th entry for a /data sector.  The 3.51
        # driver holds 127 entries (bb[1..szbb-1], szbb = HDMAXBADBLK = 128):
        # it reports "Bad block table overflow" and never reads the second
        # block, so on the machine that sector was never remapped: its data
        # stays in place, and the spare holds junk.
        cells = [v.make_bad(s, last - 1 - i) for i, s in enumerate(fillers(v, 127))]
        p = v.find_tag(150)
        spare = last * SPT + SPT - 1
        v.setsector(spare, b"JUNK" * 128)
        v.write_bbt([cells, [(p // v.pseccyl, p % v.pseccyl, last)]])
    elif sc == "chain":
        # 126 entries and a duplicate fill the first block; the second block
        # holds the /data sector.  The driver skips the duplicate (j does not
        # advance), so it has room for the 127th entry and reads block 2.
        cells = [v.make_bad(s, last - 1 - i) for i, s in enumerate(fillers(v, 126))]
        cells.append(cells[0])
        p = v.find_tag(150)
        v.write_bbt([cells, [v.make_bad(p, last)]])
    elif sc == "nxtcycle":
        p = v.find_tag(150)
        q = v.find_tag(151)
        c1 = v.make_bad(p, last) + (2,)
        c2 = v.make_bad(q, last - 1) + (1,)
        v.write_bbt([[c1, c2]])
    elif sc == "loop":
        p = v.find_tag(150)
        c = v.make_bad(p, last)
        b = bytearray(1024)
        put16(b, 4, 1)              # next table block: itself
        for i in range(1, 128):
            for j, x in enumerate(c):
                put16(b, 8 * i + 2 * j, x)
        finish(b)
        v.d[2 * 512:4 * 512] = b
        v.set_resmap(1, 1)
    elif sc == "shared":
        p = v.find_tag(150)
        q = v.find_tag(151)
        c1 = v.make_bad(p, last)
        c2 = v.make_bad(q, last)    # overwrites the spare: p's data is lost
        v.write_bbt([[c1, c2]])
    elif sc == "altbad":
        p = v.find_tag(150)
        c1 = v.make_bad(p, last)
        spare = last * SPT + SPT - 1
        c2 = (spare // v.pseccyl, spare % v.pseccyl, last - 1)
        v.write_bbt([[c1, c2]])
    elif sc == "bbtsum":
        p = v.find_tag(150)
        v.write_bbt([[v.make_bad(p, last)]])
        v.d[2 * 512 + 1000] ^= 1    # one bit in an unused cell
    elif sc == "vhbsum":
        v.set_resmap(0, 0)
        v.d[600] ^= 1
    elif sc == "vhb512":
        v.set_resmap(0, 0)
        v.d[600:604] = b"cpio"
        b = bytearray(v.d[0:512])
        finish(b, 512, 4)
        v.d[0:512] = b
    elif sc == "vhb1024":
        v.set_resmap(0, 0)
        v.d[600:604] = b"cpio"
        v.finish_vhb()
    elif sc == "oldstyle":
        # Old form: each slot is a 16-bit start track and a 16-bit count of
        # 1 KiB blocks.  Slice 0: tracks 0-1 (16 blocks); slice 1: track 1;
        # slice 2: from track 2 to the end.
        v.set_resmap(0, 0)
        v.d[22] &= ~0x08 & 0xff
        ntr = v.cyls * v.heads
        slots = [(0, 8), (1, 8), (2, (ntr - 2) * 8)]
        for i in range(16):
            s, c = slots[i] if i < len(slots) else (0, 0)
            put16(v.d, 26 + 4 * i, s)
            put16(v.d, 28 + 4 * i, c)
        v.finish_vhb()
    elif sc == "gap":
        pass
    else:
        sys.exit("unknown scenario " + sc)
    v.save()


if __name__ == "__main__":
    main()
