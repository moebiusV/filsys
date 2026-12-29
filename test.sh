#!/bin/sh
# Smoke test for mount.filsys: read, write, persist, and truncate.
# (flock was deliberately removed so root and /usr of one image can mount
#  together, so there is no emulator-lock assertion here.)
# Operates on a copy of the image so the pristine rp06-0.disk is untouched.
set -eu

# The programs are in the current directory, the build's; the disk image is
# there or with the sources (make check gives $srcdir in an out-of-tree build).
srcdir=${srcdir:-$(dirname "$0")}
srcdir=$(cd "$srcdir" && pwd)
HERE=$(pwd -P)

IMG=rp06-0.disk
[ -f "$IMG" ] || IMG=$srcdir/rp06-0.disk
COPY=testcopy.disk
MNT=mnt

[ -f "$IMG" ] || { echo "FAIL: disk image absent (run ./fetch.sh first)"; exit 1; }
[ -x ./mount.filsys ] || { echo "run make first"; exit 1; }

# Unmount the FUSE filesystem, picking the tool the platform uses: Linux
# mounts through the setuid fusermount3/fusermount helper, so it unmounts
# through it too; the BSDs and macOS mount directly and use plain umount (a
# command of fusermount's name there, as NetBSD's, is not used).
fs_unmount_once() {
    if [ "$(uname -s)" = Linux ] && command -v fusermount3 >/dev/null 2>&1; then
        fusermount3 -uz "$1" 2>/dev/null || true
    elif [ "$(uname -s)" = Linux ] && command -v fusermount >/dev/null 2>&1; then
        fusermount -uz "$1" 2>/dev/null || true
    else
        umount "$HERE/$1" 2>umount.log || umount -f "$HERE/$1" 2>>umount.log ||
            true
    fi
}

# Is $1 a mount point?  df names it by its real path, where the mount table's
# form differs from system to system.
fs_mounted() {
    [ "$(df -P "$1" 2>/dev/null | awk 'NR == 2 { print $NF }')" = "$HERE/$1" ]
}

# Wait for the mount that was just started: a kernel can take seconds over it,
# and the first since a boot may have to load the FUSE driver (macFUSE).  If
# it never appears, the step that follows says what is wrong.
fs_wait() {
    for i in $(seq 1 30); do
        fs_mounted "$1" && break
        sleep 1
    done
}

# Unmount, and do not go on while the mount is still there: a BSD can refuse
# for a moment (NetBSD), and the next mount would be tested through the old one.
fs_umount() {
    fs_unmount_once "$1"
    tries=0
    while fs_mounted "$1" && [ $tries -lt 20 ]; do
        sleep 1
        fs_unmount_once "$1"
        tries=$((tries + 1))
    done
    if [ $tries -ge 20 ]; then
        echo "FAIL: $1 will not unmount:" && cat umount.log 2>/dev/null
        exit 1
    fi
}

# truncate(1) is GNU coreutils + FreeBSD base + macOS; OpenBSD and NetBSD base
# lack it.  Prefer the native tool, then coreutils' g-prefixed build, then perl
# (OpenBSD base).  The test needs an actual truncate(2) so it exercises the FUSE
# truncate callback, not a rewrite.
truncate_to() {
    if command -v truncate >/dev/null 2>&1; then
        truncate -s "$2" "$1"
    elif command -v gtruncate >/dev/null 2>&1; then
        gtruncate -s "$2" "$1"
    elif command -v perl >/dev/null 2>&1; then
        perl -e 'truncate($ARGV[0], $ARGV[1]) or die "truncate: $!"' "$1" "$2"
    else
        echo "FAIL: no truncate(1), gtruncate, or perl available" >&2
        exit 1
    fi
}

cleanup() {
    fs_umount "$MNT" || true
}
trap cleanup EXIT

mkdir -p "$MNT"
rm -f "$COPY"
cp "$IMG" "$COPY"

echo "== mount read-only on the pristine image =="
./mount.filsys -v v7 -r -f "$IMG" "$MNT" >mount.log 2>&1 &
fs_wait "$MNT"
[ -f "$MNT/etc/passwd" ] || { echo "FAIL: cannot read /etc/passwd"; cat mount.log; exit 1; }
grep -q '^root:' "$MNT/etc/passwd" && echo "  ok: read /etc/passwd"
ls "$MNT/bin" >/dev/null && echo "  ok: list /bin"
fs_umount "$MNT"; sleep 1

