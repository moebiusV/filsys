#!/bin/sh
# deb.sh TARBALL OUTDIR: the Debian packages from the release tarball, as root
# on a Debian or Ubuntu system (it installs what it needs).
# SPDX-License-Identifier: ISC
set -eu
[ $# -eq 2 ] || { echo "usage: deb.sh TARBALL OUTDIR" >&2; exit 2; }
top=$(cd "$(dirname "$0")/../.." && pwd)
tarball=$(realpath "$1"); mkdir -p "$2"; out=$(realpath "$2")
v=$(basename "$tarball" .tar.gz); v=${v#filsys-}
export DEBIAN_FRONTEND=noninteractive
apt-get update -q
apt-get install -y -q build-essential debhelper pkg-config libfuse3-dev
w=$(mktemp -d "${TMPDIR:-/var/tmp}/deb.XXXXXX")
tar -C "$w" -xzf "$tarball"
cp -R "$top/packaging/debian" "$w/filsys-$v/debian"
log=$w/filsys-$v/debian/changelog
if ! head -n 1 "$log" | grep -q "^filsys ($v-"; then
    { printf 'filsys (%s-1) unstable; urgency=medium\n\n  * Built by the release workflow.\n\n -- David Walther <david@clearbrookdistillery.com>  %s\n\n' \
          "$v" "$(date -R)"; cat "$log"; } >"$log.new"
    mv "$log.new" "$log"
fi
(cd "$w/filsys-$v" && dpkg-buildpackage -us -uc -b)
cp "$w"/*.deb "$out/"
