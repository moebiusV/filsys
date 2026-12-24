#!/bin/sh
# SPDX-License-Identifier: ISC
# gen-images.sh: run in a BSD or illumos guest, in a scratch directory.  Makes UFS volumes
# with the system's own newfs (or makefs), fills them, and leaves NAME.img,
# NAME.manifest (what the system sees in it) and NAME.verdict (what its fsck
# says) beside the script.  tools/judge/run-guest.sh drives it; the host then
# reads each image with filsys and compares.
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

populate() {   # populate DIR
    (cd "$1" || exit 1
     mkdir -p d1 d2 d1/sub; echo hello >a; ln -s a sl; ln a hl
     ln -s "$(printf %200s '' | tr ' ' x)" longlink
     dd if=/dev/urandom of=big bs=1000 count=3000 2>/dev/null
     dd if=/dev/urandom of=d1/mid bs=1000 count=100 2>/dev/null
     dd if=/dev/urandom of=sparse bs=1 count=100 seek=50000000 2>/dev/null
     dd if=/dev/urandom of=d1/sub/small bs=1000 count=1 2>/dev/null
     dd if=/dev/urandom of=odd bs=1000 count=17 2>/dev/null
     i=0; while [ $i -lt 300 ]; do echo $i >d2/file-with-a-longish-name-$i; i=$((i+1)); done
     mkfifo fifo; chmod 4755 a)
}
h256() {   # hash and name, whichever way this system's sha256 prints
    if sha256 -r /dev/null >/dev/null 2>&1; then sha256 -r "$1"
    else sha256 "$1" | sed 's/^SHA256 (\(.*\)) = \(.*\)$/\2 \1/'; fi
}
manifest() {   # manifest DIR NAME
    (cd "$1" || exit 1
     find . -type f | while read -r f; do h256 "$f"; done | sort -k2
     find . -type l | sort | while read -r l; do echo "L $l -> $(readlink "$l")"; done
     find . -type d ! -name .snap ! -path './.snap*' | sort | sed 's/^/D /') >"$2.manifest" 2>&1
}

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

# mk NAME MB NEWFS-ARGS...: made and filled by the system, mounted read-write
mk() {
    n=$1; mb=$2; shift 2
    dd if=/dev/zero of="$n.img" bs=1m count=0 seek="$mb" 2>/dev/null || truncate -s "${mb}m" "$n.img"
    case $os in
    NetBSD) newfs -F -s $((mb * 2048)) "$@" "$n.img" >/dev/null || { echo "!! $n: newfs failed"; return; }
            attach "$n" || return ;;
    *)      attach "$n" || return
            newfs_it "$@" "${rdevbase}${parts%% *}" >/dev/null || { echo "!! $n: newfs failed"; detach; return; } ;;
    esac
    mount_it || { echo "!! $n: mount failed"; detach; return; }
    populate "$mnt"
    manifest "$mnt" "$n"
    umount "$mnt"
    verdict "$n"
    detach
}

# mkm NAME MB MAKEFS-ARGS...: made from a tree by makefs, read-only mount
mkm() {
    n=$1; mb=$2; shift 2
    makefs -s "${mb}m" "$@" "$n.img" "$tree" >/dev/null 2>&1 || { echo "!! $n: makefs failed"; return; }
    attach "$n" || return
    if mount_it -r; then
        manifest "$mnt" "$n"; umount "$mnt"
    else
        manifest "$tree" "$n"   # the system will not mount this order: the tree is the answer
        dev=${devbase}${parts%% *}; rdev=${rdevbase}${parts%% *}
    fi
    verdict "$n"
    detach
}

mkdir -p "$tree" "$mnt"; populate "$tree"
case $os in
SunOS)
    mk s1 64
    mk s1b8 64 -b 8192 -f 8192
    mk s1i8k 64 -i 8192 ;;
NetBSD)
    mk n0 64 -O 0
    mk n1 64 -O 1
    mk n2 64 -O 2
    mk n2ea 64 -O 2ea
    mk n2b8 64 -O 2 -b 8192 -f 1024
    mk n2b64 128 -O 2 -b 65536 -f 8192
    mk n1b4 64 -O 1 -b 4096 -f 512
    mkm nbe1 64 -t ffs -B be -o version=1
    mkm nbe2 64 -t ffs -B be -o version=2
    # a journal: mounted with logging once, then left clean
    n=n2log; dd if=/dev/zero of=$n.img bs=1m count=0 seek=64 2>/dev/null
    newfs -F -s 131072 -O 2 $n.img >/dev/null && attach $n && {
        mount_it -o log && { populate "$mnt"; manifest "$mnt" $n; umount "$mnt"; }
        verdict $n; detach; } ;;
OpenBSD)
    mk o0 64 -O 0
    mk o1 64 -O 1
    mk o2 64 -O 2
    mk o2b8 64 -O 2 -b 8192 -f 1024
    mk o2b32 128 -O 2 -b 32768 -f 4096
    mk o2b64 128 -O 2 -b 65536 -f 8192
    mk o1b4 64 -O 1 -b 4096 -f 512
    mk o2i1k 64 -O 2 -i 1024 ;;
DragonFly)
    mk d1 64
    mk d1u 64 -U
    mk d1b8 64 -b 8192 -f 1024
    # DragonFly 6.4.2's -O writes a root with no . or ..: its own fsck
    # says so, so d0 is expected to fail
    mk d0 64 -O ;;
*)
    mk fdef 64 -O2
    mk fsu 64 -O2 -U
    mk fsuj 64 -O2 -U -j
    mk fb8 64 -O2 -b 8192 -f 1024
    mk fb64 128 -O2 -b 65536 -f 8192
    mk fmeta 64 -O2 -U -n
    mk fu1 64 -O1
    mk fu1b 64 -O1 -b 4096 -f 512 ;;
esac
# the system's own description of its formats, for reading the field names
for h in ufs/ffs/fs.h ufs/ufs/dinode.h; do
    [ -f "/usr/include/$h" ] && cp "/usr/include/$h" "ref-$(echo "$h" | tr / -)"
done
# Solaris tar, which brings the results back, cannot hold the tree's long link
[ "$os" = SunOS ] && rm -rf "$tree"
uname -a >uname.txt
chmod -R a+rw . 2>/dev/null
echo "done"
