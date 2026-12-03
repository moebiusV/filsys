#!/bin/bash
# labeltests.sh - volume-handling comparison of filsys and FUSE-sysv on
# crafted AT&T UNIX PC volumes (VHB checksum, slices, bad-block table).
#
# Usage: labeltests.sh WORKDIR
# Environment: FILSYS (built filsys tree), FSV (sysv_fuse binary), CMP (this
#   directory), MNT (mount-point directory).
# Builds base.img (60/4/17; slice 1 = track 1, slice 2 = track 2 to the end,
# a sysvr2 filesystem in slice 2 holding /data, 400 tagged sectors, and a few
# small files), then for each scenario of vhbpatch.py: copies base.img,
# patches it, mounts it read-only with each program, and reports whether the
# mount succeeded, whether /data reads back identical to the original, and
# whether the whole tree matches the unpatched base.
set -u
W=$1
mkdir -p "$W" "$MNT/a" "$MNT/b"
. "$CMP/umwait.sh"

base=$W/base.img
rm -f "$base"
"$FILSYS/disklabel.filsys" -t unixpc -g 60/4/17 -s 1:1t: -s 2:2t: "$base" > /dev/null
"$FILSYS/mkfs.filsys" -v sysvr2 -a 3b1 -B 1024 -S 2 "$base" > /dev/null
"$FILSYS/mount.filsys" -o slice=2 "$base" "$MNT/a"
python3 -I -c '
import sys
with open(sys.argv[1], "wb") as f:
    for n in range(400):
        t = b"TAG data %06d " % n
        f.write((t * 64)[:512])
' "$MNT/a/data"
mkdir "$MNT/a/dir"
for i in 1 2 3 4 5; do echo "small file $i" > "$MNT/a/dir/small$i"; done
ln "$MNT/a/dir/small1" "$MNT/a/hard"
um "$MNT/a"
want=$(python3 -I -c '
import hashlib
h = hashlib.sha256()
for n in range(400):
    t = b"TAG data %06d " % n
    h.update((t * 64)[:512])
print(h.hexdigest())')
"$FILSYS/fsck.filsys" -n "$base" | tail -1

# The reference tree: the unpatched base through each program.
"$FILSYS/mount.filsys" -r "$base" "$MNT/a"
python3 -I "$CMP/treedump.py" "$MNT/a" | cut -f1-5,8-10 > "$W/ref.filsys"
um "$MNT/a"
"$FSV" -o ro "$base" "$MNT/b"
python3 -I "$CMP/treedump.py" "$MNT/b" | cut -f1-5,8-10 > "$W/ref.fsv"
um "$MNT/b"

short() { sed -e "s|$W/||g" -e "s|$FILSYS/||g" -e 's|^.*/||' | tail -1 | cut -c1-110; }

run() {   # prog image -> "mount=ok|FAIL(...) data=ok|WRONG|- tree=same|DIFF"
    local prog=$1 img=$2 m out err
    if [ "$prog" = filsys ]; then
        m=$MNT/a
        err=$("$FILSYS/mount.filsys" -r -o slice=${SLICE:-2} "$img" "$m" 2>&1) ||
            { echo "mount=FAIL($(echo "$err" | short))"; return; }
    else
        m=$MNT/b
        err=$("$FSV" -o ro ${PART:+--partition $PART} "$img" "$m" 2>&1) ||
            { echo "mount=FAIL($(echo "$err" | short))"; return; }
    fi
    sleep 0.3
    local got
    got=$(sha256sum < "$m/data" 2>/dev/null | cut -d' ' -f1)
    local d=ok
    [ "$got" = "$want" ] || d=WRONG
    [ -z "$got" ] && d="unreadable"
    local bad
    bad=$(python3 -I -c 'import sys; print(open(sys.argv[1], "rb").read().count(b"BAD!") // 128)' "$m/data" 2>/dev/null)
    [ "$bad" = 0 ] && bad=
    python3 -I "$CMP/treedump.py" "$m" | cut -f1-5,8-10 > "$W/tree.$prog"
    local t=same
    cmp -s "$W/tree.$prog" "$W/ref.$prog" || t=DIFF
    um "$m"
    echo "mount=ok data=$d${bad:+ (BAD! sectors seen: $bad)} tree=$t"
}

for sc in none empty one cyl0 many chain chain128 nxtcycle loop shared altbad bbtsum \
          vhbsum vhb512 vhb1024 oldstyle; do
    img=$W/$sc.img
    cp "$base" "$img"
    python3 -I "$CMP/vhbpatch.py" "$img" "$sc"
    echo "[$sc]"
    echo "  filsys:    $(run filsys "$img")"
    echo "  FUSE-sysv: $(run fsv "$img")"
done

# Slice selection.  Filesystem in slice 1 only (no slice 2).
try() {   # label prog args... : mount, list, unmount
    local label=$1 prog=$2; shift 2
    local m=$MNT/a; [ "$prog" = fsv ] && m=$MNT/b
    local out
    if [ "$prog" = filsys ]; then out=$("$FILSYS/mount.filsys" -r "$@" "$m" 2>&1)
    else out=$("$FSV" -o ro "$@" "$m" 2>&1); fi
    if [ $? -ne 0 ]; then echo "  $label: mount FAILED: $(echo "$out" | short)"; return; fi
    sleep 0.3
    echo "  $label: mounted; root holds: $(ls -A "$m" | tr '\n' ' ')"
    um "$m"
}
img=$W/slice1.img
rm -f "$img"
"$FILSYS/disklabel.filsys" -t unixpc -g 60/4/17 -s 1:1t: "$img" > /dev/null
"$FILSYS/mkfs.filsys" -v sysvr2 -a 3b1 -B 1024 -S 1 "$img" > /dev/null
"$FILSYS/mount.filsys" -o slice=1 "$img" "$MNT/a" && echo x > "$MNT/a/inslice1" && um "$MNT/a"
echo "[slice1: filesystem in slice 1, no slice 2]"
try "filsys (no slice named)" filsys "$img"
try "FUSE-sysv (no partition named)" fsv "$img"
try "FUSE-sysv --partition 1" fsv --partition 1 "$img"

# Slots 1 and 3 used, slot 2 empty; filesystem in slice 3.
img=$W/gap.img
rm -f "$img"
"$FILSYS/disklabel.filsys" -t unixpc -g 60/4/17 -s 1:1t: -s 3:10t: "$img" > /dev/null
"$FILSYS/mkfs.filsys" -v sysvr2 -a 3b1 -B 1024 -S 3 "$img" > /dev/null
"$FILSYS/mount.filsys" -o slice=3 "$img" "$MNT/a" && echo x > "$MNT/a/inslice3" && um "$MNT/a"
echo "[gap: slices 1 and 3, slot 2 empty, filesystem in slice 3]"
try "filsys (no slice named)" filsys "$img"
try "FUSE-sysv --partition 3" fsv --partition 3 "$img"
