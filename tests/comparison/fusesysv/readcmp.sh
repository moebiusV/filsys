#!/bin/bash
# readcmp.sh - read-fidelity comparison of filsys and FUSE-sysv on one image.
#
# Usage: readcmp.sh NAME IMAGE [FSV-OPTIONS...]
# Environment: FILSYS (built filsys tree), FSV (sysv_fuse binary),
#   FSDUMP (fsdump binary), CMP (this directory), OUT (output directory),
#   MNT (mount-point directory).
# Mounts IMAGE read-only with mount.filsys (mnt/a) and with sysv_fuse -o ro
# (mnt/b), dumps both trees with treedump.py, dumps the tree again through
# libfilsys with fsdump (on-disk owners, no permission checks), unmounts,
# and prints the differences:
#   OUT/NAME.filsys.txt  FUSE view through mount.filsys
#   OUT/NAME.fsv.txt     FUSE view through sysv_fuse
#   OUT/NAME.lib.txt     libfilsys view (fsdump)
# Columns compared: path type mode size nlink uid gid rdev mtime content.
set -u
name=$1 img=$2; shift 2
a=$MNT/a b=$MNT/b
mkdir -p "$a" "$b" "$OUT"
"$FILSYS/mount.filsys" -r "$img" "$a" || echo "filsys: mount failed"
"$FSV" -o ro "$@" "$img" "$b" || echo "sysv_fuse: mount failed"
sleep 1
python3 -I "$CMP/treedump.py" --ino "$a" > "$OUT/$name.filsys.txt"
python3 -I "$CMP/treedump.py" --ino "$b" > "$OUT/$name.fsv.txt"
. "$CMP/umwait.sh"
um "$a"
um "$b"
"$FSDUMP" "$img" | sort > "$OUT/$name.lib.txt"
echo "== $name: entries filsys=$(wc -l < "$OUT/$name.filsys.txt") fsv=$(wc -l < "$OUT/$name.fsv.txt") lib=$(wc -l < "$OUT/$name.lib.txt")"
echo "-- lib vs fsv, columns 1-10 (all but ino):"
diff <(cut -f1-10 "$OUT/$name.lib.txt") <(cut -f1-10 "$OUT/$name.fsv.txt") > "$OUT/$name.lib-fsv.diff"
echo "   differing lines: $(grep -c '^<' "$OUT/$name.lib-fsv.diff") lib, $(grep -c '^>' "$OUT/$name.lib-fsv.diff") fsv"
echo "   of which rdev only: $(diff <(cut -f1-7,9-10 "$OUT/$name.lib.txt") <(cut -f1-7,9-10 "$OUT/$name.fsv.txt") | grep -c '^<') remain after ignoring rdev"
echo "-- lib vs filsys FUSE, ignoring uid/gid (FUSE reports the mounting user):"
diff <(cut -f1-5,8-11 "$OUT/$name.lib.txt") <(cut -f1-5,8-11 "$OUT/$name.filsys.txt") > "$OUT/$name.lib-filsys.diff"
echo "   differing lines: $(grep -c '^<' "$OUT/$name.lib-filsys.diff") lib, $(grep -c '^>' "$OUT/$name.lib-filsys.diff") filsys; EACCES in filsys FUSE view: $(grep -c EACCES "$OUT/$name.filsys.txt")"
