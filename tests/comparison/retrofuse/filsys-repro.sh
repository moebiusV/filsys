#!/bin/sh
# filsys-repro.sh FILSYS BIN WORK [V7IMAGE]
# Reproducers for the filsys defects found by the retro-fuse comparison.
#   FILSYS   a built filsys tree (mkfs.filsys, fsck.filsys, mount.filsys)
#   BIN      the directory build.sh filled (rfdrv-*, fsdrv)
#   WORK     a scratch directory (created)
#   V7IMAGE  a real V7 disk whose superblock totals are stale (for R2),
#            e.g. prebsd's images/v7-rp06.disk; R2 is skipped without it
# Each reproducer prints what it ran and the decisive output.
FT=$1 BIN=$2 W=$3 V7=$4
mkdir -p "$W"; cd "$W" || exit 1
fsck() { "$FT/fsck.filsys" -v "$@"; }
run() { printf "$2" > s.s; "$BIN/fsdrv" "$1" run "$3" s.s $4 $5; }

echo "== R1: a crash while appending through an existing indirect block leaves a block free and in use"
for ed in v6 v7 bsd29 bsd211; do
  case $ed in v6) pre=5000 n=8000;; v7) pre=6000 n=8000;; *) pre=6000 n=4000;; esac
  rm -f m.img; "$FT/mkfs.filsys" -v $ed m.img $n >/dev/null 2>&1
  run $ed "create /f 644\nwrite /f 0 $pre 1\n" m.img >/dev/null
  printf "write /f $pre 2500 1\n" > app.s
  cp m.img c.img; W=$("$BIN/fsdrv" $ed run c.img app.s | sed -n 's/.*writes=\([0-9]*\).*/\1/p')
  bad=
  for k in $(seq 0 "$W"); do
    cp m.img k.img; "$BIN/fsdrv" $ed run k.img app.s 3 $k >/dev/null
    d=$(fsck $ed -n k.img | grep "^used blocks" | sed 's/.*dup=\([0-9]*\).*/\1/')
    [ "$d" != 0 ] && bad="$bad $k"
  done
  echo "$ed: append after $pre bytes, $W writes; prefixes with dup>0:${bad:- none}"
done
cp m.img k.img; "$BIN/fsdrv" bsd211 run k.img app.s 3 6 >/dev/null
echo "bsd211, prefix 6:"; fsck bsd211 -n k.img
run bsd211 "create /g 644\nwrite /g 0 3000 7\n" k.img >/dev/null
echo "then one more file written without fsck -s:"; fsck bsd211 -n k.img | grep -v '^k.img'

echo "== R2: statfs reports V7's stale s_tfree/s_tinode"
if [ -n "$V7" ]; then
  dd if="$V7" of=v7.img bs=512 count=5000 status=none; mkdir -p mnt
  fsck v7 -n v7.img | grep -E 'superblock|used blocks'
  "$FT/mount.filsys" -v v7 -r v7.img mnt && stat -f -c 'statfs: blocks=%b bfree=%f files=%c ffree=%d' mnt
  fusermount3 -u mnt
fi

echo "== R3: fsck passes a directory cycle cut off from the root"
rm -f r.img; "$BIN/rfdrv-v7" mkfs r.img 8000 0 >/dev/null
printf 'mkdir /d 755\nmkdir /d/s 755\nrename /d /d/s/t\n' > c.s
"$BIN/rfdrv-v7" run r.img c.s | grep '^op 3'
echo "fsck -n:"; fsck v7 -n -f r.img | grep -v 'in superblock'
run v7 "" r.img | sed -n '/^dump/,$p'

echo "== R4: fsck passes two entries of the same name in one directory"
rm -f m7.img; "$FT/mkfs.filsys" -v v7 m7.img 8000 >/dev/null 2>&1
run v7 "create /a 644\ncreate /b 644\nlink /a /b\n" m7.img | grep -E '^op 3|^/'
fsck v7 -n m7.img

echo "== R5: library path calls that corrupt the volume (the kernel stops them before FUSE)"
for t in 'rename into a file:create /a 644\ncreate /f 644\nrename /a /f/b\n' \
         'rmdir of /d/.:mkdir /d 755\nrmdir /d/.\n' \
         'rename of /d/.:mkdir /d 755\nrename /d/. /e\n' \
         'truncate a directory:mkdir /d 755\ncreate /d/x 644\ntrunc /d 0\n' \
         'write into a directory:mkdir /d 755\nwrite /d 0 100 1\n' \
         'rename a missing name to itself:rename /nx /nx\n'; do
  name=${t%%:*}; body=${t#*:}
  rm -f m7.img; "$FT/mkfs.filsys" -v v7 m7.img 8000 >/dev/null 2>&1
  echo "-- $name"; run v7 "$body" m7.img | grep '^op' | tail -1
  fsck v7 -n m7.img | grep -v '^m7.img:$'
done

echo "== R6: through the FUSE mount, a hard link shows stale nlink and size for up to a second"
rm -f m7.img; "$FT/mkfs.filsys" -v v7 m7.img 8000 >/dev/null 2>&1; mkdir -p mnt
"$FT/mount.filsys" -v v7 m7.img mnt
( cd mnt && touch a && ln a b && ln a c && rm b && stat -c '%n nlink=%h' a c &&
  echo hello > x && ln x y && stat -c 'y size=%s' y && head -c 70000 /dev/zero >> x &&
  stat -c 'y size right after writing x: %s' y && printf 'bytes read through y: ' && cat y | wc -c &&
  sleep 1.5 && stat -c 'after 1.5 s: %n nlink=%h size=%s' a c y )
fusermount3 -u mnt

echo "== R7: link counts written after the entries they count (crash prefixes)"
for t in 'link:create /a 644|link /a /b' 'mkdir:mkdir /p 755|mkdir /p/q 755' \
         'rename dir:mkdir /p 755|mkdir /q 755|mkdir /p/d 755|rename /p/d /q/d'; do
  name=${t%%:*}; body=${t#*:}
  pre=$(echo "$body" | tr '|' '\n' | sed '$d'); op=$(echo "$body" | tr '|' '\n' | tail -1)
  rm -f m7.img; "$FT/mkfs.filsys" -v v7 m7.img 8000 >/dev/null 2>&1
  printf '%s\n' "$pre" > pre.s; "$BIN/fsdrv" v7 run m7.img pre.s >/dev/null
  printf '%s\n' "$op" > op.s; cp m7.img c.img
  W=$("$BIN/fsdrv" v7 run c.img op.s | sed -n 's/.*writes=\([0-9]*\).*/\1/p'); out=
  for k in $(seq 0 "$W"); do
    cp m7.img k.img; "$BIN/fsdrv" v7 run k.img op.s 3 $k >/dev/null
    m=$(fsck v7 -n k.img | grep -E 'entries=[0-9]+ link=' | tr '\n' ' ')
    [ -n "$m" ] && out="$out k=$k[$m]"
  done
  echo "$name ($op), $W writes:${out:- none}"
done
