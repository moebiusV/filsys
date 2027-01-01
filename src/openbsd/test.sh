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
editions=${*:-v6 v7 vax32 bsd29 bsd211 retrobsd sysiii sysvr2 sysvr4 v8 v9 v10 coherent xenix ufs1 ufs2}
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

# A damaged disk: a directory with an entry naming itself (V7: a 16-bit
# little-endian inode number before the name).  A rename onto it is refused and
# must leave the directory unlocked.
self_entry() {
    mnt_rw
    mkdir "$mnt/loop" "$mnt/mover"
    : >"$mnt/loop/selfentry"
    ino=$(stat -f %i "$mnt/loop")
    umount "$mnt"
    vnconfig -u "$vnd"
    check "damage: an entry names its directory" perl -e '
        open(F, "+<", $ARGV[0]) or die "$!\n"; binmode F;
        read(F, $d, -s F); $at = index($d, "selfentry\0");
        die "no entry\n" if $at < 2;
        seek(F, $at - 2, 0); print F pack("v", $ARGV[1]); close(F) or die' \
        "$img" "$ino"
    vnd=$(vnconfig "$img")
    mnt_rw
    same "the entry is the directory" "$ino" "$(stat -f %i "$mnt/loop/selfentry")"
    refuse "rename onto it" perl -e 'rename($ARGV[0], $ARGV[1]) or die "$!\n"' \
        "$mnt/mover" "$mnt/loop/selfentry"
    # A lock left held stops this for ever, and the unmount with it.  The
    # sleepers take the place of the process that renamed: the next one in it
    # would be taken for the lock's owner and let through.
    for i in 1 2 3 4 5 6 7 8 9 10 11 12; do sleep 10 >/dev/null 2>&1 & done
    ls "$mnt/loop" >/dev/null 2>&1 &
    lister=$!
    sleep 5
    if kill -0 $lister 2>/dev/null; then
        bad "the directory is left locked; reboot this machine"
        trap - EXIT
        echo "FAIL: $fails check(s)"
        exit 1
    fi
    ok "the directory is not left locked"
    umount "$mnt"
}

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
    # a directory held open and then removed: its number goes to the next
    # one made, whose names it must not show
    got=$(perl -e '$m = shift; mkdir "$m/gone" or die "$!\n";
        opendir(D, "$m/gone") or die "$!\n"; rmdir "$m/gone" or die "$!\n";
        mkdir "$m/other" or die "$!\n";
        open(F, ">", "$m/other/theirs") or die "$!\n"; close(F);
        print join(" ", grep { !/^\.\.?$/ } readdir(D))' "$mnt" 2>&1)
    same "a removed directory lists nothing" "" "$got"
    rm -r "$mnt/other"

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

    # mounted read-only, updated, and unmounted while still read-write
    check "mount read-only again" mount_unixfs -o rdonly -v "$ed" "/dev/${vnd}c" "$mnt"
    check "update to read-write again" mount -u -o rw "$mnt"
    check "write after it" sh -c "echo last >$mnt/w"
    check "unmount while read-write" umount "$mnt"
    fsck_clean "after unmounting an updated mount"
    check "and it is there" mount_unixfs -o rdonly -v "$ed" "/dev/${vnd}c" "$mnt"
    same "the last write" last "$(cat "$mnt/w")"
    umount "$mnt"
    # UFS has a judge of its own
    case $ed in
    ufs*) check "OpenBSD's fsck_ffs agrees" fsck_ffs -fn "/dev/r${vnd}c" ;;
    esac

    check "mount, finding the edition" mount_unixfs -o rdonly "/dev/${vnd}c" "$mnt"
    same "autodetected: big file" "$bigsum" "$(sha256 -q "$mnt/e/big")"
    # V7, 32V and System III fit each other's superblocks and write them
    # differently: with no edition named, no writing
    case $ed in
    v7|vax32|sysiii) refuse "a tie is not remounted to write" mount -u -o rw "$mnt" ;;
    esac
    umount "$mnt"
    case $ed in
    v7|vax32|sysiii)
        refuse "a tie is not mounted to write" mount_unixfs "/dev/${vnd}c" "$mnt" ;;
    esac
    # a FIFO is System III alone: the disk is no longer a tie, and is written
    if [ "$ed" = sysiii ]; then
        mnt_rw
        check "make a FIFO" mkfifo "$mnt/pipe"
        umount "$mnt"
        check "a FIFO shows System III" mount_unixfs "/dev/${vnd}c" "$mnt"
        check "and it is written" rm "$mnt/pipe"
        umount "$mnt"
    fi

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
    [ $ed = v7 ] && self_entry

    vnconfig -u "$vnd"
    vnd=