if [ "$(uname -s)" = DragonFly ] && [ "$(sysctl -n kern.osreldate)" -lt 600600 ]; then
    echo "  skip: the rest: this kernel cannot write to FUSE filesystems"
    echo PASS
    exit 0
fi

echo "== mount read-write on a copy =="
./mount.filsys -v v7 -f "$COPY" "$MNT" >mount.log 2>&1 &
fs_wait "$MNT"
echo "hello v7" > "$MNT/tmp/hosttest.txt"
[ "$(cat "$MNT/tmp/hosttest.txt")" = "hello v7" ] && echo "  ok: write + read"
echo "persist me" > "$MNT/tmp/persist.txt"
mkdir "$MNT/tmp/subdir" && echo "  ok: mkdir"
echo "nested" > "$MNT/tmp/subdir/n.txt"
mv "$MNT/tmp/hosttest.txt" "$MNT/tmp/subdir/moved.txt" && echo "  ok: rename"
rm "$MNT/tmp/subdir/n.txt" && echo "  ok: unlink"
rm "$MNT/tmp/subdir/moved.txt" && echo "  ok: unlink #2"
rmdir "$MNT/tmp/subdir" && echo "  ok: rmdir"
# copy a binary off
cp "$MNT/bin/ls" ./ls-off
[ -s ./ls-off ] && echo "  ok: copy binary off"
# ftruncate on an unlinked-but-open fd: the FUSE adapter must reach the inode
# through the open handle, not the (now gone) path.  FUSE3/macFUSE pass; FUSE2
# (OpenBSD) has no fi in truncate and reports skip.  (fstat immediately after
# unlink is not tested: the Linux FUSE kernel answers it with ESTALE up front.)
# Its 77 (skip) must not end the script under set -e: catch the status.
rc=0
./test_fuse_unlink_open "$MNT/tmp/truncfd" || rc=$?
case $rc in
    0) echo "  ok: ftruncate on unlinked-open fd" ;;
    77) echo "  skip: FUSE2 truncate has no fi (unlinked-open ftruncate unsupported)" ;;
    *) echo "  FAIL: ftruncate on unlinked-open fd"; exit 1 ;;
esac

# Two names of one file: a cached size would stop a read through the other
# name short (F5 of docs/comparison.md).  The low-level adapter gives both
# names one kernel node; the path adapter invalidates the other names on a
# change.  FreeBSD makes the link at all only with the low-level adapter.
printf 'abcdef' > "$MNT/tmp/hl_x"
ln "$MNT/tmp/hl_x" "$MNT/tmp/hl_y" || { echo "  FAIL: ln"; exit 1; }
ls -l "$MNT/tmp/hl_y" >/dev/null        # stat it: its size is cached (stat -c is GNU's)
dd if=/dev/zero bs=70000 count=1 2>/dev/null >> "$MNT/tmp/hl_x"   # head -c is not in OpenBSD
if [ "$(wc -c < "$MNT/tmp/hl_y")" -eq 70006 ] &&
   [ "$(ls -l "$MNT/tmp/hl_y" | awk '{print $2}')" -eq 2 ]; then
    echo "  ok: a hard link sees the other name's write at once"
else
    echo "  FAIL: a hard link shows a stale size"; exit 1
fi
# The link count through the other names, at once: a third name in another
# directory, then one removed.
mkdir "$MNT/tmp/hl_d"
ln "$MNT/tmp/hl_x" "$MNT/tmp/hl_d/hl_z" || { echo "  FAIL: ln into another directory"; exit 1; }
ls -l "$MNT/tmp/hl_y" >/dev/null
rm -f "$MNT/tmp/hl_d/hl_z"
if [ "$(ls -l "$MNT/tmp/hl_y" | awk '{print $2}')" -eq 2 ] &&
   [ "$(ls -l "$MNT/tmp/hl_x" | awk '{print $2}')" -eq 2 ]; then
    echo "  ok: a hard link's count is right through every name at once"
else
    echo "  FAIL: a hard link shows a stale link count"; exit 1
fi
rmdir "$MNT/tmp/hl_d"
rm -f "$MNT/tmp/hl_x" "$MNT/tmp/hl_y"

fs_umount "$MNT"; sleep 1

