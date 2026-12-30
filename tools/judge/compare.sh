#!/bin/sh
# SPDX-License-Identifier: ISC
# compare.sh DIR...: for each NAME.img with a NAME.manifest and NAME.verdict that
# gen-images.sh left in DIR, say whether filsys finds it, checks it clean, extracts
# what the system saw in it, and counts as the system's fsck did.  Prints one line
# per image, and exits 1 if any differs.
build=${builddir:-.}
work=$(mktemp -d) || exit 1
trap 'rm -rf "$work"' EXIT
fails=0
for dir in "$@"; do
    for img in "$dir"/*.img; do
        n=$(basename "$img" .img)
        [ -f "$dir/$n.manifest" ] || { echo "$dir/$n: no manifest (skipped)"; continue; }
        why=
        class=$("$build/findfs.filsys" "$img" 2>&1 | sed -n 's/^found a \([A-Za-z0-9]*\).*/\1/p' | head -1)
        [ -n "$class" ] || why="$why not found;"
        # the flavour findfs names against the system that made the volume
        # (gen-images.sh leaves its uname in SYSTEM)
        if [ -f "$dir/SYSTEM" ]; then
            case $(cat "$dir/SYSTEM") in
            OpenBSD) want=OpenBSD ;;
            NetBSD) want=NetBSD ;;
            DragonFly) want="FreeBSD 4.5" ;;
            *BSD) want=FreeBSD ;;    # FreeBSD and its derivatives
            *) want= ;;
            esac
            got=$("$build/findfs.filsys" -V "$img" 2>&1 | sed -n 's/^  probably made by: \([^:(]*\).*/\1/p' | sed 's/ *$//' | head -1)
            [ -z "$want" ] || [ "$got" = "$want" ] || why="$why flavour $got, expected $want;"
        fi
        rm -rf "$work/out"
        "$build/extract.filsys" "$img" "$work/out" >"$work/log" 2>&1 || why="$why extract: $(tail -1 "$work/log");"
        if [ -d "$work/out" ]; then
            (cd "$work/out" && {
                find . -type f -exec sha256sum {} \; | awk '{print $1" "$2}' | sort -k2
                find . -type l | sort | while read -r l; do echo "L $l -> $(readlink "$l")"; done
                find . -type d | sort | sed 's/^/D /'; }) |
                grep -v 'lost+found\|\.snap\|sujournal' >"$work/got"
            grep -v 'lost+found\|\.snap\|sujournal' "$dir/$n.manifest" | grep -v '^[0-9a-f]* \./fifo' >"$work/want"
            sort "$work/want" -o "$work/want" && sort "$work/got" -o "$work/got" &&
                diff "$work/want" "$work/got" >"$work/log" 2>&1 ||
                why="$why contents differ: $(head -3 "$work/log" | tr '\n' ' ');"
        fi
        "$build/fsck.filsys" -n "$img" >"$work/log" 2>&1
        rc=$?
        [ $rc -eq 0 ] || why="$why fsck rc=$rc: $(grep -v '^$' "$work/log" | head -3 | tr '\n' ' ');"
        used=$(sed -n 's/.*used blocks=\([0-9]*\).*/\1/p' "$work/log" | head -1)
        free=$(sed -n 's/.*free blocks=\([0-9]*\).*/\1/p' "$work/log" | head -1)
        wused=$(sed -n 's/.* \([0-9]*\) used, \([0-9]*\) free.*/\1/p' "$dir/$n.verdict" 2>/dev/null | head -1)
        wfree=$(sed -n 's/.* \([0-9]*\) used, \([0-9]*\) free.*/\2/p' "$dir/$n.verdict" 2>/dev/null | head -1)
        if [ -n "$wused" ] && { [ "$used" != "$wused" ] || [ "$free" != "$wfree" ]; }; then
            why="$why counts $used/$free, the system's $wused/$wfree;"
        fi
        if [ -n "$why" ]; then
            echo "FAIL $n ($class):$why"
            fails=$((fails + 1))
        else
            echo "ok   $n ($class) used=$used free=$free"
        fi
    done
done
[ $fails -eq 0 ]
