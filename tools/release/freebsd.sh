#!/bin/sh
# freebsd.sh TARBALL OUTDIR: the FreeBSD package from the release tarball,
# through the ports tree, as root (it fetches the tree if there is none).
# SPDX-License-Identifier: ISC
set -eu
[ $# -eq 2 ] || { echo "usage: freebsd.sh TARBALL OUTDIR" >&2; exit 2; }
top=$(cd "$(dirname "$0")/../.." && pwd)
tarball=$(realpath "$1"); mkdir -p "$2"; out=$(realpath "$2")
v=$(basename "$tarball" .tar.gz); v=${v#filsys-}
pkg install -y gmake pkgconf fusefs-libs3 git-lite
[ -f /usr/ports/Mk/bsd.port.mk ] ||
    git clone -q --depth 1 https://git.FreeBSD.org/ports.git /usr/ports
p=/usr/ports/sysutils/filsys
rm -rf "$p"; mkdir -p "$p" /var/tmp/distfiles
cp -R "$top/packaging/freebsd/." "$p/"
sed -i '' "s/^PORTVERSION=.*/PORTVERSION=	$v/" "$p/Makefile"
cp "$tarball" /var/tmp/distfiles/
export DISTDIR=/var/tmp/distfiles BATCH=yes
make -C "$p" makesum
make -C "$p" stage check-plist
make -C "$p" package
cp "$p"/work/pkg/filsys-*.pkg "$out/filsys-$v.freebsd-$(uname -p).pkg"
