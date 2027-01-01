# Bugs of the original systems that filsys does not have

Reading old disks means reading the code that wrote them, and that code had
bugs.  A comment that says something the code does not do is one of them:
whoever reads the source to learn the format is misled, and we were.  This
file lists each bug we have found in the original sources that filsys is
immune to: what the original did, what it cost, and what filsys
does instead, with the place in filsys that does it and the test that proves
it.  The one-line list is in the README, under "Bugs of the originals".

Each entry was found by reading the original source, not inferred from
behaviour; the source file is named relative to its own tree.  The trees:

- 2.11BSD: the TUHS Unix Tree, <https://www.tuhs.org/cgi-bin/utree.pl?file=2.11BSD>.
- AT&T UNIX PC (3B1, 7300) 3.51: `unix-pc-src-v-3.51.zip` on Bitsavers,
  <http://bitsavers.org/bits/ATT/unixPC/system_software_3.51/>.
- AT&T System V Release 4 (i386): <https://github.com/calmsacibis995/svr4-src>.
- Research V7: the TUHS Unix Tree.
- RetroBSD: <https://github.com/RetroBSD/retrobsd>, commit e7a6580.

At the end are the behaviours filsys keeps although they look like flaws,
because data on real disks depends on them, and bugs in later readers of
these disks (the Linux driver, plan9port).

## 2.11BSD

<a id="ob-1"></a>
### OB-1  An unsorted bad-sector table leaves sectors unreplaced

- **Original:** `usr.sbin/bad144/bad144.c` writes the DEC STD 144 table's
  entries in the order it is given them.  The kernel's lookup,
  `isbad()` in `sys/pdpuba/dkbad.c`, walks the entries and stops at the
  first one above the sector it seeks (`if (blk < bblk || bblk < 0) break`),
  so it assumes them sorted.
- **Cost:** a bad sector listed after a higher one is never found.  The drive
  reports it bad, the driver does not revector it, and every read or write of
  it fails, although the table says it has a replacement.
- **filsys:** sorts the table and replaces every entry; a sector listed twice
  makes the track no table at all (zeroes on the last track look like that).
  `label.c`, `bsd211_bad144`.
- **Test:** "bad144: an unsorted table (which isbad() half misses) replaces
  every entry".

<a id="ob-18"></a>
### OB-18  rename over a directory leaves its parent one link high

- **Original:** `rename()` in `sys/ufs_syscalls.c`, replacing an empty
  directory, drops the replaced directory's link count to 0 and truncates
  it, but never lowers its parent's count for the `..` that goes with it.
  Across parents the moved directory's new `..` raises the parent by one
  ("dp->i_nlink++"), so the parent ends one high either way.  4.4BSD's
  `ufs_rename` has the missing decrement.
- **Cost:** the parent's count stays one high, and 2.11's `rmdir`, which
  requires `i_nlink == 2`, refuses the parent with ENOTEMPTY once it is
  empty, until fsck corrects the count.
- **filsys:** lowers the parent's count after the replaced directory is gone
  (`filsys.c`, `filsys_rename_in`).
- **Test:** "a directory renamed over an empty one leaves the parent's count
  right", and the crash and fault mutator `rename_dir_over`.

<a id="ob-2"></a>
### OB-2  The xp driver finds the bad-sector table through partition h

- **Original:** `sys/pdpuba/xp.c` reads the table at
  `ncyl * nspc - nsect` through the `h` partition, with the comment "XXX -
  The 'h' partition is used below to access the bad block area.  This will
  almost certainly be wrong if the user has defined another partition to span
  the entire drive including the bad block area."  `hk.c` uses `c` instead,
  and says so.
- **Cost:** with a disklabel whose `h` does not start at sector 0 and cover
  the drive, the driver reads some other sector as the bad-sector table and
  revectors the wrong sectors, or none.
- **filsys:** reads the table at its absolute place on the disk, whatever the
  partitions are.  `label.c`, `bsd211_bad144`.

## RetroBSD

<a id="ob-19"></a>
### OB-19  fsutil's check reads indirect blocks as 16-bit numbers

- **Original:** `scan_indirect_block()` in `tools/fsutil/check.c` steps
  through an indirect block two bytes at a time.  A block number is a
  `daddr_t`, 32 bits, 256 to the block (`sys/include/fs.h`, `NINDIR`;
  `tools/fsutil/file.c` reads them so).  The block listing in `fsutil.c`
  reads 16 bits too.
