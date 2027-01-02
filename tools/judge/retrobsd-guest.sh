#!/bin/sh
# retrobsd-guest.sh: judge filsys's RetroBSD against RetroBSD itself, booted on
# an emulated PIC32 board by prebsd (https://github.com/moebiusV/prebsd).
#
#   sh tools/judge/retrobsd-guest.sh /path/to/prebsd
#
# Run from a built filsys tree.  filsys makes a volume in the spare partition of
# the SD card (sd0c), RetroBSD checks, mounts and changes it, and filsys checks
# and extracts what RetroBSD left.  PREBSD names the prebsd binary when it is not
# /path/to/prebsd/prebsd.
#
# SPDX-License-Identifier: ISC

dir=${1:?usage: retrobsd-guest.sh prebsd-directory}
top=$PWD
[ -x "$top/mkfs.filsys" ] || { echo "run from a built filsys tree" >&2; exit 2; }
dir=$(cd "$dir" && pwd) || exit 2
prebsd=${PREBSD:-$dir/prebsd}
[ -x "$prebsd" ] || { echo "no prebsd at $prebsd (build it, or set PREBSD)" >&2; exit 2; }
mkdir -p "$top/tmp" || exit 2
work=$(mktemp -d "$top/tmp/judge-retrobsd-guest.XXXXXX") || exit 2
export TMPDIR="$top/tmp"
fails=0
ok() {                                  # ok WHAT STATUS
    if [ "$2" -eq 0 ]; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi
}

# the kernel, the card and the emulator, as prebsd pins them
(cd "$dir" && "$prebsd" -f retrobsd) >"$work/fetch.log" 2>&1 ||
    { echo "prebsd cannot fetch retrobsd: $work/fetch.log" >&2; exit 2; }
cp "$dir/images/retrobsd-sdcard.img" "$work/card.img" || exit 2

# What filsys writes: nesting, a long name, a file through the double indirect
# block, a symlink and a directory of several blocks.
tree=$work/tree
mkdir -p "$tree/a/b/c" "$tree/many"
echo deep >"$tree/a/b/c/deep"
echo long >"$tree/a-name-of-many-more-than-fourteen-characters"
awk 'BEGIN { for (i = 0; i < 20000; i++) printf "line %06d of a big file\n", i }' >"$tree/big"
: >"$tree/empty"
ln -s a/b/c/deep "$tree/link"
i=100
while [ $i -lt 250 ]; do echo $i >"$tree/many/entry-number-$i"; i=$((i + 1)); done

vol=$work/vol.img
"$top/mkfs.filsys" -v retrobsd "$vol" 4000 >"$work/mkfs.log" 2>&1; ok "filsys makes a volume" $?
mkdir "$work/mnt"
if ! { [ -x "$top/mount.filsys" ] && "$top/mount.filsys" "$vol" "$work/mnt" >"$work/mount.log" 2>&1; }; then
    echo "skip: mount.filsys cannot mount here, so filsys cannot fill the volume ($work/mount.log)"
    exit 0
fi
cp -a "$tree/." "$work/mnt/"
fusermount3 -u "$work/mnt" 2>/dev/null || fusermount -u "$work/mnt" || umount "$work/mnt"
sleep 1                                 # the unmount returns before the flush
# sd0c starts at sector 208898
dd if="$vol" of="$work/card.img" bs=512 seek=208898 conv=notrunc status=none || exit 2

# prebsd's own manifest for the card, but on the copy
cat >"$work/card.ini" <<INI
: set console telnet=10030
exec "$dir/simh/bin/qemu-pic32" -machine pic32mx7-explorer16 -nographic -monitor none \\
    -serial vc -serial telnet:127.0.0.1:10030,server \\
    -kernel "$dir/images/retrobsd-unix.hex" -sd "$work/card.img"
INI
cat >"$work/card.json" <<JSON
{ "name": "retrobsd-judge", "ini": "$work/card.ini", "simh": "sh", "tty": "bsd" }
JSON

# Each step waits for a marker that its own echoed command does not contain.
# No step may hold a '>' or a '|': prebsd's sequence uses both.
steps='login: |root>Password:|># '
step=0
run() {                                 # run COMMAND...
    step=$((step + 1))
    steps="$steps|$*; echo ST''EP$step>STEP$step"
}
run "fsck -n /dev/sd0c"
run "mkdir /mnt; mount /dev/sd0c /mnt"
run "cd /mnt; cp big guest-big; cp -r a a-copy"
run "mkdir new; mv many/entry-number-101 new/moved; ln new/moved new/hard"
run "ln -s new/moved new/soft"
run "rm many/entry-number-100 many/entry-number-102 many/entry-number-104"
run "cp a-name-of-many-more-than-fourteen-characters new/a-name-the-guest-made-itself"
run "cd /; sync; umount /dev/sd0c"
run "fsck -n /dev/sd0c"
(cd "$dir" && "$prebsd" -t 300 -b "$steps" "$work/card.json") >"$work/console.log" 2>&1
ok "RetroBSD boots and runs every step" $?

# fsck's report is what lies between its command and that step's marker
fsck_says() {                           # fsck_says STEP
    tr -d '\r' <"$work/console.log" | sed -n '/^=== console ===/,$p' |
        sed -n "/fsck -n .*EP$1\$/,/^STEP$1/p" | sed '1d;$d'
}
for s in 1 $step; do
    fsck_says $s >"$work/fsck-$s.log"
    grep -q 'files.*used.*free' "$work/fsck-$s.log" &&
        ! grep -v -e '^$' -e '^\*\* ' -e '^File System:' -e 'files.*used.*free' "$work/fsck-$s.log" >"$work/fsck-$s.bad"
    case $s in
    1) ok "RetroBSD's fsck passes filsys's volume" $? ;;
    *) ok "RetroBSD's fsck passes it after the changes" $? ;;
    esac
done

# the same changes on the host
want=$work/want
cp -a "$tree" "$want"
(cd "$want" && cp big guest-big && cp -r a a-copy && mkdir new &&
 mv many/entry-number-101 new/moved && ln new/moved new/hard && ln -s new/moved new/soft &&
 rm many/entry-number-100 many/entry-number-102 many/entry-number-104 &&
 cp a-name-of-many-more-than-fourteen-characters new/a-name-the-guest-made-itself)

dd if="$work/card.img" of="$work/after.img" bs=512 skip=208898 count=8000 status=none
"$top/fsck.filsys" -n "$work/after.img" >"$work/fsck.log" 2>&1; ok "filsys checks what RetroBSD left" $?
"$top/extract.filsys" "$work/after.img" "$work/got" >"$work/extract.log" 2>&1 &&
    diff -r --no-dereference -x lost+found "$want" "$work/got" >"$work/diff.log" 2>&1
ok "filsys extracts what RetroBSD left" $?

echo "work in $work"
[ "$fails" -eq 0 ]
