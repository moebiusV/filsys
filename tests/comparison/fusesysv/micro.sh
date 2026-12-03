#!/bin/bash
# micro.sh - one write operation per fresh image, through each program,
# each result checked with fsck.filsys -n.  Isolates which operation leaves
# a filesystem inconsistent.
#
# Usage: micro.sh RAWIMAGE WORKDIR [CASE...]
# Environment: FILSYS, FSV, MNT (as for readcmp.sh).
# Prints, per case and program: the command's status and fsck's summary
# line, with fsck's complaint lines when it found errors.
set -u
raw=$1 W=$2; shift 2
mkdir -p "$W" "$MNT/a" "$MNT/b"
. "$CMP/umwait.sh"

declare -A C
C[dir-over-nonempty]='mkdir a; mkdir -p b/x; mv -T a b'
C[dir-over-empty]='mkdir -p a/s; mkdir b; mv -T a b'
C[dir-move-down]='mkdir -p a/s; mkdir c; mv a c/'
C[dir-rename]='mkdir -p a/s; mv a b'
C[file-over-file]='echo 1 > a; echo 2 > b; mv a b'
C[many]='mkdir m; for i in $(seq 1 100); do : > m/n$i; done; for i in $(seq 1 2 100); do rm m/n$i; done; for i in $(seq 1 30); do : > m/k$i; done; rm -r m'
C[create-unlink]=': > a; rm a'
C[mkdir-rmdir]='mkdir a; rmdir a'
C[mkfifo]='mkfifo p'
C[symlink]='ln -s target s'
C[trunc]='head -c 300000 /dev/zero | tr "\0" x > f; truncate -s 5000 f; truncate -s 400000 f; truncate -s 0 f'
C[link-unlink]='echo x > a; ln a b; rm a; rm b'
C[big]='head -c 3145728 /dev/zero | tr "\0" y > f; rm f'
C[name15]='touch abcdefghijklmno'

cases=("$@")
[ ${#cases[@]} -eq 0 ] && cases=(dir-over-nonempty dir-over-empty dir-move-down dir-rename file-over-file many create-unlink mkdir-rmdir mkfifo symlink trunc link-unlink big name15)
for c in "${cases[@]}"; do
    for p in filsys fsv; do
        img=$W/$c.$p.img
        cp "$raw" "$img"
        if [ $p = filsys ]; then m=$MNT/a; "$FILSYS/mount.filsys" "$img" "$m" || continue
        else m=$MNT/b; "$FSV" --fs "$img" "$m" || continue; sleep 0.3; fi
        out=$(cd "$m" && bash -c "${C[$c]}" 2>&1); rc=$?
        um "$m"
        f=$("$FILSYS/fsck.filsys" -n "$img" 2>&1 | tail -n +2)
        printf '%-18s %-7s rc=%d %s\n' "$c" "$p" $rc "$(echo "$f" | tail -1)"
        [ -n "$out" ] && echo "      output: $(echo "$out" | tr '\n' ' ' | cut -c1-150)"
        echo "$f" | head -n -1 | sed 's/^/      fsck: /'
    done
done
