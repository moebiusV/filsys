#!/bin/sh
# The judge for UFS2 check hashes: FreeBSD's fsck_ffs and kernel against
# volumes mkfs.filsys made and mount.filsys filled, and fsck.filsys against
# what FreeBSD then wrote.
#   freebsd-hash.sh make BUILDDIR DIR     here: volumes into DIR
#   freebsd-hash.sh guest                 in DIR, on FreeBSD, with sudo
#   freebsd-hash.sh check BUILDDIR DIR    here, after the guest
# Each step ends with JUDGE-OK, or JUDGE-FAILED and exit 1.
set -u
export LC_ALL=C               # sort must agree between the two systems
vols="b4096 b32768 b65536 mended"
bad=0
no() { echo "JUDGE-FAILED: $*"; bad=1; }
end() { [ $bad = 0 ] || exit 1; echo "JUDGE-OK $1"; exit 0; }

case $1 in
make)
    b=$(cd "$2" && pwd); d=$3; mkdir -p "$d/mnt"; cd "$d" || exit 1
    for v in $vols; do
        bs=${v#b}; [ $v = mended ] && bs=32768
        "$b/mkfs.filsys" -v ufs2 -T freebsd -B $bs $v.img 400000 || { no "mkfs $v"; continue; }
        "$b/mount.filsys" -v ufs2 $v.img mnt || { no "mount $v"; continue; }
        cp -R "$b"/tools "$b"/packaging "$b"/src mnt/ || no "cp $v"
        ln -s tools/judge mnt/link || no "link $v"
        mkdir mnt/many && ( cd mnt/many && i=0; while [ $i -lt 1500 ]; do : > f$i; i=$((i+1)); done ) || no "many $v"
        rm mnt/many/f1[0-4]* || no "rm $v"
        ( cd mnt && find . -type f -exec cksum {} + | sort -k3 ) > $v.sums
        fusermount3 -u mnt || no "umount $v"
        sleep 1
    done
    # three wrong hashes: superblock, group 0, the third inode; then mended
    python3 -I - mended.img <<'PY' || no "damage"
import struct, sys
f = open(sys.argv[1], 'r+b')
f.seek(65536); sb = f.read(1536)
g = lambda o: struct.unpack_from('<I', sb, o)[0]
for at in (65536 + 1304, g(12) * g(52) + 132, g(16) * g(52) + 2 * 256 + 244):
    f.seek(at); c = f.read(1)[0]; f.seek(at); f.write(bytes([c ^ 0x55]))
PY
    "$b/fsck.filsys" -f -y -v ufs2 mended.img > mended.fsck 2>&1
    n=$(grep -c "check hash wrong" mended.fsck)
    [ "$n" = 3 ] || no "fsck -y saw $n wrong hashes of 3"
    for v in $vols; do
        "$b/fsck.filsys" -f -n -v ufs2 $v.img > $v.fsck0 2>&1
        grep -q "errors=0" $v.fsck0 || { no "fsck.filsys $v"; cat $v.fsck0; }
    done
    rmdir mnt
    end make ;;
guest)
    uname -sr
    mkdir -p mnt
    for v in $vols; do
        echo "== $v"
        md=$(sudo mdconfig -f $v.img) || { no "mdconfig $v"; continue; }
        sudo fsck_ffs -f -n /dev/$md > $v.f1 2>&1 || no "fsck_ffs before $v"
        grep -E -i "hash|BAD|INCONSIST|SALVAGE|UNREF|MISSING|WRONG|[?] no" $v.f1 && no "fsck_ffs before $v complains"
        # the second group's copy of the superblock, in 512 byte sectors
        alt=$(sudo dumpfs /dev/$md | awk '/^fpg|[ \t]fpg/ {for(i=1;i<NF;i++) if($i=="fpg") f=$(i+1)} /^fsize|[ \t]fsize/ {for(i=1;i<NF;i++) if($i=="fsize") s=$(i+1)} /sblkno/ {for(i=1;i<NF;i++) if($i=="sblkno") k=$(i+1)} END {print (f+k)*s/512}')
        sudo fsck_ffs -f -n -b $alt /dev/$md > $v.fb 2>&1 || no "fsck_ffs -b $alt $v"
        grep -E -i "hash|cannot|BAD SUPER" $v.fb && no "fsck_ffs -b $alt $v complains"
        sudo mount /dev/$md mnt || { no "mount $v"; continue; }
        ( cd mnt && sudo find . -type f -exec cksum {} + | sort -k3 ) > $v.guest
        cmp $v.sums $v.guest || no "content $v"
        sudo mkdir mnt/bsd && sudo cp -R /usr/include/sys mnt/bsd/ || no "write $v"
        sudo rm -r mnt/many/f2* mnt/tools || no "remove $v"
        sudo mv mnt/packaging mnt/bsd/moved || no "rename $v"
        ( cd mnt && sudo find . -type f -exec cksum {} + | sort -k3 ) > $v.after
        sudo umount mnt || no "umount $v"
        sudo fsck_ffs -f -n /dev/$md > $v.f2 2>&1 || no "fsck_ffs after $v"
        grep -E -i "hash|BAD|INCONSIST|SALVAGE|UNREF|MISSING|WRONG|[?] no" $v.f2 && no "fsck_ffs after $v complains"
        sudo mdconfig -d -u $md || no "mdconfig -d $v"
    done
    dmesg | grep -i -E "check.?hash|ck.?hash|bad super|cylinder checksum" && no "the kernel complained"
    rmdir mnt
    end guest ;;
check)
    b=$(cd "$2" && pwd); cd "$3" || exit 1; mkdir -p mnt
    for v in $vols; do
        # FreeBSD must still be keeping the hashes, or fsck.filsys skips them
        set -- $(od -An -tu4 -j 66844 -N 8 $v.img)
        [ $(($1 & 7)) = 7 ] && [ $(($2 & 512)) = 512 ] || no "$v: no hashes kept (metackhash $1 flags $2)"
        echo "$v: fs_metackhash $1 fs_flags $2"
        "$b/fsck.filsys" -f -n -v ufs2 $v.img > $v.fsck1 2>&1
        grep -q "errors=0" $v.fsck1 || { no "fsck.filsys $v"; head -20 $v.fsck1; }
        grep -q "check hash" $v.fsck1 && no "hashes $v"
        "$b/mount.filsys" -v ufs2 $v.img mnt || { no "mount $v"; continue; }
        ( cd mnt && find . -type f -exec cksum {} + | sort -k3 ) > $v.back
        fusermount3 -u mnt || no "umount $v"
        sleep 1
        cmp $v.after $v.back || no "content $v"
        echo "$v: $(wc -l < $v.back) files; $(tail -3 $v.fsck1 | tr '\n' ' ')"
    done
    rmdir mnt
    end check ;;
*)  echo "usage: $0 make BUILDDIR DIR | guest | check BUILDDIR DIR"; exit 2 ;;
esac
