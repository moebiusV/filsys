/* unixpc.h - UNIX PC / 3B1 raw-disk map in front of an s5fs image.
 *
 * The volume home block, spare-sector logical map, and bad-block table live
 * here, reached through label.c.  The filesystem behind the map is the 68k
 * sysvr2; nothing in this header is part of the installed filsys.h API.
 *
 * SPDX-License-Identifier: ISC
 */
#ifndef UNIXPC_H
#define UNIXPC_H

#include "filsys_common.h"

#include <stdio.h>

enum {
    UNIXPC_MAGIC  = 0x55515651,
    UNIXPC_SECTOR = 512,
    UNIXPC_VHB    = 1024,   /* the home block: logical block 0, sectors 0 and 1 */
    UNIXPC_NSLICE = 16,
};

typedef struct unixpc_vhb {
    uint16_t cyls, heads, psectrk, pseccyl, sectorsz;
    uint8_t  flags;
    int      newstyle;                 /* flag byte has NEWPARTTAB (0x08) */
    uint32_t tracks;                   /* cyls * heads */
    uint32_t blocks_per_track;
    uint8_t  spare;                    /* 1: the last sector of a track is a
                                        * spare (odd psectrk); 0: none */
    uint8_t  floppy;                   /* 1: a floppy (unixpc_floppy) */
    uint32_t part_start[UNIXPC_NSLICE]; /* track number (0 = absent, except slice 0) */
    uint16_t part_count[UNIXPC_NSLICE]; /* old-style logical block count */
    uint32_t loader_blk;
    uint16_t loader_len;
    uint32_t bbt_blk;
    uint16_t bbt_len;
} unixpc_vhb_t;

/* The floppy: iv(1M) initializes one from a type FD description (usr/lib/iv
 * FDnl, FD10nl, FD18nl ...): 40 cylinders, 1 or 2 heads, 8 or 10 sectors,
 * named "Floppy" ("FLOPPY" by the Diagnostic Disk), and only a floppy may
 * have the density flags.  A home block
 * is a floppy's if it is named so, has a density flag, or has a floppy's
 * geometry: an even sector count (no spare, no bad-block table), at most two
 * heads and 80 cylinders, which no Winchester description has (17 sectors). */
enum { UNIXPC_FPDENSITY = 0x01, UNIXPC_FPMIXDENS = 0x02 };
int unixpc_floppy_geometry(uint32_t cyls, uint32_t heads, uint32_t psectrk);

/* Parse a 512-byte volume home block.  Geometry comes only from the label.
 * *why is a static string on failure. */
int unixpc_parse_vhb(const uint8_t sec[UNIXPC_VHB], unixpc_vhb_t *out,
                     const char **why);

/* Absolute logical origin and block count of one slice.  -ENOENT if the
 * slice is absent; -EINVAL if it is present but illegal. */
int unixpc_slice(const unixpc_vhb_t *v, int slice,
                 uint32_t *origin, uint32_t *nblocks, const char **why);

/* Two physical 512-byte LBAs for one absolute logical block.  Fails past the
 * disk and if either sector is the track's spare. */
int unixpc_map_block(const unixpc_vhb_t *v, uint32_t block,
                     uint32_t lba[2], const char **why);

/* The label.c entries for this label.  unixpc_slices: a mask of the present
 * slices, -ENOENT when sector 0 is not a UNIX PC volume home block.
 * unixpc_bind: read the label through fs->io (fs->fd open) and stack the
 * slice map on it, fs->imgsize the slice's logical length; filsys_io_release
 * undoes it.  Both read only through fs->io. */
int unixpc_slices(filsys_edition_t *fs, const char **why);
int unixpc_bind(filsys_edition_t *fs, int slice, const char **why);

/* The names of the iv descriptions (label.c), one to a line, on f.  Here,
 * not in filsys_ops.h, so that the engine's headers need no stdio's FILE. */
void filsys_label_iv_list(FILE *f);

#endif /* UNIXPC_H */
