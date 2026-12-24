#!/bin/sh
# SPDX-License-Identifier: ISC
# 43bsd-guest.sh: in OpenBSD 5.4, whose kernel mounts the old-inode (newfs -O 0) form: for each *.img here
# mount it, check what filsys wrote is there, write more, unmount, mount read-only and read it all, unmount.
# Exit status 0 and a last line JUDGE-OK only if every image showed every mark of success.
# (5.4's fsck_ffs refuses these volumes, so the kernel's own mount is the only judge on this side.)
PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH; export PATH
mkdir -p mnt
dd if=/dev/urandom of=data bs=1024 count=900 2>/dev/null
bad=0 seen=0
for img in *.img; do
    r="$img:"
    seen=$((seen+1))
    vnconfig vnd0 $img || { echo "$img: VNCONFIG-FAILED"; bad=1; continue; }
    if mount -t ffs /dev/vnd0c mnt 2>f3; then
        r="$r mounted"
        # what filsys wrote (wr.c): /w with e0..e149 (the even ones below 60 removed), s0..s29, big, sl, sub/moved
        [ -d mnt/w ] && r="$r w-seen" || r="$r NO-W"
        [ -f mnt/w/big ] && r="$r big=$(ls -l mnt/w/big | awk '{print $5}')"
        [ -f mnt/w/sub/moved ] && r="$r moved-ok"
        [ "$(readlink mnt/w/sl)" = s3 ] && r="$r symlink-ok" || r="$r SYMLINK-BAD($(readlink mnt/w/sl))"
        n=$(ls mnt/w | wc -l); r="$r w-entries=$n"
        # the kernel writes
        mkdir mnt/k; cp data mnt/k/data; ln -s k/data mnt/ksym; ln -s /nonexistent-target-longer-than-sixty-bytes-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx mnt/klong
        i=0; while [ $i -lt 60 ]; do true >mnt/k/f$i; i=$((i+1)); done
        cmp data mnt/k/data || r="$r CMP-FAILED"
        rm mnt/k/f1 mnt/k/f3; mv mnt/k/f5 mnt/k/g5
        cp mnt/w/big mnt/k/bigcopy && cmp mnt/w/big mnt/k/bigcopy || r="$r BIGCOPY-FAILED"
        ls -laiR mnt > $img.ls; df -i mnt >> $img.ls
        umount mnt && r="$r wrote+umount" || r="$r UMOUNT-FAILED"
    else r="$r MOUNT-FAILED $(cat f3)"; fi
    if mount -r -t ffs /dev/vnd0c mnt 2>f4; then
        cmp data mnt/k/data || r="$r RECMP-FAILED"
        # every file is read and every link's target (tar cannot: its names stop at 100 characters)
        rd=ok
        find mnt -type f -print >$img.files || rd=bad
        find mnt -type l -print >$img.links || rd=bad
        while IFS= read -r f; do cat "$f" >/dev/null || rd=bad; done <$img.files
        while IFS= read -r f; do readlink "$f" >/dev/null || rd=bad; done <$img.links
        nf=$(($(wc -l <$img.files))) nl=$(($(wc -l <$img.links)))
        echo $nf >$img.nfiles
        [ $rd = ok ] && [ $nf -gt 200 ] && [ $nl -ge 3 ] && r="$r reread-ok files=$nf links=$nl" || r="$r REREAD-FAILED files=$nf links=$nl"
        umount mnt
    else r="$r REMOUNT-FAILED $(cat f4)"; fi
    vnconfig -u vnd0
    echo "$r"
    case $r in
    *FAIL*|*BAD*|*NO-W*) bad=1 ;;
    *w-seen\ big=3000000\ moved-ok\ symlink-ok*wrote+umount\ reread-ok*) ;;
    *) bad=1 ;;
    esac
done
uname -sr
[ $seen -gt 0 ] && [ $bad = 0 ] || { echo "JUDGE-FAILED"; exit 1; }
echo JUDGE-OK
