#!/bin/sh
# SPDX-License-Identifier: ISC
# Make, read, write, damage, check and repair UFS volumes, in both byte
# orders and a range of block sizes: mkfs.filsys's own, and those makefs(8),
# NetBSD's image maker, writes.  Then damaged volumes, which must not crash
# anything.  MAKEFS=PATH names the program; without one the parts that need it
# are left out.
makefs=${MAKEFS:-makefs}
command -v "$makefs" >/dev/null 2>&1 || makefs=
[ "$(uname -s)" = Linux ] && find --version >/dev/null 2>&1 ||
    { echo "needs Linux and GNU tools: skipped"; exit 77; }
build=${builddir:-.}
work=$(mktemp -d) || exit 1
trap 'rm -rf "$work"' EXIT
fails=0
bad() { echo "FAIL: $*"; fails=$((fails + 1)); }
skip() { echo "skip $*"; }
# Unmount $work/mnt.  Another process may hold it for a moment (on a loaded
# machine it was "busy"), and waiting on a server still mounted never ends.
unmount() {
    n=0
    until fusermount3 -u "$work/mnt" 2>"$work/umount.log" ||
          fusermount -u "$work/mnt" 2>>"$work/umount.log"; do
        n=$((n + 1))
        if [ $n -ge 50 ]; then
            bad "cannot unmount: $(cat "$work/umount.log")"
            fusermount3 -u -z "$work/mnt" || fusermount -u -z "$work/mnt"
            return
        fi
        sleep 0.2
    done
}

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

if [ -z "$makefs" ]; then
    skip "UFS1 and UFS2 volumes made by makefs: no makefs (MAKEFS=PATH)"
