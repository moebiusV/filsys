#!/bin/sh
# test.sh TOOLS MODULE -- the Linux driver against the FUSE mount.
#
# TOOLS is a filsys build directory (mkfs.filsys, mount.filsys), MODULE the
# unixfs.ko.  Run as root on a test machine: it loads the module and mounts.
# For each edition an image is made and filled through FUSE, listed through
# FUSE, then mounted by the kernel: the two listings must be the same.  It is
# then mounted read-write and changed in every way; fsck.filsys must find
# nothing, and FUSE must list what the kernel left.
# SPDX-License-Identifier: ISC
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 2; }
[ $# = 2 ] || { echo "usage: test.sh TOOLS MODULE" >&2; exit 2; }
tools=$(cd "$1" && pwd)
ko=$2
work=$(mktemp -d /tmp/unixfs-test.XXXXXX) || exit 1
m=$work/mnt
mkdir "$m"
chmod 755 "$work"       # another user writes through the mount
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

clean() {               # edition, label: fsck finds nothing
    if "$tools/fsck.filsys" -v "$1" -n "$work/img" >"$work/fsck.log" 2>&1; then
        ok
    else
        bad "fsck $2:"; tail -5 "$work/fsck.log"
    fi
}
free_blocks() { sync -f "$m"; stat -f -c '%f %d' "$m"; }

# shared and private mappings of a file of the disk, against read and write
cat >"$work/mm.py" <<'END'
import mmap, os, sys
p = sys.argv[1]
if len(sys.argv) > 2:                      # a store into a hole, no room left
    fd = os.open(p, os.O_RDWR)
    m = mmap.mmap(fd, 65536)
    m[40000:40001] = b"x"
    sys.exit(0)
fd = os.open(p, os.O_RDWR | os.O_CREAT, 0o644)
os.write(fd, b"a" * 10000)
m = mmap.mmap(fd, 10000)
m[5000:5001] = b"Z"
assert os.pread(fd, 1, 5000) == b"Z", "read does not see a stored byte"
os.pwrite(fd, b"W", 5001)
assert m[5000:5002] == b"ZW", "the mapping does not see a written byte"
m.flush()
m.close()
os.ftruncate(fd, 200000)                   # a hole, stored into
m = mmap.mmap(fd, 200000)
m[150000:150003] = b"end"
m.close()
os.fsync(fd)
v = mmap.mmap(fd, 200000, flags=mmap.MAP_PRIVATE)
v[0:1] = b"P"
v.close()
os.close(fd)
os.system("sync; echo 3 >/proc/sys/vm/drop_caches")
d = open(p, "rb").read()
assert d[4999:5003] == b"aZWa", "not on the disk: stored and written bytes"
assert d[150000:150003] == b"end" and d[0:1] == b"a", "not on the disk: the hole, or a private store"
END

# every way of changing a mounted disk; names fit 14 characters
changes() {
    w=$m/w
    check "mkdir" mkdir "$w" "$w/d" "$w/d/e"
    check "create and write" sh -c "echo one >$w/a && echo two >>$w/a"
    check "what was written" sh -c "[ \"\$(cat $w/a)\" = \"\$(printf 'one\ntwo')\" ]"
    head -c 700000 /dev/urandom >"$work/big"
    check "a big file" cp "$work/big" "$w/big"
    check "big file read back" cmp "$work/big" "$w/big"
    check "overwrite inside it" dd if=/dev/zero of="$w/big" bs=1000 count=3 seek=50 conv=notrunc
    check "a hole" dd if="$work/big" of="$w/holes" bs=1000 count=1 seek=200
    check "shorten" truncate -s 1000 "$w/big"
    check "lengthen" truncate -s 5000 "$w/big"
    check "the cut part reads as zero" sh -c "[ \$(tail -c 4000 $w/big | tr -d '\000' | wc -c) = 0 ]"
    check "open with truncation" sh -c ": >$w/holes && [ ! -s $w/holes ]"
    check "hard link" ln "$w/a" "$w/d/l"
    check "two links" sh -c "[ \$(stat -c %h $w/a) = 2 ]"
    # not every edition has symbolic links or pipes
    if ln -s ../a "$w/d/s" 2>/dev/null; then check "through the link" cmp "$w/a" "$w/d/s"; fi
    check "device" mknod "$w/cdev" c 4 2
    if mkfifo "$w/pipe" 2>/dev/null; then check "a pipe" test -p "$w/pipe"; fi
    case $ed in
    ufs*)   # mkfs.filsys makes OpenBSD's form, whose minor has 24 bits
        check "a minor past a byte" mknod "$w/wide" c 4 300
        check "it reads back" sh -c "[ \"\$(stat -c %t:%T $w/wide)\" = 4:12c ]" ;;
    *)  refused "a device number too large" mknod "$w/toobig" c 4 300 ;;
    esac
    check "mode" chmod 604 "$w/a"
    check "owner" chown 7:3 "$w/a"
    check "times" touch -d @1000000 "$w/a"
    check "they read back" sh -c "[ \"\$(stat -c '%a %u %g %Y' $w/a)\" = '604 7 3 1000000' ]"
    check "set-id cleared by another's write" sh -c "echo x >$w/suid && chmod 4777 $w/suid && setpriv --reuid=7 --regid=3 --clear-groups sh -c 'echo y >>$w/suid' && [ ! -u $w/suid ]"
    check "a directory with its parent's set-group-ID" sh -c "mkdir $w/g && chmod 2775 $w/g && mkdir $w/g/s && [ -g $w/g/s ]"
    check "rename" mv "$w/big" "$w/d/e/moved"
    check "move a directory" mv "$w/d/e" "$w/e"
    check "its parent counts" sh -c "[ \$(stat -c %h $w/d) = 2 ]"
    echo new >"$w/n"; echo old >"$w/o"
    check "rename over a file" mv "$w/n" "$w/o"
    check "which is replaced" sh -c "[ \"\$(cat $w/o)\" = new ] && [ ! -e $w/n ]"
    mkdir "$w/x" "$w/y"
    check "rename over an empty directory" mv -T "$w/x" "$w/y"
    refused "rename over a full one" mv -T "$w/y" "$w/e"
    refused "a directory into itself" mv "$w/d" "$w/d/in"
    refused "rmdir of a full one" rmdir "$w/e"
    check "remove" rm "$w/d/l" "$w/o"
    check "rmdir" rmdir "$w/y"

    before=$(free_blocks)
    exec 3<>"$w/open"
    head -c 100000 "$work/big" >&3
    check "remove an open file" rm "$w/open"
    check "still written" sh -c "echo more >&3"
    check "still read" sh -c "[ \$(wc -c <&3) = 0 ] && [ \$(stat -L -c %s /proc/self/fd/3) = 100005 ]"
    exec 3>&-
    check "freed when closed" sh -c "[ \"$before\" = \"\$(sync -f $m; stat -f -c '%f %d' $m)\" ]"

    mkdir "$w/gone"
    exec 4<"$w/gone"
    check "remove an open directory" rmdir "$w/gone"
    echo mine >"$w/next"; chmod 600 "$w/next"    # may take its number
    refused "change the removed one" chmod 777 /proc/self/fd/4
    check "not the file that followed" sh -c "[ \$(stat -c %a $w/next) = 600 ]"
    exec 4<&-

    check "many names" sh -c "mkdir $w/many && for i in \$(seq 200); do : >$w/many/f\$i || exit 1; done"
    check "and some gone" sh -c "rm $w/many/f1*"
    check "a program runs from the disk" sh -c "cp /bin/true $w/prog && $w/prog"
    check "and from a cold cache" sh -c "sync; echo 3 >/proc/sys/vm/drop_caches; $w/prog"
    check "written over, the new one runs" sh -c "cp /bin/false $w/prog && ! $w/prog"
    check "a script runs" sh -c "printf '#!/bin/sh\necho ran\n' >$w/sc && chmod 755 $w/sc && [ \$($w/sc) = ran ]"
    if command -v python3 >/dev/null; then
        check "mappings" python3 "$work/mm.py" "$w/mapped"
    else
        echo "skip mappings: no python3"
    fi

    before=$(free_blocks)
    truncate -s 64k "$w/nohole"
    dd if=/dev/zero of="$w/fill" bs=64k 2>/dev/null
    refused "full disk" dd if=/dev/zero of="$w/fill2" bs=64k count=1
    if command -v python3 >/dev/null; then
        # a 64 KB write that does not fit leaves blocks: take the last ones
        dd if=/dev/zero of="$w/fill3" bs=512 2>/dev/null
        python3 "$work/mm.py" "$w/nohole" full >/dev/null 2>&1
        st=$?
        [ $st = 135 ] && ok || bad "a store with no room is not SIGBUS: status $st, $(stat -f -c %f $m) free"
    fi
    check "room again" rm -f "$w/fill" "$w/fill2" "$w/fill3" "$w/nohole"
    check "all blocks back" sh -c "[ \"$before\" = \"\$(sync -f $m; stat -f -c '%f %d' $m)\" ]"
    check "sync" sync -f "$m"
    check "fsync of a file" dd if=/dev/zero of="$w/synced" bs=100 count=1 conv=fsync
}

