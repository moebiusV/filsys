#!/bin/bash
# runall.sh - run the whole FUSE-sysv vs filsys comparison.
#
# Usage: runall.sh IMAGES WORK
#   IMAGES  directory holding 3b1-vcf-hd.img, 3b1-robbins-{allsw,full,empty}-hd.img
#           and 3b1-351-0[1-4].IMD (never written: copies are made in WORK)
#   WORK    scratch directory (several GB free)
# Environment:
#   FILSYS  a built filsys tree (mount.filsys, fsck.filsys, mkfs.filsys,
#           disklabel.filsys, libfilsys.a, and prebsd's imd2raw beside IMAGES)
#   FSV     the sysv_fuse binary; FSVUNPACK the sysv_unpack binary
#           (zig build in a FUSE-sysv clone, Zig 0.17.0)
# Output goes to WORK/out.  Every mount is unmounted, and its daemon waited
# for, before a checker reads the image (umwait.sh).
set -eu
IMAGES=$1 WORK=$2
export CMP=$(cd "$(dirname "$0")" && pwd)
export MNT=$WORK/mnt OUT=$WORK/out
mkdir -p "$WORK/img" "$MNT" "$OUT"
cc -std=c17 -O2 -I"$FILSYS" -o "$WORK/fsdump" "$CMP/fsdump.c" "$FILSYS/libfilsys.a" -lcrypto
cc -std=c17 -O2 -I"$FILSYS" -o "$WORK/slicecopy" "$CMP/slicecopy.c" "$FILSYS/libfilsys.a"
export FSDUMP=$WORK/fsdump

# (a) read fidelity on the real disks and the install floppies.
for n in vcf robbins-allsw robbins-full robbins-empty; do
    cp "$IMAGES/3b1-$n-hd.img" "$WORK/img/"
    bash "$CMP/readcmp.sh" "$n" "$WORK/img/3b1-$n-hd.img"
done
for n in 01 02 03 04; do
    python3 -I "$IMAGES/../imd2raw" "$IMAGES/3b1-351-$n.IMD" "$WORK/img/fd$n.img"
    bash "$CMP/readcmp.sh" "fd$n" "$WORK/img/fd$n.img"
done

# (b) volume handling on crafted volumes.
bash "$CMP/labeltests.sh" "$WORK/label" | tee "$OUT/labeltests.txt"

# (c) writes on a raw filesystem image (vcf slice 2), and per operation on a
# small fresh one.
"$WORK/slicecopy" out "$WORK/img/3b1-vcf-hd.img" 2 "$WORK/img/vcf-s2.fs"
bash "$CMP/writecmp.sh" "$WORK/img/vcf-s2.fs" "$WORK/write" | tee "$OUT/writecmp.txt"
"$FILSYS/mkfs.filsys" -v sysvr2 -a 3b1 -B 1024 "$WORK/img/small.fs" 8000
bash "$CMP/micro.sh" "$WORK/img/small.fs" "$WORK/micro" | tee "$OUT/micro.txt"
python3 -I "$CMP/tinode.py" "$FILSYS" "$WORK/tinode" "$MNT/a" | tee "$OUT/tinode.txt"
bash "$CMP/livecopy.sh" "$WORK/img/small.fs" "$WORK/live" | tee "$OUT/livecopy.txt"
