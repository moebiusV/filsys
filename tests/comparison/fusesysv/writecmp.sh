#!/bin/bash
# writecmp.sh - run ops.sh through filsys and through FUSE-sysv, each on
# its own copy of one raw filesystem image, then check each result.
#
# Usage: writecmp.sh RAWIMAGE WORKDIR
# Environment: FILSYS, FSV, CMP, MNT (as for readcmp.sh); FSVUNPACK (the
#   sysv_unpack binary).
# For each program P (filsys, fsv):
#   WORKDIR/P.img       the copy written by P
#   WORKDIR/P.log       the ops.sh log
#   WORKDIR/P.fsck      fsck.filsys -n on the result
#   WORKDIR/P.by-X.txt  the result's tree (subtree t) read by program X
# The logs and the trees are then diffed.
set -u
raw=$1 W=$2
mkdir -p "$W" "$MNT/a" "$MNT/b"
. "$CMP/umwait.sh"
python3 -I "$CMP/mkdata.py" "$W/data"

cp "$raw" "$W/filsys.img"
cp "$raw" "$W/fsv.img"

"$FILSYS/mount.filsys" "$W/filsys.img" "$MNT/a" || exit 1
bash "$CMP/ops.sh" "$MNT/a" "$W/data" > "$W/filsys.log" 2>&1
um "$MNT/a"

"$FSV" --fs "$W/fsv.img" "$MNT/b" || exit 1
sleep 0.5
bash "$CMP/ops.sh" "$MNT/b" "$W/data" > "$W/fsv.log" 2>&1
um "$MNT/b"

for p in filsys fsv; do
    "$FILSYS/fsck.filsys" -n "$W/$p.img" > "$W/$p.fsck" 2>&1
    echo "fsck.filsys -n on the $p result: $(tail -1 "$W/$p.fsck")"
    "$FILSYS/mount.filsys" -r "$W/$p.img" "$MNT/a"
    python3 -I "$CMP/treedump.py" "$MNT/a/t" | cut -f1-5,8,10 > "$W/$p.by-filsys.txt"
    um "$MNT/a"
    "$FSV" -o ro --fs "$W/$p.img" "$MNT/b"
    sleep 0.3
    python3 -I "$CMP/treedump.py" "$MNT/b/t" | cut -f1-5,8,10 > "$W/$p.by-fsv.txt"
    um "$MNT/b"
    rm -rf "$W/$p.unpack"
    "$FSVUNPACK" --fs "$W/$p.img" "$W/$p.unpack" /t > "$W/$p.unpack.log" 2>&1
    echo "sysv_unpack on the $p result: exit $? ($(tail -1 "$W/$p.unpack.log"))"
done
echo "== ops logs (filsys <, FUSE-sysv >):"
diff "$W/filsys.log" "$W/fsv.log"
echo "== each result read by both programs:"
for p in filsys fsv; do
    if cmp -s "$W/$p.by-filsys.txt" "$W/$p.by-fsv.txt"; then echo "$p result: both programs read the same tree"
    else echo "$p result: the programs read it differently:"; diff "$W/$p.by-filsys.txt" "$W/$p.by-fsv.txt"; fi
done
echo "== the two results compared (read by filsys; mtimes excluded):"
diff <(cut -f1-5,7 "$W/filsys.by-filsys.txt") <(cut -f1-5,7 "$W/fsv.by-filsys.txt")
