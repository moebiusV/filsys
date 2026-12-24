#!/bin/sh
# apk.sh TARBALL OUTDIR: the Alpine packages from the release tarball, as root
# on an Alpine system (it installs what it needs, and builds as a user of its
# own, as abuild requires).
# SPDX-License-Identifier: ISC
set -eu
[ $# -eq 2 ] || { echo "usage: apk.sh TARBALL OUTDIR" >&2; exit 2; }
top=$(cd "$(dirname "$0")/../.." && pwd)
tarball=$(realpath "$1"); mkdir -p "$2"; out=$(realpath "$2")
v=$(basename "$tarball" .tar.gz); v=${v#filsys-}
apk add -q alpine-sdk fuse3-dev bsd-compat-headers
id builder >/dev/null 2>&1 || adduser -D builder
addgroup builder abuild
w=$(mktemp -d /var/tmp/apk.XXXXXX)
mkdir "$w/filsys" "$w/src" "$w/repo"
sed "s/^pkgver=.*/pkgver=$v/" "$top/packaging/alpine/APKBUILD" >"$w/filsys/APKBUILD"
cp "$tarball" "$w/src/"
chown -R builder "$w"
su builder -c 'abuild-keygen -a -n' >/dev/null
find /home/builder -name "*.rsa.pub" -exec cp {} /etc/apk/keys/ \;
su builder -c "cd $w/filsys && SRCDEST=$w/src REPODEST=$w/repo abuild checksum && SRCDEST=$w/src REPODEST=$w/repo abuild -d"
find "$w/repo" -name '*.apk' -exec cp {} "$out/" \;