dmesg -C
rmmod unixfs 2>/dev/null
modprobe loop 2>/dev/null
insmod "$ko" || exit 1

for ed in v6 v7 vax32 bsd29 bsd211 retrobsd sysiii sysvr2 sysvr4 v8 v9 v10 coherent xenix ufs1 ufs2; do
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
    # V7, 32V and System III fit each other's superblocks and write them
    # differently: with no edition named, no writing
    case $ed in
    v7|vax32|sysiii)
        dev=$(losetup -f --show "$work/img")
        refused "a tie is not mounted to write" mount -t unixfs "$dev" "$m"
        if mount -t unixfs -o ro "$dev" "$m" 2>"$work/err"; then
            refused "nor remounted to write" mount -o remount,rw "$m"
            umount "$m"
        else
            bad "a tie read-only: $(cat "$work/err"; dmesg | tail -2)"
        fi
        losetup -d "$dev" ;;
    esac
    # a FIFO is System III alone: the disk is no longer a tie, and is written
    if [ $ed = sysiii ]; then
        cp "$work/img" "$work/fifo"
        if mount -t unixfs -o loop,edition=sysiii "$work/fifo" "$m" 2>"$work/err" &&
           mkfifo "$m/pipe" && umount "$m"; then
            if mount -t unixfs -o loop "$work/fifo" "$m" 2>"$work/err"; then
                check "a FIFO shows System III" grep -q "$m unixfs .*edition=sysiii" /proc/mounts
                check "umount" umount "$m"
            else
                bad "a disk with a FIFO: $(cat "$work/err"; dmesg | tail -2)"
            fi
        else
            bad "making a FIFO: $(cat "$work/err"; dmesg | tail -2)"
        fi
    fi

    if ! mount -t unixfs -o loop,edition=$ed "$work/img" "$m" 2>"$work/err"; then
        bad "mount read-write: $(cat "$work/err"; dmesg | tail -2)"; continue
    fi
    check "mounted read-write" grep -q "$m unixfs rw" /proc/mounts
    changes
    listing >"$work/kernel.list" 2>&1
    check "umount after changes" umount "$m"
    clean $ed "after the changes"
    fuse_mount $ed -r -o owners=disk || { bad "fuse after changes: $(tail -3 "$work/fuse.log")"; continue; }
    listing >"$work/fuse.list"
    fuse_umount
    # directory sizes and times are each system's own to report
    if diff "$work/fuse.list" "$work/kernel.list" >"$work/diff"; then ok
    else bad "after changes, listing differs:"; head -10 "$work/diff"; fi

    # read-only, then read-write, and unmounted while still so
    # a loop device of its own: mount's "-o loop,ro" makes a read-only one
    dev=$(losetup -f --show "$work/img") || { bad "losetup"; continue; }
    check "mount read-only" mount -t unixfs -o ro,edition=$ed "$dev" "$m"
    refused "read-only refuses" touch "$m/w/no"
    check "remount read-write" mount -o remount,rw "$m"
    check "then writes" sh -c "echo last >$m/w/last"
    check "remount read-only" mount -o remount,ro "$m"
    refused "which refuses again" touch "$m/w/no"
    check "remount read-write again" mount -o remount,rw "$m"
    check "write again" sh -c "echo really >>$m/w/last"
    # listings while the engine's handle is being changed under them
    ( i=0; while [ $i -lt 40 ]; do ls -lR "$m" >/dev/null || exit 1; i=$((i + 1)); done ) &
    lister=$!
    i=0
    while [ $i -lt 10 ]; do
        mount -o remount,ro "$m" && mount -o remount,rw "$m" || break
        i=$((i + 1))
    done
    check "remounts under listings" test $i = 10
    check "listings during remounts" wait $lister
    check "umount while read-write" umount "$m"
    losetup -d "$dev"
    clean $ed "after the remounts"