fi
if [ -n "$makefs" ]; then
for version in 1 2; do
for endian in le be; do
    for sizes in 4096:512 8192:1024 16384:2048 32768:4096 65536:8192; do
        what="ufs$version $endian $sizes"
        img=$work/img
        rm -rf "$img" "$work/out"
        if ! "$makefs" -t ffs -B $endian -s 32m \
            -o version=$version,bsize=${sizes%:*},fsize=${sizes#*:} \
            "$img" "$t" >"$work/log" 2>&1; then
            bad "$what: makefs: $(tail -3 "$work/log")"; continue
        fi
        "$build/findfs.filsys" "$img" | grep -q UFS$version || bad "$what: findfs"
        # -v is left out: the edition is found by looking
        "$build/extract.filsys" "$img" "$work/out" >"$work/log" 2>&1 ||
            bad "$what: extract: $(tail -3 "$work/log")"
        diff -r --no-dereference "$t" "$work/out" >"$work/log" 2>&1 ||
            bad "$what: $(head -5 "$work/log")"
        "$build/fsck.filsys" -n "$img" >"$work/log" 2>&1 ||
            bad "$what: fsck: $(tail -3 "$work/log")"
    done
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
        unmount
        wait $pid
    else
        bad "mount: $(cat "$work/fuse.log")"
        kill $pid 2>/dev/null
    fi
fi
fi

# Writing: one set of changes made to a plain directory and to a mounted
# volume, which must then agree, before and after a remount.  With KEEP=DIR
# the written volumes are left there for a BSD fsck to judge.
changes() {
    d=$1
    # fragment tails: grow a file a little at a time through every size
    touch "$d/grow"
    for n in 1 100 500 700 1500 3000 5000 9000 20000 70000; do
        head -c $n "$work/rand" >>"$d/grow"
    done
    for n in 0 1 511 512 513 4095 4096 4097 8191 8193 98303 98305 300000; do
        head -c $n "$work/rand" >"$d/s$n"
    done
    head -c 5000000 "$work/rand" >"$d/huge"                  # indirect blocks
    printf abc | dd of="$d/s98305" bs=1 seek=100 conv=notrunc 2>/dev/null
    printf abc | dd of="$d/s513" bs=1 seek=2000 conv=notrunc 2>/dev/null
    printf abc | dd of="$d/holes" bs=1 seek=200000 conv=notrunc 2>/dev/null
    printf abc | dd of="$d/holes" bs=1 seek=40000 conv=notrunc 2>/dev/null
    truncate -s 3 "$d/s300000"
    truncate -s 100000 "$d/s511"
    truncate -s 6000 "$d/huge"
    truncate -s 0 "$d/s4096"
    truncate -s 10000 "$d/s8193"
    truncate -s 70000 "$d/s8193"
    mkdir "$d/dir" "$d/dir/inner"
    i=0
    while [ $i -lt 300 ]; do
        echo "$i" >"$d/dir/$i-$(printf 'e%.0s' $(seq 1 $((i % 60 + 1))))"
        i=$((i + 1))
    done
    rm "$d"/dir/1?-*                  # holes in directory chunks
    for i in $(seq 1 20); do touch "$d/dir/again$i"; done
    ln "$d/grow" "$d/dir/hard"
    ln -s grow "$d/shortlink"
    ln -s "$(printf 'y%.0s' $(seq 1 200))" "$d/longlink"
    mv "$d/s1" "$d/dir/inner/moved"
    mv "$d/dir/inner" "$d/inner2"
    mv "$d/s512" "$d/s513"
    mkdir "$d/gone" && echo x >"$d/gone/x" && rm -r "$d/gone"
    chmod 600 "$d/grow"
    rm "$d/s4095" "$d/shortlink"
    ln -s huge "$d/shortlink"
}
listw() {
    (cd "$1" && find . -mindepth 1 ! -name lost+found ! -path "./lost+found/*" -printf '%p %y %m %n %s %l\n' |
        awk '$2 == "d" { NF -= 2; print; next } { print }' | LC_ALL=C sort)
}
mounted() {   # mounted IMAGE [OPTION]: on $work/mnt, $pid its server
    "$build/mount.filsys" $2 -f "$1" "$work/mnt" >"$work/fuse.log" 2>&1 &
    pid=$!
    n=0
    while ! mountpoint -q "$work/mnt" && [ $n -lt 50 ]; do sleep 0.1; n=$((n + 1)); done
    mountpoint -q "$work/mnt" && return 0
    bad "mount: $(cat "$work/fuse.log")"
    kill $pid 2>/dev/null
    return 1
}
unmounted() {
    unmount
    wait $pid || bad "mount.filsys: status $?: $(head -5 "$work/fuse.log")"
    ! grep -q "Sanitizer\|runtime error" "$work/fuse.log" ||
        bad "mount.filsys: $(head -8 "$work/fuse.log")"
}
agree() {
    listw "$1" >"$work/want"
    listw "$work/mnt" >"$work/got"
    diff "$work/want" "$work/got" >"$work/log" || { bad "$2: listing: $(head -6 "$work/log")"; return; }
    diff -r --no-dereference -x lost+found "$1" "$work/mnt" >"$work/log" 2>&1 ||
        bad "$2: contents: $(head -5 "$work/log")"
}
# Checking: a volume filsys wrote is clean; each kind of damage to the maps,
# the counts and the clean flag is reported, repaired and then gone.
fsck() {   # fsck IMAGE OPTION...
    f=$1; shift
    timeout 120 "$build/fsck.filsys" -v ufs1 "$@" "$f" >"$work/fsck.log" 2>&1
    rc=$?
    [ $rc -le 2 ] && ! grep -q "Sanitizer\|runtime error" "$work/fsck.log" ||
        bad "fsck $*: status $rc: $(head -8 "$work/fsck.log")"
    return $rc
}
u32() {    # u32 IMAGE OFFSET, in the volume's byte order
    od -An -tu4 --endian=$order -j "$2" -N4 "$1" | tr -d ' '
}
smash() {  # smash OFFSET COUNT: random bytes into $work/bad
    head -c "$2" /dev/urandom |
        dd of="$work/bad" bs=1 seek="$1" conv=notrunc 2>/dev/null
}
put32() {  # put32 IMAGE OFFSET VALUE, in the byte order of $order
    b0=$(($3 & 255)) b1=$(($3 >> 8 & 255)) b2=$(($3 >> 16 & 255)) b3=$(($3 >> 24 & 255))
    [ $order = little ] || set -- "$1" "$2" $b3 $b2 $b1 $b0
    [ $order = big ] || set -- "$1" "$2" $b0 $b1 $b2 $b3
    printf "$(printf '\\%03o\\%03o\\%03o\\%03o' "$3" "$4" "$5" "$6")" |
        dd of="$1" bs=1 seek="$2" conv=notrunc 2>/dev/null
}
# Turn a new volume into 4.2BSD's form: four cylinders to a group and four
# tracks to a cylinder, so that the rotational tables have something to say.
# The group headers are wiped and built again by fsck.
make42() {  # make42 IMAGE
    order=little
    [ "$(u32 "$1" 9564)" = 72020 ] || order=big
    fsize=$(u32 "$1" 8244) ncg=$(u32 "$1" 8236) fpg=$(u32 "$1" 8380)
    sblk=$(u32 "$1" 8200) cblk=$(u32 "$1" 8204)
    spc=$((fpg * (fsize / 512) / 4))
    g=0
    while [ $g -lt $ncg ]; do
        for sb in 8192 $(((g * fpg + sblk) * fsize)); do
            put32 "$1" $((sb + 132)) $((spc / 4)); put32 "$1" $((sb + 136)) 1
            put32 "$1" $((sb + 168)) $((spc / 4)); put32 "$1" $((sb + 172)) $spc
            put32 "$1" $((sb + 176)) $((ncg * 4)); put32 "$1" $((sb + 180)) 4
            put32 "$1" $((sb + 1356)) 4294967295; put32 "$1" $((sb + 1360)) 8
            printf '\000' | dd of="$1" bs=1 seek=$((sb + 211)) conv=notrunc 2>/dev/null
        done
        dd if=/dev/zero of="$1" bs=$fsize seek=$((g * fpg + cblk)) count=1 \
            conv=notrunc 2>/dev/null
        g=$((g + 1))
    done
}
damage_and_repair() {   # damage_and_repair IMAGE WHAT
    fsck "$1" -f ||
        { bad "$2: not clean: $(head -8 "$work/fsck.log")"; return; }
    order=little
    [ "$(u32 "$1" 9564)" = 72020 ] || order=big
    fsize=$(u32 "$1" 8244) ncg=$(u32 "$1" 8236)
    cg=$(($(u32 "$1" 8204) * fsize))
    cs=$(($(u32 "$1" 8344) * fsize))
    ino=$(($(u32 "$1" 8208) * fsize))
    iused=$((cg + $(u32 "$1" $((cg + 92)))))
    free=$((cg + $(u32 "$1" $((cg + 96)))))
    clu=$((cg + $(u32 "$1" $((cg + 108)))))
    header=$((cg + 4)) tables=
    if [ "$(u32 "$1" 9548)" = 4294967295 ]; then    # 4.2BSD's fixed places
        iused=$((cg + 724)) free=$((cg + 984)) clu=$cg header=$((cg + 980))
        tables=tables:$((cg + 84)):64
    fi
    # the totals are in the 64-bit fields where the superblock keeps them
    if [ $(($(od -An -tu1 -j $((8192 + 211)) -N1 "$1") & 128)) -ne 0 ]; then
        tot=$((8192 + 1008)):32
    else
        tot=$((8192 + 192)):16
    fi
    for kind in totals:$tot summary:$cs:16 counts:$((cg + 24)):16 \
                runs:$((cg + 52)):32 inodes:$iused:16 free:$free:64 \
                clusters:$clu:8 header:$header:4 blocks:$((ino + 360)):4 $tables; do
        at=${kind#*:}
        if [ "${kind%%:*}" = clusters ] && [ "$clu" -le "$cg" ]; then
            skip "$2: damage to clusters: the volume has no cluster summary"
            continue
        fi
        cp "$1" "$work/bad"
        smash "${at%:*}" "${at#*:}"
        fsck "$work/bad" -f && bad "$2: damage to ${kind%%:*} not seen"
        fsck "$work/bad" -f -y
        fsck "$work/bad" -f ||
            bad "$2: damage to ${kind%%:*} left: $(head -8 "$work/fsck.log")"
    done
    # the superblock gone: checked from the first group's copy, and put back
    copy=$(($(u32 "$1" 8200) * fsize / 512))
    cp "$1" "$work/bad"
    dd if=/dev/zero of="$work/bad" bs=512 seek=16 count=3 conv=notrunc 2>/dev/null
    fsck "$work/bad" -f && bad "$2: a wiped superblock not seen"
    fsck "$work/bad" -b $copy -y
    fsck "$work/bad" -f ||
        bad "$2: not clean after -b $copy: $(head -8 "$work/fsck.log")"
    # all of the maps at once, and the files are still what they were
    cp "$1" "$work/bad"
    smash "${tot%:*}" "${tot#*:}"; smash $cs 16; smash $iused 16; smash $free 256
    fsck "$work/bad" -s
    fsck "$work/bad" -f ||
        bad "$2: salvage left: $(head -8 "$work/fsck.log")"
    rm -rf "$work/out"
    "$build/extract.filsys" "$work/bad" "$work/out" >"$work/log" 2>&1 &&
        diff -r --no-dereference -x lost+found "$work/mirror" "$work/out" \
            >"$work/log" 2>&1 ||
        bad "$2: files changed by repair: $(head -5 "$work/log")"
}
crash() {   # crash IMAGE WHAT: the server dies while writing
    cp "$1" "$work/bad"
    mounted "$work/bad" || return
    (
        i=0
        while head -c 30000 "$work/rand" >"$work/mnt/c$i" 2>/dev/null; do
            mkdir "$work/mnt/d$i" && mv "$work/mnt/c$i" "$work/mnt/d$i/f" &&
                rm -r "$work/mnt/d$((i / 2))"
            i=$((i + 1))
        done
    ) >/dev/null 2>&1 &
    writer=$!
    sleep "0.$(($(od -An -N1 -tu1 /dev/urandom) % 8 + 1))"
    kill -9 $pid
    wait $pid 2>/dev/null
    kill $writer 2>/dev/null
    wait $writer 2>/dev/null
    fusermount3 -u -z "$work/mnt" 2>/dev/null || fusermount -u -z "$work/mnt"
    "$build/mount.filsys" -f "$work/bad" "$work/mnt" >"$work/log" 2>&1 &&
        bad "$2: a crashed volume mounted for writing"
    fsck "$work/bad" -f -y
    fsck "$work/bad" -f ||
        { bad "$2: after a crash: $(head -8 "$work/fsck.log")"; return; }
    [ -z "$KEEP" ] || cp "$work/bad" "$KEEP/crash-$name.img"
    mounted "$work/bad" && unmounted
}
if [ -x "$build/mount.filsys" ] && [ -w /dev/fuse ]; then
    mkdir -p "$work/mnt" "$work/empty"
    head -c 6000000 /dev/urandom >"$work/rand"
    # VOLUMES="FILE ..." writes to copies of those (BSD newfs's own, say)
    for spec in ${VOLUMES:-$(for e in le be ${makefs:+made-le made-be}; do
        for z in 4096:512 8192:1024 16384:2048 32768:4096 65536:8192; do
            echo "$e:$z"; done; done
        echo old-le:8192:1024 old-be:16384:2048)}; do
            what="write $spec"
            img=$work/w.img
            rm -rf "$img" "$work/mirror"
            mkdir "$work/mirror"
            if [ -f "$spec" ]; then
                cp "$spec" "$img"
                name=$(basename "$spec" .img)
                # what is on it already must still be there afterwards
                rmdir "$work/mirror"
                "$build/extract.filsys" "$img" "$work/mirror" >"$work/log" 2>&1 ||
                    { bad "$what: extract: $(tail -3 "$work/log")"; continue; }
            else
                endian=${spec%%:*} sizes=${spec#*:}
                name=$endian-${sizes%:*}
                case $endian in
                le | old-le) a=x86 ;;
                be | old-be) a=sparc ;;
                esac
                case $endian in
                made-*)
                    "$makefs" -t ffs -B ${endian#made-} -s 24m -f 2000 \
                        -o version=1,bsize=${sizes%:*},fsize=${sizes#*:} \
                        "$img" "$work/empty" >"$work/log" 2>&1 ||
                        { bad "$what: makefs"; continue; } ;;
                *)
                    "$build/mkfs.filsys" -v ufs1 -a $a -B ${sizes%:*} \
                        "$img" 49152 >"$work/log" 2>&1 ||
                        { bad "$what: mkfs: $(tail -3 "$work/log")"; continue; }
                    case $endian in
                    old-*)
                        make42 "$img"
                        fsck "$img" -s ;;
                    esac
                    fsck "$img" -f ||
                        bad "$what: new: $(head -8 "$work/fsck.log")" ;;
                esac
            fi
            mounted "$img" || continue
            chmod 755 "$work/mirror"
            changes "$work/mirror" 2>"$work/err1"
            changes "$work/mnt" 2>"$work/err2" || :
            [ -s "$work/err2" ] && bad "$what: $(head -3 "$work/err2")"
            agree "$work/mirror" "$what"
            # fill the volume, then give it all back
            free=$(stat -f -c %f "$work/mnt")
            dd if=/dev/zero of="$work/mnt/fill" bs=65536 2>/dev/null &&
                bad "$what: the volume never filled"
            rm "$work/mnt/fill" || bad "$what: deleting from a full volume"
            [ "$(stat -f -c %f "$work/mnt")" = "$free" ] ||
                bad "$what: free blocks $(stat -f -c %f "$work/mnt") after filling, $free before"
            # Short files share blocks as fragments.  With no whole block
            # free, growing one must fail and leave its neighbours alone.
            for d in "$work/mirror" "$work/mnt"; do
                for i in $(seq 1 24); do
                    head -c 700 "$work/rand" >"$d/short$i"
                done
            done
            # (a write that does not fit is undone whole, so finish in small ones)
            mkdir "$work/mnt/tiny"
            many=$(($(stat -f -c %d "$work/mnt") - 40))   # free inodes
            [ $many -le 1200 ] || many=1200
            for i in $(seq 1 $many); do true >"$work/mnt/tiny/$i"; done
            dd if=/dev/zero of="$work/mnt/fill" bs=65536 2>/dev/null
            # then every last fragment, with tiny files in a directory
            # made big enough beforehand
            for i in $(seq 1 $many); do
                head -c 500 "$work/rand" 2>/dev/null >"$work/mnt/tiny/$i" || break
            done 2>/dev/null
            for i in $(seq 1 2 23); do
                if head -c 70000 "$work/rand" 2>/dev/null >>"$work/mnt/short$i"; then
                    bad "$what: a full volume took more"
                fi 2>/dev/null
                cp "$work/mnt/short$i" "$work/mirror/short$i"
                [ "$(stat -c %s "$work/mnt/short$i")" -eq 700 ] ||
                    head -c 700 "$work/rand" | cmp -s -n 700 - "$work/mnt/short$i" ||
                    bad "$what: short$i after a failed append"
            done
            rm -r "$work/mnt/fill" "$work/mnt/tiny" ||
                bad "$what: deleting from a full volume"
            for d in "$work/mirror" "$work/mnt"; do
                for i in $(seq 1 24); do
                    head -c 3000 "$work/rand" >"$d/after$i"
                done
            done
            agree "$work/mirror" "$what, after filling"
            unmounted
            if mounted "$img" -r; then
                agree "$work/mirror" "$what, remounted"
                unmounted
            fi
            [ -z "$KEEP" ] || cp "$img" "$KEEP/$name.img"
            damage_and_repair "$img" "$what"
            crash "$img" "$what"
    done
    img=$work/img
