Name:           filsys
Version:        4.5.0
Release:        1%{?dist}
Summary:        FUSE driver for Research Unix (PDP-7 through V10, 32V, Coherent, Xenix, 2.9/2.11BSD, System III/V) filesystem images

License:        ISC
URL:            https://github.com/moebiusV/filsys
Source0:        https://github.com/moebiusV/filsys/releases/download/v%{version}/%{name}-%{version}.tar.gz

BuildRequires:  gcc
BuildRequires:  make
BuildRequires:  pkgconfig(fuse3)

Requires:       fuse3
Recommends:     v7unix-toolchain
Recommends:     prebsd

%description
filsys mounts a Research Unix filesystem image (PDP-7 through V10, plus 32V,
Coherent, Xenix, 2.9/2.11BSD, System III, and System V) as a FUSE filesystem,
so files can be copied on and off the image for use with a simulator such as
SIMH pdp11.

It understands each edition's on-disk format exactly - middle-endian byte order
and the kernel's own free-list allocation discipline - so files staged with it
are seen by a running kernel of that edition after the image is booted.

%package        devel
Summary:        Static library and headers for reading Research Unix filesystem images
Provides:       %{name}-static = %{version}-%{release}

%description    devel
The filsys access library without FUSE: the static library libfilsys.a, the
headers filsys/filsys.h and filsys/filsys_engine.h, and filsys.pc.

%prep
%autosetup

%build
%configure
%make_build

%install
%make_install

%files
%license COPYING
%doc README.md AUTHORS NEWS ChangeLog
%{_bindir}/disklabel.filsys
%{_bindir}/extract.filsys
%{_bindir}/findfs.filsys
%{_bindir}/fsck.filsys
%{_bindir}/mkfs.filsys
%{_sbindir}/mount.filsys
%{_mandir}/man1/disklabel.filsys.1*
%{_mandir}/man1/extract.filsys.1*
%{_mandir}/man1/findfs.filsys.1*
%{_mandir}/man1/fsck.filsys.1*
%{_mandir}/man1/mkfs.filsys.1*
%{_mandir}/man1/mount.filsys.1*
%{_mandir}/man5/filsys.5*

%files devel
%license COPYING
%{_includedir}/filsys/
%{_libdir}/libfilsys.a
%{_libdir}/pkgconfig/filsys.pc
%{_mandir}/man3/filsys.3*

%changelog
* Mon Dec 28 2026 David Walther <david@clearbrookdistillery.com> - 4.5.0-1
- UFS times, flags, generation and device numbers as the natives keep them.

* Sun Dec 27 2026 David Walther <david@clearbrookdistillery.com> - 4.4.2-1
- Linux driver read-write; NeXT labels and volumes; whole-volume detection.

* Mon Dec 21 2026 David Walther <david@clearbrookdistillery.com> - 4.4.1-1
- fsck fixes: damaged UFS1 inodes and directories, and interrupted rmdir.

* Mon Dec 21 2026 David Walther <david@clearbrookdistillery.com> - 4.4.0-1
- UFS1 read and write, UFS2 read; fsck -b and -r; fixes to the kernel drivers.

* Sun Dec 20 2026 David Walther <david@clearbrookdistillery.com> - 4.3.0-1
- extract.filsys; 3BSD to 4.1BSD (-v bsd41);
  mounting on Windows (WinFsp), macOS and DragonFly; Linux and OpenBSD
  kernel drivers (unixfs); AT&T 3B2 disk labels; and fixes for V8, V9 and
  V10 volumes, mkfs on used disks and fsck's numbers.

* Thu Dec 03 2026 David Walther <david@clearbrookdistillery.com> - 4.2.0-1
- UNIX PC (3B1) disks, floppies and boot code; four kinds of disk label and
  disklabel.filsys; 2.11BSD directories, System V free lists and linked
  directories as their kernels keep them; bad blocks in mkfs and fsck; and a
  POSIX-free filsys.h (filsys_readdir, filsys_open_ino and filsys_fill_stat
  removed, the on-disk types in filsys_engine.h).

