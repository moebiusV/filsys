#!/bin/sh
# netbsd.sh TARBALL OUTDIR: the NetBSD package from the release tarball,
# through pkgsrc, as root (it fetches pkgsrc if there is none).
# SPDX-License-Identifier: ISC
set -eu
[ $# -eq 2 ] || { echo "usage: netbsd.sh TARBALL OUTDIR" >&2; exit 2; }
top=$(cd "$(dirname "$0")/../.." && pwd)
tarball=$(realpath "$1"); mkdir -p "$2"; out=$(realpath "$2")
v=$(basename "$tarball" .tar.gz); v=${v#filsys-}
# the build tools as binary packages where a repository is set; pkgsrc itself
# refuses to work while PKG_PATH is set
/usr/sbin/pkg_add gmake pkgconf >/dev/null 2>&1 || true
unset PKG_PATH
if [ ! -f /usr/pkgsrc/mk/bsd.pkg.mk ]; then
    ftp -o /var/tmp/pkgsrc.tar.gz https://cdn.NetBSD.org/pub/pkgsrc/current/pkgsrc.tar.gz
    tar -C /usr -xzf /var/tmp/pkgsrc.tar.gz
    rm /var/tmp/pkgsrc.tar.gz
fi
p=/usr/pkgsrc/sysutils/filsys
rm -rf "$p"; mkdir -p "$p" /var/tmp/distfiles
cp -R "$top/packaging/netbsd/." "$p/"
sed -e "s/^DISTNAME=.*/DISTNAME=	filsys-$v/" -e "s,/download/v[0-9.]*/,/download/v$v/," \
    "$top/packaging/netbsd/Makefile" >"$p/Makefile"
cp "$tarball" /var/tmp/distfiles/
cd "$p"
make DISTDIR=/var/tmp/distfiles makesum
make DISTDIR=/var/tmp/distfiles package
cp "$(make show-var VARNAME=PKGFILE)" "$out/filsys-$v.netbsd-$(uname -p).tgz"
