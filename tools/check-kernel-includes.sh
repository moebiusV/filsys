#!/bin/sh
# check-kernel-includes.sh - the engine (MANIFEST.kernel) as the kernels see it.
# First, system headers come from filsys_sys.h alone.  Then it is compiled
# against real kernel headers: the Linux driver when there is a build tree for
# them (LINUX_KBUILD, or the running kernel's), the engine as OpenBSD compiles
# it when OPENBSD_SYS names a sys directory.  With neither, the check is
# reported as skipped (77), not passed.
# SPDX-License-Identifier: ISC
top=${srcdir:-.}
bad=0
for f in $(grep -v '^#' "$top/MANIFEST.kernel"); do
    [ "$f" = filsys_sys.h ] && continue
    # the installed header: its includes are skipped after filsys_sys.h
    [ "$f" = filsys.h ] && continue
    if grep -Hn '^ *# *include *<' "$top/$f"; then
        bad=1
    fi
done
[ $bad -eq 0 ] || { echo "system headers belong in filsys_sys.h" >&2; exit 1; }

compiled=0
kdir=${LINUX_KBUILD:-/lib/modules/$(uname -r)/build}
if [ "$(uname -s)" = Linux ] && [ -f "$kdir/Makefile" ]; then
    work=$(mktemp -d) || exit 1
    trap 'rm -rf "$work"' EXIT INT TERM
    # 512 bytes of frame, as check-kernel-engine.sh holds OpenBSD to
    if ! KCFLAGS="-Werror -Wframe-larger-than=512" sh "$top/tools/linux-drop.sh" "$work" "$kdir" >"$work/log" 2>&1
    then
        grep -E 'error|warning|undefined' "$work/log" || tail -20 "$work/log"
        echo "the Linux driver does not build against $kdir" >&2
        exit 1
    fi
    echo "built against $kdir"
    compiled=1
fi
if [ -n "${OPENBSD_SYS:-}" ]; then
    sh "$top/tools/check-kernel-engine.sh" "$OPENBSD_SYS" || exit 1
    compiled=1
fi
[ $compiled -eq 1 ] || {
    echo "no kernel headers (LINUX_KBUILD, OPENBSD_SYS): nothing compiled"
    exit 77
}
