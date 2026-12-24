#!/bin/sh
# openbsd.sh TARBALL OUTDIR: the OpenBSD package from the release tarball,
# through the ports tree, as root (it fetches the tree, and checks its
# signature, if there is none).
# SPDX-License-Identifier: ISC
set -eu
[ $# -eq 2 ] || { echo "usage: openbsd.sh TARBALL OUTDIR" >&2; exit 2; }
top=$(cd "$(dirname "$0")/../.." && pwd)
tarball=$(realpath "$1"); mkdir -p "$2"; out=$(realpath "$2")
v=$(basename "$tarball" .tar.gz); v=${v#filsys-}
rel=$(uname -r)
if [ ! -f /usr/ports/infrastructure/mk/bsd.port.mk ]; then
    cd /usr
    ftp -V "https://cdn.openbsd.org/pub/OpenBSD/$rel/ports.tar.gz"
    ftp -V "https://cdn.openbsd.org/pub/OpenBSD/$rel/SHA256.sig"
    signify -C -p "/etc/signify/openbsd-$(echo "$rel" | tr -d .)-base.pub" -x SHA256.sig ports.tar.gz
    tar -xzf ports.tar.gz
    rm ports.tar.gz SHA256.sig
fi
p=/usr/ports/sysutils/filsys
rm -rf "$p"; mkdir -p "$p" /usr/ports/distfiles
cp -R "$top/packaging/openbsd/." "$p/"
sed "s/^V =.*/V =		$v/" "$top/packaging/openbsd/Makefile" >"$p/Makefile"
cp "$tarball" /usr/ports/distfiles/
cd "$p"
make makesum
make package
make port-lib-depends-check
/usr/ports/infrastructure/bin/portcheck
cp "/usr/ports/packages/$(uname -p)/all/filsys-$v.tgz" "$out/filsys-$v.openbsd-$(uname -p).tgz"
