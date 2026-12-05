#! /bin/sh
# openbsd-drop.sh -- put the unixfs driver into an OpenBSD source tree.
#
#     tools/openbsd-drop.sh SRC
#
# SRC is the top of an OpenBSD source tree (the directory holding sys/ and
# sbin/).  This copies src/openbsd/sys/unixfs to SRC/sys/unixfs, the engine
# (the files MANIFEST.kernel names) to SRC/sys/unixfs/engine,
# src/openbsd/sbin/mount_unixfs to SRC/sbin/mount_unixfs, and applies
# src/openbsd/registration.diff (the five kernel edits and sbin/Makefile) unless
# it is applied already.  Run it again after changing filsys: the copies are
# refreshed and the diff left alone.  Then build a kernel with `option UNIXFS`
# (GENERIC has it after the diff) and make in sbin/mount_unixfs;
# src/openbsd/README says how.
set -e
top=$(cd "$(dirname "$0")/.." && pwd)
src=${1:?usage: openbsd-drop.sh SRC}
src=$(cd "$src" && pwd)
[ -d "$src/sys/kern" ] && [ -d "$src/sbin" ] ||
    { echo "openbsd-drop.sh: $src is not an OpenBSD source tree" >&2; exit 1; }

# Copy one file to a temporary name beside its destination, then rename it in.
put() {
    mkdir -p "$(dirname "$2")"
    cp "$1" "$2.drop$$"
    mv -f "$2.drop$$" "$2"
}

for f in "$top"/src/openbsd/sys/unixfs/*; do
    put "$f" "$src/sys/unixfs/$(basename "$f")"
done
for f in $(grep -v '^#' "$top/MANIFEST.kernel"); do
    put "$top/$f" "$src/sys/unixfs/engine/$f"
done
for f in "$top"/src/openbsd/sbin/mount_unixfs/*; do
    put "$f" "$src/sbin/mount_unixfs/$(basename "$f")"
done

diff=$top/src/openbsd/registration.diff
if patch -s -f -R --dry-run -p1 -d "$src" < "$diff" >/dev/null 2>&1; then
    echo "registration.diff: already applied"
else
    patch -s -f -p1 -d "$src" < "$diff"
    echo "registration.diff: applied"
fi
echo "unixfs dropped into $src"