done

# device numbers past a byte, as a BSD writes them into a UFS1 inode: the
# word is put there directly, mknod here taking a byte of each.  The inode of
# a file in the first group is at fs_iblkno fragments, 128 bytes each; the
# device word is its first block address, 40 bytes in.
echo "== ufs1, wide device numbers"
cat >"$work/rdev.py" <<'END'
import struct, sys
img, ino, word = sys.argv[1], int(sys.argv[2]), int(sys.argv[3], 0)
with open(img, "r+b") as f:
    f.seek(8192)
    sb = f.read(1376)
    iblkno, fsize = (struct.unpack_from("<I", sb, at)[0] for at in (16, 52))
    f.seek(iblkno * fsize + ino * 128 + 40)
    f.write(struct.pack("<I", word))
END
rm -f "$work/img"; truncate -s 20M "$work/img"
"$tools/mkfs.filsys" -v ufs1 "$work/img" 8000 >"$work/mkfs.log" 2>&1 || bad "mkfs ufs1"
if fuse_mount ufs1; then
    mknod "$m/held" c 4 2
    mknod "$m/past" c 4 2
    held=$(stat -c %i "$m/held") past=$(stat -c %i "$m/past")
    fuse_umount
    # 4,0x1234, which Linux holds, and 4,0x200000, a minor past its 20 bits
    check "write the wide word" python3 "$work/rdev.py" "$work/img" "$held" 0x120434
    check "write the wider word" python3 "$work/rdev.py" "$work/img" "$past" 0x20000400
    if mount -t unixfs -o loop,ro,edition=ufs1 "$work/img" "$m" 2>"$work/err"; then
        check "a wide minor" sh -c "[ \"\$(stat -c %t:%T $m/held)\" = 4:1234 ]"
        check "one Linux cannot hold is no device" sh -c "[ \"\$(stat -c %t:%T $m/past)\" = 0:0 ]"
        refused "and opens nothing" sh -c "exec 3<$m/past"
        umount "$m"
    else
        bad "mount ufs1: $(cat "$work/err")"
    fi
