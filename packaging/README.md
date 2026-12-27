# Distro packaging for filsys

Templates for the main package formats.  Each builds from the release tarball
produced by `make dist` (or an upstream release download).

## Debian / Ubuntu (.deb)

```sh
# from an unpacked source tree that has a debian/ directory
cp -r packaging/debian debian
debuild -us -uc            # or: dpkg-buildpackage -us -uc
```

## Fedora / RHEL / openSUSE (.rpm)

```sh
# place the tarball where rpmbuild expects it, then:
rpmbuild -ba packaging/filsys.spec
```

## Arch (PKGBUILD)

```sh
# drop PKGBUILD into a dir with the tarball, then:
makepkg -si
```

## Notes

- `libfuse3-dev` (Debian), `fuse3-devel` (Fedora), and `fuse3` (Arch) provide
  the `fuse3.pc` pkg-config file used by `./configure`.
- Each recipe puts the files where its system wants them, from the one
  `make install` (five tools in bin, mount.filsys in sbin, libfilsys.a, the
  headers in include/filsys, filsys.pc, seven man pages): Debian and RPM split
  the library and headers into libfilsys-dev / filsys-devel; Alpine into
  -static, -dev and -doc; Arch merges sbin into /usr/bin; FreeBSD and GhostBSD
  put filsys.pc in libdata/pkgconfig; Slackware uses /usr/man, /usr/lib64 and
  /sbin for the mount helper.
- Disk images are not part of the package; prebsd keeps them.
- After a release, the tarball's checksums are pinned in PKGBUILD, APKBUILD,
  the distinfo files and the Homebrew formula (nix reports its own hash).
