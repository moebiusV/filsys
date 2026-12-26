#!/bin/sh
# SPDX-License-Identifier: ISC
# freecounts-guest.sh STAGE: whether a UFS1 volume's free counts survive being
# written by another BSD.  In a guest, as root or with doas/sudo, in the
# directory holding the image (u.img):
#   1 (OpenBSD)  make the volume and fill much of it
#   2 (NetBSD)   delete all of that
#   3 (OpenBSD)  see what it says is free, use it, and have fsck look
# Each stage appends to report.txt and keeps a copy of the image as sSTAGE.img.
stage=$1
if [ "$(id -u)" != 0 ]; then
    if doas -n true 2>/dev/null; then exec doas sh "$0" "$@"; fi
    if sudo -n true 2>/dev/null; then exec sudo sh "$0" "$@"; fi
    echo runner | sudo -S sh "$0" "$@"
    exit $?
fi
os=$(uname -s)
mnt=/mnt
# 32-bit words of the superblock (at 8192): the old totals are ndir nbfree
# nifree nffree at 192; the newer ones, 64-bit, at 1008
words() { dd if=u.img bs=1 skip=$((8192 + $1)) count="$2" 2>/dev/null | od -A n -t "$3" | tr -s ' ' | tr '\n' ' '; }
state() {
    echo "  $1: old totals (ndir nbfree nifree nffree):$(words 192 16 d4)"
    echo "  $1: new totals (ndir nbfree nifree nffree):$(words 1008 32 d8)"
    echo "  $1: fs_old_flags:$(words 211 1 x1)"
}
attach() {
    case $os in
    NetBSD)  vnconfig vnd0 "$PWD/u.img" || exit 1; rdev=/dev/rvnd0; parts="a d c" ;;
    OpenBSD) vnconfig vnd0 "$PWD/u.img" || exit 1; rdev=/dev/rvnd0; parts="c" ;;
    *) echo "not a guest this knows: $os"; exit 1 ;;
    esac
}
detach() { vnconfig -u vnd0; sync; }
mount_it() {
    for p in $parts; do
        if mount "/dev/vnd0$p" "$mnt" 2>/dev/null; then dev=/dev/vnd0$p; rdev=/dev/rvnd0$p; return 0; fi
    done
    echo "cannot mount"; exit 1
}
space() { df -ik "$mnt" | tail -1 | awk '{printf "  %s: df says %s KB used, %s KB available, %s inodes used\n", w, $3, $4, $6}' w="$1"; }
{
echo "== stage $stage: $os $(uname -r)"
case $stage in
1)  dd if=/dev/zero of=u.img bs=1048576 count=32 2>/dev/null
    attach
    newfs -O 1 "${rdev}c" >/dev/null || exit 1
    mount_it
    state "made"
    dd if=/dev/zero of=$mnt/big bs=65536 count=360 2>/dev/null
    i=0; mkdir $mnt/many
    while [ $i -lt 500 ]; do echo $i >$mnt/many/f$i; i=$((i + 1)); done
    sync; space "filled"
    umount "$mnt"; detach; state "unmounted" ;;
2)  attach; mount_it
    space "before"
    rm -rf $mnt/big $mnt/many
    sync; space "after deleting everything"
    umount "$mnt"; detach; state "unmounted" ;;
3)  state "as received"; attach
    echo "  fsck before mounting:"; fsck_ffs -f -n "${rdev}c" 2>&1 | sed 's/^/    /'
    mount_it
    space "mounted"
    echo "  files on it: $(find $mnt -type f | wc -l)"
    if dd if=/dev/zero of=$mnt/new bs=65536 count=320 2>dd.err; then echo "  writing 20 MB: succeeded"
    else echo "  writing 20 MB: FAILED"; sed 's/^/    /' dd.err; fi
    space "after writing"
    umount "$mnt"
    echo "  fsck afterwards:"; fsck_ffs -f -n "$rdev" 2>&1 | sed 's/^/    /'
    detach; state "unmounted" ;;
esac
} 2>&1 | tee -a report.txt
cp u.img "s$stage.img"