else
    bad "fuse mount ufs1"
fi

# A wide number made by the kernel: only where the volume says whose it is,
# so that the word means to that system what was asked.
echo "== ufs1, mknod of a wide device number"
rm -f "$work/img"; truncate -s 20M "$work/img"
"$tools/mkfs.filsys" -v ufs1 -T openbsd "$work/img" 8000 >"$work/mkfs.log" 2>&1 || bad "mkfs ufs1 openbsd"
if mount -t unixfs -o loop,rw,edition=ufs1 "$work/img" "$m" 2>"$work/err"; then
    check "mknod 4,0x1234" mknod "$m/wide" c 4 4660
    refused "a major past a byte" mknod "$m/no" c 300 1
    umount "$m"
    if mount -t unixfs -o loop,ro,edition=ufs1 "$work/img" "$m" 2>"$work/err"; then
        check "and it reads back" sh -c "[ \"\$(stat -c %t:%T $m/wide)\" = 4:1234 ]"
        umount "$m"
    else
        bad "remount ufs1: $(cat "$work/err")"
    fi
else
    bad "mount ufs1 rw: $(cat "$work/err")"
fi

# A system named: netbsd's volume with a word another system would read as its
# flags (1308 of the superblock, at 8192)
echo "== ufs1, the system named"
rm -f "$work/img"; truncate -s 20M "$work/img"
"$tools/mkfs.filsys" -v ufs1 -T netbsd "$work/img" 8000 >"$work/mkfs.log" 2>&1 || bad "mkfs ufs1 netbsd"
check "write the other's flags" python3 -c 'import sys
with open(sys.argv[1], "r+b") as f:
    f.seek(8192 + 1308)
    f.write(bytes((8, 0, 0, 0)))' "$work/img"
