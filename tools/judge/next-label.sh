#!/bin/sh
# SPDX-License-Identifier: ISC
# next-label.sh DARWIN03.git OUTDIR: build next-label from NeXT's driver code,
# taken from a clone of the Darwin 0.3 sources (nothing of theirs is kept here).
repo=${1:?usage: next-label.sh DARWIN03.git OUTDIR} out=${2:?}
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$out/inc/bsd/sys" "$out/inc/bsd/dev" "$out/inc/driverkit" "$out/inc/sys" "$out/inc/architecture" || exit 1
show() { git -C "$repo" show "HEAD:$1" >"$out/$2" || exit 1; }
show driverkit-3/libDriver/label_subr.c label_subr.c
show driverkit-3/libDriver/i386/disk_label.c disk_label.c
show driverkit-3/driverkit/disk_label.h inc/driverkit/disk_label.h
show kernel-7/bsd/dev/disk_label.h inc/bsd/dev/disk_label.h
show kernel-7/bsd/sys/disktab.h inc/sys/disktab.h
cp "$out/inc/sys/disktab.h" "$out/inc/bsd/sys/disktab.h"
show driverkit-3/driverkit/diskstruct.h inc/driverkit/diskstruct.h
printf '#include <sys/param.h>\n' >"$out/inc/bsd/sys/param.h"
cat >"$out/inc/architecture/byte_order.h" <<'H'
#include <arpa/inet.h>
static inline unsigned NXSwapBigIntToHost(unsigned x) { return ntohl(x); }
static inline unsigned NXSwapHostIntToBig(unsigned x) { return htonl(x); }
static inline unsigned short NXSwapBigShortToHost(unsigned short x) { return ntohs(x); }
static inline unsigned short NXSwapHostShortToBig(unsigned short x) { return htons(x); }
H
cat >"$out/apple.h" <<'H'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <bsd/sys/param.h>
#include <bsd/dev/disk_label.h>
#include <driverkit/disk_label.h>
#include <driverkit/diskstruct.h>
#include "label_subr.c"
H
cp "$here/next-label.c" "$out/next-label.c"
${CC:-cc} -std=gnu89 -w -I"$out/inc" -include strings.h -c -o "$out/disk_label.o" "$out/disk_label.c" &&
    ${CC:-cc} -std=gnu99 -w -I"$out/inc" -I"$out" -o "$out/next-label" "$out/next-label.c" "$out/disk_label.o"
