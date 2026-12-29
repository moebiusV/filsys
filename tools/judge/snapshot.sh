#!/bin/sh
# SPDX-License-Identifier: ISC
# snapshot.sh OUT [IMAGE-OR-DIR...]: record what this build says of every image
# (findfs -V, fsck -n) and writes into new volumes and disk labels (their
# checksums).  Run it before and after a change that should change nothing and
# compare the two OUT directories with diff -r.  The tools are taken from
# ${builddir:-.}; images are only read.  Linux (preloads fixclock.c).
build=$(cd "${builddir:-.}" && pwd) || exit 1
src=$(cd "$(dirname "$0")" && pwd) || exit 1
[ $# -ge 1 ] || { echo "usage: snapshot.sh OUT [IMAGE-OR-DIR...]" >&2; exit 2; }
mkdir -p "$1/img" "$1/new" || exit 1
out=$(cd "$1" && pwd)
shift
vol=$out.vol
rm -rf "$vol" && mkdir -p "$vol" || exit 1
${CC:-cc} -shared -fPIC -O2 -o "$vol/fixclock.so" "$src/fixclock.c" || exit 1

say() {   # say COMMAND...: the command, what it printed and how it ended
    echo "\$ $*"
    tool=$1; shift
    timeout 600 "$build/$tool" "$@" 2>&1
    echo "exit $?"
}
look() {  # look DIR NAME REPORT
    (cd "$1" || exit 1
     say findfs.filsys -V "$2"
     say fsck.filsys -n "$2") >"$3"
}
for a in "$@"; do
    if [ -d "$a" ]; then find "$a" -type f ! -name '*.pdf' ! -name 'README*'
    else echo "$a"; fi
done | LC_ALL=C sort | while IFS= read -r f; do
    look "$(dirname "$f")" "./$(basename "$f")" "$out/img/$(echo "$f" | tr '/ ' '__')"
done

write() {  # write TOOL ARGS...: with the clock and the random number fixed
    (cd "$vol" && LD_PRELOAD=$vol/fixclock.so say "$@")
}
made() {   # made NAME: its checksum, and what the tools say of it
    (cd "$vol" && [ -f "$1.img" ] && sha256sum "$1.img") >>"$out/new/$1"
    look "$vol" "$1.img" "$vol/look"
    cat "$vol/look" >>"$out/new/$1"
}
for e in pdp7 v1 v6 v7 v8 v9 v10 vax32 coherent xenix bsd41 ufs1 ufs2 bsd29 \
         bsd211 sysiii sysvr2 sysvr4; do
    case $e in
    pdp7) n= ;;       # its size is fixed by the drive
    v1) n=4000 ;;
    *) n=8000 ;;
    esac
    write mkfs.filsys -v $e $e.img $n >"$out/new/$e"
    made $e
done
for s in openbsd netbsd freebsd freebsd22 freebsd45 nextstep; do
    write mkfs.filsys -v ufs1 -T $s ufs1-$s.img 8000 >"$out/new/ufs1-$s"
    made ufs1-$s
done
head -c 446 /dev/zero | tr '\0' B >"$vol/boot"
for k in unixpc 3b2 smi bsd211 next vtoc solaris freebsd dragonfly openbsd \
         netbsd bsd mbr; do
    img=label-$k.img geom= s0=0:2048:16000 s1=1:18048:8000 fs=0
    case $k in
    3b2|smi) geom="-g 80/16/64" s0=0:2048:16384 s1=1:18432:8192 ;;
    unixpc) geom="-g 80/16/64" s0=0:64:16320 s1=1:16384:65536 fs=1 ;;
    vtoc) s0=0:63:81857 s1=1:2048:16000 fs=1 ;;
    mbr) s0=1:2048:16000 s1=2:18048:8000 fs=1 ;;
    esac
    truncate -s 40M "$vol/$img"
    {
        write disklabel.filsys -t $k $geom -s $s0 -s $s1 $img
        write mkfs.filsys -v v7 -S $fs $img
        write disklabel.filsys $img
        write disklabel.filsys -t $k $geom -b boot -s $s0 -s $s1 $img
        write disklabel.filsys $img
    } >"$out/new/label-$k"
    made label-$k
done
rm -rf "$vol"
