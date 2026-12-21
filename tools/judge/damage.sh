#!/bin/sh
# SPDX-License-Identifier: ISC
# damage.sh [DIR]: make a small little-endian UFS1 volume, damage its inodes
# and directories one way at a time (DIR/bad-KIND.img), and repair a copy of
# each with fsck.filsys (DIR/fixed-KIND.img), for the system's fsck_ffs to
# judge.  Needs FUSE; the tools are taken from ${builddir:-.}.
build=${builddir:-.}
out=${1:-out-damage}
mkdir -p "$out" "$out/mnt" || exit 1
good=$out/good.img
"$build/mkfs.filsys" -v ufs1 -B 8192 "$good" 8192 >/dev/null || exit 1
"$build/mount.filsys" -f -v ufs1 "$good" "$out/mnt" &
pid=$!
n=0
while ! mountpoint -q "$out/mnt" && [ $n -lt 100 ]; do sleep 0.1; n=$((n + 1)); done
mountpoint -q "$out/mnt" || { kill $pid; exit 1; }
head -c 20000 /dev/urandom >"$out/mnt/a"
head -c 30000 /dev/urandom >"$out/mnt/b"
head -c 200000 /dev/urandom >"$out/mnt/big"
mkdir "$out/mnt/d" "$out/mnt/d/e"
head -c 3000 /dev/urandom >"$out/mnt/d/c"
ino() { stat -c %i "$out/mnt/$1"; }
a=$(ino a) b=$(ino b) big=$(ino big) d=$(ino d) c=$(ino d/c) e=$(ino d/e)
fusermount3 -u "$out/mnt"
wait $pid

u32() { od -An -tu4 -j "$2" -N4 "$1" | tr -d ' '; }
# put FILE OFFSET WIDTH VALUE: little-endian
put() {
    v=$4 i=0 s=
    while [ $i -lt "$3" ]; do
        s="$s\\$(printf '%03o' $((v & 255)))"
        v=$((v >> 8)) i=$((i + 1))
    done
    printf "$s" | dd of="$1" bs=1 seek="$2" conv=notrunc 2>/dev/null
}
fsize=$(u32 "$good" 8244)
itab=$(($(u32 "$good" 8208) * fsize))
di() { echo $((itab + $1 * 128)); }
db() { u32 "$good" $(($(di "$1") + 40 + ${2:-0} * 4)); }
# entry DIRINO NAME: the byte offset of its directory entry, and of the one before
entry() {
    at=$(($(db "$1") * fsize)) end=$((at + 512)) prev=
    while [ $at -lt $end ]; do
        reclen=$(od -An -tu2 -j $((at + 4)) -N2 "$good" | tr -d ' ')
        len=$(od -An -tu1 -j $((at + 7)) -N1 "$good" | tr -d ' ')
        name=$(dd if="$good" bs=1 skip=$((at + 8)) count="$len" 2>/dev/null)
        [ "$name" = "$2" ] && { echo "$at $prev"; return; }
        prev=$at at=$((at + reclen))
    done
    echo "no entry $2" >&2
    exit 1
}
damage() {   # damage KIND OFFSET WIDTH VALUE
    cp "$good" "$out/bad-$1.img"
    put "$out/bad-$1.img" "$2" "$3" "$4"
}
damage nlink $(($(di $a) + 2)) 2 5
damage freeino "$(di $a)" 2 0
damage badmode "$(di $a)" 2 $((0030644))
damage dupblk $(($(di $b) + 40)) 4 "$(db $a)"
damage badblk $(($(di $b) + 40)) 4 99999999
damage duptail $(($(di $c) + 40)) 4 "$(db $a)"
damage size $(($(di $b) + 8)) 4 5000
damage blocks $(($(di $b) + 104)) 4 7
damage indirect $(($(di $big) + 88)) 4 99999999
set -- $(entry 2 a)
cp "$good" "$out/bad-orphan.img"
before=$(od -An -tu2 -j $(($2 + 4)) -N2 "$good" | tr -d ' ')
own=$(od -An -tu2 -j $(($1 + 4)) -N2 "$good" | tr -d ' ')
put "$out/bad-orphan.img" $(($2 + 4)) 2 $((before + own))
set -- $(entry $d ..)
damage dotdot "$1" 4 "$a"
set -- $(entry $d c)
damage reclen $(($1 + 4)) 2 0
damage dirnlink $(($(di $e) + 2)) 2 9
set -- $(entry $d c)
damage entryrange "$1" 4 999999

# what a crash inside rmdir leaves: no name in the parent, and no ".."
set -- $(entry $d e)
cp "$good" "$out/bad-rmdir.img"
before=$(od -An -tu2 -j $(($2 + 4)) -N2 "$good" | tr -d ' ')
own=$(od -An -tu2 -j $(($1 + 4)) -N2 "$good" | tr -d ' ')
put "$out/bad-rmdir.img" $(($2 + 4)) 2 $((before + own))
put "$out/bad-rmdir.img" $(($(db $e) * fsize + 4)) 2 512

for img in "$out"/bad-*.img; do
    k=${img##*/bad-} k=${k%.img}
    cp "$img" "$out/fixed-$k.img"
    "$build/fsck.filsys" -v ufs1 -f -n "$img" >"$out/$k.check" 2>&1
    c=$?
    "$build/fsck.filsys" -v ufs1 -r "$out/fixed-$k.img" >"$out/$k.repair" 2>&1
    "$build/fsck.filsys" -v ufs1 -f -y "$out/fixed-$k.img" >>"$out/$k.repair" 2>&1
    "$build/fsck.filsys" -v ufs1 -f -n "$out/fixed-$k.img" >"$out/$k.after" 2>&1
    echo "$k: damaged check=$c, after repair=$?"
done
rmdir "$out/mnt"