* Mon Sep 14 2026 David Walther <david@clearbrookdistillery.com> - 4.1.2-1
- fsck no longer leaks its autodetected byte-order string; 2.11BSD directory
  records respect the 512-byte DIRBLKSIZ boundary; V6 inode liveness is one
  predicate; six code-review findings are fixed and regression-tested; and the
  engine is consolidated (one descriptor, fewer vtable slots, targeted
  directory updates, engine types split out of v7fs.h) with no API change.

* Mon Sep 14 2026 David Walther <david@clearbrookdistillery.com> - 4.1.1-1
- fsck -i no longer spins on end-of-input; stat returns -EIO when an indirect
  block is unreadable instead of silently reporting st_blocks == 0.

* Sun Sep 13 2026 David Walther <david@clearbrookdistillery.com> - 4.1.0-1
- Format probes report a confidence level and an explicit -v is verified
  before a read-write mount, so a mis-decoded superblock is refused rather
  than silently corrupted; the per-edition st_blocks counters are folded
  into one shared walker.

* Wed Sep 09 2026 David Walther <david@clearbrookdistillery.com> - 3.1.1-1
- filsys_close no longer reports success on a failed deferred free or flush;
  add FUSE-boundary ftruncate-on-unlinked-open and rename crash-prefix tests,
  and the FILSYS_ONLY/FILSYS_MUT test selectors.

* Wed Sep 09 2026 David Walther <david@clearbrookdistillery.com> - 3.1.0-1
- Fix hard_remove lifecycle bugs (rename-over-open inode free, fsck orphan
  report, pending free drain, fstat/ftruncate on unlinked-open fd); make
  test.sh BSD-portable and the BSD CI actually run the image test.

* Wed Sep 09 2026 David Walther <david@clearbrookdistillery.com> - 3.0.2-1
- Correct the stale "V0-V7, 32V" coverage in the package descriptions; note
  that packaging/ and README.distributions are source-only, not in the tarball.

* Wed Sep 09 2026 David Walther <david@clearbrookdistillery.com> - 3.0.1-1
- Fix the stale "v6fs/v7fs backends" header comment; make test_matrix build
  mkfs/fsck/findfs before it runs.

* Wed Sep 09 2026 David Walther <david@clearbrookdistillery.com> - 3.0.0-1
- V8/V9/V10 and System III/System V editions; FUSE-free core; symlink support;
  open-unlink (hard_remove); the advisory image lock (-o no_lock); st_blocks;
  the durability work; and a BSD/macOS/distro CI matrix.

* Sun Sep 06 2026 David Walther <david@clearbrookdistillery.com> - 2.0.3-1
- Fold the V6 and 2.11BSD backends into the V7 engine; add the byte-order
  ops table (byteorder.c) and the per-edition format descriptor
  (filsys_format.c).

* Sat Sep 05 2026 David Walther <david@clearbrookdistillery.com> - 2.0.2-1
- Per-edition block size and zero-fill in the facade; name-length matrix test.

* Sat Sep 05 2026 David Walther <david@clearbrookdistillery.com> - 2.0.1-1
- Fix 2.11BSD long filenames (63-character names were rejected by the facade).

* Sat Sep 05 2026 David Walther <david@clearbrookdistillery.com> - 2.0.0-1
- Xenix, 2.9BSD and 2.11BSD filesystem support (mount, fsck, mkfs, findfs).
- 32V renamed vax32; mount/fsck/mkfs require an explicit -v.

* Fri Sep 04 2026 David Walther <david@clearbrookdistillery.com> - 1.3.0-1
- Coherent (Mark Williams Co.) filesystem support: mount, fsck, mkfs, findfs.
- fsck: per-inode state byte, bad-block handling, duplicate-block rescan,
  and interactive repair (-i / -y).

* Fri Sep 04 2026 David Walther <david@clearbrookdistillery.com> - 1.2.6-1
- fsck preen (-p), lost+found recovery, dcheck validation, clean/dirty flag.

* Fri Sep 04 2026 David Walther <david@clearbrookdistillery.com> - 1.2.5-1
- Support V0 (PDP-7) through V7 and 32V; fsck/mkfs validation fixes.
