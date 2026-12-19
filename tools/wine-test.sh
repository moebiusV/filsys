#!/bin/sh
# Check the Windows programs against the native ones, on the same images.
#   tools/wine-test.sh WINDIR NATIVEDIR [V7IMAGE]
# WINDIR holds the .exe programs (run through $WINE, default wine), NATIVEDIR
# the programs built for this machine.  Wine cannot load WinFsp's kernel
# driver, so nothing is mounted here (test.ps1 does that, on Windows).
set -u
[ $# -ge 2 ] || { echo "usage: $0 WINDIR NATIVEDIR [V7IMAGE]" >&2; exit 2; }
W=$(cd "$1" && pwd)
N=$(cd "$2" && pwd)
IMG=${3:+$(cd "$(dirname "$3")" && pwd)/$(basename "$3")}
WINE=${WINE-wine}
T=$(mktemp -d) || exit 1
trap 'rm -rf "$T"' EXIT
cd "$T" || exit 1
fails=0
ok()   { echo "  ok: $1"; }
bad()  { echo "FAIL: $1"; fails=$((fails + 1)); sed 's/^/    /' log | head -8; }
try()  { what=$1; shift; if "$@" >log 2>&1; then ok "$what"; else bad "$what"; fi; }
win()  { p=$1; shift; $WINE "$W/$p.exe" "$@"; }

for v in v1 v6 v7 v8 v9 v10 vax32 coherent xenix bsd29 bsd211 sysiii sysvr2 sysvr4; do
    rm -f w.img n.img
    if ! "$N/mkfs.filsys" -v "$v" n.img 2000 >log 2>&1; then
        echo "  skip: $v: not made natively either"
        continue
    fi
    try "$v: Windows mkfs" win mkfs.filsys -v "$v" w.img 2000
    try "$v: native fsck of the Windows image" "$N/fsck.filsys" -n -v "$v" w.img
    try "$v: Windows fsck of the native image" win fsck.filsys -n -v "$v" n.img
    try "$v: the two images are one size" test "$(wc -c < w.img)" = "$(wc -c < n.img)"
done

if [ -n "$IMG" ]; then
    cp "$IMG" v7.img
    try "extract: Windows, a V7 system disk" win extract.filsys -v v7 v7.img wx
    try "extract: native" "$N/extract.filsys" -v v7 v7.img nx
    try "extract: the same files and bytes" diff -r --no-dereference -q wx nx
    try "findfs: the same answer" sh -c "'$N/findfs.filsys' v7.img > n.txt; $WINE '$W/findfs.filsys.exe' v7.img | tr -d '\\r' > w.txt; diff n.txt w.txt"
fi

dd if=/dev/zero of=d.img bs=512 count=8192 2>/dev/null
try "disklabel: Windows writes a table" win disklabel.filsys -t mbr -a 1 -s 1:2048:4096:0x63 d.img
try "disklabel: native reads the same" sh -c "'$N/disklabel.filsys' d.img | grep -q 2048"

echo "$fails failure(s)"
[ $fails -eq 0 ]
