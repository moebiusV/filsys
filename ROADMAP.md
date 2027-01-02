# Roadmap

filsys is at 4.5.0 (4.6.0 unreleased; 4.x is pre-5.0 consolidation).  Version policy is in
per [VERSIONING.md](VERSIONING.md).

## Shipped

- Research Unix filesystems from PDP-7 (V0) through V10, plus 32V, Coherent,
  Xenix, 2.9BSD, 2.11BSD, System III, and System V (s5fs) — `mount`, `fsck`,
  `mkfs`, and `findfs`.

## Next

- Re-integrate the System III oracle regression test against **prebsd**, where
  the disk images and boot scripts live.  filsys does not ship disk images;
  the oracle fixtures and the test that exercised them moved to prebsd.

## Order of work

Decided 2026-12-20: first the FUSE tools are made correct for every format
version (mount, `mkfs`, `fsck`, `findfs`), then the kernel drivers.

## 5.0.0

Native drivers.  The major number marks the move beyond FUSE (VERSIONING.md);
the architecture is in `docs/native-drivers.md`.

- **OpenBSD** (`src/openbsd/`) and **Linux** (`src/linux/`) read and write,
  and programs run from the disks.
  They show a PDP-7 file as 7-bit text only; a mount option for the
  `simh32` and `raw18` codecs of `mount.filsys` is not written yet.
- **FreeBSD, NetBSD, Haiku** (native and FUSE), **Plan 9** (a server) and
  **QNX** (a resource manager); details pending.  macOS stays on FUSE.
- **UFS2 extended attributes**, read and written through the native drivers.
  Until then they are not shown: the engine only keeps, counts and frees their
  blocks.
- **The `unixfs` layout split**: the engine in `src/engine/`, with
  `MANIFEST.lib` for what FUSE, the servers and the tools build, and
  `MANIFEST.kernel` for what a kernel does.

## Rules

Decided 2026-12-20:

- **Never violate OpenBSD security policies**, in the kernel driver or in the
  tools.
- **Use skalibs wherever it can be used** (details pending).  It cannot go
  into the engine, which the kernels compile.  The tools built as part of
  OpenBSD link no outside library: `tools/openbsd-drop.sh` copies the few
  parts they use from `compat/skalibs`.  Windows builds those parts too.

## BSD filesystems

BSD is in scope, from the earliest release to the modern systems, with
`mount`, `mkfs`, `fsck` and `findfs` support.  2.9BSD, 2.11BSD and the VAX
releases from 3BSD to 4.1BSD (`bsd41`) are done.  UFS1 (`ufs1`) and UFS2
(`ufs2`) are read, written and checked, and made (`mkfs`) in the 4.4BSD form
of cylinder group; NeXT's UFS1 is read and written, and Solaris's is read
only.
Remaining FFS / UFS work:

- **4.2/4.3BSD and SunOS period validation:** the 4.2BSD form of cylinder
  group has been checked with OpenBSD's `fsck_ffs` on converted volumes (which
  does not validate rotational tables); test against genuine period kernels
  and media.
- **4.2BSD-form `mkfs`:** `mkfs.filsys` currently emits the 4.4BSD form only.
- **Solaris UFS** (OpenIndiana/illumos, SunOS): currently read and checked with
  its log counted; write, repair, and `mkfs` remain (keeping read-only refusal
  for unsupported logging/shadow inodes).
- **Indirect-block duplicate resolution** in `fsck` across editions.
- **OpenIndiana and NetBSD i386** `tools/judge` checks.
- Journals that cannot be replayed or unknown features stay read-only;
  FreeBSD crc32c check hashes are maintained or the volume stays read-only.

Every step is tested against the native tools of each modern system in the
prebsd mirror where UFS applies (FreeBSD and its derivatives, NetBSD,
OpenBSD, DragonFly, OpenIndiana), one guest at a time; never HAMMER or ZFS.
`tools/judge` makes the volumes in each guest and compares filsys with what
the guest sees.

Round of 2026-12-20, UFS read: filsys agrees with OpenBSD 8.0 (amd64 and
i386, UFS1 and UFS2), DragonFly 6.4.2 (UFS1), GhostBSD 26.2, HardenedBSD 15
and MidnightBSD 4.1.0 (UFS1 and UFS2) on every volume but one: DragonFly's
`newfs -O` writes a root directory without `.` or `..`, which its own `fsck`
reports too.  OpenBSD's `newfs` does not make UFS0.  Still to do:
OpenIndiana (the generator has no Solaris case) and NetBSD i386 (its guest's
user cannot attach disks).

## Minix

Minix is in scope (the author, 2026-12-20: "we'll support minix too, at least
the original minix, i don't know what changed by minix3").  The first
filesystem is the original Minix's (V1: 32-byte inodes, 16-bit zone numbers,
16-byte directory entries, bitmaps for inodes and zones, byte order of the
machine that made it).  It is a descendant of the V6/V7 design with a bitmap
allocator, so it should be mostly descriptor fields and a superblock.  Then
the V2 filesystem (Minix 2: 64-byte inodes, 32-bit zones, three times) and V3
(Minix 3: 60-character names, a block size in the superblock), and the
30-character-name variants Linux's minix driver knows.  All of this is from
memory and is to be read from the Minix sources and that driver first; a
"Minix 4" filesystem is not known to exist; details tbd.  `mount`, `mkfs`, `fsck` and `findfs`, as for the
others.

## Tape driver

A driver that mounts Unix tapes (details tbd):

- **Tape images**: SIMH's `.tap` container, which keeps the records and the
  file marks, so each tape file can be shown by itself.
- **`tap` and `tp`**: the research Unix archivers, a directory followed by the
  files' blocks.
- **`dump`**: a filesystem written to tape, inode by inode, in its V7, VAX and
  BSD forms.

## Out of scope

- ZFS, HAMMER and HAMMER2: designs of their own, not of this family.