- **Cost:** once a file or directory with an indirect block uses blocks
  numbered 65536 or more (past 64 MB), `--check` reports the high half of each
  number as a bad or duplicated block, or crashes on it, and `--check --fix`
  clears the inode.
  On a sound volume of 70,103 files it cleared every directory with an
  indirect block and left 3 files.
- **filsys:** reads the 32-bit numbers (`blocktree.c`).  Proven by
  `retrobsd_tests` in `test_tools.c`, and by `tools/judge/retrobsd.sh`
  against a copy of `check.c` with the two lines corrected.

## AT&T UNIX PC (3B1) 3.51

<a id="ob-3"></a>
### OB-3  A looping bad-block table hangs the disk driver

- **Original:** `gdldbbtbl()` in `uts/kern/io/gd.c` follows the chain of
  bad-block table blocks (cell 0's `altblk`) until a 0 link or an end cell.
  A cell for a sector already in the table is skipped without advancing the
  table index `j`, and only `j` reaching the table's size (128) stops the walk
  early.
- **Cost:** a table block with no end cell whose cells repeat a sector, and
  whose link points back to itself or an earlier block, is read for ever: the
  open of the disk never returns.
- **filsys:** holds the chain to the reserved area's length and refuses a
  link to a block already read.  `unixpc.c`, `load_bbt`.
- **Test:** "a bad-block table chain that loops is refused (the driver
  hangs)".

<a id="ob-4"></a>
### OB-4  Two bad sectors can share one spare

- **Original:** `gdldbbtbl()` (`io/gd.c`) copies each cell's alternate
  track without checking it against the others, and `io/gdhd.c` sends a bad
  sector to that track's spare sector.
- **Cost:** two bad sectors with one alternate are stored in the same spare:
  a write to either destroys the other, silently.
- **filsys:** refuses such a table.  `unixpc.c`, `bbt_block`.
- **Test:** "two bad sectors sharing one alternate fail".

<a id="ob-5"></a>
### OB-5  A replacement that is itself bad

- **Original:** the driver does not check that a cell's alternate sector is
  not itself listed bad.
- **Cost:** the data of a bad sector goes to a sector known to be bad.
- **filsys:** refuses such a table.  `unixpc.c`, `load_bbt`.
- **Test:** "replacement that is itself bad fails".

## Research V7

<a id="ob-7"></a>
### OB-7  A directory link can make a cycle

- **Original:** V7's `link(2)` lets the superuser give a directory a second
  name (`if ((ip->i_mode & IFMT) == IFDIR && !suser())`), anywhere, its own
  subtree included, and does not rewrite its `..`.
- **Cost:** a directory inside itself.  `find`, `fsck`, `dump` and `restor`
  had no defence against the cycle.
- **filsys:** keeps V7's directory links, but refuses a link or rename that
  would put a directory inside its own subtree, and fails closed when the
  parent chain cannot be followed.  `filsys.c`, `filsys_link_in` and the
  rename path (`dir_ancestor`); `ncheck` stops at a depth of 64.
- **Test:** `dir_link_semantics`, `rename_semantics`, and the oracle test
  against V7's own `icheck`/`dcheck` under simh (`test_oracle.c`).

<a id="ob-8"></a>
### OB-8  A failed write is reported as written

- **Original:** V7's `bwrite` returns `void`, and `writei` does not check
  `B_ERROR`.
- **Cost:** a disk error during a write is dropped: the caller is told it
  succeeded and the data is not on the disk.  Measured in
  `docs/comparison.md`: success reported at all 396 fault
  positions of one write.
- **filsys:** every write returns its error; a failed write frees the blocks
  it took and leaves the inode as it was, and `filsys_close` never returns 0
  if any step failed.
- **Test:** the fault-injection suites `fault_test` and `fault_mutator`.

<a id="ob-17"></a>
### OB-17  A failed inode read can wipe live inodes (V6, V7)

- **Original:** `iget()` (`ken/iget.c` in V6, `sys/iget.c` in V7) takes a
  free slot of the inode table without clearing it.  If the read of the
  inode's block fails it calls `iput()`, which sees the link count the slot's
  previous inode left: 0 for a slot never used or last held by a deleted
  file.  `iput` then truncates, clears the mode, calls `ifree` on the live
  inode's number and writes the slot back with `iupdat`.  V7's `iupdat`
  rereads the block and writes only if that read succeeds; V6's `iupdat`
  does not look at the error and writes the buffer back whatever it holds.
- **Cost:** in V7 a transient read error (one that fails in `iget` and
  succeeds in `iupdat`) overwrites a live inode with mode 0, link count 0
  and no blocks: the file is gone and its blocks are lost.  In V6 one failed
  read can overwrite the whole block of 16 inodes with whatever the buffer
  held.
