# filsys

Parent: [All Projects](https://moebiusv.github.io/) | Git Repo: [github.com/moebiusV/filsys](https://github.com/moebiusV/filsys) | `git clone https://github.com/moebiusV/filsys`

Fifty-seven years of Unix filesystems in one C17 library, six tools, and two
native kernel drivers.  Mount, create, check, repair, scan, label, or extract
**Research Unix** (1969 PDP-7 through Tenth Edition), **32V**, **Coherent**,
early **Xenix**, **2.9BSD**, **2.11BSD**, **RetroBSD**, **System III**, **System V**
(VAX, 3B2, 68k, PDP-11, and the AT&T UNIX PC / 3B1 / 7300), **BSD FFS / UFS1 /
UFS2** (4.2BSD through FreeBSD 15, OpenBSD 8, NetBSD 11, DragonFly 6.4, and
Solaris), and **NeXTSTEP / OpenStep / Darwin 0.x** — on Linux, Windows
(WinFsp), macOS (macFUSE), FreeBSD, NetBSD, OpenBSD, illumos, HardenedBSD,
MidnightBSD, GhostBSD, and DragonFly.

Linux removed its own `sysv`/`v7` driver in 6.15 (2025) after a 23-year-old
locking bug — and it never supported PDP-7 through V6, 32V, System III, or
V8–V10, and never had `mkfs`, `fsck`, or `findfs`.  filsys covers all **19
editions** across **16-, 18-, 32-, and 64-bit** layouts in **little-, big-, and
middle-endian** byte order, runs natively on 32- and 64-bit hosts of both
endiannesses, and checks every write against the exact kernel rules of the
filesystem on disk.

**What filsys does for you:**

- **Zero-flag forensic autodetection**: omit `-v` and one shared library engine
  identifies the disk label, edition, CPU byte order, struct alignment, block
  size, free-space format, and which BSD/Solaris/NeXT kernel last wrote a UFS
  volume — reading the whole volume when a superblock is ambiguous and refusing
  unsafe writes when two incompatible formats genuinely tie.
- **Six complete tools + `libfilsys`**: `mount.filsys` (read/write FUSE mount),
  `findfs.filsys` (partition & superblock scanner with forensic `-V` reports),
  `fsck.filsys` (multi-phase BSD integrity checker & repair + System III
  accounting + bad-block lists), `mkfs.filsys` (fresh images and sliced disks),
  `disklabel.filsys` (13 disk label formats with boot blocks and bad-block
  remapping), and `extract.filsys` (unpack any image with **no mount, no FUSE,
  and no root**).
- **Two native kernel drivers in-tree** (`src/linux/` and `src/openbsd/`):
  mount, read, write, remount, and `exec` straight off Unix disk images,
  compiling the exact same libc-free 28-file engine (`MANIFEST.kernel`) with
  every stack frame under 512 bytes.  Remaining native ports (FreeBSD, NetBSD,
  Haiku, Plan 9, QNX) are planned for filsys 5.0.
- **Engineered not to eat your disks**: soft-updates write ordering, `fsync(2)`
  durability, exhaustive crash-prefix recovery verification, I/O fault
  injection, property-based model checking, libFuzzer + ASan/UBSan, advisory
  extent locking, and 19 bugs of the original Unix, BSD and UNIX PC systems fixed
  ([docs/original-bugs.md](docs/original-bugs.md)).

## Status

- **19 filesystem editions**: pdp7, v1 (v2, v3), v6 (v4, v5, usgpg3), v7 (sysvr1),
  vax32, coherent, xenix, bsd41, bsd29, bsd211, retrobsd, sysiii, sysvr2 (sysvr3), sysvr4,
  v8, v9, v10, ufs1, ufs2; each with mount, fsck, mkfs, findfs, and extract;
  16-, 18-, 32-, and 64-bit; little-, big-, and middle-endian.
- **13 disk label formats** read and written: unixpc, 3b2, smi, bsd211, next,
  vtoc, solaris, freebsd, dragonfly, openbsd, netbsd, bsd, mbr; with boot
  blocks and bad-block remapping.
- **11 systems tested through FUSE**: Linux, Windows (WinFsp), macOS (macFUSE),
  FreeBSD, NetBSD, OpenBSD, illumos, HardenedBSD, MidnightBSD, GhostBSD, and
  DragonFly (read-only before 6.6); plus 4 host word-size and byte-order
  targets in CI (`amd64`, `s390x`, `m68k`, `armhf`).
- **2 native kernel drivers** in the tree (`src/linux/` and `src/openbsd/`):
  read, write, remount, and exec; both compile the same 28-file libc-free
  engine listed in `MANIFEST.kernel`, no stack frame over 512 bytes.
- **Current release**: 4.5.0 (4.6.0 in development on `main`).

Files staged with filsys obey each kernel's own on-disk free-list, bitmap,
interleave, and metadata rules, so a simulated or real Unix kernel boots and
reads them straight off the disk.

```
mount.filsys -v pdp7 pdp7.dsk mnt        # PDP-7 format, word-addressed
mount.filsys -v v1 v1root.dsk mnt        # V1 format (also V2 and V3, identical on disk)
mount.filsys -v v6 v6root.dsk mnt        # V6 format (also V4 and V5, identical on disk)
mount.filsys -v v7 rp06-0.disk mnt       # V7 format
mount.filsys -v vax32 32vroot.dsk mnt    # 32V format (V7 for the VAX, little-endian)
mount.filsys -v coherent coh.dsk mnt     # Coherent format (Mark Williams Co., V7 + interleave)
mount.filsys -v xenix xenix.dsk mnt      # early V7-derived Xenix (little-endian, 1 KB blocks)
mount.filsys -v bsd41 bsd41.dsk mnt      # 3BSD to 4.1BSD on the VAX (32V's layout, 1 KB blocks)
mount.filsys -v ufs1 sunos.dsk mnt       # UFS1, the Berkeley Fast File System
mount.filsys -v ufs2 freebsd.img mnt     # UFS2
mount.filsys -v bsd29 bsd29.dsk mnt      # 2.9BSD format (V7 inode, 1 KB blocks)
mount.filsys -v bsd211 bsd211.dsk mnt    # 2.11BSD format (32-bit inode, variable dirs)
mount.filsys -v sysiii sys3.dsk mnt      # System III (little-endian unless -o arch= says)
mount.filsys -v sysvr2 3b1.hd mnt        # System V Release 2: a UNIX PC / 3B1 disk, by its label
mount.filsys -v sysvr4 sys5.dsk mnt      # System V Release 4
mount.filsys -v v8 v8.dsk mnt            # Eighth Edition (1 KB free list, or 4 KB bitmap)
mount.filsys -v v9 v9.dsk mnt            # Ninth Edition (Sun-3, or VAX)
mount.filsys -v v10 v10.dsk mnt          # Tenth Edition (1 KB free list, or 4 KB bitmap)
```

Home: <https://github.com/moebiusV/filsys>

## The BSDs and NeXT

| system | filesystem (`-v`) | what works | disk label |
|--------|-------------------|------------|------------|
| 3BSD, 4.0BSD, 4.1BSD (VAX) | `bsd41` | read, write, `mkfs`, `fsck` | none: partitions are in the kernel |
| 2.9BSD (PDP-11) | `bsd29` | read, write, `mkfs`, `fsck` | none |
| 2.11BSD (PDP-11) | `bsd211` | read, write, `mkfs`, `fsck` | 2.11BSD disklabel |
| RetroBSD (PIC32) | `retrobsd` | read, write, `mkfs`, `fsck` | MBR, type 0xB7 |
| 4.2BSD, 4.3BSD, SunOS | `ufs1`, 4.2BSD form | read, write, `fsck`; no `mkfs` | Sun SMI label (SunOS) |
| 4.4BSD | `ufs1`, `-T 44bsd` | read, write, `mkfs`, `fsck` | 4.4BSD disklabel |
| FreeBSD 2.2 to 4.4 | `ufs1`, `-T freebsd22` | read, write, `mkfs`, `fsck` | FreeBSD disklabel |
| FreeBSD 4.5 to 4.11 | `ufs1`, `-T freebsd45` | read, write, `mkfs`, `fsck` | FreeBSD disklabel |
| FreeBSD 5 and later | `ufs1`, `ufs2`, `-T freebsd` | `ufs1` as above; `ufs2` read, write, `mkfs`, `fsck` | FreeBSD disklabel |
| OpenBSD | `ufs1`, `ufs2`, `-T openbsd` | as FreeBSD 5 | OpenBSD disklabel |
| NetBSD | `ufs1`, `ufs2`, `-T netbsd` | as FreeBSD 5 | NetBSD disklabel |
| DragonFly BSD | `ufs1`, `-T freebsd45` | read, write, `mkfs`, `fsck`; HAMMER is not read | disklabel64 |
| NeXTSTEP, OpenStep, Darwin 0.x | `ufs1`, NeXT's 4.2BSD form | read, write, `mkfs` (`-T nextstep`), `fsck` | NeXT label (`next`), with boot blocks and bad-block tables |

A UFS volume is written only when filsys can keep every rule its features
need: one with a journal, or with check hashes over indirect blocks or
directories, is mounted read-only.  `-T` chooses which system's ways
`mkfs.filsys` follows; `findfs.filsys -V` says who probably made a volume.
The NeXT forms are checked against a NeXTSTEP 3.3 CD, against NeXT's label
code from the Darwin 0.3 sources, and by NetBSD 11.0, which reads a volume of
that CD's that filsys has written to: every file, checksum and link as written.
(NetBSD needs the volume to carry an Apple UFS label, and refuses the CD's own
superblock, written or not, for the -1 NeXT leaves in `fs_flags`.)
NeXTSTEP 3.3 itself, under the Previous emulator, reads a disk that
`disklabel.filsys` labelled and `mkfs.filsys -T nextstep` made and that was
then filled: its `fsck` finds it clean, and its kernel mounts it and gets the
checksums right.

## Platform support

| platform | FUSE | status |
|---|---|---|
| Linux | fuse3 (default) / fuse2 | **mounted + tested** (`make check`, `test.sh`) |
| Windows | fuse2 (WinFsp) | **mounted + tested** |
| FreeBSD | fuse3 (`fusefs-libs3`) | **mounted + tested** |
| NetBSD ≥ 10 | fuse3 (librefuse) | **mounted + tested** |
| OpenBSD | fuse2 (base libfuse; its low-level API from 8.0) | **mounted + tested** |
| illumos (OpenIndiana) | fuse2 (libfuse 2.7) | **mounted + tested** |
| HardenedBSD | fuse3 (`fusefs-libs3`) | **mounted + tested** |
| DragonFly BSD | fuse2 (`fusefs-libs`) | **built + mounted**, read-only before 6.6 |
| MidnightBSD | fuse3 (`fusefs-libs3`) | **mounted + tested** |
| GhostBSD | fuse3 (`fusefs-libs3`) | **mounted + tested** |
| macOS | fuse3 (default) / fuse2 (macFUSE) | **mounted + tested** |

**"Mounted + tested"** means the platform has mounted a real V7 image and passed
`test.sh` — read/write/mkdir/rename/truncate/persistence — in addition to
`make check` (the FUSE-free core).  Linux runs this locally and in CI; FreeBSD,
NetBSD, OpenBSD, HardenedBSD, MidnightBSD, GhostBSD and OpenIndiana run it in
CI on every push (vmactions VMs on a real kernel).  Windows runs `test.ps1`, the
same steps in PowerShell, through WinFsp in CI on every push.  macOS runs it
in local VMs (macOS 14.8, 15.8 and 26.7, macFUSE 5.5.0).  INSTALL lists the
steps macOS needs before it will mount.  DragonFly's CI mounts and reads only,
as its 6.4 kernel cannot write to FUSE filesystems.

Windows runs filsys natively: `mount.filsys.exe` and the disk tools are built
with MinGW-w64 and mount through [WinFsp](https://winfsp.dev), on a drive
letter or a directory; CI mounts the V7 disk and runs `test.ps1` on every push
(see "Windows" below).  Under WSL2 the Linux build works too.  macOS builds against macFUSE's fuse3 and runs `make
check` in CI, but a live mount needs
macFUSE's kernel extension, which requires a System Settings approval and
reboot that no CI runner can grant, so its mount test runs in a local VM.  For the two in-tree native kernel drivers (`src/linux/` and `src/openbsd/`), GitHub Actions compiles the Linux `unixfs` module while full mount/read/write/remount/`exec` verification runs locally in KVM Linux and OpenBSD guests before release.  Over SSH,
macOS also refuses to read a FUSE mount ("Operation not permitted") until
"Allow full disk access for remote users" is on (System Settings, General,
Sharing, Remote Login).

Exactly one FUSE adapter is compiled per platform.  `fuseops_ll.c` uses
libfuse's low-level API, where the kernel's node is the inode, so the names
of a hard link share one node; configure picks it wherever libfuse has that
API: libfuse 3 on Linux, the FreeBSD family and macFUSE (compiled with
`FUSE_DARWIN_ENABLE_EXTENSIONS=0` so macFUSE takes the plain libfuse types),
and FUSE 2's form of it on OpenBSD 8.0 and later, whose base libfuse gained
it in 2026 (and in any libfuse 2 that has it, illumos's among them).
FreeBSD's fusefs cannot make a hard link without it ("Server assigned wrong
inode for a hard link").  On macOS both FUSE 3 and FUSE 2 builds of it pass
`test.sh`.  macFUSE's FUSE 3 is served by this adapter only.
`fuseops.c` is the FUSE3 path-API adapter, kept for NetBSD's librefuse,
which has no low-level API; and
`fuseops_openbsd.c` is the FUSE2 path-API adapter, serving OpenBSD before
8.0 (and any OpenBSD with `--with-fuse-api=path`; CI mounts and tests both
OpenBSD adapters), **illumos** (libfuse 2.7 — illumos has no fuse3) with
`--with-fuse-api=path`, and legacy macFUSE 4.x / FUSE-T (not tested).  The Linux port additionally builds against a six-distro container
matrix (Alpine/musl, Debian, Ubuntu, Fedora, openSUSE, Arch) so libc and
pkg-config drift across Linux families is caught too.

### Windows

Install [WinFsp](https://winfsp.dev) 2.0 or later; to build, its "Developer"
feature too.  In an MSYS2 UCRT64 shell (with `make`, `autoconf`, `automake`,
`pkgconf` and `gcc`), or on Linux with `--host=x86_64-w64-mingw32`:

    ./configure && make

Then, from PowerShell or a command prompt:

    .\mkfs.filsys.exe -v v7 disk.img 20000
    .\mount.filsys.exe -v v7 disk.img X:

The program stays in the foreground; Ctrl-C unmounts.  A directory, which must
not exist yet, can stand in place of the drive letter.  Files are shown as
yours unless `-o owners=disk`, `uid=` or `gid=` says otherwise, and new ones
are root's on the disk (a change of owner from Windows is not recorded).
Windows has no way here to make hard links, and names
it cannot hold (with `\ : * ? " < > |`, or ending in a dot) are out of reach.

filsys uses WinFsp - Windows File System Proxy, Copyright (C) Bill
Zissimopoulos, <https://github.com/winfsp/winfsp>, under the exception its
licence (GPLv3) makes for free software.

### Word size and byte order

The format codecs are written against an explicit byte-order vtable (`bo_le` /
`bo_be` / `bo_me`) rather than the host's, and the engine is compiled and run
under every corner of the word-size × byte-order matrix — a 64-bit and a 32-bit
build in each byte order — so a little-endian 64-bit host is no more "the"
platform than a big-endian 32-bit one:

| host | word size | byte order | how it is exercised |
|---|---|---|---|
| amd64 (x86-64) | 64-bit | little-endian | native build |
| s390x | 64-bit | big-endian | cross-compile, run under qemu-user |
| m68k | 32-bit | big-endian | cross-compile, run under qemu-user |
| armhf | 32-bit | little-endian | cross-compile, run under qemu-user |

Each cross target compiles the FUSE-free core (`test_matrix` plus its `mkfs` /
`fsck` / `findfs` subprocesses) with that architecture's `gcc` and runs it under
`qemu-<arch>` via binfmt, so the format round-trips in `make check` execute on a
real big-endian and a real 32-bit ABI, not just the native little-endian 64-bit
one.

## Dependencies

- a C17 compiler (`gcc` or `clang`)
- **libfuse3** (`libfuse3-dev` on Debian/Ubuntu, `fuse3-devel` on Fedora, `fuse3` on Arch,
  `fusefs-libs3` on FreeBSD) — the default, everywhere but OpenBSD
- **libfuse 2.x** on OpenBSD (in base, no package) — `./configure --with-fuse=fuse2`

`mkfs.filsys` and `fsck.filsys` are built here too (see "Creating and checking
filesystems" below); they need no extra dependencies beyond a C compiler.

`./configure --with-fuse=auto|fuse3|fuse2` selects the API level; `auto` (the
default) picks fuse3 where present and falls back to fuse2.
`--with-fuse-api=auto|lowlevel|path` selects which libfuse 3 API
mount.filsys is written to: `auto` (the default) takes the low-level API
where it is found, `path` the path API's adapters (not for macFUSE's
FUSE 3), and `lowlevel` fails if the low-level API is missing.  If you can't
install the dev package (no root/sysadmin), `./fetch.sh` downloads and extracts
the libfuse3 headers and static archive into a local `fuselib/` (gitignored,
never committed) and the build links against that fallback.

## Build

```sh
./configure
make
sudo make install    # installs mount.filsys, findfs.filsys, mkfs.filsys, fsck.filsys, disklabel.filsys, extract.filsys + manpages
```

`./configure && make && make install` is the standard GNU flow; `configure` is
shipped so no autotools are needed.  (To build from a git checkout after
editing `configure.ac` or `Makefile.am`, run `autoreconf -i` first.)  The code
is compiled as C17 (not C23) to match Microsoft's toolchain ceiling.

## Usage

```sh
mount.filsys -v <edition> [options] <image> <mountpoint>
mount.filsys -v <edition> -c <image>   # integrity check (no mount)
```

`-v` takes the Unix edition: `pdp7` (the word-addressed PDP-7), `v1`/`v2`/`v3`,
`v4`/`v5`/`v6`, `v7`, `v8` (Eighth Edition), `v9` (Ninth Edition), `v10`
(Tenth Edition), `vax32` (32V), `coherent` (Mark Williams Co.), `xenix`
(early V7-derived Xenix), `bsd41` (3BSD to 4.1BSD), `bsd29` (2.9BSD), `bsd211` (2.11BSD), `retrobsd` (RetroBSD), `sysiii` (System III),
`sysvr2` (System V Release 2), or `sysvr4` (System V Release 4).  A bare number — `0`,
`1`, `2`, `3`, `4`, `5`, `6`, `7`, `8`, `9`, `10`, `32`, `33`, `34`, `35`,
`36`, `41` — is also accepted, and `v0`/`p7` spell the PDP-7.  `v1`, `v2` and `v3`
are one on-disk format, and `v4` and `v5` are byte-identical to `v6`, so the
seven pre-V7 editions collapse onto two code paths.  `usgpg3` (USG Program
Generic Issue 3) resolves to `v6`, `sysvr1` (System V Release 1) to `v7`, and
`sysvr3` to `sysvr2`,
both verified against real media.  `-v` is **optional**: omitting it is the same
as `-v unix`, which autodetects the edition (and, for the V8 family, the block
size and free-space form) by probing the superblock.  `-v v10` narrows that to
the three on-disk forms V10 can represent — the 1 KB free list, the 4 KB
in-superblock bitmap, and the 4 KB out-of-superblock ("bigmap") bitmap — and
errors if none matches; a wrong `-v` for a named edition is likewise an error,
not a fallback.  `mkfs.filsys` has nothing to detect and still requires `-v`.

Where no edition is named, a superblock that fits several is not the end of it:
each is checked through, inodes, block maps and directories, and one that would
need a file type it never wrote, or that checks worse than the best, is dropped.
What is left is used without a word if it is one.  Where several are left and the
wrong one could damage or misread the volume, nothing is written until `-v` names
one (`v7` or `vax32` against `sysiii`: read-only at most).  If it is several they are
listed, for `-v` to pick: `v7` or `vax32` against `sysiii` where the
superblock's free totals are stale and no FIFO or multiplexed file shows which,
and `v8`, `v10` or `v9`.  A UFS volume is
walked whole to tell which system made it; when more than one could have, they
are listed, for `-o system=` of `mount.filsys` or `-T` of `fsck.filsys`.

| option | meaning                          |
|--------|----------------------------------|
| `-v pdp7` | PDP-7 format, word-addressed |
| `-v v1` | V1 format (also V2/V3, identical on disk) |
| `-v v2` | V2 format (identical to V1/V3)   |
| `-v v3` | V3 format (identical to V1/V2)   |
| `-v v4` | V4 format (byte-identical to V5/V6) |
| `-v v5` | V5 format (byte-identical to V4/V6) |
| `-v v6` | V6 format                          |
| `-v v7` | V7 format                          |
| `-v vax32`| 32V format (little-endian V7)     |
| `-v coherent`| Coherent format (middle-endian V7, 64-entry free cache, interleave) |
| `-v xenix`| early V7-derived Xenix (1 KB blocks, 100-entry free cache, magic `0x2b5544`; LE or BE via `-a 68k`, detected from the magic) |
| `-v bsd41`| 3BSD to 4.1BSD on the VAX (32V's layout, 1 KB blocks, 178-entry free cache) |
| `-v bsd29`| 2.9BSD format (V7 inode, 1 KB blocks, 4+3 addresses) |
| `-v bsd211`| 2.11BSD format (32-bit inode, variable 63-char dirs) |
| `-v retrobsd`| RetroBSD format (little-endian, superblock in block 0, 32-bit i-numbers and ids) |
| `-v ufs1`| Berkeley Fast File System, UFS1: the 4.2BSD form (also 4.3BSD, SunOS) and the 4.4BSD form, either byte order.  Mount, extract and findfs; writing and fsck for both forms of cylinder group, mkfs for the 4.4BSD form |
| `-v ufs2`| UFS2, the Fast File System with 64-bit addresses: mkfs (`-T` names the BSD to imitate), mount, extract, findfs (names the BSD that last wrote it), and fsck (resolving duplicate blocks under indirect blocks remains open across editions) |
| `-v sysiii`| System III format (32V's on-disk layout; PDP-11 packed form via `-a pdp11`) |
| `-v sysvr2`| System V Release 2/3 (s5fs: 4-byte-aligned fields with magic at 504, or 2-byte-aligned on 68k/UNIX PC and middle-endian PDP-11 with magic at 496; all detected from the magic) |
| `-v sysvr4`| System V Release 4 (same layout + an `s_state` clean/dirty word) |
| `-v v8` | Eighth Edition (V7 inode, rearranged superblock; 1 KB free list or 4 KB bitmap) |
| `-v v9` | Ninth Edition (Sun-3: 8 KB blocks, big-endian; VAX: as V8) |
| `-v v10`| Tenth Edition (V8 + the out-of-superblock bitmap at 4 KB) |
| `-v unix`| autodetect any edition (the default when `-v` is omitted) |
| `-o offset=N` | mount a filesystem at byte offset N (a partition) |
| `-o slice=N` | mount slice N of a disk with a disk label (found by itself when only one slice holds a filesystem) |
| `-o arch=NAME` | override the byte order (System V on a non-default CPU) |
| `-o blocksize=N` | V8-family block size (1024/4096; 8192 for v9) |
| `-o freemap=LIST` | V8-family free space: `list` or `bitmap` (implied by block size for v8/v10) |
| `-o bitmap=SUPER\|BLOCKS` | v10 bitmap location: in-superblock (`super`) or tail blocks (`blocks`) |
| `-o byteorder=LE\|BE` | V8-family byte order (v9 is `be`; v8/v10 are `le`) |
| `-o uid=N,gid=N` | override reported ownership (default: you) |
| `-o owners=disk` | report the owners stored on the disk |
| `-o noperm` | read-only, with no permission checks: every file can be read |
| `-o allow_other,...` | pass a FUSE option through |
| `-r`   | mount read-only                  |
| `-f`   | stay in foreground               |
| `-d`   | FUSE debug output                |
| `-c`   | free-list / inode-table check    |

`extract.filsys image directory` copies a whole filesystem out of an image
with no mount and no FUSE (see `extract.filsys(1)`; `-p` keeps the disk's
owners and modes).

`-o arch=` (mount) and `-a arch` (mkfs/fsck) override the byte order the format
stores its multi-byte fields in.  The V7-family editions fix their own byte
order, so `arch` matters for the System V editions (`sysiii`, `sysvr2`,
`sysvr4`), which
ran on many CPUs and left byte order to the architecture.  Recognised names:

- little-endian: `vax`, `x86`, `386`, `i386`, `ns32k`, `ns32000`, `i860`, `clipper`
- big-endian: `3b2`, `3b20`, `we32000`, `68k`, `m68k`, `68000`, `68010`, `3b1`, `unixpc`, `7300`, `sparc`, `mips`, `parisc`, `hppa`, `powerpc`, `ppc`
- PDP-11 middle-endian: `pdp11`

### Disk labels

Most disks filsys reads have no label: their partition table was compiled into
the kernel, and `offset=` says where a filesystem starts.  A disk that carries
a label is read through it.  The kind of label is found by itself, and can
always be named instead (`-L kind`, or `mount.filsys -o label=kind`; `none`
for no label), which overrides autodetection.  The image may be a disk
itself: its size comes from its system (Linux, the BSDs, macOS, illumos),
and a raw disk that takes only whole sectors is read and written in whole
sectors.
These kinds are known: the AT&T UNIX PC / 3B1 volume home block, the AT&T 3B2
VTOC, the Sun SMI label, the 2.11BSD disklabel, the SVR4 i386 VTOC, the Solaris x86 VTOC, the
FreeBSD, OpenBSD and NetBSD disklabels in their MBR partitions, DragonFly's
disklabel64, the 4.4BSD disklabel on a disk with no MBR (in either byte order,
wherever its port puts it), NeXT's label (on its own disks, optical ones
included, and in a PC's MBR partition), and the PC MBR.  `disklabel.filsys` prints a label
or writes one, and `mkfs.filsys -S N` makes a filesystem in a slice.  It is a
label tool in its own right: a slice may hold a filesystem filsys does not
read, such as HAMMER, and the label is read and written all the same.  The labels of real install images (OpenBSD 7.7
amd64, i386 and sparc64; NetBSD 11.1 amd64 and sparc; FreeBSD 14.5 i386;
DragonFly 6.4.2) are found with no options, their slice `a` holds a UFS
superblock where the label says, and the command `disklabel.filsys` prints
for each writes it back byte for byte.

```
disklabel.filsys -t unixpc -g 40/2/8 -s 1:1t: floppy.img   # a UNIX PC floppy
mkfs.filsys -v sysvr2 -a 3b1 -B 1024 -S 1 floppy.img
fsck.filsys -n floppy.img                                  # finds slice 1
disklabel.filsys floppy.img                                # prints the label
```

The UNIX PC / 3B1 (Motorola 68010, AT&T's SVR2-based UNIX System V 3.x) hard
disk was contributed by Viz:

```
findfs.filsys 3b1.hd                     # lists the slices and what they hold
mount.filsys 3b1.hd /mnt                 # mounts the one slice with a filesystem
fsck.filsys -n -S 2 3b1.hd               # checks slice 2
```

The volume home block in sector 0 gives the geometry and the slices; a track
with an odd number of sectors (17 on the hard disk) keeps its last one as a
spare, and a bad-block table sends bad sectors to those spares.  The filesystem in a slice is `sysvr2` as the 68k port lays it
out, with 32-bit fields aligned to 2 bytes (magic at 496, not 504); a flat
image of that layout opens too.  `filsys.5` documents the label, with its
sources.  Reading and writing are supported, and `mkfs.filsys -a 68k` writes
the 2-byte-aligned layout.  The tests use disks built by the test
suite.  Real media found and checked with no options (2026-12-03): the
contributor's two disks (67 MB and 186 MB); the four hard disks prebsd boots
(a 1024/8/17 disk from the Vintage Computer Federation and three 1400/16/17
disks from Arnold Robbins); and the 3.51 install floppies 01 to 04 (05 to 12
are cpio archives, not filesystems).  All are 1024-byte-block filesystems in
the 2-byte-aligned layout, and fsck finds them clean.

For the editions that carry a superblock magic word (`xenix`, `sysvr2`,
`sysvr4`), the byte order is **detected from that magic**, so a big-endian
System V volume opens (mounts or fsck's) correctly even with no `arch` at all —
the kernel does the same, reading `s_magic` in both orders before it reads
anything else.  An explicit `arch` that contradicts the magic is a hard error:

```sh
$ fsck.filsys -v sysvr2 -a vax big-endian.dk
fsck.filsys: big-endian.dk: superblock magic is big-endian, but arch 'vax' is little-endian
```

`-F` (mount) / `-F` (fsck) overrides a magic word that matches *neither* byte
order, forcing the `arch` you name (for a foreign or damaged image).

**"Xenix" names two different on-disk formats, a decade apart.**  `-v xenix` is
the *early* V7-derived Xenix (Microsoft, the PDP-11/Z8000/8086 era): magic
`0x2b5544`, 1 KB blocks, little-endian, a 100-entry free-list cache.  The later
SCO Xenix (286/386, after Xenix was rebased on System III and then System V)
stored its filesystem as the System V `s5fs` — magic `0xfd187e20`.  That is
**not a Xenix variant**; it is System V's filesystem, byte-identical to
`sysvr2`/`sysvr4`, and it mounts under those names, never under `-v xenix`.

**The V8 family** (Eighth/Ninth/Tenth Edition) is V7's inode, directory and
block-mapping engine with a *rearranged* superblock, a varying block size, a
free-space **bitmap** as an alternative to the free list, and symbolic links.
Unlike System V it carries no magic word, so its geometry is named on the
command line rather than read from disk:

- **v8** and **v10**: one device bit selects block size *and* free space
  together — 1024 ⇒ free list, 4096 ⇒ bitmap (in-superblock).  A 1 KB bitmap or
  4 KB free list cannot exist, and those combinations are rejected.
- **v9** comes in two forms.  The **Sun-3** port has 8 KB blocks,
  **big-endian**, and the free-list/bitmap choice is the one place block size
  does not settle it (both are legal at 8 KB), so `-o freemap=` may be needed.
  Its superblock keeps the 68000's alignment, longs on 2-byte boundaries:
  `s_fsize` is at byte 2, not the VAX's 4.  The **VAX** form (V9's
  `sys/h.old`) has V8's: 1 KB with a free list or 4 KB with a bitmap,
  little-endian; `-v v9` opens it too.
- **v10** adds the **out-of-superblock** bitmap: when a 4 KB bitmap volume is
  too large for the 961-longword in-superblock map (data area > 30752 blocks),
  the bitmap lives in trailing blocks (`-o bitmap=blocks`).  v8 and v9 cannot
  represent it.

With no `-o`, an edition's defaults are used (`v8`/`v10` = 1 KB free list, `v9`
= 8 KB free list).  `findfs.filsys` detects the block size, byte order and
free-space form itself — see "Finding partitions" below.

```sh
mkdir mnt
mount.filsys -v v7 rp06-0.disk mnt        # read-write (make a copy first!)
ls mnt
cp mnt/etc/passwd .             # copy a file off
cp host.txt mnt/tmp/            # copy a file on
fusermount3 -u mnt              # unmount

mount.filsys -v v6 -c v6root.dsk          # verify the free list + inode table
```

See `filsys.5` for both the tool and the on-disk format.

## Creating and checking filesystems

Two small tools ship alongside the mount driver for creating and checking a
filesystem of any edition on a disk image (`fsck.filsys` runs the same
free-list/inode-table check that the mount driver's `-c` does):

```sh
mkfs.filsys -v v7 image.dk             # size the fs to the whole image
mkfs.filsys -v v7 image.dk 5000        # ...or to an explicit block count
mkfs.filsys -v v7 -o 18392 image.dk    # start the fs at block 18392 (a partition)
mkfs.filsys -v v7 -b /v7/mdec/rp06boot image.dk   # write a PDP-11 boot block first
mkfs.filsys -v sysvr2 -B 1024 image.dk  # a 1K-block System V filesystem
mkfs.filsys -v sysvr4 -B 2048 image.dk  # a 2K-block System V filesystem
mkfs.filsys -v v10 -g blocksize=4096,freemap=bitmap image.dk   # a 4K-block V10 bitmap filesystem
mkfs.filsys -v v10 -g blocksize=4096,freemap=bigmap image.dk   # ...with the bitmap in tail blocks

fsck.filsys -v v7 -f image.dk          # force a check of the filesystem at block 0
fsck.filsys -v v7 -o 18392 image.dk    # check a filesystem at block 18392
fsck.filsys -v v7 -p image.dk          # preen: fix the safe subset without prompting
fsck.filsys -v v7 -i image.dk          # prompt before each repair
fsck.filsys -v v10 -g blocksize=4096,freemap=bitmap image.dk   # check a bitmap filesystem
```

`mkfs.filsys` writes a superblock, a zeroed i-list, an interleaved free-block
list, and an empty root directory, laying out the root inode (and, for V7/32V,
the empty bad-block file) exactly as that edition expects — root is inode 1 in
V6, inode 2 in V7/32V and the V8 family, inode 41 in V1–V3, and inode 4 on the
PDP-7.  `-o`
places the filesystem at a block offset for multi-partition images; `-b`
installs a boot block (a PDP-11 `a.out`, V7 magic `0407`) into block 0 before
the superblock.  filsys ships no boot blocks of its own — the PDP-11
bootstraps come from the [prebsd](https://github.com/moebiusV/prebsd) project,
so pass one of those to `-b`.  `-B` sets
the logical block size of a System V filesystem
(`sysvr2`/`sysvr4`) to 512, 1024, or 2048 bytes — the `s_type` superblock field
— since System V is the one edition whose block size is read from the
superblock rather than fixed by the format; every other edition ignores `-B`.
The V8 family's block size and free-space form are named with `-g`
(`-g blocksize=4096,freemap=bitmap`), mirroring `mount.filsys`'s `-o` options.

`fsck.filsys` is more than the mount driver's `-c`: it folds V7's
`icheck`+`dcheck` pair into one pass (block-bitmap and duplicate detection,
free-list walk, link-count cross-check) and adds repair — `-s` rebuilds the
free list, `-r` copies out duplicate blocks (`salv -a`), `-p`/`-y` fix the safe
subset, `-i` prompts on each fix, and `-N`/`-C` are `ncheck`/`clri`.

In auto-fix modes (`-p`, `-y`, `-i`), a volume that already looks clean
(its `s_fmod` flag is clear) is skipped unless **`-f`** is given, printing
"filesystem clean; skipped".  A plain read-only report `fsck.filsys` always
runs the full check, because a clear flag only means cleanly unmounted, not
internally consistent.  Pass **`-f`** with `-p`/`-y`/`-i` to force the check
regardless: `fsck.filsys -v v7 -p -f image.dk`.  `-g blocksize=,freemap=,byteorder=`
names the V8-family geometry the same way `mount.filsys`'s `-o` does.

These checker features are the classic **BSD `fsck`** design — the multi-phase
structure, the per-inode state byte, the bad-block/errflag handling, the
phase-1b duplicate rescan, and the `query()`/YES/NO/ASK `-y`/`-n` prompting —
which filsys folds back into its checker for *every* edition (it descends from
**2BSD**'s `fsck`):
the state byte flags an inode whose type bits name nothing recognised, the
errflag stops a badly-corrupt image from cascading into phantom missing blocks,
phase-1b names a block's first owner, and `-i`/`-y` prompt or auto-answer each
repair.  **System III's `fsck`** adds checks of its own that filsys also
adopts: it flags an unreferenced non-regular inode (an install leaves FIFOs
behind), it compares `s_tfree`/`s_tinode` against the live free-block and
free-inode counts, and its superblock carries `s_dinfo[4]` — an extra field
that shifts `s_tfree`/`s_tinode` eight bytes later than V7, which filsys reads
and writes correctly.

## Implementor's Notes

These are the format facts learned the hard way while building this, folded
together with the history of the filesystem itself.  They are the
documentation of record for the `pdp7fs.c` / `v1fs.c` / `v7fs.c`
backends (V6 is folded into `v7fs.c` alongside the V7/32V/Coherent/Xenix/BSD
and V8-family codecs).

### History

- The filesystem was designed on blackboards and scribbled notes in 1969 by
  **Kenneth Lane Thompson, Dennis MacAlistair Ritchie and Rudd Canaday**.
  Thompson was the
  architect; Ritchie claims the one idea of *device files*; Canaday is the
  third name.  The design **predates the hardware**; Thompson modeled its disk
  behaviour on Multics (GE-645) before there was a computer to run it on, and
  the filesystem **predates the operating system**: it was built on the PDP-7
  first, and the exercising programs (editor, assembler, kernel) grew into
  Unix in the summer of 1969.
- The name **filsys** is an homage to the original filesystem code: the on-disk
  superblock has been `struct filsys` (short for "file system") in the Unix
  headers from day one, entering the source as `filsys.h`.  The term itself
  came from the GE GECOS mainframe the early Bell Labs PDP-7/11 sat alongside,
  which is why `/etc/passwd` still carries a `GECOS` field half a century later.
- **V1-V3** (1971-73) kernels are PDP-11 **assembly**, and all three share one
  on-disk format: **10-byte** directory entries (2-byte i-number + 8-char name),
  a **bitmap** free-block/inode allocator, a 32-byte inode, device files marked
  by i-numbers below 41 (the root is inode 41), and times in 60ths of a second.
  The i-list, directories-as-files, and device files were already there from the
  1969 design.  Note that no original V1 media survives — what filsys reads is
  the *reconstructed* V1-era format, verified against Yufeng Gao's mid-1972
  "V2 beta" RF image rebuilt from Dennis Ritchie's s1/s2 DECtapes (see
  Acknowledgments); the bytes on a real 1971 V1 pack may have differed in ways
  no longer observable.
- **V4 (1973)** is the **C rewrite** of the kernel *and* the filesystem, and
  the first edition with the **16-byte directory entry** (`d_ino` +
  `d_name[14]`), the same struct that survives into V7's `dir.h`.  The 14 is
  an artifact of making the entry 16 bytes once the i-number took two.  The V4
  inode is **32 bytes** (16 per block): eight 16-bit block addresses, the
  `ILARG` flag switching them to indirect, and a 24-bit size split across a
  byte and a word.
- **V5, V6 (1974-75)**: **no on-disk change** from V4.  V6 alone added
  `int pad[50]` to the superblock struct, but the extra bytes never reach disk
  (see the pad note below), so the on-disk layout is unchanged.
- **V7 (1979)** is the **only format break** in the range.  Disks had grown
  enough that 16-bit block numbers were a handicap, so V7 widened block
  numbers to 24 bits (packed three to a byte-triple by `l3tol`/`ltol3`),
  doubled the inode to 64 bytes (13 addresses: ten direct + single/double/
  triple indirect), made the size a full 32 bits, and added `ctime`.  The
  widening is generally Ken Thompson's, driven by the same portability work
  (Johnson and Ritchie's Interdata port) that produced `daddr_t`.
- **32V** is V7 recompiled for the VAX; structurally identical, but many
  fields have a different byte order (see below).
- **Coherent** (Mark Williams Co.) is V7 with three small changes: a 64-entry
  free-list cache (V7 has 50), an `s_unique` superblock field, and an
  `s_m`/`s_n` cylinder interleave applied when the free list is built.  Its
  byte order is the PDP-11's middle-endian — the format was fixed on the PDP-11
  and preserved verbatim on x86 — so it rides the V7 code path, not 32V's.
- **V8 (Eighth Edition, 1985)**, **V9 (Ninth, 1986)**, **V10 (Tenth, 1989)** are
  the post-V7 Research line.  They keep V7's 64-byte inode (13 three-byte
  addresses) and 16-byte directory entry **byte-identical**, but rearrange the
  superblock — the free list moves into a union at the *end* (offset 248), and
  `s_fsmnt[14]`, `s_lasti` and `s_nbehind` appear — and add symbolic links
  (`IFLNK`).  Free space can be the V7 free list **or a bitmap**; the block size
  grew to 1 KB (V8/V10) and 8 KB (V9), and the free-list cache depth to 178
  (V8/V10) and 946 (V9).  **V9 is big-endian**: it is the Sun-3 (m68k) port, the
  only one whose sources survive.  V10 further adds an *out-of-superblock*
  bitmap for volumes too large for the in-superblock map.  filsys implements
  the family from the published kernel sources (`usr/src/cmd/mkfs.c`,
  `sys/sys/filsys.h`, `filsys.c`); V8 is tested against a disk written and checked by V8 on SIMH VAX-11/780,
  and V9 against V9's own `mkfs`/`fsck` under SunOS 4.1.1 (TME); only V10 has
  not yet been cross-checked against surviving V10 media.

### Format table

| edition | block size | inode size | block addresses | allocator | file size | root inode | bad-block file | directory entry |
|---|---|---|---|---|---|---|---|---|
| PDP-7 | 64 words (256 B) | 12 words (5/block) | 7 words | free list | 56 KB | 4 | none | 8 words |
| V1 / V2 / V3 | 512 | 32 B (16/block) | 8 × 16-bit | bitmap (in superblock) | 64 KB (16-bit) | 41 | none | 10 B |
| V4 / V5 / V6 | 512 | 32 B (16/block) | 8 × 16-bit | free list | 24-bit | 1 | none | 16 B (`d_ino` + 14-char) |
| V7 | 512 | 64 B (8/block) | 13 × 24-bit (3-byte packed) | free list | 32-bit | 2 | inode 1 | 16 B |
| 32V | 512 | 64 B (8/block) | 13 × 24-bit (LE) | free list | 32-bit | 2 | inode 1 | 16 B |
| System III | 512 | 64 B (8/block) | 13 × 24-bit (LE) | free list | 32-bit | 2 | inode 1 | 16 B |
| System V | 512 / 1024 / 2048 / 4096 | 64 B (8/block) | 13 × 24-bit (LE) | free list | 32-bit | 2 | inode 1 | 16 B |
| UNIX PC / 3B1 | 1024 (512 possible) | 64 B (16/block) | 13 × 24-bit (BE) | free list | 32-bit | 2 | inode 1 | 16 B |
| Coherent | 512 | 64 B (8/block) | 13 × 24-bit (ME) | free list (interleaved) | 32-bit | 2 | inode 1 | 16 B |
| Xenix (early) | 1024 | 64 B (16/block) | 13 × 24-bit (LE) | free list (100-entry) | 32-bit | 2 | inode 1 | 16 B |
| 2.9BSD | 1024 | 64 B (16/block) | 7 × 24-bit (ME) | free list | 32-bit | 2 | inode 1 | 16 B |
| 2.11BSD | 1024 | 64 B (16/block) | 7 × 32-bit (ME) | free list | 32-bit | 2 | inode 1 | variable (≤ 63-char) |
| RetroBSD | 1024 | 64 B (16/block) | 7 × 32-bit (LE) | free list (200-entry) | 32-bit | 2 | inode 1 | variable (≤ 63-char), 32-bit i-number |
| V8 | 1024 / 4096 | 64 B (16/64 per block) | 13 × 24-bit (LE) | free list or bitmap | 32-bit | 2 | inode 1 | 16 B |
| V9 (Sun-3; VAX as V8) | 8192 | 64 B (128/block) | 13 × 24-bit (BE) | free list or bitmap | 32-bit | 2 | inode 1 | 16 B |
| V10 | 1024 / 4096 | 64 B (16/64 per block) | 13 × 24-bit (LE) | free list or bitmap (or tail-blocks) | 32-bit | 2 | inode 1 | 16 B |

One engine covers the whole range: a `filsys_desc_t` descriptor (plus its
per-mount `filsys_edition_t` state) and a
`filsys_ops` vtable (`v7fs.c` / `filsys.c` / `filsys_format.c` / `check.c`).
What survives per edition is only what genuinely differs on disk — the inode
codec, the directory-entry codec, the block-mapping topology and the allocator —
each exposed as a vtable op.  `v1fs.c` carries V1's 32-byte inode, 10-byte
dirent and bitmap allocator; `pdp7fs.c` carries the word-addressed block codec,
the 8-word dirent and the on-disk free list; `v7fs.c` carries the V6/V7 inode and
the 2.11BSD variable-length dirent.  File read/write and path lookup are shared
across all of them: they touch only logical bytes and route block I/O through the
`blk_get`/`blk_put` data-block codec (next section).

The PDP-7 row's "block size" is its on-disk **container** (64 × 4-byte word
slots = 256 B); its **logical** block size — the `blocksize` the data layer sees
— is 128 B (64 words × two 7-bit characters).

### Block codec

The abstraction that lets a single file/dir engine serve byte- *and*
word-addressed editions is the data-block codec, `blk_get`/`blk_put` in
`filsys_ops`:

- `read_block`/`write_block` move a raw **container** block to/from the image:
  512 or 1024 bytes for the byte-addressed editions, 64 × 4-byte word slots
  (256 B) for the PDP-7.
- `blk_get`/`blk_put` move a **logical** block — `blocksize` bytes of file data,
  the `bsize` descriptor field — between that container block and a byte buffer.

For the byte-addressed editions the two coincide, so `blk_get`/`blk_put` are
literally `read_block`/`write_block`.  For the PDP-7 they differ: an 18-bit word
is two 7-bit ASCII characters packed in the low bits of each 9-bit half, so a
256-byte container block becomes 128 logical bytes.  `v7fs_file_read`/`file_write`
and `v7fs_lookup` therefore run unchanged for every edition — they only touch
logical bytes and route block I/O through `bmap` + `blk_get`/`blk_put`.

The corollary is a one-line invariant: **`bsize` is the *logical* block size, not
the on-disk footprint.**  The `open` size check `fsize × bsize ≤ image_size`
holds for the byte-addressed editions (logical == physical) but not the PDP-7,
whose on-disk footprint is `fsize × 256` and whose filesystem sits at
`base + P7_SURFACE1`; `p7fs_open` checks the container size directly rather than
deriving it from `bsize`.

### Limits

On-disk architectural maxima — what the format can address, not what a given
disk image holds:

| edition | max filesystem size | max files (inodes) | max file size |
|---|---|---|---|
| PDP-7 | 64 MB (2¹⁸ blocks × 256 B) | 262,144 (18-bit i-number) | 56 KB (7 × 64 × 64 words) |
| V1 / V2 / V3 | 6528 blocks × 512 B (~3.3 MB) | 65,536 (16-bit i-number) | 64 KB (16-bit size field) |
| V4 / V5 / V6 | 32 MB | 65,536 | 1 MB (8 single-indirect × 256 blocks) |
| V7 | 8 GB (2²⁴ blocks × 512 B) | 65,536 | ~1.08 GB (triple indirect) |
| 32V | 8 GB | 65,536 | ~1.08 GB |
| System III | 8 GB | 65,536 | ~1.08 GB |
| System V (R2/R4) | 16 GB | 65,536 | 2 GB (signed `off_t`) (32-bit `di_size`; triple indirect reaches ~16.1 GB) |
| Coherent | 8 GB | 65,536 | ~1.08 GB |
| Xenix (early) | 16 GB (2²⁴ blocks × 1024 B) | 65,536 | 2 GB (signed `off_t`) (32-bit `di_size`; triple indirect reaches ~16.1 GB) |
| 2.9BSD | 16 GB | 65,536 | 2 GB (signed `off_t`) (32-bit `di_size`; triple indirect reaches ~16.1 GB) |
| 2.11BSD | 4 TB (2³² blocks × 1024 B) | 65,536 | 2 GB (signed `off_t`) (32-bit `di_size`; triple indirect reaches ~16.1 GB) |
| RetroBSD | 4 TB (2³² blocks × 1024 B) | 2³² (32-bit i-number) | 2 GB (signed `off_t`) (32-bit `di_size`; triple indirect reaches ~16.1 GB) |
| V8 / V10 | 16 GB (2²⁴ blocks × 1024 B), or 64 GB (2²⁴ × 4096 B) | 65,536 (16-bit i-number) | 2 GB (signed `off_t`) (32-bit `di_size`; triple indirect reaches ~16 GB) |
| V9 | 128 GB (2²⁴ blocks × 8192 B) | 65,536 | 2 GB (signed `off_t`) (32-bit `di_size`; triple indirect reaches ~128 GB) |

The PDP-7's real RB09 disk held only 8000 blocks (2 MB) per surface; 64 MB is
the 18-bit block-number ceiling.  V1's 16-bit block numbers could address 32 MB,
but its free-block and inode bitmaps live *inside the two-block superblock*, so
a V1 volume is capped at 6528 blocks (~3.3 MB) — the bitmaps cannot fit past
that.  V1's 16-bit size field separately caps a file at 64 KB even though the
large-file flag can address a megabyte of blocks.

### Gotchas

- **Installing Unix from tape left the free list in a bad state.**  The early
  distribution tapes laid a filesystem down with `dd`/`restor` rather than a
  clean `mkfs`, and the free list it carried was often stale or incomplete.  On
  the first boot after an install the free blocks were wrong enough that the
  standard procedure was to run `fsck` — specifically `fsck -s`, which rebuilds
  the free list — and repair the disk *before* finishing the installation.
  filsys's `-s` (salvage) is that same rebuild-the-free-list repair, and is what
  a tape install effectively demanded before the system was trusted.
- **The V6 24-bit size is `(size0 << 16) | size1`.**  `size0` (one byte at
  inode offset +5) is the *high* byte and `size1` (the word at +6) is the
  *low* 16 bits, not the other way around.  Getting this backwards makes a
  160-byte root directory read as 40960 and every write fail `ENOSPC`.
- **Root inode differs by edition.**  V4/V5/V6 have `ROOTINO 1` and no
  bad-block file; V7/32V have `ROOTINO 2` and reserve inode 1.  Do not carry
  the V7 "root is 2 / inode 1 is bad blocks" convention back to V6.
- **`s_isize` means two different things.**  In both editions block 0 is the
  boot block and block 1 is the superblock, but what the superblock's `isize`
  field *counts* changed silently between V6 and V7.  V6's `s_isize` is the
  **number of i-list blocks**, so the i-list is blocks `2..s_isize+1` and the
  first data block is `s_isize+2` (the V6 kernel's `ialloc` reads block `i+2`
  for `i < s_isize`, and `badblock` rejects `bn < s_isize+2`).  V7's `s_isize`
  is the **first data block**, so the i-list is blocks `2..s_isize-1`.  A tool
  that reads `isize` with the wrong interpretation is silently off by two
  blocks at the high end of the i-list — exactly the sort of thing that only
  shows up on a full disk.
- **The V7 bad-block file.**  Inode 1 is a regular file with `nlink = 0`
  (nameless), and its `di_addr` entries *are* the bad block numbers,
  marking them allocated.  The kernel's `badblock()` in `alloc.c` is
  unrelated; it is just a range check, and the bad-block *list* is used by
  `mkfs`/`fsck`/`icheck`, not by the running allocator.  Stock V7 `mkfs`
  stubs `badblk()` out and creates an empty bad-block file.
- **A device file's `i_addr[0]` is not a block number; it is the device
  number.**  In V4-V7 a character or block special file stores its
  major/minor device number in `i_addr[0]` (e.g. `/dev/tty0` is `0x300`,
  `/dev/null` is `0x800`, `/dev/mem` is `0x100`) and leaves the rest of
  `i_addr` zero.  Those small numbers collide with the low data-block numbers,
  so a naive "walk every inode and flag a block owned twice" checker reports a
  **double allocation** where there is none: `/bin/cdb` owns block 768, and
  `/dev/tty0` is *also* "768", but only as a device number.  For a while this
  looked like a genuine "two files sharing a block" corruption on the V6
  image; it was always the device files.  A block-ownership audit must skip
  type `IFCHR`/`IFBLK` before reading `i_addr` as block pointers.
- **The device number is `(major << 8) | minor`, and `mknod` stages `/dev`.**
  V7 packs an 8-bit major and 8-bit minor into one 16-bit word —
  `makedev(x,y) = (x<<8)|y` in `/usr/include/sys/types.h` — and that word is
  what sits in `i_addr[0]` (`/dev/tty0` is `0x300` = major 3, minor 0; `/dev/rp3`
  is `0x607` = major 6, minor 7).  `mount.filsys` implements the `mknod`
  operation, so a bootable `/dev` can be staged by running `mknod` on the
  mounted image: the driver re-encodes the host's `makedev(major, minor)` into
  V7's `(major<<8)|minor` and drops it in `i_addr[0]`, leaving the rest of
  `i_addr` zero exactly as V7's `mknod` does.  (The host needs `CAP_MKNOD`, so
  stage as root.)
- **Hard-linking a directory was legal in V7 — and modern Linux won't let a FUSE
  driver even try.**  V7's `link(2)` guarded directory links with
  `if ((ip->i_mode & IFMT) == IFDIR && !suser())`: the superuser could hand a
  directory a second name, and the filesystem recorded it faithfully — nlink
  bumped, `..` *not* rewritten, so the linked directory still points at its
  original parent, which is exactly how you built a cycle.  It was a famous
  footgun; `find`, `fsck`, and the dump/restore tools had no defence against a
  directory cycle until later editions hardened `link()` against directories.
  `mount.filsys` stays faithful: its `link` operation permits directory links.
  But on a Linux host you cannot actually exercise it — the kernel's
  `vfs_link()` returns `EPERM` for `S_ISDIR` *before* a FUSE filesystem's
  `link` callback is ever reached.  The permissiveness survives in the driver
  as archaeology, even where the host platform has since closed the door.
- **V6 added `int pad[50]` to the superblock struct; V4/V5 have no pad.**  The
  V6 `filsys` is 516 bytes, 4 bytes *over* the 512-byte block.  It does
  **not** spill into block 2: V6's `bcopy` counts in 16-bit *words* (its body
  is `*b++ = *a++` over `int *`), and the superblock I/O calls `bcopy(..., 256)`
  = 256 words = 512 bytes, so the last 4 bytes of `pad[50]` (`pad[48]`,
  `pad[49]`) are never written to disk.  Block 2 is the start of the i-list
  and is untouched.  The pad looks like an over-count: `pad[48]` (96 bytes)
  would have landed the struct on exactly 512; `pad[50]` overshoots by 4.
- **32V is not byte-identical to V7 at all.**  *Every* 32-bit field flips byte
  order: `di_size`, `di_atime`/`di_mtime`/`di_ctime`, `s_fsize`, `s_free[]`,
  `s_time`, and the indirect-block `daddr_t` entries.  The **3-byte `di_addr`
  addresses differ too**: the V7 `iexpand` packs them `[hi, lo, mid]`, the 32V
  `iexpand` packs them `[lo, mid, hi]`.  The two kernels' `iexpand` differ in
  exactly where the zero pad byte goes (byte 1 on the PDP-11, byte 3 on the
  VAX).  Only the 16-bit fields (`di_mode`, `di_nlink`, `di_uid`, `di_gid`,
  `s_isize`, `s_nfree`, `s_ninode`, `s_inode[]`) are byte-order neutral.
  filsys handles this with a `-v vax32` selector.
- **V3-and-earlier directories are 10 bytes** (V1–V3: a 2-byte i-number and an
  8-character name), and the PDP-7's are 8 words, so the directory-entry *codec*
  differs from the 16-byte-entry V4-and-later editions.  V1 rides the shared
  codec with `dirent_size=10`/`max_namlen=8`; the PDP-7 keeps a word-based
  `dir_read`/`dir_add`/`dir_remove`.  The directory *walker* above the codec
  (`dir_lookup`) is shared across all of them.

### Byte order (PDP-11)

The PDP-11 is **middle-endian**:

- 16-bit fields: little-endian.
- 32-bit fields (`daddr_t`/`off_t`/`time_t`): high word first, each word
  little-endian.
- 3-byte block pointers in `di_addr` (V7): the low three bytes of that
  middle-endian layout, i.e. `[ hi, lo, mid ]`.
- V7 indirect blocks: 4-byte middle-endian `daddr_t`, 128 entries/block.
- V6 indirect blocks: 2-byte little-endian block numbers, 256 entries/block.
- **32V (VAX)** is little-endian throughout: 32-bit fields low word first, and
  the 3-byte `di_addr` packed `[lo, mid, hi]`.  The `-v vax32` selector flips all
  of these in `v7fs.c` (the `le` byte-order flag).
- **32V also shifts several *superblock* fields two bytes later**: the VAX
  aligns `daddr_t`/`time_t` to 4 bytes, so `s_fsize` moves +2->+4, `s_nfree`
  +6->+8, `s_free[]` +8->+12, `s_ninode` +208->+212, and `s_time` +414->+420
  (each 2-byte field `s_isize`/`s_nfree`/`s_ninode` gains a 2-byte pad after
  it).  The free-list dump block shifts the same way: `df_nfree` is a 4-byte
  `int` on the VAX (2 bytes on the PDP-11), so `df_free[]` moves +2->+4.  The
  inode and directory entry are *not* shifted (their fields already fall on
  4-byte boundaries), so only `filsys` and `fblk` differ in *layout*; every
  other structure differs from V7 only in byte order.
- **V8/V10** are **little-endian** (VAX/386), and **V9** is **big-endian** (the
  Sun-3/m68k port): every multi-byte field — `s_fsize`, `s_tfree`, the 3-byte
  `di_addr` packed `[lo, mid, hi]` vs `[hi, mid, lo]`, the 4-byte free-list
  `df_nfree`/`df_free[]` — follows that byte order.  The descriptor's `bo_le` /
  `bo_be` byte-order ops handle both, with `-o byteorder=` to override.

`v7fs.c` implements `balloc`/`bfree`/`ialloc`/`ifree`/`itrunc`
mirroring the respective kernel's `sys/alloc.c` (V6's and V7's free-list
discipline, and the V8-family's free-list and bitmap allocators), so the free
list stays interchangeable with what a running kernel expects.

### Disk partitions

A V7 disk is a **partitioned** disk, and the partition table is *not on the
disk*; it is compiled into the kernel's device driver (`rp.c`'s `rp_sizes`,
`rk.c`'s table).  The pcollinson RP06 images divide their 340,671 blocks as:

| partition | blocks | size | holds |
|---|---|---|---|
| root (`/dev/rp0`) | 0-4999 | 2.5 MB | `/`, `etc/rc`, `/unix` |
| swap + spare | 5000-18391 | 6.5 MB | (mostly zeroed) |
| `/usr` (`/dev/rp3` = `rp0h`) | 18392-340669 | 165 MB | full source tree |

The root's `/etc/rc` gives it away: `mount /dev/rp3 /usr`, and `/dev/rp3` is a
block device (major 6, minor 7 = `rp0h`).  So the "root smaller than the disk"
is not waste; it is the normal V7 root/swap//usr split, and the `/usr`
filesystem sits **intact** at block 18392 (superblock at 18393: `isize=8189`,
`fsize=322278`, middle-endian).  Mount it in place with the byte offset
(`18392 x 512 = 9416704`): `mount.filsys -v v7 -o offset=9416704 rp06-0.disk mnt`,
and `-c` reports 2064 used inodes, `errors=0`; it mounts as a complete
May-1979 source tree (`/usr/src`, `/usr/sys`, man pages, games).

To locate such a partition you read `/etc/rc` (for the *name*), read the
driver's partition table (for the *offset*), or run **`findfs.filsys`** (see
below), which scans for superblocks at cylinder boundaries and, with `-i`,
traces inode-table runs backwards to their superblocks.  Do not cap `isize`
too low: this `/usr` has `isize=8189` (65,512 inodes), which a naive
"small i-list" heuristic wrongly skips.

`mount.filsys -o offset=N` shifts the superblock read to byte `N`, so a
partition mounts in place without `dd`, and the root and `/usr` partitions
can be mounted from the *same* file at once, nested:

```
mount.filsys -v v7 rp06-0.disk mnt/
mount.filsys -v v7 -o offset=9416704 rp06-0.disk mnt/usr
```

The second (nested) mount works because mount.filsys reports files as the
mounting user (override with `-o uid=,gid=`), so the inner mount point is
owned by you.

### Mount commands

Copy-paste commands per image (images distributed by the
[prebsd](https://github.com/moebiusV/prebsd) project):

    # V7 (rp06-0.disk): root 0-4999, swap 5000-18391, /usr 18392+
    mount.filsys -v v7  rp06-0.disk mnt
    mount.filsys -v v7  -o offset=9416704 rp06-0.disk mnt/usr

    # 32V (32v-rp06.disk): same layout as V7
    mount.filsys -v vax32 32v-rp06.disk mnt
    mount.filsys -v vax32 -o offset=9416704 32v-rp06.disk mnt/usr

    # single-filesystem images
    mount.filsys -v vax32 32v-root.disk mnt       # 32V root only
    mount.filsys -v v6  rk0 mnt                 # V6 root only

Mount the root first, then nest the `/usr` mount on top.

### Finding partitions (findfs.filsys)

`findfs.filsys` locates the filesystems on a raw image.  It scans for superblocks
(validating the edition, i-list and volume sizes, and that the free list holds
only in-range blocks), and with `-i` also scans for inode-table runs and
traces backwards to their superblocks.  Scan at cylinder boundaries to dodge
the false positives a block-by-block sweep of file data produces:

```
findfs.filsys -s 418 rp06-0.disk
# found a v7 (sysvr1) or sysiii filesystem at block 0 (byte 0), isize=202 fsize=5000, chain ok ...
# found a v7 (sysvr1) or sysiii filesystem at block 18392 (byte 9416704), isize=8189 fsize=322278, ...
```

Mount any hit with `mount.filsys -o offset=<byte>`.

It identifies the V8 family by *traversal* rather than a magic word — it chases
the root inode, walks the i-list (which rules out the wrong byte order), and
then decides free-list vs bitmap by walking whichever representation survives
against `s_tfree`.  It reports the **equivalence class** and the geometry it
found (`found a v8 or v10, bs=1024 filesystem …`), honestly grouping the
byte-identical editions (`v1 (v2, v3)`, `v6 (v4, v5, usgpg3)`,
`v7 (sysvr1) or sysiii`); the copy-paste `mount.filsys` line underneath uses a
single canonical `-v` token (`v1`, `v6`, `v7`, `v8`, …).  By default it is
**silent about the hypotheses it discarded**; pass `-V` to see each rejected
candidate and the reason.

## Verification

Every edition and label format is verified on two tracks: **real media and real
OS kernels** wherever surviving disks or emulators exist, plus exhaustive
automated round-trips (`make check` / `test_matrix`) across `amd64`, `s390x`,
`m68k`, and `armhf`.

| edition / family | real media / kernel oracle | `-c` / `fsck` | mount | create/write | chmod/chown | delete |
|---|---|---|---|---|---|---|
| PDP-7 | pdp7-unix reconstruction | yes | yes | yes | yes | yes |
| V1 / V2 / V3 | Gao's `V2 beta` RF (reconstruction) | yes | yes | yes | yes | yes |
| V4 | TUHS `Utah_v4/disk.rk` | yes | yes | yes | yes (on-disk bytes verified) | yes |
| V5 | TUHS `Dennis_v5/v5root` | yes | yes | yes | yes | yes |
| V6 | pcollinson `rk0` / SIMH `uv6swre` | yes | yes | yes | yes | yes |
| V7 | pcollinson `rp06-0.disk` | yes | yes | yes | yes | yes |
| 32V (VAX) | `32v-root.disk`, `32v-rp06.disk` (`/usr`) | yes | yes | yes | yes | yes |
| System III | `sysIII_vax_root.img`, PDP-11 mini-root | yes | yes | yes | yes | yes |
| System V R2 | `sysvr2.rp6` (VAX 1K), UNIX PC 3.51 disks & floppies (68k 1K) | yes | yes | yes | yes | yes |
| Coherent | `disk1..4.4.10.dd` (PUPS base floppies) | yes | yes | yes | yes | yes |
| V8 | installed & `fsck`'d by V8 itself (SIMH VAX-11/780) | yes | yes | yes | — | — |
| V9 | disks made by V9's Sun-3 `mkfs` under SunOS 4.1.1 (TME) | yes | `findfs`, `fsck`, `extract` | counts match V9's `fsck` | — | — |
| V10 | synthetic images across all 3 V10 geometries (no media survive) | yes | yes | yes | yes | yes |
| UFS1 (4.2/4.3/SunOS/NeXT) | NeXTSTEP 3.3 CD & Previous emulator + NetBSD 11 | yes | yes | yes | yes | yes |
| UFS1 / UFS2 (modern BSDs) | FreeBSD 15 / 14.5, OpenBSD 8, NetBSD 11, DragonFly 6.4.2, GhostBSD, HardenedBSD, MidnightBSD | yes | yes | yes | yes | yes |

On-disk verification confirmed raw inode bytes after `chmod`/`chown` and full
free-list/inode restoration on delete (`errors=0`).  NeXTSTEP 3.3 under the
Previous emulator mounts and `fsck`s clean on disks labelled by
`disklabel.filsys` and created by `mkfs.filsys -T nextstep`; NetBSD 11, OpenBSD
8, FreeBSD 15, and DragonFly 6.4.2 install images are identified with zero flags
and round-trip their labels byte for byte.  V8 is tested on a disk written and
checked by V8 itself on SIMH VAX-11/780 (<https://github.com/timnewsham/myv8>);
V9 is checked against V9's own `mkfs`/`fsck` under SunOS 4.1.1 (TME).  RetroBSD
is checked both ways against its own `fsutil` (`tools/judge/retrobsd.sh`), and
against RetroBSD itself on an emulated PIC32 board
(`tools/judge/retrobsd-guest.sh`, with prebsd).  All 19
editions, 6 UFS1 flavors, and 13 label kinds are additionally exercised by
`test_matrix` and `tools/judge/snapshot.sh`.

## Coordination with the simulator

> **Rule: the simulator must not run while the disk is mounted.**  The running
> kernel caches the superblock free list, the inode table, and the buffer
> cache, so editing the disk behind it leaves those stale.  The safe workflow
> is to stage files while the system is *not* running, then boot it fresh.
> (`sync` inside before halting flushes its buffers.)

mount.filsys takes an **advisory byte-range lock** over the filesystem's own
extent: a read-write mount holds an exclusive lock (an OFD lock on Linux, a
POSIX record lock on the BSDs/macOS) from `offset` to `offset + fsize*bsize`, so
a second read-write mount of the *same* filesystem fails with `already open
read-write (use -o no_lock to override)`.  Because the lock spans only the
filesystem's range, mounting the root and `/usr` partitions of one V7 disk at
two mount points is still fine: the extents are disjoint.  A read-only mount
takes no lock at all, but warns if a read-write mount already holds its range.
Pass `-o no_lock` to skip the lock (e.g. when the image is open read-write
through another handle you do not control); the lock is advisory, so it does not
stop a running emulator, which does not participate.  The rule above — do not
let the simulator run while the disk is mounted — remains the real protection
against corrupting an image the emulator has open.

## Layout

- `v7fs.h` / `v7fs.c`: the shared engine — `filsys_desc_t` descriptor and
  per-mount `filsys_edition_t` state, V6/V7/32V/Coherent/Xenix/2.9BSD/2.11BSD
  and V8/V9/V10 codecs, and unified free-list/bitmap probes.
- `ffs.h` / `ffsfs.c` / `alloc_ffs.c` / `ffs_mkfs.c`: Berkeley FFS, UFS1
  (4.2BSD/4.3BSD/4.4BSD/NeXT/Solaris), and UFS2, including the declarative
  `ffs_sb_tells[]` forensic classifier.
- `v1fs.h` / `v1fs.c`: V1/V2/V3 — 32-byte inode, 10-byte dirent, bitmap
  allocator.
- `pdp7fs.h` / `pdp7fs.c`: PDP-7 — 18-bit word codecs (`rb09`, `packed18`,
  `rim`), 8-word dirents, and on-disk free list.
- `alloc_freelist.c` / `alloc_v8bitmap.c`: free-list and V8/V10 bitmap
  allocators.
- `dir_fixed.c` / `dir_var.c`: fixed-width, and the variable-length 2.11BSD and FFS
  directory codecs.
- `label.c` / `unixpc.c`: declarative 13-format disk label table (`kinds[]`),
  multi-label probing (`filsys_label_probe_all()`), boot blocks, bad-block
  remapping, and `filsys_identify_disk()`.
- `filsys.h` / `filsys.c` / `filsys_detect.c` / `filsys_format.c` /
  `filsys_names.c` / `filsys_ops.h`: public API, single library autodetector
  and tie resolver, descriptor table, edition name/alias table, backend vtable.
- `blocktree.c` / `check.h` / `check.c`: shared indirect-block walker and
  multi-phase integrity checker.
- `byteorder.h` / `byteorder.c`: explicit byte-order ops (`bo_le`/`bo_be`/`bo_me`).
- `fuse_core.c` / `fuseops_ll.c` / `fuseops.c` / `fuseops_openbsd.c`: FUSE-free
  core callbacks and per-platform libfuse adapters (one compiled per platform).
- `mount.filsys.c`, `findfs.filsys.c`, `mkfs.filsys.c`, `fsck.filsys.c`,
  `disklabel.filsys.c`, `extract.filsys.c`: the six tools, all sharing the
  library's single detection and descriptor path.
- `src/linux/` & `src/openbsd/`: native kernel drivers compiling the same
  libc-free 28-file engine listed in `MANIFEST.kernel`.
- `test_matrix.c`, `test_check.c`, `test_faults.c`, `test_label.c`,
  `test_tools.c`, `test_ufs.c`, `test_unixpc.c`, `test_oracle.c`: regression,
  confusion-matrix, fault-injection, crash-prefix, property, and oracle tests.
- `tools/judge/`: `format-matrix.py` (derives collision/signature/label
  matrices straight from the C tables with `--diff --verify`), `snapshot.sh`,
  `compare.sh`, and `TELLS`.
- `filsys.5`, `mount.filsys.1`, `findfs.filsys.1`, `mkfs.filsys.1`,
  `fsck.filsys.1`, `disklabel.filsys.1`, `extract.filsys.1`, `filsys.3`:
  format, tool, and library manpages.
- `configure.ac`, `Makefile.am`, `test.sh`, `test.ps1`, `fetch.sh`,
  `packaging/`: build, test, and distro packaging templates (Debian, RPM, Arch,
  Alpine, FreeBSD, NetBSD, OpenBSD, Slackware, NixOS, Gentoo, Homebrew).

## Notes

- Mount read-write only on a **copy** of the image; V4-V7 have no journal; a
  bug corrupts the image.
- **Crash safety and durability**: `test_matrix` proves both process-crash
  recovery and I/O fault tolerance.  After any single injected read/write error
  or crash before close, no block is ever both free and referenced (`dup == 0`),
  every live link count stays at or above its directory entry count, and
  `fsck.filsys -s` recovers cleanly.  `fsync(2)` (and unmount) calls `fsync` on
  the backing image fd, so completed syncs survive host crash and power loss.
- **Soft-updates write ordering** (McKusick & Ganger): never point to a
  structure before initializing it; never reuse a resource before clearing every
  previous pointer to it (`dup == 0`); never drop the last pointer to a live
  resource before installing the replacement.  Link counts rise before the
  directory entry lands and drop only after it is removed, so a crash can leave
  a harmless leak for `fsck` — never a dangling low count.
  `crash_prefix_test` exhaustively checks every single write prefix `k = 0..W`
  of every covered operation (including `append_indirect` and `link`), and
  requires zero aliasing, safe link counts, and clean `fsck -s` recovery at
  every prefix.
- **`mkdir` crash prefix**: `mkdir` writes its initialized inode and `.`/`..`
  before adding the parent entry (rule 1).  A crash between those writes can
  orphan the new directory (which `dup == 0` still protects); `mkdir`'s error
  rollback is covered by fault injection.
- **`property_sequences` drives random operation histories** against the library
  and a small in-memory model, then requires the image to be fsck-clean and every
  surviving file to read back at its modelled size.  A hand-written matrix only
  finds bugs someone thought to write a case for; this finds a different class.
- **High-level FUSE adapter (`fuseops.c` / FUSE2) `tmpfile(3)` caveat:**
  Linux `mount.filsys` uses the low-level inode-keyed adapter (`fuseops_ll.c`,
  no `hard_remove`), where `tmpfile(3)` works.  Under the high-level path
  adapter with `hard_remove`, the kernel answers `fstat(2)` on an
  unlinked-but-still-open descriptor with `-ESTALE` *before* `getattr` is
  dispatched, so `tmpfile(3)` fails with `ESTALE`.  On fuse3 path builds,
  `ftruncate(2)` on the same descriptor still works via `fi->fh` (pinned by
  `test_fuse_unlink_open` in `test.sh`).
- The `-c` integrity check walks the free list and the inode table and
  reports out-of-range block numbers, cycles, and unreadable inodes.
- The triple-indirect path is exercised by `v7_triple_indirect` in
  `test_matrix`: a 9 MiB write crosses the double-indirect boundary (16522
  blocks) and forces `di_addr[12]`, then reads back and fsck's clean.
- The on-disk `fsize` and every inode's `size` are validated against the real
  image size and the data area **before any allocation**, so a corrupt image
  cannot trigger a multi-gigabyte `malloc` or an unbounded loop.  (libFuzzer +
  ASan/UBSan found this class of bug before it shipped.  `make fuzz` seeds a
  corpus of every edition and disk label and runs the read and write paths,
  fsck's repairs among them; build for it with `CC=clang`,
  `CFLAGS="-g -fsanitize=fuzzer-no-link,address,undefined
  -fno-sanitize-recover=undefined"` and
  `--enable-fuzzing`.  `clang --analyze` is quiet; `gcc -fanalyzer` reports one false
  positive — it cannot see through the `fs->io->read` / `fs->word->get`
  indirection in `pdp7fs.c`'s `read_words` to prove all 64 slots are filled.)

`make check` exercises the FUSE-free core (the format codecs, allocators and
checker) through `test_matrix`; it depends on `all`, which also builds
`mount.filsys`, so a link against libfuse is still needed even to run
`make check` alone.  To run the same suite without any FUSE on the link path,
build the test binary directly — `make test_matrix && ./test_matrix` — which
links only `libfilsys.a` (the FUSE-free core) and never touches `mount.filsys`.

## Bugs of the originals

Bugs found in the original sources that filsys does not have (a wrong
comment counts), one to a line:
system, source, the bug, what filsys does.  Each is written up, with its
cost, the code and the test, in [docs/original-bugs.md](docs/original-bugs.md).

- [OB-1](docs/original-bugs.md#ob-1) 2.11BSD `bad144(8)`, `isbad()`: an unsorted table leaves bad sectors unreplaced; filsys sorts it and replaces every one.
- [OB-18](docs/original-bugs.md#ob-18) 2.11BSD `rename(2)`: replacing a directory leaves the parent one link high, and `rmdir` then refuses it; filsys lowers it.
- [OB-2](docs/original-bugs.md#ob-2) 2.11BSD `xp.c`: reads the bad-sector table through partition `h`, wrong if `h` is not the whole drive; filsys reads it at its place on the disk.
- [OB-19](docs/original-bugs.md#ob-19) RetroBSD `fsutil --check`: reads indirect blocks as 16-bit, so past 64 MB `--fix` clears sound files; filsys reads 32 bits.
- [OB-3](docs/original-bugs.md#ob-3) UNIX PC 3.51 `gd.c`: a bad-block table chain that loops back hangs the open for ever; filsys refuses it.
- [OB-4](docs/original-bugs.md#ob-4) UNIX PC 3.51 `gd.c`: two bad sectors may share one spare, each overwriting the other; filsys refuses it.
- [OB-5](docs/original-bugs.md#ob-5) UNIX PC 3.51 `gd.c`: a bad sector may be replaced by a sector itself listed bad; filsys refuses it.
- [OB-7](docs/original-bugs.md#ob-7) V7 `link(2)`: a directory can be linked into its own subtree, a cycle; filsys refuses that link or rename.
- [OB-8](docs/original-bugs.md#ob-8) V7 `bwrite`/`writei`: a failed write is reported as done; filsys returns the error and unwinds.
- [OB-9](docs/original-bugs.md#ob-9) 32V, System III: `s_tfree`/`s_tinode` go stale; filsys counts them afresh.
- [OB-17](docs/original-bugs.md#ob-17) V6, V7 `iget`: a failed inode read frees the inode through a stale link count, and can overwrite it (V7) or its whole block (V6); filsys returns EIO and writes nothing.
- [OB-14](docs/original-bugs.md#ob-14) V7, 32V `icheck -s`: counts the list's closing 0 as a free block, so `s_tfree` is one too high; filsys counts the blocks.
- [OB-15](docs/original-bugs.md#ob-15) V7, 32V `icheck -s`: writes `s_tinode` as 0; filsys counts the free inodes.
- [OB-16](docs/original-bugs.md#ob-16) V7, 32V `icheck -s`: never frees the last block when `s_fsize - 1` is a multiple of `s_n`; filsys frees it.

Wrong comments, which mislead whoever learns the format from the source:

- [OB-6](docs/original-bugs.md#ob-6) UNIX PC 3.51 `gdisk.h`: says the home block's checksum covers 512 bytes, the driver sums 1024; filsys sums 1024.
- [OB-10](docs/original-bugs.md#ob-10) 2.11BSD `dkbad.h`: says 126 bad sectors, the kernel uses 32; filsys reads 32.
- [OB-11](docs/original-bugs.md#ob-11) 2.11BSD `dkbad.h`: says five identical copies, `bad144` writes only the first; filsys reads the first.
- [OB-12](docs/original-bugs.md#ob-12) 2.11BSD `dkbad.h`: says the table is reached through partition `c`, `xp.c` uses `h`; filsys uses neither.
- [OB-13](docs/original-bugs.md#ob-13) UNIX PC 3.51 `gdisk.h`: describes a count, `nxtind` chains and 256-cell blocks the driver ignores or lacks; filsys reads as the driver does.

## Linux kernel support

A short history of how the mainline kernel handled (and then stopped handling)
these filesystems, and why filsys is a FUSE driver rather than a kernel module.

### The driver was removed in 6.15

The `sysv`/`v7` driver had been orphaned since 2023 with nobody willing to
maintain it, and Jan Kara's removal patch landed in the VFS branch for the 6.15
merge window.  The commit is `sysv: Remove the filesystem` (2025-02-21),
dropping ~3.4k lines.

The rationale is worth reading in full, because it bears directly on this
project:

> Since 2002 (change "Replace BKL for chain locking with sysvfs-private rwlock")
> the sysv filesystem was doing IO under a rwlock in its get_block() function
> (yes, a non-sleepable lock hold over a function used to read inode metadata
> for all reads and writes).  Nobody noticed until syzbot in 2023.  This shows
> nobody is using the filesystem.  Just drop it.

Twenty-three years of sleeping under a spinlock on every read and write,
discovered by a fuzzer rather than a user.  The last kernel with it is 6.14; the
driver registry confirms `fs/sysv/super.c` covering 2.5.45 through 6.14 for both
the `sysv` and `v7` type names.

### What it supported: V7 only

`CONFIG_SYSV_FS` registered two filesystem types from one driver.  `-t sysv`,
`-t xenix`, and `-t coherent` were interchangeable names for the SysV family;
`-t v7` was a separate `file_system_type` for Seventh Edition.

V6, V5, and V4 were never supported.  The layouts differ in ways the driver had
no code for — `NICFREE` is 100 rather than 50, the inode is 32 bytes with 8
`addr[]` entries rather than 64 with 40, and `s_isize` counts something
different.  32V was never supported either, for the reason the rest of this
README makes so much of: the 32-bit fields are middle-endian, and the driver's
`fs32_to_cpu` only handled straight LE and BE.

### How it told them apart: magic for SysV, guesswork for V7

Xenix, SysV, and Coherent each have a superblock magic (`0x2b5544`, `0xfd187e20`,
and a `s_fname`/`s_fpack` check respectively), tried in sequence with
byte-swapped variants to determine endianness.

V7 has no magic number at all, so `v7_sanity_check()` guessed.  Roughly:

- superblock plausibility — `s_nfree <= 50`, `s_ninode <= 100`, `s_fsize` under
  the V7 maximum;
- then read block 2 and inspect the root inode at offset 64: it must be a
  directory, non-zero size, size a multiple of 16, and no larger than
  `V7_NFILES` entries.

Because that's a heuristic rather than a magic check, `v7` was never in the
autodetect chain.  You had to name it explicitly with `-t v7`, or nothing
happened — and the heuristic false-negatived on real disks (Lubomir Rintel's
2010 commit is literally titled "fs/sysv: v7: adjust sanity checks for some
volumes").

The detection story outlived the driver only partway.  libblkid still probes
`sysv` and `xenix`, but there is no `v7` prober — same reason: nothing to match
on.

### System V: two alignments, and two places the Linux header misleads

The obvious reference for the System V on-disk format is the kernel's own
`include/linux/sysv_fs.h`, and it is wrong in two places — both caught by
checking against the AT&T sources (`filsys.h` in the 3B2/32000 System V R2
tree, `s5filsys.h` in the i386 R4 tree) and real media (VAX `sysvr2.rp6` and
UNIX PC 3.51 disks):

1. **There is no `s_pad2`.**  `struct sysv4_super_block` puts a 2-byte pad
   between `s_ninode` and `s_inode`, pushing `s_inode` to offset 216.  The real
   struct has none: `ino_t` is `ushort`, so `s_inode` sits at 214 on 4-byte-
   aligned 32-bit ports (VAX, 3B2, x86: `s_magic` at 504, `s_type` at 508).
   On 2-byte-aligned ports (68k / UNIX PC / 3B1, and middle-endian PDP-11),
   32-bit fields pack to 2 bytes, placing `s_magic` at 496 (`s_type` at 500).
   filsys detects both alignments directly from where `s_magic` sits.

2. **`s_state` clean is `FsOKAY = 0x7c269d38`, not `0xcb096f43`.**  `0xcb096f43`
   is `FsBAD` (bad root); mounted/dirty is `FsACTIVE = 0x5e72d81a`.  On clean
   unmount, SVR4 (`s5vfsops.c`) stores `FsOKAY - s_time`, so a volume is clean
   when `s_state + s_time == FsOKAY`.  `s_state` exists on R4 only (4-byte
   aligned); R2/R3 leave that word as `s_fill`.

A fourth finding, this one about System III rather than the header: **System III
is 32V-shaped, not V6 or V7**.  Its on-disk `s5fs` layout is 32V's — `daddr_t`/
`time_t` 4-byte-aligned, little-endian, no magic, no `s_state` — confirmed
against the `sysIII_vax_root.img` distribution image and the System V R2 source.
The PDP-11 form is the same struct but PDP-11-packed (no 4-byte alignment) and
middle-endian, reached as `-v sysiii -a pdp11`.  Its `fsck` adds three checks
filsys adopts: an unreferenced non-regular inode (an install leaves FIFOs
behind), `s_tfree`/`s_tinode` superblock-total checks, and `s_dinfo[4]` — an
8-byte field between `s_time` and `s_tfree` that shifts those totals eight bytes
past the V7 offset.  (The Cloutier USG PG3 tape that first looked like "the V6
precursor" is a USG Programmer's Workbench tape, V6-based and predating System
III proper.)  PDP-11 System V Release 1 is V7 with no magic at all; the
`0xfd187e20` s5fs magic only appears on the 32-bit ports (VAX/3B2/68k) from
Release 2 on.

### mkfs and fsck: never existed

Not removed — never written.  util-linux ships exactly these:

```
/sbin/mkfs.{bfs,cramfs,ext2,ext3,ext4,minix}
/sbin/fsck.{cramfs,ext2,ext3,ext4,minix}
```

No `mkfs.sysv`, no `fsck.sysv`, no `v7` variants.  fsck(8)'s own SEE ALSO lists
ext2/ext3, cramfs, jfs, nfs, minix, msdos, vfat, xfs and reiserfsck — nothing in
the family.  So even in 6.14 you could mount a V7 image read-write with a driver
carrying a 23-year-old locking bug, and had no way to create one or check one.

### What this means for filsys

Mainline Linux supported **one** Research Unix edition (V7), guessed at it,
had no `mkfs`, no `fsck`, no `findfs`, carried a 23-year-old locking bug, and
removed it in 6.15.  filsys delivers **19 editions**, **13 disk labels** with
boot blocks and bad-block remapping, zero-flag forensic autodetection, `mkfs`,
`fsck`, `findfs`, zero-mount `extract`, 11 tested FUSE platforms — **and** two
clean native kernel drivers (`src/linux/` and `src/openbsd/`) sharing one
libc-free, fuzz-tested engine whose every stack frame stays under 512 bytes.

Unlike `plan9port`'s `v10fs` (single-indirect only, wrong mode mask `0160000`
losing symlinks and corrupting files past ~4 MB), filsys walks the full
triple-indirect chain (10 direct + single + double + triple) and uses exact
per-edition mode tables — including V9/V10's `ICONC` concurrency bit (`01000`).

And because the core engine is isolated from every host VFS and fuzzed under
libFuzzer + ASan/UBSan + exhaustive crash-prefix testing, the userspace tools
never wedge a kernel on a corrupt disk image, while the Linux and OpenBSD
kernel drivers stay small, auditable, and strictly bounded in stack depth.

## Acknowledgments

filsys does not so much read filesystems as read the work of a handful of
people who built them and a smaller handful who saved them from a notebook in a
box.  We wrote none of the on-disk formats, recovered none of the listings,
typed none of the assembly, and built none of the images this project mounts;
that labour was all done by others, and the debt is total.

The formats themselves are the work of **Kenneth Lane Thompson**, **Dennis
MacAlistair Ritchie**, and **Rudd Canaday**, who designed the filesystem in
1969 and wrote it first for the word-addressed PDP-7 and then across V1–V3 in
hand-assembled PDP-11 code.  Ritchie's own account is "The Evolution of the
Unix Time-sharing System".

The reason there is anything left to read is a small group of modern
restorationists who did the unglamorous, painstaking work of lifting 1969–1973
source off paper and tape into a form we could study:

- **Norman Wilson** made the original scans of the PDP-7 (and V1) assembly
  listings while he was at Bell Labs.  There is no PDP-7 source — and no format
  to reverse-engineer — without those scans.
- **Warren Toomey** received Dennis Ritchie's original V1–V3 DECtapes in 1997,
  founded **The Unix Heritage Society (TUHS)** to preserve all of it, led the
  *pdp7-unix* resurrection, typed the barely-legible scans into assembler
  source, and wrote the `mkfs7`/`fsck7` Perl tools whose constants are the
  authoritative record of the PDP-7 on-disk format this backend follows.
- **Angelo Papenhoff** analysed the Dennis Ritchie DECtapes that Toomey had held
  back, recovering V2–V4 binaries and identifying the `NB` intermediate
  language, and published the tape contents on TUHS.
- **Yufeng Gao** rebuilt the mid-1972 "V2 beta" system from the s1/s2 tapes;
  its RF disk image is the surviving machine-readable reference against which
  the V1–V3 on-disk format was verified here.
- **Phil Budne** coaxed the restored PDP-7 kernel up to a login prompt, wrote
  the RIM bootstrap that boots it on real hardware, and fixed transcription
  errors in the shell and `ed`.
- **Robert Swierczek** made the B compiler self-hosting on the restored system.
- **Dennis Ritchie** personally preserved and donated the DECtapes and source
  that became the `Dennis_v1` archive, without which V1–V3 would be a gap.
- The **Living Computer Museum** ran the restored system on a real PDP-7,
  proving the reconstruction faithful.

The V6 and V7 disk images that filsys verifies every edition against came from
two more people, further down the preservation chain:

- **Keith Bostic** supplied the V7 tape now preserved as TUHS's
  *Keith_Bostic_v7* archive — the tape from which the V7 test image was
  unpacked.
- **Paul Collinson** (the `pcollinson` of the `unixv6-extras` and
  `unixv7-extras` projects) unpacked that tape into the `rp06-0.disk` image and
  built the V6 `rk0` image, then hosted them so a filesystem can be fetched with
  a single `curl` instead of a tape drive.

The Coherent filesystem is the work of **Mark Williams Company** (MWC), which
sold Coherent as a commercial Unix clone from 1980 into the 1990s.  **Robert
"Bob" Swartz**, MWC's founder and president, agreed on 3 January 2015 to release
the Coherent command and system sources under the **3-clause BSD license**;
that dump — source, some RCS history, tarballs, and a version-4 binary
distribution — is published at `nesssoftware.com/home/mwc/source.php`, mirrored
on the Internet Archive as `mwc-coherent-unix-clone`, and on GitHub as
`gspu/Coherent`.  It is that release that makes the Coherent backend here
possible and freely implementable.

The AT&T UNIX PC (3B1) support began with **Viz** ([visionik](https://github.com/visionik)
on GitHub), who wrote it for his own 3B1 disks and offered it in issue #1: the
volume home block and slice table, the spare-sector and bad-block mapping, the
68000 System V superblock, and the tests and real-disk check that proved them.
filsys reshaped it into the disk-label layer, but the reading of those disks is
his.

**Jay Logue**'s [retro-fuse](https://github.com/jaylogue/retro-fuse) did this
first: a FUSE driver for V6/V7/2.9BSD/2.11BSD that incorporates the *genuine*
kernel source, lightly modernized to run in userspace, rather than
reimplementing the formats.  filsys is an independent from-scratch reimplementation with a very
different architecture — one `filsys_desc_t` descriptor and a single
`filsys_ops` vtable across nineteen editions, plus an in-process `fsck` — and
wider coverage (PDP-7 through V10, 32V, Coherent, Xenix, System III/V), where
retro-fuse ships four separate per-edition C APIs and no in-process checker.
`docs/comparison.md` runs retro-fuse's four editions and
[FUSE-sysv](https://codefloe.com/mk2s/FUSE-sysv.git) (a UNIX PC System V
driver in Zig) against filsys under the same crashes, faults, random
operation sequences and real disks, and lists what filsys learned from them.

Every format table in this document was read out of code, tape, or image that
these people recovered or released; our project would not exist without their
work.

- pdp7-unix restoration: <https://github.com/DoctorWkt/pdp7-unix>
- Norman Wilson's scans: <https://www.tuhs.org/Archive/Distributions/Research/McIlroy_v0/>
- The V1–V3 archive: <https://www.tuhs.org/Archive/Distributions/Research/Dennis_v1/>
- Keith Bostic's V7 tape: <https://www.tuhs.org/Archive/Distributions/Research/Keith_Bostic_v7>
- Paul Collinson's V6/V7 images: <https://github.com/pcollinson/unixv7-extras>
- The Unix Heritage Society: <https://www.tuhs.org/>
- Coherent source (Robert Swartz's 2015 BSD-licensed release): <http://www.nesssoftware.com/home/mwc/source.php>
- Coherent source mirror (GitHub): <https://github.com/gspu/Coherent>
- Ritchie's history: <https://www.bell-labs.com/usr/dmr/www/hist.html>

## Contributing

Contributions are welcome: code, disk images, sources and corrections alike.

- **With a change:** fork the repository on GitHub, make your change on a
  branch, and open a pull request against `main`.  Say what it does and how
  you tested it.  `./configure && make && make check` should pass; a change to
  how filsys writes should also pass the slow crash and fault suite
  (`FILSYS_SLOW_TESTS=1 ./test_matrix`).  New behaviour wants a test in
  `test_matrix.c`, and a new option or file format its man page.  Add a line to
  `NEWS` and an entry to `ChangeLog`.
- **Without code:** open an issue.  A bug report, a disk image filsys cannot
  read, a citation for an on-disk format, or a description of a change you
  have made elsewhere (issue #1, the UNIX PC disks, began that way) are all
  useful.  A small or scrubbed image that shows the problem helps most.

A pull request may be reshaped before it is merged, to fit what is already
here; you stay its author, and `AUTHORS`, `NEWS` and the README credit you.
Contributions are taken under the ISC licence below.

## License

Everything in this repository — the library and tools (`pdp7fs.c`, `v1fs.c`,
`v7fs.c`, `filsys.c`, `filsys_format.c`, `filsys_names.c`, `blocktree.c`,
`byteorder.c`, `check.c`, `fuse_core.c`, `mount.filsys.c`, `findfs.filsys.c`,
`mkfs.filsys.c`, `fsck.filsys.c`, the FUSE adapters `fuseops_ll.c` / `fuseops.c` /
`fuseops_openbsd.c`, the test drivers `test_matrix.c` /
`test_oracle.c`, their headers, and the manpages) — is licensed under the
**ISC license**: Copyright (c) 2026 David Walther.  The text is in
[`COPYING`](COPYING).
