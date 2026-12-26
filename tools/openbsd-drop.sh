#! /bin/sh
# openbsd-drop.sh -- put the unixfs driver into an OpenBSD source tree, and
# optionally build and install it.
#
#     tools/openbsd-drop.sh [--build | --install] [--kernel BASE] SRC
#
# SRC is the top of an OpenBSD source tree (the directory holding sys/ and
# sbin/), /usr/src as a rule.  With no option this only copies:
#
#   src/openbsd/sys/unixfs        -> SRC/sys/unixfs
#   the engine (MANIFEST.kernel)  -> SRC/sys/unixfs/engine, with the manifest
#   src/openbsd/sbin/mount_unixfs -> SRC/sbin/mount_unixfs
#   src/openbsd/sbin/{fsck,newfs,disklabel}_unixfs
#                                 -> SRC/sbin, each with the filsys files
#                                    its Makefile names, and the parts of
#                                    compat/skalibs it uses
#
# and applies src/openbsd/registration.diff unless it is applied already.  Run
# it again after changing filsys: the copies are refreshed, the diff left alone.
#
# --build (on OpenBSD) then builds a kernel and the programs.  The kernel
# is BASE (GENERIC.MP; --kernel GENERIC for one processor), which has option
# UNIXFS after the diff, built under a name of its own, UNIXFS.MP (UNIXFS), so
# that the release's GENERIC.MP relink kit in /usr/share/relink/kernel, which
# syspatch(8) keeps, is left as it is: the kernel's make install puts its own
# kit beside it, and the boot-time relinking (KARL) uses that one.  The build
# goes where release(8) puts it (make obj: /usr/obj), so run it as root or as
# a member of wsrc and wobj.
#
# --install builds, then installs, as root: the kernel as /bsd (the old one
# kept as /obsd, as the kernel's own make install does), the programs
# with their manuals, and the two changed headers, sys/mount.h and
# sys/vnode.h, in /usr/include/sys.  Reboot to run the new kernel.
set -e
top=$(cd "$(dirname "$0")/.." && pwd)
usage() {
    echo "usage: openbsd-drop.sh [--build | --install] [--kernel BASE] SRC" >&2
    exit 1
}
die() {
    echo "openbsd-drop.sh: $*" >&2
    exit 1
}

build=0
install=0
base=GENERIC.MP
while [ $# -gt 0 ]; do
    case $1 in
    --build) build=1 ;;
    --install) build=1; install=1 ;;
    --kernel) [ $# -gt 1 ] || usage; base=$2; shift ;;
    --*) usage ;;
    *) break ;;
    esac
    shift
done
[ $# -eq 1 ] || usage
src=$(cd "$1" && pwd)
[ -d "$src/sys/kern" ] && [ -d "$src/sbin" ] || die "$src is not an OpenBSD source tree"
if [ $build = 1 ]; then
    [ "$(uname -s)" = OpenBSD ] || die "--build and --install run on OpenBSD"
    case $base in
    GENERIC|GENERIC.*) ;;
    *) die "--kernel: a GENERIC kernel (GENERIC, GENERIC.MP)" ;;
    esac
fi
if [ $install = 1 ]; then
    [ "$(id -u)" = 0 ] || die "--install runs as root (doas)"
fi

# Copy one file to a temporary name beside its destination, then rename it in.
put() {
    mkdir -p "$(dirname "$2")"
    cp "$1" "$2.drop$$"
    mv -f "$2.drop$$" "$2"
}
# Write standard input to a file the same way.
putstdin() {
    mkdir -p "$(dirname "$1")"
    cat > "$1.drop$$"
    mv -f "$1.drop$$" "$1"
}
# The words of the variable $1 in the Makefile $2 (continuation lines too).
mkvar() {
    awk -v v="$1" '
        !go && $0 ~ "^" v "[ \t]*=" { go = 1; sub("^" v "[ \t]*=", "") }
        go { c = sub(/\\$/, ""); printf "%s ", $0; if (!c) exit }
    ' "$2"
}