else
    skip "the same volume through FUSE: no mount.filsys, or no /dev/fuse"
    skip "writing through FUSE: no mount.filsys, or no /dev/fuse"
fi

# what mkfs refuses, it does not write
for args in "100" "-B 1000 20000" "-B 131072 20000"; do
    rm -f "$work/no.img"
    "$build/mkfs.filsys" -v ufs1 $(echo "$args" | sed "s,[0-9]*$,,") \
        "$work/no.img" "${args##* }" >"$work/log" 2>&1 && bad "mkfs $args accepted"
done

[ -n "$makefs" ] || {
    skip "damaged small volumes: no makefs"
    [ $fails -eq 0 ] || { echo "FAIL: $fails check(s)"; exit 1; }
    echo PASS
    exit 0
}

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
    if [ $((i % 4)) -eq 1 ]; then
        cp "$work/img" "$work/bad"
        for opt in -f -y; do
            timeout 20 "$build/fsck.filsys" -v ufs1 $opt "$work/bad" \
                >"$work/log" 2>&1
            rc=$?
            if [ $rc -gt 2 ] && [ $rc -ne 124 ] ||
               grep -q "Sanitizer\|runtime error" "$work/log"; then
                bad "damaged volume $i fsck $opt: status $rc: $(head -5 "$work/log")"
            fi
        done
    fi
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
    # and every fourth one is written to
    if [ $((i % 4)) -eq 0 ] && [ -x "$build/mount.filsys" ] && [ -w /dev/fuse ]; then
        "$build/mount.filsys" -v ufs1 -f "$work/img" "$work/mnt" >"$work/log" 2>&1 &
        pid=$!
        n=0
        while ! mountpoint -q "$work/mnt" && kill -0 $pid 2>/dev/null && [ $n -lt 200 ]; do
            sleep 0.05; n=$((n + 1))
        done
        # A server that is neither mounted nor gone would be waited for
        # forever: a slow one is stopped, and one that mounts is unmounted.
        if ! mountpoint -q "$work/mnt"; then
            kill $pid 2>/dev/null
        else
            (
                cd "$work/mnt" || exit
                head -c 70000 "$work/rand" >new
                head -c 900 "$work/rand" >>new
                mkdir d && echo x >d/x
                for f in file1 file2 file3; do head -c 3000 "$work/rand" >>$f; done
                rm -f file4 file5 new
                mv file6 d/y
                rm -r d
            ) >/dev/null 2>&1
            fusermount3 -u "$work/mnt" 2>/dev/null || fusermount -u "$work/mnt" ||
                { bad "damaged volume $i: cannot unmount"; kill $pid; }
        fi
        wait $pid
        rc=$?
        ! mountpoint -q "$work/mnt" ||
            { fusermount3 -u -z "$work/mnt"; bad "damaged volume $i: left mounted"; }
        if [ $rc -gt 124 ] || grep -q "Sanitizer\|runtime error" "$work/log"; then
            bad "damaged volume $i written: status $rc: $(head -5 "$work/log")"
            break
        fi
    fi
    i=$((i + 1))
