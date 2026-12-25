#!/bin/sh
# SPDX-License-Identifier: ISC
# age-images.sh: run in a BSD guest.  Makes small UFS volumes with few inodes and
# uses them hard: filled until nothing more can be made and emptied, ROUNDS times,
# so that every inode and group has been reused and what newfs left is gone.
# Leaves NAME.img, NAME.verdict and NAME.churn beside the script.  What findfs
# says of them must still name the system.  tools/judge/run-guest.sh GUEST age
# drives it.
if [ "$(id -u)" != 0 ]; then
    # the guests' user may need its password ("runner", the one prebsd's guests ship with)
    if doas -n true 2>/dev/null; then exec doas sh "$0" "$@"; fi
    if sudo -n true 2>/dev/null; then exec sudo sh "$0" "$@"; fi
    echo runner | sudo -S sh "$0" "$@"
    exit $?
fi
os=$(uname -s)
command -v fsck_ffs >/dev/null 2>&1 || fsck_ffs() { fsck "$@"; }   # DragonFly: fsck is its UFS checker (no fsck_ffs)
rm -f ./*.img ./*.manifest ./*.verdict
uname -s >SYSTEM
tree=$PWD/tree
mnt=/mnt

ROUNDS=6
# ---- attaching an image file as a disk, per system
newfs_it() { newfs "$@"; }
mount_it_as() { mount "$@"; }
case $os in
SunOS)  # illumos and Solaris: a lofi device, and newfs asks before it writes
    attach() { devbase=$(lofiadm -a "$PWD/$1.img") || return 1
               rdevbase=$(echo "$devbase" | sed 's,/lofi/,/rlofi/,'); parts=""; }
    detach() { lofiadm -d "$devbase"; }
    newfs_it() { echo y | newfs "$@"; }
    mount_it_as() { mount -F ufs "$@"; }
    fsck_ffs() { shift; fsck -F ufs -n "$@"; } ;;   # shift: its -fn is -n here
NetBSD)
    attach() { vnconfig vnd0 "$PWD/$1.img" || return 1
               devbase=/dev/vnd0; rdevbase=/dev/rvnd0; parts="a d c"; }
    detach() { vnconfig -u vnd0; } ;;
OpenBSD)
    attach() { vnconfig vnd0 "$PWD/$1.img" || return 1
               devbase=/dev/vnd0; rdevbase=/dev/rvnd0; parts="c"; }
    detach() { vnconfig -u vnd0; } ;;
DragonFly)
    attach() { vnconfig -c vn0 "$PWD/$1.img" || return 1
               devbase=/dev/vn0; rdevbase=/dev/vn0; parts=""; }
    detach() { vnconfig -u vn0; } ;;
*)  # FreeBSD and its derivatives
    attach() { md=$(mdconfig -a -t vnode -f "$PWD/$1.img") || return 1
               devbase=/dev/$md; rdevbase=/dev/$md; parts=""; }
    detach() { mdconfig -d -u "$md"; } ;;
esac
# mount the attached image on $mnt (arguments are mount's options), finding
# the partition that holds it; sets dev and rdev
mount_it() {
    for p in $parts ""; do
        if mount_it_as "$@" "$devbase$p" "$mnt" 2>/dev/null; then
            dev=$devbase$p; rdev=$rdevbase$p; return 0
        fi
    done
    return 1
}

verdict() {   # verdict NAME
    echo "$(fsck_ffs -fn "$rdev" 2>&1 | grep -v '^\*\*' | tr '\n' ' ')" >"$1.verdict" 2>&1
    echo "== $1: $(cat "$1.verdict")"
}


churn() {   # churn NAME: fill and empty, then leave half
    r=0; made=0
    while [ $r -lt $ROUNDS ]; do
        i=0; ( mkdir "$mnt/dirs" ) 2>/dev/null
        while [ $i -lt 4000 ]; do
            if [ $((i % 17)) = 0 ]; then mkdir "$mnt/dirs/d$i" 2>/dev/null || break
            else (echo "$r $i" >"$mnt/f$i") 2>/dev/null || break; fi
            i=$((i+1))
        done
        made=$((made+i))
        sync
        [ $r -lt $((ROUNDS-1)) ] && rm -rf "$mnt"/f* "$mnt/dirs"
        r=$((r+1))
    done
    i=1
    while [ $i -lt 4000 ]; do rm -f "$mnt/f$i"; i=$((i+2)); done
    rm -rf "$mnt/.snap"; touch "$mnt"
    echo "$1: $made inodes made over $ROUNDS rounds, $(df -i "$mnt" | tail -1)" >"$1.churn"
    cat "$1.churn"
}

# age NAME MB NEWFS-ARGS...
age() {
    n=$1; mb=$2; shift 2
    dd if=/dev/zero of="$n.img" bs=1m count=0 seek="$mb" 2>/dev/null || truncate -s "${mb}m" "$n.img"
    case $os in
    NetBSD) newfs -F -s $((mb * 2048)) "$@" "$n.img" >/dev/null || { echo "!! $n: newfs failed"; return; }
            attach "$n" || return ;;
    *)      attach "$n" || return
            newfs_it "$@" "${rdevbase}${parts%% *}" >/dev/null || { echo "!! $n: newfs failed"; detach; return; } ;;
    esac
    mount_it || { echo "!! $n: mount failed"; detach; return; }
    churn "$n"
    umount "$mnt"
    verdict "$n"
    detach
}

mkdir -p "$mnt"
case $os in
NetBSD)
    age a0 32 -O 0 -i 32768
    age a1 32 -O 1 -i 32768
    age a2 32 -O 2 -i 32768 ;;
OpenBSD)
    case $(uname -r) in
    [1-6].*|7.[0-4]) age a0 32 -O 0 -i 32768 ;;
    esac
    age a1 32 -O 1 -i 32768
    age a2 32 -O 2 -i 32768 ;;
*)
    age a1 32 -O 1 -i 32768
    age a2 32 -O 2 -i 32768 ;;
esac
