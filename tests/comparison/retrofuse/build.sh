#!/bin/sh
# build.sh RFTREE OUTDIR [FILSYSTREE] - build rfdrv-{v6,v7,bsd29,bsd211} against a copy of
# retro-fuse (https://github.com/jaylogue/retro-fuse) at RFTREE.  The copy is
# patched with dskio-fault-hook.patch (if not already) and its per-edition
# objects are built with its own Makefile, leaving out the FUSE front ends.
set -e
RF=$(cd "$1" && pwd); OUT=$(mkdir -p "$2" && cd "$2" && pwd); HERE=$(cd "$(dirname "$0")" && pwd)
grep -q dsk_fault_arm "$RF/src/dskio.c" || patch -d "$RF" -p0 < "$HERE/dskio-fault-hook.patch"
printf 'print-%%:\n\t@echo $($*)\n' > "$OUT/print.mk"
for E in V6 V7 BSD29 BSD211; do
  e=$(echo $E | tr A-Z a-z)
  objs="$(make -s -C "$RF" -f Makefile -f "$OUT/print.mk" print-${E}_OBJS) $(make -s -C "$RF" -f Makefile -f "$OUT/print.mk" print-${E}FS_OBJS | tr ' ' '\n' | grep -v fuse | tr '\n' ' ')"
  make -s -C "$RF" $objs
  cc -std=c17 -g -O1 -Wall -D_GNU_SOURCE -I"$RF/src" -I"$HERE" -c "$HERE/rfdrv.c" -o "$OUT/rfdrv-$e.o"
  cc -std=c17 -g -O1 -Wall -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -I"$RF/src" -I"$HERE" -c "$HERE/ops_$e.c" -o "$OUT/ops_$e.o"
  cc -o "$OUT/rfdrv-$e" "$OUT/rfdrv-$e.o" "$OUT/ops_$e.o" $(for o in $objs; do echo "$RF/$o"; done)
  echo "built $OUT/rfdrv-$e"
done
# fsdrv: the same scripts through the filsys library (optional third argument:
# a built filsys tree, which must hold libfilsys.a).
if [ -n "$3" ]; then
  FT=$(cd "$3" && pwd)
  cc -std=c17 -g -O1 -Wall -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -I"$FT" -c "$HERE/fsdrv.c" -o "$OUT/fsdrv.o"
  cc -o "$OUT/fsdrv" "$OUT/fsdrv.o" "$FT/libfilsys.a"
  echo "built $OUT/fsdrv"
fi
