#!/bin/sh
# test.sh - the unixfs driver's tests: run as root on an OpenBSD system with
# the driver's kernel and programs installed (src/openbsd/README).
#
#     doas sh src/openbsd/test.sh [edition ...]
#
# For each edition: newfs_unixfs a vnd(4) disk, mount it, change it in every
# way the driver can, unmount, fsck_unixfs it, mount it again and check what
# is there.  Exits 0 only if every check passed.
#
# SPDX-License-Identifier: ISC
set -u

[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 2; }
editions=${*:-v6 v7 vax32 bsd29 bsd211 sysiii sysvr2 sysvr4 v8 v9 v10 coherent xenix ufs1}
work=$(mktemp -d /tmp/unixfs-test.XXXXXXXXXX) || exit 2
mnt=$work/mnt
img=$work/disk
vnd=
fails=0
mkdir "$mnt"
chmod 755 "$work" "$mnt"

cleanup() {
    mount | grep -q " on $mnt " && umount -f "$mnt"
    [ -n "$vnd" ] && vnconfig -u "$vnd"
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 2' HUP INT TERM

ok() { echo "  ok: $1"; }
bad() { echo "  FAIL: $1"; fails=$((fails + 1)); }
# check "label" command...: the command succeeds
check() { l=$1; shift; if "$@" >"$work/out" 2>&1; then ok "$l"; else bad "$l"; cat "$work/out"; fi; }
# refuse "label" command...: the command fails
refuse() { l=$1; shift; if "$@" >"$work/out" 2>&1; then bad "$l"; else ok "$l"; fi; }
# same "label" want got
same() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1: want '$2', got '$3'"; fi; }

# OpenBSD has no truncate(1).
resize() { perl -e 'truncate($ARGV[1], $ARGV[0]) or die "$!\n"' "$1" "$2"; }
mnt_rw() { mount_unixfs -v "$ed" "/dev/${vnd}c" "$mnt"; }
fsck_clean() {
    if fsck_unixfs -n "/dev/r${vnd}c" >"$work/fsck" 2>&1; then
        ok "fsck clean $1"
    else
        bad "fsck $1"; cat "$work/fsck"
    fi
}

dd if=/dev/urandom of="$work/big" bs=1k count=700 2>/dev/null
bigsum=$(sha256 -q "$work/big")

for ed in $editions; do
    echo "== $ed =="
    rm -f "$img"
    dd if=/dev/zero of="$img" bs=1m count=20 2>/dev/null
    vnd=$(vnconfig "$img") || { bad "vnconfig"; break; }
    # V9's blocks are 8192 bytes: fewer of them fit the disk.
    n=8000
    [ $ed = v9 ] && n=2000
    check "newfs_unixfs" newfs_unixfs -v "$ed" "/dev/r${vnd}c" $n
    fsck_clean "when new"
    if ! mnt_rw; then
        bad "mount"; vnconfig -u "$vnd"; vnd=; continue
    fi
    free0=$(df -k "$mnt" | awk 'NR==2 {print $4}')

    echo hello >"$mnt/f"
    same "write and read" hello "$(cat "$mnt/f")"
    echo again >>"$mnt/f"
    same "append" "hello again" "$(echo $(cat "$mnt/f"))"
    check "mkdir" mkdir "$mnt/d"
    check "big file" cp "$work/big" "$mnt/d/big"
    same "big file reads back" "$bigsum" "$(sha256 -q "$mnt/d/big")"
    check "hard link" ln "$mnt/f" "$mnt/d/l"
    same "link count" 2 "$(stat -f %l "$mnt/f")"
    check "rename a file" mv "$mnt/d/l" "$mnt/l2"
    check "rename a directory" mv "$mnt/d" "$mnt/e"
    mkdir "$mnt/g" "$mnt/g/sub"
    check "move a directory to another" mv "$mnt/g/sub" "$mnt/e/sub"
    same "its .. follows" "$(stat -f %i "$mnt/e")" "$(stat -f %i "$mnt/e/sub/..")"
    echo old >"$mnt/t"
    echo new >"$mnt/s"
    check "rename over a file" mv "$mnt/s" "$mnt/t"
    same "the new contents" new "$(cat "$mnt/t")"
    refuse "rename into itself" mv "$mnt/e" "$mnt/e/sub/e"
    mkdir "$mnt/r1" "$mnt/r2"
    check "rename a directory over an empty one" \
        perl -e 'rename($ARGV[0], $ARGV[1]) or die "$!\n"' "$mnt/r1" "$mnt/r2"
    rmdir "$mnt/r2"
    refuse "rmdir not empty" rmdir "$mnt/e"
    check "rmdir" rmdir "$mnt/g"
    mkdir "$mnt/g"
    echo x >"$mnt/g/x"
    same "a new directory after one removed" x "$(cat "$mnt/g/x")"
    rm "$mnt/g/x"

    check "chmod" chmod 640 "$mnt/f"
    same "mode" 640 "$(stat -f %Lp "$mnt/f")"
    check "chown" chown 3:4 "$mnt/f"
    same "owner" 3:4 "$(stat -f %u:%g "$mnt/f")"
    check "set times" touch -t 198001021200 "$mnt/f"
    same "mtime" 198001021200 "$(stat -f %Sm -t %Y%m%d%H%M "$mnt/f")"

    check "truncate shorter" resize 3 "$mnt/t"
    same "shorter" new "$(cat "$mnt/t")"
    check "truncate longer" resize 5000 "$mnt/t"
    same "longer" 5000 "$(stat -f %z "$mnt/t")"

    # open, unlink, then write and read through the descriptor
    echo held >"$mnt/u"
    got=$( (exec 3<"$mnt/u"; rm "$mnt/u"; cat <&3) )
    same "read after unlink" held "$got"
    refuse "it is gone" test -e "$mnt/u"

    check "mknod" mknod "$mnt/dev0" c 3 5
    same "device numbers" 3,5 "$(stat -f %Hr,%Lr "$mnt/dev0")"

    # another user: permissions, set-id and sticky directories
    mkdir "$mnt/pub"
    chmod 1777 "$mnt/pub"
    echo secret >"$mnt/secret"
    chmod 600 "$mnt/secret"
    echo mine >"$mnt/pub/root"
    refuse "another user cannot read mode 600" su -s /bin/sh nobody -c "cat $mnt/secret"
    refuse "nor make a file in a 755 directory" su -s /bin/sh nobody -c "touch $mnt/e/n"
    # On V9 and V10 mode bit 01000 is ICONC (concurrency), not sticky.
    case $ed in
    v9|v10) rm "$mnt/pub/root"; echo mine >"$mnt/pub/root" ;;
    *)
        refuse "sticky: nor remove another's file" su -s /bin/sh nobody -c "rm -f $mnt/pub/root && test ! -e $mnt/pub/root"
    ;;
    esac

    if ln -s f "$mnt/sym" 2>/dev/null; then
        same "symlink" f "$(readlink "$mnt/sym")"
        same "through it" "hello again" "$(echo $(cat "$mnt/sym"))"
    fi

    # many names: the directory grows past a block; then free them all
    i=0
    while [ $i -lt 200 ]; do : >"$mnt/pub/n$i"; i=$((i + 1)); done
    same "200 names" 201 "$(ls "$mnt/pub" | wc -l | tr -d ' ')"
    rm "$mnt"/pub/n*

    check "sync" sync
    check "umount" umount "$mnt"
    fsck_clean "after the changes"

    check "mount again, read-only" mount_unixfs -o rdonly -v "$ed" "/dev/${vnd}c" "$mnt"
    same "big file survived" "$bigsum" "$(sha256 -q "$mnt/e/big")"
    same "link survived" "hello again" "$(echo $(cat "$mnt/l2"))"
    refuse "read-only refuses a write" sh -c "echo no >$mnt/f"
    check "update to read-write" mount -u -o rw "$mnt"
    check "then writes" sh -c "echo yes >$mnt/w"
    check "update to read-only" mount -u -r "$mnt"
    refuse "which refuses again" sh -c "echo no >$mnt/w"
    same "what was written stays" yes "$(cat "$mnt/w")"
    umount "$mnt"
    fsck_clean "after the updates"
    # UFS has a judge of its own
    if [ "$ed" = ufs1 ]; then
        check "OpenBSD's fsck_ffs agrees" fsck_ffs -fn "/dev/r${vnd}c"
    fi

    check "mount, finding the edition" mount_unixfs -o rdonly "/dev/${vnd}c" "$mnt"
    same "autodetected: big file" "$bigsum" "$(sha256 -q "$mnt/e/big")"
    umount "$mnt"

    # fill the disk, free it all, and count what comes back
    mnt_rw
    dd if=/dev/zero of="$mnt/fill" bs=64k 2>/dev/null
    refuse "full disk" sh -c "dd if=/dev/zero of=$mnt/fill2 bs=64k count=1 2>/dev/null && test -s $mnt/fill2"
    # lost+found, which some editions' newfs makes, stays: its block is
    # part of the count.
    find "$mnt" -mindepth 1 -maxdepth 1 ! -name lost+found -exec rm -rf {} +
    check "forced umount with a file open" sh -c "exec 3>$mnt/open; rm $mnt/open; umount -f $mnt"
    fsck_clean "after filling and emptying"
    mnt_rw
    same "all blocks came back" "$free0" "$(df -k "$mnt" | awk 'NR==2 {print $4}')"
    umount "$mnt"

    vnconfig -u "$vnd"
    vnd=
