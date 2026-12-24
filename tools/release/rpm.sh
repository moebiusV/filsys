#!/bin/sh
# rpm.sh TARBALL OUTDIR: the RPMs from the release tarball, as root on a Fedora
# system (it installs what it needs).
# SPDX-License-Identifier: ISC
set -eu
[ $# -eq 2 ] || { echo "usage: rpm.sh TARBALL OUTDIR" >&2; exit 2; }
top=$(cd "$(dirname "$0")/../.." && pwd)
tarball=$(realpath "$1"); mkdir -p "$2"; out=$(realpath "$2")
v=$(basename "$tarball" .tar.gz); v=${v#filsys-}
dnf install -y -q rpm-build gcc make pkgconf-pkg-config fuse3-devel
w=$(mktemp -d "${TMPDIR:-/var/tmp}/rpm.XXXXXX")
mkdir "$w/SOURCES" "$w/SPECS"
cp "$tarball" "$w/SOURCES/"
sed "s/^Version:.*/Version:        $v/" "$top/packaging/filsys.spec" >"$w/SPECS/filsys.spec"
rpmbuild --define "_topdir $w" -bb "$w/SPECS/filsys.spec"
find "$w/RPMS" -name '*.rpm' -exec cp {} "$out/" \;