done

# device numbers past a byte, as FreeBSD writes them into a UFS1 inode:
# the word is put there directly.  The inode of a file in the first group is at
# fs_iblkno fragments, 128 bytes each; the device word is its first block
# address, 40 bytes in.
set_rdev() {    # inode, word
    perl -e '
        open(F, "+<", $ARGV[0]) or die "$!\n"; binmode F;
        seek(F, 8192, 0); read(F, $sb, 1376) == 1376 or die "short\n";
        $iblkno = unpack("x16 V", $sb); $fsize = unpack("x52 V", $sb);
        seek(F, $iblkno * $fsize + $ARGV[1] * 128 + 40, 0);
        print F pack("V", oct($ARGV[2])); close(F) or die' "$img" "$1" "$2"
}
case " $editions " in
*" ufs1 "*)
    echo "== ufs1, wide device numbers =="
    ed=ufs1
    rm -f "$img"
    dd if=/dev/zero of="$img" bs=1m count=20 2>/dev/null
    vnd=$(vnconfig "$img")
    check "newfs_unixfs, FreeBSD's form" newfs_unixfs -v ufs1 -T freebsd "/dev/r${vnd}c" 16000
    mnt_rw
    mknod "$mnt/held" c 4 2
    mknod "$mnt/past" c 4 2
    held=$(stat -f %i "$mnt/held")
    past=$(stat -f %i "$mnt/past")
    umount "$mnt"
    vnconfig -u "$vnd"
    # FreeBSD keeps the minor in place around the major: 4,0x1002c, and
    # 4,0xff000005, past OpenBSD's 24 bits
    check "write the wide word" set_rdev "$held" 0x0001042c
    check "write the wider word" set_rdev "$past" 0xff000405
    vnd=$(vnconfig "$img")
    check "mount" mount_unixfs -o rdonly -v ufs1 "/dev/${vnd}c" "$mnt"
    same "a wide minor" 4,65580 "$(stat -f %Hr,%Lr "$mnt/held")"
    same "one OpenBSD cannot hold is no device" 255,16777215 "$(stat -f %Hr,%Lr "$mnt/past")"
    refuse "and opens nothing" sh -c "exec 3<$mnt/past"
    umount "$mnt"
    vnconfig -u "$vnd"
    vnd=
    ;;
esac

# a byte order other than the edition's own, which only -a tells the driver
case " $editions " in
*" v7 "*)
    echo "== v7, 68000 byte order =="
    rm -f "$img"
    dd if=/dev/zero of="$img" bs=1m count=20 2>/dev/null
    vnd=$(vnconfig "$img")
    check "newfs_unixfs -a 68k" newfs_unixfs -v v7 -a 68k "/dev/r${vnd}c" 8000
    refuse "not without -a" mount_unixfs -v v7 "/dev/${vnd}c" "$mnt"
    check "mount -a" mount_unixfs -a 68k -v v7 "/dev/${vnd}c" "$mnt"
    check "it is mounted" sh -c "mount | grep -q ' on $mnt '"
    check "write" sh -c "echo big >$mnt/f"
    check "update keeps the order" mount -u -r "$mnt"
    same "read back" big "$(cat "$mnt/f")"
    umount "$mnt"
    check "mount -o arch=" mount_unixfs -o rdonly,arch=68k -v v7 "/dev/${vnd}c" "$mnt"
    check "it is mounted too" sh -c "mount | grep -q ' on $mnt '"
    same "read back again" big "$(cat "$mnt/f")"
    umount "$mnt"
    vnconfig -u "$vnd"
    vnd=
    ;;
esac

