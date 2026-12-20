#!/bin/sh
# check-kernel-includes.sh - the files a kernel build compiles (MANIFEST.kernel)
# take system headers from filsys_sys.h alone: a <...> include anywhere else
# breaks the Linux and OpenBSD drivers, which `make check` does not build.
# SPDX-License-Identifier: ISC
top=${srcdir:-.}
bad=0
for f in $(grep -v '^#' "$top/MANIFEST.kernel"); do
    [ "$f" = filsys_sys.h ] && continue
    if grep -Hn '^ *# *include *<' "$top/$f"; then
        bad=1
    fi
done
[ $bad -eq 0 ] || echo "system headers belong in filsys_sys.h" >&2
exit $bad
