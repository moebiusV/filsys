/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* unixpc_iv.h - the disk descriptions of the AT&T UNIX PC's iv(1M).
 *
 * iv initializes a 3B1 disk from a description file in /usr/lib/iv; fdfmt
 * runs it on floppies.  These are the facts of every description the 3.51
 * release ships (usr/src/FND/cmd/iv/lib, SCCS 1.1), read once into this
 * table, since they do not change: disklabel.filsys -d NAME writes the label
 * iv -i would.  No description has bad-sector entries, a dump or download
 * area or automount names; each has one start track for each slice from 1.
 *
 * kind: 1 floppy (type FD), 0 Winchester (type HD).  flags: the home block's
 * density flags, 0 for single density (every floppy here says
 * singledensity), and NEWPARTTAB is added by the writer.  bbt: the blocks
 * reserved for the bad-block table, from logical block 1.  loader: the
 * description names a loader of this name for the reserved area; the loader
 * is not written (it is not part of filsys), and the tracks before slice 1
 * stay empty.  start: slice N's first track, N from 1; 0 ends the list.
 */
#ifndef UNIXPC_IV_H
#define UNIXPC_IV_H

#include <stdint.h>

typedef struct unixpc_iv {
    const char *desc;          /* the description's file name */
    uint8_t     floppy;
    char        name[7];       /* the home block's name, up to 6 bytes */
    uint16_t    cyls, heads, sects;
    uint8_t     step, flags, bbt;
    const char *loader;
    uint32_t    start[3];
} unixpc_iv_t;

static const unixpc_iv_t unixpc_iv[] = {
    { "FDnl", 1, "Floppy", 40, 2, 8, 0, 0, 0, "", { 1, 0, 0 } },
    { "FDsl", 1, "Floppy", 40, 2, 8, 0, 0, 0, "s4load.silent", { 7, 0, 0 } },
    { "FDvl", 1, "Floppy", 40, 2, 8, 0, 0, 0, "s4load.verbose", { 7, 0, 0 } },
    { "FD10nl", 1, "Floppy", 40, 2, 10, 0, 0, 0, "", { 1, 0, 0 } },
    { "FD10sl", 1, "Floppy", 40, 2, 10, 0, 0, 0, "s4load.silent", { 7, 0, 0 } },
    { "FD10vl", 1, "Floppy", 40, 2, 10, 0, 0, 0, "s4load.verbose", { 7, 0, 0 } },
    { "FD18nl", 1, "Floppy", 40, 1, 8, 0, 0, 0, "", { 1, 0, 0 } },
    { "FD19nl", 1, "Floppy", 40, 1, 10, 0, 0, 0, "", { 1, 0, 0 } },
    { "FD28nl", 1, "Floppy", 40, 2, 8, 0, 0, 0, "", { 1, 0, 0 } },
    { "FD29nl", 1, "Floppy", 40, 2, 10, 0, 0, 0, "", { 1, 0, 0 } },
    { "atasi3046", 0, "at3046", 645, 7, 17, 0, 0, 1, "s4load.silent", { 7, 507, 0 } },
    { "atasi3051", 0, "at3051", 704, 7, 17, 0, 0, 1, "s4load.silent", { 7, 507, 0 } },
    { "cdc85", 0, "cdc85", 917, 9, 17, 0, 0, 1, "s4load.silent", { 9, 509, 0 } },
    { "cdcwren2", 0, "wrenII", 989, 5, 17, 0, 0, 1, "s4load.silent", { 5, 505, 0 } },
    { "fujitsu85", 0, "fu85", 754, 11, 17, 0, 0, 1, "s4load.silent", { 11, 511, 0 } },
    { "hitachidk511-5", 0, "hi5115", 714, 7, 17, 0, 0, 1, "s4load.silent", { 7, 507, 0 } },
    { "hitachidk511-8", 0, "hi5118", 823, 10, 17, 0, 0, 1, "s4load.silent", { 10, 510, 0 } },
    { "maxtor1085", 0, "mx1085", 1024, 8, 17, 0, 0, 1, "s4load.silent", { 8, 508, 0 } },
    { "maxtor1140", 0, "mx1140", 918, 15, 17, 0, 0, 1, "s4load.silent", { 15, 515, 0 } },
    { "maxtor2190", 0, "mx2190", 1224, 15, 17, 0, 0, 1, "s4load.silent", { 15, 515, 0 } },
    { "micropolis1325", 0, "mp1325", 1024, 8, 17, 0, 0, 1, "s4load.silent", { 8, 508, 0 } },
    { "microsci1050", 0, "ms1050", 1024, 5, 17, 0, 0, 1, "s4load.silent", { 5, 505, 0 } },
    { "miniscribe3212", 0, "ms3212", 612, 2, 17, 0, 0, 1, "s4load.silent", { 4, 379, 0 } },
    { "miniscribe3425", 0, "ms3425", 612, 4, 17, 0, 0, 1, "s4load.silent", { 4, 504, 0 } },
    { "miniscribe6053", 0, "ms6053", 1024, 5, 17, 0, 0, 1, "s4load.silent", { 5, 505, 0 } },
    { "miniscribe6085", 0, "ms6085", 1024, 8, 17, 0, 0, 1, "s4load.silent", { 8, 508, 0 } },
    { "mitsumr535", 0, "mi535", 971, 5, 17, 0, 0, 1, "s4load.silent", { 5, 505, 0 } },
    { "necd5146", 0, "ne5146", 615, 8, 17, 0, 0, 1, "s4load.silent", { 8, 508, 0 } },
    { "rodime412", 0, "ro412", 1024, 4, 17, 0, 0, 1, "s4load.silent", { 4, 504, 0 } },
    { "rodime423", 0, "ro423", 1024, 6, 17, 0, 0, 1, "s4load.silent", { 6, 506, 0 } },
    { "seagate225", 0, "sg225", 612, 4, 17, 0, 0, 1, "s4load.silent", { 4, 504, 0 } },
    { "seagate251", 0, "sg251", 820, 6, 17, 0, 0, 1, "s4load.silent", { 6, 506, 0 } },
    { "seagate4051", 0, "sg4051", 977, 5, 17, 0, 0, 1, "s4load.silent", { 5, 505, 0 } },
    { "seagate4085", 0, "sg4085", 1024, 8, 17, 0, 0, 1, "s4load.silent", { 8, 508, 0 } },
    { "tandontm755", 0, "tm755", 981, 5, 17, 0, 0, 1, "s4load.silent", { 5, 505, 0 } },
    { "tulin452", 0, "tu452", 814, 6, 17, 0, 0, 1, "s4load.silent", { 6, 506, 0 } },
    { "vertex85", 0, "vx85", 1166, 7, 17, 0, 0, 1, "s4load.silent", { 7, 507, 0 } },
};

#endif /* UNIXPC_IV_H */