# a volume OpenBSD's own newfs made: written by unixfs, judged by fsck_ffs,
# and read back by the native file system
for o in 1 2; do
    case " $editions " in
    *" ufs$o "*)
        echo "== ufs$o, made by newfs =="
        rm -f "$img"
        dd if=/dev/zero of="$img" bs=1m count=40 2>/dev/null
        vnd=$(vnconfig "$img")
        check "newfs -O $o" newfs -q -O $o "/dev/r${vnd}c"
        check "mount" mount_unixfs -v "ufs$o" "/dev/${vnd}c" "$mnt"
        check "mkdir" mkdir "$mnt/e"
        check "big file" cp "$work/big" "$mnt/e/big"
        i=0
        while [ $i -lt 200 ]; do echo $i >"$mnt/e/n$i"; i=$((i + 1)); done
        rm "$mnt"/e/n1*
        check "link" ln "$mnt/e/big" "$mnt/l"
        check "a wide device number" mknod "$mnt/wide" c 4 4660
        check "umount" umount "$mnt"
        check "fsck_ffs" fsck_ffs -fn "/dev/r${vnd}c"
        check "fsck_unixfs" fsck_unixfs -n "/dev/r${vnd}c"
        check "native mount" mount -r "/dev/${vnd}c" "$mnt"
        same "read by ffs" "$bigsum" "$(sha256 -q "$mnt/l")"
        same "device read by ffs" 4,4660 "$(stat -f %Hr,%Lr "$mnt/wide")"
        same "names read by ffs" 89 "$(ls "$mnt/e" | grep -c '^n')"
        umount "$mnt"
        refuse "no such system" mount_unixfs -o rdonly,system=plan9 -v "ufs$o" \
            "/dev/${vnd}c" "$mnt"
        [ $o = 1 ] || refuse "a system the volume rules out" \
            mount_unixfs -o rdonly,system=44bsd -v ufs2 "/dev/${vnd}c" "$mnt"
        check "mount -o system=" mount_unixfs -o rdonly,system=openbsd -v "ufs$o" \
            "/dev/${vnd}c" "$mnt"
        check "it is mounted as named" sh -c "mount | grep -q ' on $mnt '"
        umount "$mnt"
        # flags set by OpenBSD's own chflags, on its own file system
        check "native mount rw" mount "/dev/${vnd}c" "$mnt"
        echo a >"$mnt/imm"; echo a >"$mnt/app"; mkdir "$mnt/idir"
        check "chflags" sh -c "chflags uchg $mnt/imm $mnt/idir && chflags sappnd $mnt/app"
        umount "$mnt"
        check "mount with flags set" mount_unixfs -v "ufs$o" "/dev/${vnd}c" "$mnt"
        same "flags shown" 2 "$(stat -f %f "$mnt/imm")"
        refuse "write an immutable file" sh -c "echo b >>$mnt/imm"
        refuse "remove it" rm -f "$mnt/imm"
        refuse "add to an immutable directory" touch "$mnt/idir/new"
        check "append to an append-only file" sh -c "echo b >>$mnt/app"
        refuse "overwrite it" sh -c ": >$mnt/app"
        refuse "rename it" mv "$mnt/app" "$mnt/app2"
        umount "$mnt"
        check "fsck_ffs after flags" fsck_ffs -fn "/dev/r${vnd}c"
        vnconfig -u "$vnd"
        vnd=
        ;;
    esac
done

# V1 and the PDP-7 have no large files, or no links or devices: a smaller round
for ed in v1 pdp7; do
    case " $editions " in *" v7 "*) ;; *) continue ;; esac
    echo "== $ed =="
    rm -f "$img"
    dd if=/dev/zero of="$img" bs=1m count=20 2>/dev/null
    vnd=$(vnconfig "$img") || { bad "vnconfig"; break; }
    n=4000
    [ $ed = pdp7 ] && n=            # the drive's own size
    check "newfs_unixfs" newfs_unixfs -v "$ed" "/dev/r${vnd}c" $n
    fsck_clean "when new"
    if ! mnt_rw; then
        bad "mount"; vnconfig -u "$vnd"; vnd=; continue
    fi
    echo hello >"$mnt/f"
    same "write and read" hello "$(cat "$mnt/f")"
    check "mkdir" mkdir "$mnt/d"
    echo x >"$mnt/d/x"
    check "remove" rm "$mnt/d/x"
    check "rmdir" rmdir "$mnt/d"
    check "umount" umount "$mnt"
    fsck_clean "after the changes"
    check "mount again, the edition found" mount_unixfs -o rdonly "/dev/${vnd}c" "$mnt"
    same "it survived" hello "$(cat "$mnt/f")"
    check "umount" umount "$mnt"
    vnconfig -u "$vnd"
    vnd=
done

echo
if [ $fails -eq 0 ]; then echo PASS; else echo "FAIL: $fails check(s)"; exit 1; fi
