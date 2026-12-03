# umwait.sh - source this: um MOUNTPOINT unmounts a FUSE mount and waits for
# its daemon to exit.  fusermount -u returns when the kernel has detached the
# mount; the daemon may still be flushing (filsys writes its superblock in
# its destroy handler), so a checker run at once can read a half-written
# image, and a new copy written over the same file can be overwritten by
# the old daemon's last writes.  Every script here waits.
um() {
    local m=$1 pids p i
    pids=$(pgrep -f -- " $m\$")
    fusermount3 -u "$m" 2>/dev/null || fusermount -u "$m" 2>/dev/null
    for p in $pids; do
        for i in $(seq 1 300); do kill -0 "$p" 2>/dev/null || break; sleep 0.1; done
        kill -0 "$p" 2>/dev/null && echo "um: daemon $p for $m still running" >&2
    done
    return 0
}
