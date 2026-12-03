#!/bin/bash
# ops.sh - the write operation set run through a FUSE mount of a raw
# System V (UNIX PC) filesystem image.  Each step prints "name: ok" or
# "name: FAIL <message>", plus any value it checks, so that two programs'
# logs can be diffed.
#
# Usage: ops.sh MOUNTPOINT DATADIR
#   DATADIR holds the input files made by mkdata.py (same bytes for every
#   program).  All work happens under MOUNTPOINT/t.
set -u
M=$1 D=$2
T=$M/t
step() {   # name command...
    local name=$1; shift
    local out
    if out=$("$@" 2>&1); then echo "$name: ok${out:+ [$out]}"
    else echo "$name: FAIL $(echo "$out" | sed -e "s|$M|MNT|g" | tail -1)"; fi
}
sizeof() { stat -c %s "$1" 2>&1 | sed -e "s|$M|MNT|g"; }
same() { cmp -s "$1" "$2" && echo same || echo DIFFERENT; }

step mkdir-t mkdir "$T"
step touch-empty touch "$T/empty"
# Boundaries: 5120/5121 and 136192 (the V7 512-byte-block limits named in
# the brief), 10240/10241 (10 direct 1 KiB blocks), 272384/272385 (the end
# of single-indirect), 1 MiB and 3 MiB (double indirect).
for n in 1 511 512 1023 1024 5120 5121 10240 10241 136192 272384 272385 1048576 3145728; do
    step "write-$n" cp "$D/r$n" "$T/f$n"
    echo "  size-$n: $(sizeof "$T/f$n") $(same "$D/r$n" "$T/f$n")"
done
# Overwrite in the middle and append past the end.
step overwrite-mid dd if="$D/r1024" of="$T/f272385" bs=1 seek=100000 conv=notrunc status=none
step append dd if="$D/r1024" of="$T/f10240" bs=1024 seek=10 conv=notrunc status=none
echo "  size-append: $(sizeof "$T/f10240")"
# Write far past the end (a hole).
step write-hole dd if="$D/r1024" of="$T/hole" bs=1024 seek=300 status=none
echo "  size-hole: $(sizeof "$T/hole")"
# Truncate down, up, to zero.
step trunc-down truncate -s 5000 "$T/f272385"
echo "  size-trunc-down: $(sizeof "$T/f272385")"
step trunc-up truncate -s 300000 "$T/f5120"
echo "  size-trunc-up: $(sizeof "$T/f5120")"
echo "  trunc-up-tail-zero: $(tail -c 294880 "$T/f5120" | tr -d '\0' | wc -c)"
step trunc-zero truncate -s 0 "$T/f3145728"
echo "  size-trunc-zero: $(sizeof "$T/f3145728")"
# Rename.
step rename-simple mv "$T/f1" "$T/g1"
step rename-over cp "$D/r511" "$T/x" && step rename-over-mv mv -T "$T/x" "$T/f512"
echo "  rename-over-result: $(same "$D/r511" "$T/f512")"
step mkdir-d1 mkdir -p "$T/d1/sub"
step put-in-d1 cp "$D/r1024" "$T/d1/sub/file"
step rename-dir mv -T "$T/d1" "$T/d2"
step mkdir-d3 mkdir "$T/d3"
step move-dir-down mv "$T/d2" "$T/d3/"
echo "  dotdot-after-move: $(stat -c %i "$T/d3/d2/.." 2>&1) vs d3 $(stat -c %i "$T/d3" 2>&1)"
echo "  nlink-d3: $(stat -c %h "$T/d3") nlink-t: $(stat -c %h "$T")"
step mkdir-e mkdir "$T/e"
step rename-dir-over-empty mv -T "$T/d3/d2" "$T/e"
step mkdir-ne mkdir -p "$T/ne/x"
step rename-dir-over-nonempty mv -T "$T/e" "$T/ne"
step rename-into-own-child mv -T "$T/ne" "$T/ne/x/y"
step rename-file-over-dir mv -T "$T/g1" "$T/ne"
step rename-dir-over-file mv -T "$T/ne" "$T/g1"
# rmdir.
step rmdir-nonempty rmdir "$T/ne"
step rmdir-empty rmdir "$T/ne/x"
step rmdir-dot rmdir "$T/ne/."
# Links.
step link ln "$T/f5121" "$T/hl"
echo "  nlink-after-link: $(stat -c %h "$T/f5121")"
step unlink-orig rm "$T/f5121"
echo "  link-survives: $(same "$D/r5121" "$T/hl") nlink $(stat -c %h "$T/hl")"
step link-dir ln "$T/e" "$T/elink"
step unlink rm "$T/f1023"
step unlink-missing rm "$T/nosuch"
# Symbolic link, fifo, device.
step symlink ln -s f1024 "$T/sl"
echo "  readlink: $(readlink "$T/sl" 2>&1 | sed -e "s|$M|MNT|g")"
step mkfifo mkfifo "$T/fifo"
echo "  fifo-type: $(stat -c %F "$T/fifo" 2>&1 | sed -e "s|$M|MNT|g")"
# Modes and times.
step chmod-4755 chmod 4755 "$T/f1024"
echo "  mode: $(stat -c %a "$T/f1024")"
step chmod-0 chmod 0 "$T/f511"
echo "  mode0: $(stat -c %a "$T/f511")"
step utime touch -m -d "1987-04-20 12:00:00 UTC" "$T/f511"
echo "  mtime: $(stat -c %Y "$T/f511")"
step utime-2040 touch -m -d "2040-01-01 00:00:00 UTC" "$T/f512"
echo "  mtime-2040: $(stat -c %Y "$T/f512")"
# Names.
step name14 touch "$T/abcdefghijklmn"
step name15 touch "$T/abcdefghijklmno"
echo "  names: $(ls "$T" | grep -c '^abcdefghijklmn')"
# Many entries in one directory: past one 1 KiB block (64 entries), then
# remove half and add again (slot reuse).
step mkdir-many mkdir "$T/many"
step create-100 bash -c 'for i in $(seq 1 100); do : > "'"$T"'/many/n$i" || exit 1; done'
step remove-50 bash -c 'for i in $(seq 1 2 100); do rm "'"$T"'/many/n$i" || exit 1; done'
step create-30 bash -c 'for i in $(seq 1 30); do : > "'"$T"'/many/m$i" || exit 1; done'
echo "  many-count: $(ls "$T/many" | wc -l) dir-size: $(sizeof "$T/many")"
step rm-many rm -r "$T/many"
# Space accounting.
echo "  statfs: $(stat -f -c '%b %f %c %d' "$M")"
sync