- **filsys:** a failed inode read returns EIO and writes nothing
  (`v7fs.c`, `v7fs_read_inode`; `alloc_freelist.c`, `v7fs_ialloc`: "read error,
  not in use").
- **Test:** the fault driver's `fail-read-N` cases, which fail every read of
  every mutator in turn and require no aliasing and a recoverable image.

<a id="ob-14"></a>
### OB-14  icheck -s writes s_tfree one too high

- **Original:** `makefree()` in V7's and 32V's `cmd/icheck.c` zeroes
  `s_tfree` and then calls `bfree(0)` to put the 0 that ends the free list in
  place; `bfree()` counts every block it is given, that 0 included.
- **Cost:** after every `icheck -s` the superblock claims one free block more
  than the free list holds.  Seen on the V7 disk prebsd builds from the Keith
  Bostic tape (5418 recorded, 5417 free) and on the 32V disk after a native
  `icheck -s` (7555 recorded, 7554 free).
- **filsys:** plants the 0 without counting it (`alloc_freelist.c`,
  `v7fs_bfree`), so `s_tfree` is the length of the list.
- **Test:** "v7: mkfs writes s_m 3, s_n 500; -s lays the free list in
  icheck's order, totals right", and the native-repair comparison in prebsd.

<a id="ob-15"></a>
### OB-15  icheck -s writes s_tinode as 0

- **Original:** `pass1()` counts the free inodes into `sblock.s_tinode`, but
  `check()` reads the superblock back over that count before `makefree()`,
  which sets `s_tinode` to 0 and writes it.
- **Cost:** after every `icheck -s` the superblock says no inode is free.
  Neither V7's nor 32V's kernel reads the field (their `alloc.c` never touches
  it), so only programs that trust it are misled.
- **filsys:** counts the free inodes in the i-list and writes that
  (`alloc_freelist.c`, `v7fs_makefree`).
- **Test:** as OB-14.

<a id="ob-16"></a>
### OB-16  icheck -s can lose the last block of the filesystem

- **Original:** `makefree()` starts at `s_fsize - 1` rounded up to a multiple
  of `s_n` and frees only the blocks below each multiple.  When `s_fsize - 1`
  is itself a multiple of `s_n` (with `s_n` 1, always), block `s_fsize - 1` is
  never put on the free list.
- **Cost:** one block lost to every such rebuild, found by no later
  `icheck` except as "missing 1".
- **filsys:** frees that block first, so that it is allocated last and every
  other block keeps the place `icheck` gives it (`alloc_freelist.c`,
  `v7_icheck_order`).
- **Test:** "v7 with s_n 1: the last block, which icheck never frees, is
  free" and "v7 with fsize-1 a multiple of 500: the last block is free".

## 32V and System III

<a id="ob-9"></a>
### OB-9  Free totals in the superblock go stale

- **Original:** 32V and System III have `s_tfree` and `s_tinode` in the
  superblock but do not keep them up to date on real media: no kernel writes
  them (V7's and 32V's `alloc.c` never touch them), only `mkfs` and
  `icheck -s` (OB-14, OB-15).
- **Cost:** a program that trusts them reports the wrong free space.
- **filsys:** counts them from the free list and the i-list when it opens
  such a volume (`v7fs.c`, the open path), and writes the true totals when it
  rebuilds the free list, as `icheck -s` means to.

## Comments that are wrong

Each of these misleads the reader of the source; filsys follows the code.

<a id="ob-6"></a>
### OB-6  The header's comment gives the wrong checksum length

- **Original:** the comment on `struct vhbd` in `uts/kern/sys/gdisk.h`
  says the checksum makes "the 32 bit sum starting from magic for 512 bytes"
  -1.  The driver (`io/gd.c`, `gdcsum(buf, 256)`) sums 256 words: the whole
  1024-byte logical block.
- **Cost:** anything written from the header alone rejects real floppies,
  whose second sector carries cpio's fields.  filsys did exactly that until
  the 3.51 install floppies were tried; so did our reading of SVR4's
  `cmd/cpiopc/cpiopc.c`, which we had called anomalous for writing those
  fields.
- **filsys:** sums 1024 bytes as the driver does, and writes and protects
  both sectors.  `unixpc.c`, `unixpc_parse_vhb`; `label.c`, `write_unixpc`.
- **Test:** every UNIX PC test builds a 1024-byte home block; the 3.51
  install floppies on Bitsavers open, and disks 01 to 04 check clean.

<a id="ob-10"></a>
### OB-10  dkbad.h: "A maximum of 126 bad sectors"

- **Original:** 2.11BSD's `sys/h/dkbad.h` says "A maximum of 126 bad sectors
  are supported", but defines `MAXBAD` as 32, and `isbad()` looks at 32
  entries only (the header's own later note admits 2.10 chose 32).
- **Cost:** a reader that believes the comment replaces entries 33 to 126,
  which 2.11BSD never did: their data was never written to the replacement.
- **filsys:** reads 32 entries.  `label.c`, `bsd211_bad144`.

<a id="ob-11"></a>
### OB-11  dkbad.h: "five identical copies"

- **Original:** `dkbad.h` says the table is kept in "the first 5 even
  numbered sectors of the last track ... five identical copies".  2.11BSD's
  `bad144(8)` writes only the first ("UNIX uses only the first, and we don't
  bother with the others"), and the kernel reads only the first.
- **Cost:** the other four copies can be stale or absent; a reader that takes
  one of them, or checks that they agree, goes wrong on a disk 2.11BSD wrote.
- **filsys:** reads the first sector of the last track only.

<a id="ob-12"></a>
### OB-12  dkbad.h: the table is reached through partition c

- **Original:** `dkbad.h` says the table and the replacement sectors are
  "conventionally only accessible through the 'c' file system partition".
  `sys/pdpuba/xp.c` reads them through `h` (see OB-2); `hk.c` through `c`.
- **Cost:** a reader looking for them through `c` on an `xp` disk looks in
  the wrong place when `c` does not cover the drive.
- **filsys:** reads them at their place on the disk (OB-2).

<a id="ob-13"></a>
### OB-13  gdisk.h: the bad-block table's count, chains and size

- **Original:** the UNIX PC's `uts/kern/sys/gdisk.h` says cell 0 of the
  table holds "the count of used cells", that `nxtind` chains the bad blocks
  of a cylinder, that each block "can hold 256 entries", and that the scheme
  allows 255 bad blocks.  The driver (`io/gd.c`, `gdldbbtbl`) ignores the
  count and `nxtind` ("Ignore disk index"), reads cells until one of cylinder
  0 and sector 0, holds 128 cells to a block (1024 bytes of 8-byte cells), and
  keeps at most 127 bad blocks: `szbb` is `HDMAXBADBLK`, 128, but it fills
  `bb[1..127]` ("Do not use entry zero").  When those are full it reads no
  more cells, reports "Bad block table overflow" if another table block
  follows, and its caller ignores the report: the 127 stay in force.
- **Cost:** a reader that trusts the count stops early or reads past the
  end; one that trusts `nxtind` refuses tables the machine used.  The code
  filsys took in did both, and refused an `nxtind` cycle the driver never
  sees.
- **filsys:** reads the table as the driver does.  `unixpc.c`, `bbt_block`.
- **Test:** "nxtind cycle is ignored, as the driver ignores nxtind"; "a full
  127-entry bad-block table binds without reading on".

## Kept on purpose

These look like flaws, but the data on real disks was written through them,
so filsys reads the disks as the original did.

- **SVR4 i386, a track in both alternates tables** (`uts/i386/io/hd.c`):
  a track with an entry in the bad-sector table uses that table only, so the
  rest of the track is read where it is even if the bad-track table lists it.
  filsys does the same (`label.c`, `vtoc_alts`).
- **SVR4 i386, slice 0 is not remapped** (`hd.c`, "Map bad blocks except on
  partition 0").  filsys does the same.

## Later readers of these disks

Not the original systems, but the other programs that read their disks.

- **Linux `fs/sysv`** did I/O under a non-sleepable rwlock in its
  `get_block()` from 2002 until a fuzzer found it in 2023; the driver was
  removed in 6.15.  filsys runs in user space and has no such lock (README,
  "Linux kernel support").
- **Linux `include/linux/sysv_fs.h`** puts a pad (`s_pad2`) before
  `s_inode`, which is at 214, not 216, and names `0xcb096f43` (FsBAD) as
  clean; clean is FsOKAY, `0x7c269d38`.  filsys follows the AT&T headers.
- **Linux `v7_sanity_check()`** guessed at V7 and failed on real disks, so V7
  was never detected automatically; filsys finds V7 by its structure.
- **plan9port `v10fs`** reads only single-indirect blocks and masks modes
  with `0160000`, so files past about 4 MB read garbage and symbolic links
  are lost; filsys walks the triple-indirect chain and uses `IFMT 0170000`.