done

# a volume OpenBSD's own newfs made: written by unixfs, judged by fsck_ffs,
# and read back by the native file system
case " $editions " in
*" ufs1 "*)
    echo "== ufs1, made by newfs =="
    rm -f "$img"
    dd if=/dev/zero of="$img" bs=1m count=40 2>/dev/null
    vnd=$(vnconfig "$img")
    check "newfs -O 1" newfs -q -O 1 "/dev/r${vnd}c"
    check "mount" mount_unixfs -v ufs1 "/dev/${vnd}c" "$mnt"
    check "mkdir" mkdir "$mnt/e"
    check "big file" cp "$work/big" "$mnt/e/big"
    i=0
    while [ $i -lt 200 ]; do echo $i >"$mnt/e/n$i"; i=$((i + 1)); done
    rm "$mnt"/e/n1*
    check "link" ln "$mnt/e/big" "$mnt/l"
    check "umount" umount "$mnt"
    check "fsck_ffs" fsck_ffs -fn "/dev/r${vnd}c"
    check "fsck_unixfs" fsck_unixfs -n "/dev/r${vnd}c"
    check "native mount" mount -r "/dev/${vnd}c" "$mnt"
    same "read by ffs" "$bigsum" "$(sha256 -q "$mnt/l")"
    same "names read by ffs" 89 "$(ls "$mnt/e" | grep -c '^n')"
    umount "$mnt"
    vnconfig -u "$vnd"
    vnd=
    ;;
esac

echo
if [ $fails -eq 0 ]; then echo PASS; else echo "FAIL: $fails check(s)"; exit 1; fi
