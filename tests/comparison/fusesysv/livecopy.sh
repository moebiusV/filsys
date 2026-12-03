#!/bin/bash
# livecopy.sh - what is on the image while it is still mounted?  Runs a few
# writes through each program, then (without unmounting) copies the image
# file, as a crash or a kill -9 of the daemon would leave it, and checks the
# copy with fsck.filsys -n.  Then unmounts and checks the image itself.
#
# Usage: livecopy.sh RAWIMAGE WORKDIR
# Environment: FILSYS, FSV, CMP, MNT.
set -u
raw=$1 W=$2
mkdir -p "$W" "$MNT/a" "$MNT/b"
. "$CMP/umwait.sh"
for p in filsys fsv; do
    for mode in nosync fsync; do
        img=$W/live-$p-$mode.img
        cp "$raw" "$img"
        if [ $p = filsys ]; then m=$MNT/a; "$FILSYS/mount.filsys" "$img" "$m"
        else m=$MNT/b; "$FSV" --fs "$img" "$m"; sleep 0.3; fi
        mkdir "$m/live"
        for i in $(seq 1 20); do head -c 20000 /dev/zero > "$m/live/f$i"; done
        if [ $mode = fsync ]; then
            for i in $(seq 1 20); do python3 -I -c 'import os,sys; fd=os.open(sys.argv[1], os.O_RDONLY); os.fsync(fd)' "$m/live/f$i"; done
            sync -f "$m/live/f1"
        fi
        sleep 1
        cp "$img" "$img.snap"
        um "$m"
        echo "$p $mode: while mounted: $("$FILSYS/fsck.filsys" -n "$img.snap" | grep -v '^/' | grep -v 'dump\|signature\|restored\|Rebuild' | tr '\n' ' ')"
        echo "$p $mode: after unmount: $("$FILSYS/fsck.filsys" -n "$img" | tail -1)"
    done
done
