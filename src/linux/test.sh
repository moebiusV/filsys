#!/bin/sh
# test.sh TOOLS MODULE -- the Linux driver against the FUSE mount.
#
# TOOLS is a filsys build directory (mkfs.filsys, mount.filsys), MODULE the
# unixfs.ko.  Run as root on a test machine: it loads the module and mounts.
# For each edition an image is made and filled through FUSE, listed through
# FUSE, then mounted by the kernel: the two listings must be the same.
# SPDX-License-Identifier: ISC
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 2; }
[ $# = 2 ] || { echo "usage: test.sh TOOLS MODULE" >&2; exit 2; }
tools=$(cd "$1" && pwd)
ko=$2
work=$(mktemp -d /tmp/unixfs-test.XXXXXX) || exit 1
m=$work/mnt
mkdir "$m"
trap 'umount "$m" 2>/dev/null; rm -rf "$work"' EXIT INT TERM
fails=0 passes=0
ok() { passes=$((passes + 1)); }
bad() { fails=$((fails + 1)); echo "  FAIL: $*"; }
check() { what=$1; shift; if "$@" >/dev/null 2>&1; then ok; else bad "$what"; fi; }
refused() { what=$1; shift; if "$@" >/dev/null 2>&1; then bad "$what"; else ok; fi; }

mounted() { awk -v m="$m" '$2 == m { f = 1 } END { exit !f }' /proc/mounts; }
fuse_mount() {          # edition, then mount.filsys options
    e=$1; shift
    "$tools/mount.filsys" -v "$e" "$@" -f "$work/img" "$m" >"$work/fuse.log" 2>&1 &
    fpid=$!
    i=0
    until mounted; do
        i=$((i + 1)); [ $i -gt 300 ] && return 1; sleep 0.1
    done
}
fuse_umount() { umount "$m" && wait "$fpid"; }

listing() {             # everything a user can see, but not atime
    (cd "$m" && find . -printf '%y %m %n %U %G %s %T@ %C@ %l %p\n' |
        sed 's/\.0000000000//g' | LC_ALL=C sort -k9
     find . \( -type b -o -type c \) -exec stat -c '%t:%T %n' {} + | sort
     find . -type f -exec sha256sum {} + | LC_ALL=C sort -k2)
}

dmesg -C
rmmod unixfs 2>/dev/null
modprobe loop 2>/dev/null
insmod "$ko" || exit 1

for ed in v6 v7 vax32 bsd29 bsd211 sysiii sysvr2 sysvr4 v8 v9 v10 coherent xenix ufs1 ufs2; do
    echo "== $ed"
    rm -f "$work/img"
    truncate -s 20M "$work/img"
    if ! "$tools/mkfs.filsys" -v $ed "$work/img" 8000 >"$work/mkfs.log" 2>&1; then
        bad "mkfs: $(tail -1 "$work/mkfs.log")"; continue
    fi
    if ! fuse_mount $ed; then bad "fuse mount: $(tail -1 "$work/fuse.log")"; continue; fi
    echo "hello, world" >"$m/file"
    echo more >>"$m/file"
    : >"$m/empty"
    mkdir "$m/dir" "$m/dir/sub" "$m/many"
    head -c 700000 /dev/urandom >"$m/dir/big"
    dd if=/dev/urandom of="$m/dir/holes" bs=1000 count=1 seek=300 2>/dev/null
    ln "$m/file" "$m/dir/sub/link"
    ln -s ../file "$m/dir/sym" 2>/dev/null
    mknod "$m/cdev" c 4 2
    mknod "$m/bdev" b 1 3
    echo secret >"$m/secret"
    chmod 640 "$m/secret"
    chown 7:3 "$m/secret"
    i=0
    while [ $i -lt 150 ]; do : >"$m/many/f$i"; i=$((i + 1)); done
    fuse_umount
    fuse_mount $ed -r -o owners=disk || { bad "fuse remount: $(tail -3 "$work/fuse.log")"; continue; }
    listing >"$work/fuse.list"
    fuse_umount

    if ! mount -t unixfs -o loop,ro,edition=$ed "$work/img" "$m" 2>"$work/err"; then
        bad "kernel mount: $(cat "$work/err"; dmesg | tail -2)"; continue
    fi
    ok
    listing >"$work/kernel.list" 2>&1
    if diff "$work/fuse.list" "$work/kernel.list" >"$work/diff"; then ok
    else bad "listing differs:"; head -10 "$work/diff"; fi
    check "statfs" stat -f "$m"
    check "a name that is not there" test ! -e "$m/nothing"
    refused "write a new file" touch "$m/new"
    refused "remove a file" rm "$m/file"
    refused "remount read-write" mount -o remount,rw "$m"
    check "read at an offset" sh -c "[ \"\$(dd if=$m/file bs=1 skip=7 count=5 2>/dev/null)\" = world ]"
    sync; echo 3 >/proc/sys/vm/drop_caches
    check "parallel reads" sh -c "for i in 1 2 3 4; do (ls -lR $m >/dev/null && cat $m/dir/big >/dev/null) & p=\"\$p \$!\"; done; for q in \$p; do wait \$q || exit 1; done"
    check "umount" umount "$m"
    # no edition: the driver finds it, and the tree is the same
    if mount -t unixfs -o loop,ro "$work/img" "$m" 2>"$work/err"; then
        ok
        check "shows the edition found" grep -q "$m unixfs .*edition=" /proc/mounts
        listing >"$work/auto.list" 2>&1
        check "autodetected listing" cmp -s "$work/fuse.list" "$work/auto.list"
        check "umount" umount "$m"
    else
        bad "autodetect: $(cat "$work/err"; dmesg | tail -2)"
    fi
done

echo "== refusals"
refused "unknown edition" mount -t unixfs -o loop,ro,edition=v99 "$work/img" "$m"
refused "an edition with no kernel mount" mount -t unixfs -o loop,ro,edition=pdp7 "$work/img" "$m"
head -c 4M /dev/urandom >"$work/junk"
refused "a disk of noise" mount -t unixfs -o loop,ro,edition=v7 "$work/junk" "$m"
refused "noise, no edition given" mount -t unixfs -o loop,ro "$work/junk" "$m"
truncate -s 4M "$work/junk2"
refused "a disk of zeroes" mount -t unixfs -o loop,ro,edition=v7 "$work/junk2" "$m"
# damaged images: any answer will do, but no crash
rm -f "$work/img"; truncate -s 2M "$work/img"
"$tools/mkfs.filsys" -v v7 "$work/img" 2000 >/dev/null
cp "$work/img" "$work/good"
i=0
while [ $i -lt 300 ]; do
    cp "$work/good" "$work/img"
    # 40 random bytes into the superblock, the i-list or the root directory
    j=0
    while [ $j -lt 40 ]; do
        at=$(($(od -An -N3 -tu4 /dev/urandom) % 65536))
        dd if=/dev/urandom of="$work/img" bs=1 seek=$at count=1 conv=notrunc 2>/dev/null
        j=$((j + 1))
    done
    if mount -t unixfs -o loop,ro,edition=v7 "$work/img" "$m" 2>/dev/null; then
        timeout 10 ls -lR "$m" >/dev/null 2>&1
        timeout 10 find "$m" -type f -size -1M -exec cat {} + >/dev/null 2>&1
        stat -f "$m" >/dev/null 2>&1
        umount "$m" || { bad "umount of a damaged image"; break; }
    fi
    i=$((i + 1))
done

check "unload the module" rmmod unixfs
if dmesg | grep -E 'BUG|WARNING:|Oops|general protection|KASAN|UBSAN|lockdep'; then
    bad "the kernel complained"
fi
echo "PASS $passes FAIL $fails"
[ $fails = 0 ]
