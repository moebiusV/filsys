#!/bin/sh
# linux-drop.sh DIR [KERNEL-BUILD-DIR]
#
# Put the unixfs Linux driver (src/linux) and the filsys engine
# (MANIFEST.kernel) together in DIR and build the module there, against the
# running kernel's headers or those given.  The result is DIR/unixfs.ko.
# SPDX-License-Identifier: ISC
set -eu

die() { echo "linux-drop.sh: $*" >&2; exit 1; }

[ $# -ge 1 ] && [ $# -le 2 ] || die "usage: linux-drop.sh DIR [KERNEL-BUILD-DIR]"
top=$(cd "$(dirname "$0")/.." && pwd)
kdir=${2:-/lib/modules/$(uname -r)/build}
[ -f "$kdir/Makefile" ] || die "$kdir: no kernel headers there"

mkdir -p "$1/engine"
out=$(cd "$1" && pwd)
cp "$top"/src/linux/*.[ch] "$top/src/linux/Kbuild" "$out/"
cp "$top/MANIFEST.kernel" "$out/engine/"
for f in $(grep -v '^#' "$top/MANIFEST.kernel"); do
    cp "$top/$f" "$out/engine/"
done
make -C "$kdir" M="$out" modules