done

[ $slow -le 10 ] || bad "$slow of 200 damaged volumes timed out"

# damaged inodes and directories: clean after repair, and where nothing had to
# be given up, the files as they were
if [ -x "$build/mount.filsys" ] && [ -w /dev/fuse ]; then
    dmg=$work/dmg
    builddir=$build sh "$(dirname "$0")/judge/damage.sh" "$dmg" >"$work/log" 2>&1 ||
        bad "damage.sh: $(tail -5 "$work/log")"
    "$build/extract.filsys" "$dmg/good.img" "$dmg/good" >/dev/null 2>&1 ||
        bad "damage: extract"
    for img in "$dmg"/fixed-*.img; do
        kind=${img##*/fixed-} kind=${kind%.img}
        "$build/fsck.filsys" -f -n "$img" >"$work/log" 2>&1 ||
            bad "damaged $kind: not repaired: $(head -6 "$work/log")"
        case $kind in
        blocks|dirnlink|dotdot|nlink)
            "$build/extract.filsys" "$img" "$dmg/$kind" >"$work/log" 2>&1 &&
                diff -r -x lost+found "$dmg/good" "$dmg/$kind" >"$work/log" 2>&1 ||
                bad "damaged $kind: files changed: $(head -5 "$work/log")" ;;
        esac
    done
fi

[ $fails -eq 0 ] || { echo "FAIL: $fails check(s)"; exit 1; }
echo PASS