refused "another system's flags" mount -w -t unixfs -o loop,edition=ufs1 "$work/img" "$m"
if mount -w -t unixfs -o loop,edition=ufs1,system=netbsd "$work/img" "$m" 2>"$work/err"; then
    ok
    check "shows the system named" grep -q "$m unixfs rw.*system=netbsd" /proc/mounts
    check "and writes" touch "$m/named"
    check "umount" umount "$m"
else
    bad "mount system=netbsd: $(cat "$work/err"; dmesg | tail -2)"
fi
refused "a system the volume rules out" mount -t unixfs -o loop,ro,edition=ufs1,system=44bsd "$work/img" "$m"
refused "no such system" mount -t unixfs -o loop,ro,edition=ufs1,system=plan9 "$work/img" "$m"

# FreeBSD's UFS2 keeps a minor past a byte in the upper 32 bits of the word
echo "== ufs2, a FreeBSD device word past 32 bits"
rm -f "$work/img"; truncate -s 20M "$work/img"
"$tools/mkfs.filsys" -v ufs2 -T freebsd "$work/img" 8000 >"$work/mkfs.log" 2>&1 || bad "mkfs ufs2 freebsd"
if mount -t unixfs -o loop,rw,edition=ufs2 "$work/img" "$m" 2>"$work/err"; then
    check "mknod 4,0x1234" mknod "$m/wide" c 4 4660
    umount "$m"
    if mount -t unixfs -o loop,ro,edition=ufs2 "$work/img" "$m" 2>"$work/err"; then
        check "and it reads back" sh -c "[ \"\$(stat -c %t:%T $m/wide)\" = 4:1234 ]"
        umount "$m"
    else
        bad "remount ufs2: $(cat "$work/err")"
    fi
else
    bad "mount ufs2 rw: $(cat "$work/err")"
fi

# chflags: the word is put into the inodes directly (UFS1: 100 bytes in), and
# the driver and the VFS keep it
echo "== ufs1, chflags"
rm -f "$work/img"; truncate -s 20M "$work/img"
"$tools/mkfs.filsys" -v ufs1 -T netbsd "$work/img" 8000 >"$work/mkfs.log" 2>&1 || bad "mkfs ufs1 netbsd"
if mount -t unixfs -o loop,rw,edition=ufs1 "$work/img" "$m" 2>"$work/err"; then
    echo a >"$m/imm"; echo a >"$m/app"; mkdir "$m/idir"
    imm=$(stat -c %i "$m/imm") app=$(stat -c %i "$m/app") idir=$(stat -c %i "$m/idir")
    umount "$m"
    check "set the flags" python3 -c 'import struct, sys
