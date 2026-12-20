#!/bin/sh
# SPDX-License-Identifier: ISC
# Read UFS1 volumes that makefs(8), NetBSD's image maker, wrote: both byte
# orders and a range of block and fragment sizes; then the refusals, and
# damaged volumes, which must not crash the reader.
# MAKEFS=PATH names the program; without one the test is skipped (77).
makefs=${MAKEFS:-makefs}
command -v "$makefs" >/dev/null 2>&1 || { echo "no makefs: skipped"; exit 77; }
find --version >/dev/null 2>&1 || { echo "needs GNU tools: skipped"; exit 77; }
build=${builddir:-.}
work=$(mktemp -d) || exit 1
trap 'rm -rf "$work"' EXIT
fails=0
bad() { echo "FAIL: $*"; fails=$((fails + 1)); }

t=$work/tree
mkdir -p "$t/sub"
echo hello >"$t/f"
dd if=/dev/urandom of="$t/big" bs=1000 count=9000 2>/dev/null   # indirect blocks
dd if=/dev/urandom of="$t/tail" bs=1000 count=5 2>/dev/null     # fragments
dd if=/dev/null of="$t/sparse" bs=1000 seek=3000 2>/dev/null
ln -s f "$t/short"
ln -s "$(printf 'x%.0s' $(seq 1 100))" "$t/long"
ln "$t/f" "$t/sub/hard"
echo long >"$t/sub/$(printf 'n%.0s' $(seq 1 255))"
for i in $(seq 1 200); do : >"$t/sub/file$i"; done

for endian in le be; do
    for sizes in 4096:512 8192:1024 16384:2048 32768:4096 65536:8192; do
        what="$endian $sizes"
        img=$work/img
        rm -rf "$img" "$work/out"
        if ! "$makefs" -t ffs -B $endian -s 32m \
            -o version=1,bsize=${sizes%:*},fsize=${sizes#*:} \
            "$img" "$t" >"$work/log" 2>&1; then
            bad "$what: makefs: $(tail -3 "$work/log")"; continue
        fi
        "$build/findfs.filsys" "$img" | grep -q UFS1 || bad "$what: findfs"
        # -v is left out: the edition is found by looking
        "$build/extract.filsys" "$img" "$work/out" >"$work/log" 2>&1 ||
            bad "$what: extract: $(tail -3 "$work/log")"
        diff -r --no-dereference "$t" "$work/out" >"$work/log" 2>&1 ||
            bad "$what: $(head -5 "$work/log")"
    done
done

# the same volume through FUSE: names, types, modes, links, sizes, times
list() {
    (cd "$1" && find . -mindepth 1 ! -name lost+found -printf '%p %y %m %n %s %l %T@\n' |
        sed 's/\.[0-9]*$//' | awk '$2 == "d" { NF -= 3; print; next } { print }' | LC_ALL=C sort)
}
if [ -x "$build/mount.filsys" ] && [ -w /dev/fuse ]; then
    mkdir -p "$work/mnt"
    "$build/mount.filsys" -r -f "$img" "$work/mnt" >"$work/fuse.log" 2>&1 &
    pid=$!
    n=0
    while ! mountpoint -q "$work/mnt" && [ $n -lt 50 ]; do sleep 0.1; n=$((n + 1)); done
    if mountpoint -q "$work/mnt"; then
        list "$t" >"$work/want"
        list "$work/mnt" >"$work/got"
        diff "$work/want" "$work/got" >"$work/log" || bad "mounted listing: $(head -6 "$work/log")"
        cmp -s "$t/big" "$work/mnt/big" || bad "mounted read"
        [ "$(stat -c %b "$work/mnt/big")" -ge 17000 ] || bad "block count of a big file"
        touch "$work/mnt/new" 2>/dev/null && bad "a mounted volume took a write"
        fusermount3 -u "$work/mnt" 2>/dev/null || fusermount -u "$work/mnt"
        wait $pid
    else
        bad "mount: $(cat "$work/fuse.log")"
        kill $pid 2>/dev/null
    fi
fi

# nothing writes to the last volume
cp "$img" "$work/before"
"$build/fsck.filsys" -v ufs1 "$img" >"$work/log" 2>&1 && bad "fsck of UFS accepted"
"$build/fsck.filsys" -v ufs1 -y "$img" >"$work/log" 2>&1 && bad "fsck -y of UFS accepted"
"$build/mkfs.filsys" -v ufs1 "$img" 1000 >"$work/log" 2>&1 && bad "mkfs of UFS accepted"
cmp -s "$img" "$work/before" || bad "a refusal changed the volume"

# damaged volumes: any answer will do, but no crash and no hang
"$makefs" -t ffs -s 4m -o version=1,bsize=4096,fsize=512 "$work/good" "$t/sub" \
    >/dev/null 2>&1 || bad "makefs: small volume"
i=0
slow=0
while [ $i -lt 200 ]; do
    cp "$work/good" "$work/img"
    j=0
    while [ $j -lt 12 ]; do
        r=$(od -An -N4 -tu4 /dev/urandom | tr -d ' ')
        # the superblock, or the inodes and directories after it
        if [ $((j % 2)) -eq 0 ]; then at=$((8192 + r % 1376))
        else at=$((16384 + r % 262144)); fi
        dd if=/dev/urandom of="$work/img" bs=1 seek=$at count=1 \
            conv=notrunc 2>/dev/null
        j=$((j + 1))
    done
    rm -rf "$work/out"
    timeout 10 "$build/extract.filsys" -v ufs1 "$work/img" "$work/out" \
        >"$work/log" 2>&1
    rc=$?
    # A damaged size may truthfully ask for gigabytes of holes, which takes
    # as long as it takes; many timeouts would be a loop.
    if [ $rc -eq 124 ]; then
        slow=$((slow + 1))
    elif [ $rc -gt 124 ] || grep -q "Sanitizer\|runtime error" "$work/log"; then
        bad "damaged volume $i: status $rc: $(head -5 "$work/log")"
        break
    fi
    i=$((i + 1))
done

[ $slow -le 10 ] || bad "$slow of 200 damaged volumes timed out"

[ $fails -eq 0 ] || { echo "FAIL: $fails check(s)"; exit 1; }
echo PASS