# ---- the copies -----------------------------------------------------------
for f in "$top"/src/openbsd/sys/unixfs/*; do
    put "$f" "$src/sys/unixfs/$(basename "$f")"
done
for f in MANIFEST.kernel $(grep -v '^#' "$top/MANIFEST.kernel"); do
    put "$top/$f" "$src/sys/unixfs/engine/$f"
done
programs="mount_unixfs fsck_unixfs newfs_unixfs disklabel_unixfs"
for d in $programs; do
    for f in "$top"/src/openbsd/sbin/$d/*; do
        put "$f" "$src/sbin/$d/$(basename "$f")"
    done
    mk=$top/src/openbsd/sbin/$d/Makefile
    # make looks here before it looks in the engine: a copy an older drop
    # left of what is now an engine file would be built in its place
    for f in ffs.c $(grep -v '^#' "$top/MANIFEST.kernel"); do
        rm -f "$src/sbin/$d/$f"
    done
    for f in $(mkvar FILSYS_SRCS "$mk") $(mkvar FILSYS_HDRS "$mk"); do
        put "$top/$f" "$src/sbin/$d/$f"
    done
    for f in $(mkvar SKALIBS_SRCS "$mk"); do
        put "$top/compat/skalibs/$f" "$src/sbin/$d/skalibs/$f"
        put "$top/compat/skalibs/COPYING" "$src/sbin/$d/skalibs/COPYING"
    done
    for f in $(mkvar SKALIBS_HDRS "$mk"); do
        put "$top/compat/skalibs/include/skalibs/$f" "$src/sbin/$d/include/skalibs/$f"
    done
done

diff=$top/src/openbsd/registration.diff
if patch -s -f -R --dry-run -p1 -d "$src" < "$diff" >/dev/null 2>&1; then
    echo "registration.diff: already applied"
elif patch -s -f --dry-run -p1 -d "$src" < "$diff" >/dev/null 2>&1; then
    patch -s -f -p1 -d "$src" < "$diff"
    echo "registration.diff: applied"
else
    die "registration.diff neither applies nor is applied (another version of it, or of OpenBSD?): put back the files it names and run this again"
fi
echo "unixfs dropped into $src"
[ $build = 1 ] || exit 0

# ---- the build --------------------------------------------------------------
m=$(machine)
conf=UNIXFS${base#GENERIC}
confdir=$src/sys/arch/$m/conf
[ -f "$confdir/$base" ] || die "no kernel $base for $m in $confdir"
putstdin "$confdir/$conf" <<EOF
#	$conf: $base (which has option UNIXFS) under a name of its own, so
#	that its relink kit does not replace the release's.  Written by
#	filsys's tools/openbsd-drop.sh.
include "arch/$m/conf/$base"
EOF
putstdin "$src/sys/arch/$m/compile/$conf/Makefile" <<'EOF'
.include "../Makefile.inc"
EOF
ncpu=$(sysctl -n hw.ncpuonline)
echo "building the $conf kernel"
(cd "$src/sys/arch/$m/compile/$conf" && make obj >/dev/null && make config && make -j"$ncpu")
for d in $programs; do
    echo "building $d"
    (cd "$src/sbin/$d" && make obj >/dev/null && make clean >/dev/null && make)
done
[ $install = 1 ] || {
    echo "built: install with --install (as root), then reboot"
    exit 0
}

# ---- the installation -----------------------------------------------------
(cd "$src/sys/arch/$m/compile/$conf" && make install)
for d in $programs; do
    (cd "$src/sbin/$d" && make install)
done
install -o root -g bin -m 444 "$src/sys/sys/mount.h" "$src/sys/sys/vnode.h" /usr/include/sys/
echo "installed the $conf kernel as /bsd (the old one is /obsd), the unixfs programs: reboot to run it"