img = sys.argv[1]
with open(img, "r+b") as f:
    f.seek(8192)
    sb = f.read(1376)
    iblkno, fsize = (struct.unpack_from("<I", sb, at)[0] for at in (16, 52))
    for ino, fl in zip(sys.argv[2:], (2, 0x40000, 2)):
        f.seek(iblkno * fsize + int(ino) * 128 + 100)
        f.write(struct.pack("<I", fl))' "$work/img" "$imm" "$app" "$idir"
    if mount -t unixfs -o loop,rw,edition=ufs1 "$work/img" "$m" 2>"$work/err"; then
        refused "write an immutable file" sh -c "echo b >>$m/imm"
        refused "remove it" rm -f "$m/imm"
        refused "add to an immutable directory" touch "$m/idir/new"
        check "append to an append-only file" sh -c "echo b >>$m/app"
        refused "overwrite it" sh -c ": >$m/app"
        refused "rename it" mv "$m/app" "$m/app2"
        check "both lines are there" sh -c "[ \"\$(wc -l <$m/app)\" = 2 ]"
        umount "$m"
    else
        bad "mount with flags: $(cat "$work/err")"
    fi
else
    bad "mount ufs1 rw: $(cat "$work/err")"
fi

# V1 and the PDP-7 have no large files, or no links or devices: their own,
# smaller round
for ed in v1 pdp7; do
    echo "== $ed"
    rm -f "$work/img"
    truncate -s 20M "$work/img"
    n=4000
    [ $ed = pdp7 ] && n=            # the drive's own size
    if ! "$tools/mkfs.filsys" -v $ed "$work/img" $n >"$work/mkfs.log" 2>&1; then
        bad "mkfs: $(tail -1 "$work/mkfs.log")"; continue
    fi
    if ! fuse_mount $ed; then bad "fuse mount: $(tail -1 "$work/fuse.log")"; continue; fi
    echo "hello, world" >"$m/file"
    mkdir "$m/dir"
    head -c 3000 /dev/urandom >"$m/dir/data"
    fuse_umount
    fuse_mount $ed -r -o owners=disk || { bad "fuse remount: $(tail -3 "$work/fuse.log")"; continue; }
    listing >"$work/fuse.list"
    fuse_umount
    for o in "ro,edition=$ed" ro; do    # named, and found
        if mount -t unixfs -o loop,$o "$work/img" "$m" 2>"$work/err"; then
            listing >"$work/kernel.list" 2>&1
            if diff "$work/fuse.list" "$work/kernel.list" >"$work/diff"; then ok
            else bad "listing differs ($o):"; head -10 "$work/diff"; fi
            umount "$m"
        else
            bad "kernel mount ($o): $(cat "$work/err"; dmesg | tail -2)"
        fi
    done
    if mount -t unixfs -o loop,rw,edition=$ed "$work/img" "$m" 2>"$work/err"; then
        check "write" sh -c "echo from the kernel >$m/new"
        check "mkdir" mkdir "$m/kdir"
        check "remove" rm "$m/dir/data"
        check "umount" umount "$m"
        clean $ed "after the kernel's writes"
        if fuse_mount $ed -r; then
            check "FUSE reads it back" sh -c "[ \"\$(cat $m/new)\" = 'from the kernel' ] && [ -d $m/kdir ] && [ ! -e $m/dir/data ]"
            fuse_umount
        else
            bad "fuse after the kernel: $(tail -3 "$work/fuse.log")"
        fi
    else
        bad "mount rw: $(cat "$work/err")"
    fi
done

echo "== refusals"
refused "unknown edition" mount -t unixfs -o loop,ro,edition=v99 "$work/img" "$m"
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
    cp "$work/img" "$work/hurt"
    if mount -t unixfs -o loop,edition=v7 "$work/hurt" "$m" 2>/dev/null; then
        timeout 10 sh -c "mkdir $m/t; echo x >$m/t/f; mv $m/t $m/u; rm -r $m/u
            find $m -mindepth 1 -maxdepth 2 -exec mv {} $m/z \\;
            find $m -type f -size -1M -exec truncate -s 0 {} +
            rm -rf $m/*" >/dev/null 2>&1
        umount "$m" || { bad "umount of a changed damaged image"; break; }
    fi
    i=$((i + 1))
done

check "unload the module" rmmod unixfs
if dmesg | grep -E 'BUG|WARNING:|Oops|general protection|KASAN|UBSAN|lockdep'; then
    bad "the kernel complained"
fi
echo "PASS $passes FAIL $fails"
[ $fails = 0 ]
