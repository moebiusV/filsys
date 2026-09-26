/* unixpc.h - UNIX PC / 3B1 raw-disk map in front of an s5fs image.
 *
 * The volume home block, spare-sector logical map, and bad-block table live
 * here.  The filesystem behind the map is sysvr2; nothing in this header is
 * part of the installed filsys.h API.
 *
 * SPDX-License-Identifier: ISC
 */
#ifndef UNIXPC_H
#define UNIXPC_H

#include "filsys_common.h"

#define UNIXPC_MAGIC   0x55515651u
#define UNIXPC_SECTOR  512
#define UNIXPC_NSLICE  16

typedef struct unixpc_vhb {
    uint16_t cyls, heads, psectrk, pseccyl, sectorsz;
    uint8_t  flags;
    int      newstyle;                 /* flag byte has NEWPARTTAB (0x08) */
    uint32_t tracks;                   /* cyls * heads */
    uint32_t blocks_per_track;
    uint32_t part_start[UNIXPC_NSLICE]; /* track number (0 = absent, except slice 0) */
    uint16_t part_count[UNIXPC_NSLICE]; /* old-style logical block count */
    uint32_t loader_blk;
    uint16_t loader_len;
    uint32_t bbt_blk;
    uint16_t bbt_len;
} unixpc_vhb_t;

/* Parse a 512-byte volume home block.  Geometry comes only from the label.
 * *why is a static string on failure. */
int unixpc_parse_vhb(const uint8_t sec[UNIXPC_SECTOR], unixpc_vhb_t *out,
                     const char **why);

/* Absolute logical origin and block count of one slice.  -ENOENT if the
 * slice is absent; -EINVAL if it is present but illegal. */
int unixpc_slice(const unixpc_vhb_t *v, int slice,
                 uint32_t *origin, uint32_t *nblocks, const char **why);

/* Two physical 512-byte LBAs for one absolute logical block.  Fails past the
 * disk and if either sector is the track's spare. */
int unixpc_map_block(const unixpc_vhb_t *v, uint32_t block,
                     uint32_t lba[2], const char **why);

/* Read the label through fs->io (the inner transport) and install a slice
 * map as fs->io.  fs->fd is already open.  On success fs->imgsize is the
 * slice's logical byte length and fs->base stays the caller's problem
 * (v7fs_open sets it to 0).  The map owns nothing the caller opened. */
int unixpc_bind(filsys_edition_t *fs, int slice, const char **why);
void unixpc_unbind(filsys_edition_t *fs);

/* Physical byte span of a bound slice, one spare sector per track. */
int unixpc_phys_span(const filsys_edition_t *fs, uint64_t *off, uint64_t *len);

/* sysvr2 on this path: pack4 clear, s_dinfo present, magic at 496.
 * Other editions are left alone.  Does not consult arch=. */
void unixpc_pack_sysv(filsys_desc_t *d);

/* "unixpc" or "unixpc,slice=N".  *slice_set is 0 when slice is omitted. */
int unixpc_parse_spec(const char *spec, int *slice, int *slice_set,
                      const char **why);

#endif /* UNIXPC_H */