echo "== truncate must not produce duplicate block references =="
./mount.filsys -v v7 -f "$COPY" "$MNT" >mount.log 2>&1 &
fs_wait "$MNT"
dd if=/dev/urandom of="$MNT/tmp/trunctest" bs=1024 count=64 2>/dev/null
for sz in 60000 30000 45000 1000 40000; do
    truncate_to "$MNT/tmp/trunctest" "$sz"
done
sync
fs_umount "$MNT"; sleep 1
if ./fsck.filsys -f -v 7 "$COPY" 2>&1 | grep -q 'dup=0'; then
    echo "  ok: no duplicate blocks after truncate"
else
    echo "  FAIL: duplicate blocks after truncate"; exit 1
fi

echo "== persistence across remount =="
./mount.filsys -v v7 -r -f "$COPY" "$MNT" >mount.log 2>&1 &
fs_wait "$MNT"
if [ "$(cat "$MNT/tmp/persist.txt")" = "persist me" ]; then
    echo "  ok: file survived remount"
else
    echo "  FAIL: persist.txt missing or wrong"; exit 1
fi
fs_umount "$MNT"; sleep 1

echo "== owners=disk and noperm =="
./mount.filsys -v v7 -f "$COPY" "$MNT" >mount.log 2>&1 &
fs_wait "$MNT"
echo "secret" > "$MNT/tmp/locked" && chmod 000 "$MNT/tmp/locked"
fs_umount "$MNT"; sleep 1
./mount.filsys -v v7 -r -o owners=disk -f "$COPY" "$MNT" >mount.log 2>&1 &
fs_wait "$MNT"
# /etc/init belongs to bin (3) on the V7 disk.  Not /etc/passwd: root's, and
# these tests run as root on some hosts.
owner=$(ls -ln "$MNT/etc/init" | awk '{print $3}')
if [ "$owner" = 3 ]; then
    echo "  ok: owners=disk shows the disk's owner ($owner)"
else
    echo "  FAIL: owners=disk shows $owner"; cat mount.log; exit 1
fi
fs_umount "$MNT"; sleep 1
./mount.filsys -v v7 -o noperm -f "$COPY" "$MNT" >mount.log 2>&1 &
fs_wait "$MNT"
if [ "$(cat "$MNT/tmp/locked")" = "secret" ] && ! (: > "$MNT/tmp/new") 2>/dev/null; then
    echo "  ok: noperm reads a mode-000 file and refuses writes"
else
    echo "  FAIL: noperm"; mount; cat mount.log; exit 1
fi
fs_umount "$MNT"; sleep 1

echo "== UFS times =="
# nanoseconds and a time before 1970, set through the mount and read back after
# another mount
rm -f times.img
dd if=/dev/zero of=times.img bs=512 count=0 seek=70000 2>/dev/null
./mkfs.filsys -v ufs2 times.img 70000 >mount.log 2>&1
./mount.filsys -v ufs2 -f times.img "$MNT" >mount.log 2>&1 &
fs_wait "$MNT"
touch "$MNT/t"
TZ=UTC0 touch -d "1960-05-05T05:05:05.123456789Z" "$MNT/t" 2>/dev/null ||
    TZ=UTC0 touch -t 196005050505.05 "$MNT/t"
set_as=$(TZ=UTC0 ls -l --time-style=full-iso "$MNT/t" 2>/dev/null || TZ=UTC0 ls -lT "$MNT/t" 2>/dev/null || TZ=UTC0 ls -l "$MNT/t")
fs_umount "$MNT"; sleep 1
./mount.filsys -v ufs2 -r -f times.img "$MNT" >mount.log 2>&1 &
fs_wait "$MNT"
read_back=$(TZ=UTC0 ls -l --time-style=full-iso "$MNT/t" 2>/dev/null || TZ=UTC0 ls -lT "$MNT/t" 2>/dev/null || TZ=UTC0 ls -l "$MNT/t")
if [ -n "$set_as" ] && [ "$set_as" = "$read_back" ] && echo "$read_back" | grep -q 1960; then
    echo "  ok: a time before 1970 and its fraction survive a remount"
else
    echo "  FAIL: set '$set_as', read back '$read_back'"; cat mount.log; exit 1
fi
fs_umount "$MNT"; sleep 1
rm -f times.img

rm -f ./ls-off
echo "PASS"
