#!/bin/sh
# realread.sh BIN FILSYS WORK EDITION IMAGE [SKIP COUNT]
# Read fidelity on a real disk: copy COUNT 512-byte sectors from SKIP of
# IMAGE into WORK, then dump the whole tree with retro-fuse (rfdrv, empty
# script), with the filsys library (fsdrv) and through a read-only filsys
# FUSE mount (rfposix.py), and diff the three dumps (names, types, modes,
# link counts, sizes, content hashes, symlink targets).
set -e
BIN=$1 FT=$2 W=$3 ED=$4 IMG=$5 SKIP=${6:-0} COUNT=$7
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$W"; B=$(basename "$IMG")
if [ -n "$COUNT" ]; then dd if="$IMG" of="$W/$B.rf" bs=512 skip="$SKIP" count="$COUNT" status=none
else cp "$IMG" "$W/$B.rf"; fi
cp "$W/$B.rf" "$W/$B.fs"; cp "$W/$B.rf" "$W/$B.fuse"
: > "$W/empty.s"
"$BIN/rfdrv-$ED" run "$W/$B.rf" "$W/empty.s" 2>"$W/$B.rf.err" | sed -n '/^dump$/,$p' | sed 1d > "$W/$B.rf.dump"
"$BIN/fsdrv" "$ED" run "$W/$B.fs" "$W/empty.s" 2>"$W/$B.fs.err" | sed -n '/^dump$/,$p' | sed 1d > "$W/$B.fs.dump"
mkdir -p "$W/mnt"
"$FT/mount.filsys" -v "$ED" -r "$W/$B.fuse" "$W/mnt"
python3 -I "$HERE/rfposix.py" "$W/mnt" "$W/empty.s" | sed 1d > "$W/$B.fuse.dump" || true
fusermount3 -u "$W/mnt"
echo "$B: entries rf=$(wc -l < "$W/$B.rf.dump") fs=$(wc -l < "$W/$B.fs.dump") fuse=$(wc -l < "$W/$B.fuse.dump")"
echo "  rf vs fs:   $(diff "$W/$B.rf.dump" "$W/$B.fs.dump" | grep -c '^[<>]') differing lines"
echo "  fs vs fuse: $(diff "$W/$B.fs.dump" "$W/$B.fuse.dump" | grep -c '^[<>]') differing lines"
