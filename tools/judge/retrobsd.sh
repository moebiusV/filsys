#!/bin/sh
# retrobsd.sh: judge filsys's RetroBSD against RetroBSD's own tools/fsutil,
# which is built here from a checkout of https://github.com/RetroBSD/retrobsd.
#
#   sh tools/judge/retrobsd.sh /path/to/retrobsd
#
# Run from a built filsys tree.  Both directions: volumes fsutil makes are
# checked and extracted by filsys; volumes filsys makes and writes are checked
# and extracted by fsutil.  The writing goes through mount.filsys, and is
# skipped, saying why, where that cannot mount.
#
# SPDX-License-Identifier: ISC

src=${1:?usage: retrobsd.sh retrobsd-checkout}
top=$PWD
[ -x "$top/mkfs.filsys" ] || { echo "run from a built filsys tree" >&2; exit 2; }
mkdir -p "$top/tmp" || exit 2
work=$(mktemp -d "$top/tmp/judge-retrobsd.XXXXXX") || exit 2
export TMPDIR="$top/tmp"
fails=0
ok() {                                  # ok WHAT STATUS
    if [ "$2" -eq 0 ]; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi
}

mkdir "$work/fsutil" && cp "$src"/tools/fsutil/*.c "$src"/tools/fsutil/*.h \
    "$src"/tools/fsutil/Makefile "$work/fsutil/" &&
    make -C "$work/fsutil" >"$work/build.log" 2>&1 ||
    { echo "cannot build fsutil: $work/build.log" >&2; exit 2; }
fsutil=$work/fsutil/fsutil

# The tree: nesting, long names, a file through the double indirect block, a
# symlink and a directory of several blocks.
tree=$work/tree
mkdir -p "$tree/a/b/c" "$tree/many"
echo deep >"$tree/a/b/c/deep"
echo long >"$tree/a-name-of-many-more-than-fourteen-characters"
awk 'BEGIN { for (i = 0; i < 20000; i++) printf "line %06d of a big file\n", i }' >"$tree/big"
: >"$tree/empty"
ln -s a/b/c/deep "$tree/link"
i=100
while [ $i -lt 250 ]; do echo $i >"$tree/many/entry-number-$i"; i=$((i + 1)); done

# What fsutil's check says besides its phases and totals.
complaints() {
    "$fsutil" --check "$@" >"$work/check.log" 2>&1
    grep -q 'files .* blocks .* free' "$work/check.log" || echo "no totals"
    grep -v -e '^\*\* Phase' -e 'files .* blocks .* free' "$work/check.log"
}
same() {                                # same WANT GOT
    diff -r --no-dereference -x lost+found "$1" "$2" >"$work/diff.log" 2>&1
}
fs_extract() {                          # fs_extract DIR fsutil-arguments...
    d=$1; shift
    mkdir "$d" && (cd "$d" && "$fsutil" --extract "$@" >"$work/extract.log" 2>&1)
}

# fsutil makes, filsys reads
img=$work/theirs.img
"$fsutil" --new --size=8192 "$img" "$tree" >"$work/new.log" 2>&1
[ -z "$(complaints "$img")" ]; ok "fsutil's own volume passes its check" $?
"$top/fsck.filsys" -n "$img" >"$work/fsck.log" 2>&1; ok "filsys detects and checks it" $?
"$top/extract.filsys" "$img" "$work/x1" >"$work/x1.log" 2>&1 && same "$tree" "$work/x1"
ok "filsys extracts it as it was" $?

# the same, in partition 1 of a partitioned disk
disk=$work/disk.img
"$fsutil" --repartition=fs=8m:swap=1m "$disk" >"$work/part.log" 2>&1
truncate -s 10M "$disk"
"$fsutil" --new --partition=1 "$disk" "$tree" >>"$work/part.log" 2>&1
"$top/fsck.filsys" -n -S 1 "$disk" >"$work/fsck-p.log" 2>&1; ok "filsys checks a partition of fsutil's" $?
"$top/extract.filsys" -S 1 "$disk" "$work/x2" >"$work/x2.log" 2>&1 && same "$tree" "$work/x2"
ok "filsys extracts the partition as it was" $?

# filsys makes, fsutil reads
img=$work/ours.img
"$top/mkfs.filsys" -v retrobsd "$img" 8192 >"$work/mkfs.log" 2>&1; ok "filsys makes a volume" $?
[ -z "$(complaints "$img")" ]; ok "fsutil finds nothing wrong with it" $?
# the free list of an empty volume: the superblock's entries and each chain
# block's, as far as their counts go
"$fsutil" --new --size=8192 "$work/empty-theirs.img" >"$work/empty.log" 2>&1
word() { od -An -tu4 -j "$2" -N 4 "$1" | tr -d ' '; }
same_list() {                           # same_list OURS THEIRS
    at=16
    while :; do
        n=$(word "$1" $at)
        cmp -s -n $((4 + 4 * n)) -i $at "$1" "$2" || return 1
        next=$(word "$1" $((at + 4)))
        [ "$next" -ne 0 ] || return 0
        at=$((next * 1024))
    done
}
same_list "$img" "$work/empty-theirs.img"; ok "the free list is laid out as fsutil lays it" $?

# filsys writes, on its own volume and on fsutil's
mkdir "$work/mnt"
for v in ours theirs; do
    img=$work/$v.img
    want=$work/want-$v
    if ! { [ -x "$top/mount.filsys" ] &&
           "$top/mount.filsys" "$img" "$work/mnt" >"$work/mount-$v.log" 2>&1; }; then
        echo "skip writing ($v): mount.filsys cannot mount here ($work/mount-$v.log)"
        continue
    fi
    cp -a "$tree" "$want"
    [ $v = ours ] && cp -a "$tree/." "$work/mnt/"
    for d in "$want" "$work/mnt"; do
        (cd "$d" &&
         i=100 && while [ $i -lt 250 ]; do rm "many/entry-number-$i"; i=$((i + 2)); done &&
         mv many/entry-number-101 a/moved && mv a/b a/renamed-directory &&
         mkdir -p new/er && cp big new/er/big-again && ln new/er/big-again new/hard &&
         : >big && echo short >big)
    done
    same "$want" "$work/mnt"; ok "the mounted volume matches ($v)" $?
    fusermount3 -u "$work/mnt" 2>/dev/null || fusermount -u "$work/mnt" || umount "$work/mnt"
    # the unmount returns before the server has flushed and gone
    sleep 1
    c=$(complaints "$img")
    [ -z "$c" ]; ok "fsutil finds nothing wrong after writing ($v)" $?
    [ -z "$c" ] || printf '%s\n' "$c" | head -10
    fs_extract "$work/y-$v" "$img" && same "$want" "$work/y-$v"
    ok "fsutil extracts what filsys wrote ($v)" $?
done

# Past 64 MB.  fsutil's own check reads indirect blocks as 16-bit numbers
# (docs/original-bugs.md, OB-19), so a copy with that corrected is the judge,
# and fsutil's extract, which reads 32 bits, is used as it is.
mkdir "$work/fsu32" && cp "$work"/fsutil/*.c "$work"/fsutil/*.h "$work"/fsutil/Makefile "$work/fsu32/" &&
    sed -i 's/i < BSDFS_BSIZE; i+=2)/i < BSDFS_BSIZE; i+=4)/
            s/nb = data \[i+1\] << 8 | data \[i\];/nb = (unsigned) data[i+3] << 24 | data[i+2] << 16 | data[i+1] << 8 | data[i];/' \
        "$work/fsu32/check.c" &&
    make -C "$work/fsu32" >"$work/build32.log" 2>&1 ||
    { echo "cannot build the corrected fsutil: $work/build32.log" >&2; exit 2; }
img=$work/large.img
"$top/mkfs.filsys" -v retrobsd "$img" 100000 >"$work/mkfs-large.log" 2>&1
if [ -x "$top/mount.filsys" ] && "$top/mount.filsys" "$img" "$work/mnt" >"$work/mount-large.log" 2>&1; then
    # 66 MB first, so that what follows lies past block 65535
    cp -a "$tree" "$work/want-large"
    dd if=/dev/urandom of="$work/want-large/0-filler" bs=1M count=66 status=none
    cp "$work/want-large/0-filler" "$work/mnt/"
    cp -a "$tree/." "$work/mnt/"
    fusermount3 -u "$work/mnt" 2>/dev/null || fusermount -u "$work/mnt" || umount "$work/mnt"
    sleep 1
    stock=$fsutil
    fsutil=$work/fsu32/fsutil
    [ -z "$(complaints "$img")" ]; ok "corrected fsutil finds nothing wrong past block 65535" $?
    fsutil=$stock
    # it reports sound blocks as bad, or crashes on them
    [ -n "$(complaints "$img")" ]; ok "the stock check still has OB-19" $?
    fs_extract "$work/y-large" "$img" && same "$work/want-large" "$work/y-large"
    ok "fsutil extracts the large volume as written" $?
else
    echo "skip past block 65535: mount.filsys cannot mount here ($work/mount-large.log)"
fi

echo "work in $work"
[ "$fails" -eq 0 ]
