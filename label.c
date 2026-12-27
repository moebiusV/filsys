/* label.c - disk labels: the slices of a labelled disk image.
 *
 * Most of the disks filsys reads have no label: their partition table is
 * compiled into the kernel, and offset= names where a filesystem starts.  Some
 * carry one in their first sectors.  Each kind this library knows is one entry
 * in `kinds`: a function that lists the slices the label names, and one that
 * stacks a slice's transport on the image (filsys_io_t), so that the
 * filesystem code reads bytes of the slice and never sees the disk.
 *
 * The UNIX PC maps around spare sectors and bad blocks, and has a transport
 * of its own (unixpc.c).  Every other kind here names slices that lie in one
 * piece on the disk: its reader fills a filsys_label_t (each slice's first
 * sector and length, the sectors holding the label itself, and the bad
 * sectors its driver replaced), and one window transport serves them all.  The layouts and their sources are in filsys(5),
 * DISK LABELS.
 *
 * SPDX-License-Identifier: ISC
 */
#define _POSIX_C_SOURCE 200809L

#include "ffs.h"
#include "filsys.h"
#include "filsys_ops.h"
#include "byteorder.h"
#include "unixpc.h"
#include "unixpc_iv.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <unistd.h>

enum { SECT = 512 };


static int lfail(const char **why, const char *msg, int rc) {
    if (why)
        *why = msg;
    return rc;
}

static int rd(filsys_edition_t *fs, void *buf, size_t n, uint64_t off) {
    const filsys_io_t *io = fs->io ? fs->io : &filsys_io_file;
    return io->read(fs, buf, n, (off_t)off);
}

static void protect(filsys_label_t *t, uint64_t start, uint64_t len) {
    if (t->nprot < 4) {
        t->prot_start[t->nprot] = start;
        t->prot_len[t->nprot++] = len;
    }
}

/* Replace sectors bad..bad+len-1 by alt..: one entry of the remap list. */
static int remap_add(filsys_label_t *t, uint32_t bad, uint32_t len, uint32_t alt) {
    if (t->nremap == FILSYS_NREMAP)
        return -1;
    t->remap[t->nremap].bad = bad;
    t->remap[t->nremap].len = len;
    t->remap[t->nremap++].alt = alt;
    return 0;
}

/* Sort the remap list and check it: no two bad ranges and no two
 * replacement ranges overlap, and every replacement is on the disk. */
static int remap_finish(filsys_label_t *t, uint64_t disk_sects, const char **why) {
    for (int i = 1; i < t->nremap; i++)
        for (int j = i; j > 0 && t->remap[j - 1].bad > t->remap[j].bad; j--) {
            __typeof__(t->remap[0]) x = t->remap[j];
            t->remap[j] = t->remap[j - 1];
            t->remap[j - 1] = x;
        }
    for (int i = 0; i < t->nremap; i++) {
        uint64_t b = t->remap[i].bad, a = t->remap[i].alt, n = t->remap[i].len;
        if (b + n > disk_sects || a + n > disk_sects)
            return lfail(why, "a bad sector or its replacement lies past the disk", -EINVAL);
        if (i && (uint64_t)t->remap[i - 1].bad + t->remap[i - 1].len > b)
            return lfail(why, "a bad sector is listed twice", -EINVAL);
        for (int j = 0; j < i; j++) {
            uint64_t a2 = t->remap[j].alt, n2 = t->remap[j].len;
            if (a < a2 + n2 && a2 < a + n)
                return lfail(why, "two bad sectors share a replacement", -EINVAL);
        }
    }
    return 0;
}

/* ---- PC master boot record (SVR4 i386 <sys/fdisk.h>) ----------------- */

/* The partition table of a PC MBR: four 16-byte entries at byte 446, the
 * signature 0xAA55 at 510, little-endian.  Slices 1 to 4 are entries 1 to
 * 4, as fdisk numbers them; an empty or extended entry is no slice.  A boot
 * sector with the signature but no sane entry (a filesystem's own boot
 * block) is no label. */
static int mbr_read(filsys_edition_t *fs, uint8_t sec[SECT], filsys_label_t *t,
                    int *unix_entry) {
    if (rd(fs, sec, SECT, 0) || bo_get16le(sec + 510) != 0xAA55)
        return -ENOENT;
    uint64_t disk = 0;
    if (filsys_dev_size(fs->fd, &disk))
        return -ENOENT;
    disk /= SECT;
    memset(t, 0, sizeof *t);
    *unix_entry = -1;
    t->active = -1;
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = sec + 446 + 16 * i;
        uint8_t boot = e[0], type = e[4];
        uint32_t rel = bo_get32le(e + 8), num = bo_get32le(e + 12);
        if (type == 0 && rel == 0 && num == 0)
            continue;
        if ((boot != 0 && boot != 0x80) || type == 0 || rel == 0 || num == 0 ||
            (uint64_t)rel + num > disk)
            return -ENOENT;   /* not a partition table */
        if (type == 0x05 || type == 0x0f || type == 0x85)
            continue;         /* extended: logical partitions, details tbd */
        for (int j = 1; j <= 4; j++)
            if ((t->mask & (1 << j)) && rel < t->start[j] + t->size[j] &&
                t->start[j] < (uint64_t)rel + num)
                return -ENOENT;   /* overlapping entries */
        t->mask |= 1 << (i + 1);
        t->start[i + 1] = rel;
        t->size[i + 1] = num;
        t->type[i + 1] = type;
        if (boot == 0x80 && t->active < 0)
            t->active = i + 1;
        /* SVR4's hd.c uses the active UNIX partition (systid 99). */
        if (type == 99 && (*unix_entry < 0 || boot == 0x80))
            *unix_entry = i + 1;
    }
    if (!t->mask)
        return -ENOENT;
    protect(t, 0, 1);
    return 0;
}

/* The active entry of the MBR around a label, or 0 when there is no MBR. */
static int mbr_active_with(filsys_edition_t *fs, uint8_t *sec, filsys_label_t *m) {
    int ux;
    return mbr_read(fs, sec, m, &ux) ? 0 : m->active;
}

static int mbr_active(filsys_edition_t *fs) {
    struct { uint8_t sec[SECT]; filsys_label_t m; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = mbr_active_with(fs, b->sec, &b->m);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int mbr_table_with(filsys_edition_t *fs, filsys_label_t *t, const char **why, uint8_t *sec) {
    int ux;
    (void)why;
    return mbr_read(fs, sec, t, &ux);
}

static int mbr_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    struct { uint8_t sec[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = mbr_table_with(fs, t, why, b->sec);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- SVR4 i386 VTOC (<sys/vtoc.h>, <sys/alttbl.h>, io/hd.c) ---------- */

/* Inside the MBR's UNIX partition: pdinfo at its sector 29 (VALID_PD), the
 * VTOC at pdinfo.vtoc_ptr bytes from the partition start (VTOC_SANE), 16
 * partitions of {tag, flag, start, size}, start counted from the start of
 * the disk.  Little-endian.  The alternates table (alt_ptr) remaps bad
 * sectors and tracks (vtoc_alts). */
/* The alternates table (<sys/alttbl.h> struct alt_info, little-endian) as
 * hd.c applies it: entry n of the bad-sector table (absolute sectors) goes
 * to alt_base + n; entry n of the bad-track table (absolute tracks) to the
 * nsecs sectors from alt_base + n * nsecs; a track with an entry in the
 * bad-sector table uses that table only; -1 is an empty entry, and a sector
 * listed twice goes where its first entry says.  Not applied to slice 0,
 * the whole UNIX partition. */
static int vtoc_alts_with(filsys_edition_t *fs, filsys_label_t *t, uint64_t at,
                     uint64_t ustart, uint64_t usize, uint64_t disk, const char **why, uint8_t *a) {
    if (rd(fs, a, (2048), at) || bo_get32le(a) != 0xdeadbeefu)
        return lfail(why, "VTOC: pdinfo names no sane alternates table", -EINVAL);
    uint32_t nsecs = t->sects;
    unsigned tused = bo_get16le(a + 8), sused = bo_get16le(a + 1028);
    if (bo_get16le(a + 4) != 2 || tused > bo_get16le(a + 10) ||
        sused > bo_get16le(a + 1030) || tused > 253 || sused > 253)
        return lfail(why, "VTOC: the alternates table is damaged", -EINVAL);
    if ((tused || sused) && !nsecs)
        return lfail(why, "VTOC: alternates but no sectors per track", -EINVAL);
    uint32_t tbase = bo_get32le(a + 12), sbase = bo_get32le(a + 1032);
    uint64_t first = nsecs ? ustart / nsecs : 0;
    uint64_t last = nsecs ? (ustart + usize - 1) / nsecs : 0;
    for (unsigned n = 0; n < sused; n++) {
        uint32_t b = bo_get32le(a + 1036 + 4 * n);
        if (b == 0xffffffffu)
            continue;
        if (b / nsecs < first || b / nsecs > last)
            return lfail(why, "VTOC: a bad sector lies outside the UNIX partition", -EINVAL);
        int seen = 0;
        for (unsigned k = 0; k < n; k++)
            seen |= bo_get32le(a + 1036 + 4 * k) == b;
        if (!seen && ((uint64_t)sbase + n > UINT32_MAX || remap_add(t, b, 1, sbase + n)))
            return lfail(why, "VTOC: too many alternates, or one past the disk", -EINVAL);
    }
    for (unsigned n = 0; n < tused; n++) {
        uint32_t tr = bo_get32le(a + 16 + 4 * n);
        if (tr == 0xffffffffu)
            continue;
        if (tr < first || tr > last)
            return lfail(why, "VTOC: a bad track lies outside the UNIX partition", -EINVAL);
        int skip = 0;
        for (unsigned k = 0; k < n; k++)
            skip |= bo_get32le(a + 16 + 4 * k) == tr;
        for (unsigned k = 0; k < sused; k++) {
            uint32_t b = bo_get32le(a + 1036 + 4 * k);
            skip |= b != 0xffffffffu && b / nsecs == tr;
        }
        if (skip)
            continue;
        uint64_t bad = (uint64_t)tr * nsecs, alt = tbase + (uint64_t)n * nsecs;
        if (bad > UINT32_MAX || alt > UINT32_MAX ||
            remap_add(t, (uint32_t)bad, nsecs, (uint32_t)alt))
            return lfail(why, "VTOC: too many alternates, or one past the disk", -EINVAL);
    }
    t->remap_mask = ~1;
    return remap_finish(t, disk / SECT, why);
}

static int vtoc_alts(filsys_edition_t *fs, filsys_label_t *t, uint64_t at,
                     uint64_t ustart, uint64_t usize, uint64_t disk, const char **why) {
    struct { uint8_t a[2048]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = vtoc_alts_with(fs, t, at, ustart, usize, disk, why, b->a);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int vtoc_table_with(filsys_edition_t *fs, filsys_label_t *t, const char **why, uint8_t *sec, filsys_label_t *m, uint8_t *pd, uint8_t *v) {
    int ux;
    if (mbr_read(fs, sec, m, &ux) || ux < 0)
        return -ENOENT;
    uint64_t base = m->start[ux];
    if (rd(fs, pd, SECT, (base + 29) * SECT) || bo_get32le(pd + 4) != 0xCA5E600Du)
        return -ENOENT;   /* an MBR, but no VTOC in its UNIX partition */
    if (bo_get32le(pd + 36) != SECT)
        return lfail(why, "VTOC: the sector size is not 512", -EINVAL);
    uint32_t vptr = bo_get32le(pd + 84);
    if (rd(fs, v, (316), base * SECT + vptr) || bo_get32le(v) != 0x600DDEEEu)
        return lfail(why, "VTOC: pdinfo names no sane VTOC", -EINVAL);
    unsigned nparts = bo_get16le(v + 16);
    if (nparts > 16)
        return lfail(why, "VTOC: more than 16 partitions", -EINVAL);
    uint64_t disk = 0;
    if (filsys_dev_size(fs->fd, &disk))
        return -ENOENT;
    memset(t, 0, sizeof *t);
    for (unsigned i = 0; i < nparts; i++) {
        const uint8_t *e = v + 60 + 12 * i;
        uint32_t start = bo_get32le(e + 4), size = bo_get32le(e + 8);
        if (size == 0)
            continue;
        t->mask |= 1 << i;
        t->start[i] = start;
        t->size[i] = size;
        t->type[i] = bo_get16le(e);
    }
    t->active = m->active;
    t->cyls = bo_get32le(pd + 24);
    t->heads = bo_get32le(pd + 28);
    t->sects = bo_get32le(pd + 32);
    uint32_t aptr = bo_get32le(pd + 92);
    uint16_t alen = bo_get16le(pd + 96);
    if (aptr && alen) {
        int rc = vtoc_alts(fs, t, base * SECT + aptr, m->start[ux], m->size[ux], disk, why);
        if (rc)
            return rc;
        protect(t, base + aptr / SECT, (aptr % SECT + alen + SECT - 1) / SECT);
    }
    protect(t, 0, 1);
    protect(t, base + 29, 1);
    protect(t, base + vptr / SECT, (vptr % SECT + (316) + SECT - 1) / SECT);
    return 0;
}

static int vtoc_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    struct { uint8_t sec[SECT]; filsys_label_t m; uint8_t pd[SECT]; uint8_t v[316]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = vtoc_table_with(fs, t, why, b->sec, &b->m, b->pd, b->v);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- AT&T 3B2 VTOC (System V/3B2 <sys/vtoc.h>, <sys/id.h>) ------------ */

/* Big-endian, and no partition table around it.  Sector 0 is the pdsector:
 * sanity 0xCA5E600D at 4, the geometry at 24, the sector size at 36, the
 * sector of "logical sector 0" at 40 and the defect map at 60 (sector) and
 * 64 (bytes).  The VTOC is in logical sector 1: three words of boot
 * information, sanity 0x600DDEEE at 12, the sector size and partition count
 * at 28, and 16 entries of {tag, flag, start, size} from 72, the starts
 * counted from logical sector 0. */
enum { B32_PART = 72, B32_NPART = 16, B32_DEFMAX = 2048 };

/* The defect map, as the integral disk's driver (id.c) reads it: from the
 * sector pdinfo names, entries of {bad, good}, each a physical address of
 * cylinder (two bytes), head and sector from 0; unused entries are all ones.
 * The driver reads and writes a bad sector's replacement in its place,
 * whichever slice it lies in. */
static int b32_defects_with(filsys_edition_t *fs, filsys_label_t *t, uint64_t at,
                       uint32_t len, const char **why, uint8_t *map) {
    uint64_t disk = 0;
    if (len > B32_DEFMAX)
        return lfail(why, "3B2 label: the defect map is too large", -EINVAL);
    if (filsys_dev_size(fs->fd, &disk))
        return lfail(why, "cannot size the disk", -EIO);
    for (uint32_t off = 0; off + SECT <= len; off += SECT) {
        if (rd(fs, map, SECT, at * SECT + off))
            return lfail(why, "3B2 label: cannot read the defect map", -EINVAL);
        for (unsigned i = 0; i < SECT; i += 8) {
            if (bo_get32be(map + i) == 0xFFFFFFFFu)
                continue;
            uint64_t sector[2];
            for (int k = 0; k < 2; k++) {
                const uint8_t *a = map + i + 4 * k;
                if (a[2] >= t->heads || a[3] >= t->sects)
                    return lfail(why, "3B2 label: a defect map entry does not fit the "
                                 "geometry", -EINVAL);
                sector[k] = ((uint64_t)bo_get16be(a) * t->heads + a[2]) * t->sects + a[3];
            }
            if (sector[0] == sector[1])
                continue;
            int seen = 0;              /* the driver takes the first */
            for (int n = 0; n < t->nremap; n++)
                seen |= t->remap[n].bad == sector[0];
            if (!seen && (sector[0] > UINT32_MAX || sector[1] > UINT32_MAX ||
                          remap_add(t, (uint32_t)sector[0], 1, (uint32_t)sector[1])))
                return lfail(why, "3B2 label: a replaced sector lies past the disk", -EINVAL);
        }
    }
    t->remap_mask = ~0;
    return remap_finish(t, disk / SECT, why);
}

static int b32_defects(filsys_edition_t *fs, filsys_label_t *t, uint64_t at,
                       uint32_t len, const char **why) {
    struct { uint8_t map[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = b32_defects_with(fs, t, at, len, why, b->map);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int b32_table_with(filsys_edition_t *fs, filsys_label_t *t, const char **why, uint8_t *pd, uint8_t *v) {
    if (rd(fs, pd, SECT, 0) || bo_get32be(pd + 4) != 0xCA5E600Du)
        return -ENOENT;
    if (bo_get32be(pd + 36) != SECT)
        return lfail(why, "3B2 label: the sector size is not 512", -EINVAL);
    uint64_t ls = bo_get32be(pd + 40);
    if (rd(fs, v, SECT, (ls + 1) * SECT) || bo_get32be(v + 12) != 0x600DDEEEu)
        return lfail(why, "3B2 label: no sane VTOC in logical sector 1", -EINVAL);
    unsigned nparts = bo_get16be(v + 30);
    if (nparts > B32_NPART)
        return lfail(why, "3B2 label: more than 16 partitions", -EINVAL);
    uint32_t dst = bo_get32be(pd + 60), dsz = bo_get32be(pd + 64);
    memset(t, 0, sizeof *t);
    t->big = 1;
    t->cyls = bo_get32be(pd + 24);
    t->heads = bo_get32be(pd + 28);
    t->sects = bo_get32be(pd + 32);
    t->at = ls * SECT;
    for (unsigned i = 0; i < nparts; i++) {
        const uint8_t *e = v + B32_PART + 12 * i;
        uint32_t start = bo_get32be(e + 4), size = bo_get32be(e + 8);
        if (!size)
            continue;
        t->mask |= 1 << i;
        t->start[i] = ls + start;
        t->size[i] = size;
        t->type[i] = bo_get16be(e);
    }
    protect(t, 0, 1);
    protect(t, ls + 1, 1);
    if (dsz)
        protect(t, dst, (dsz + SECT - 1) / SECT);
    return dsz ? b32_defects(fs, t, dst, dsz, why) : 0;
}

static int b32_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    struct { uint8_t pd[SECT]; uint8_t v[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = b32_table_with(fs, t, why, b->pd, b->v);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- 2.11BSD disklabel (h/disklabel.h, sys/ufs_disksubr.c) ----------- */

/* In sector 1, as a PDP-11 stored it: 16-bit words little-endian, longs
 * high word first.  DISKMAGIC at 0 and at 108, a 16-bit XOR checksum over
 * the label through the last partition, up to 8 partitions of {size,
 * offset} in sectors from 120.  Slices 0 to 7 are partitions a to h. */
/* The DEC STD 144 bad-sector table (h/dkbad.h, pdpuba/dkbad.c, xp.c, hk.c):
 * the first sector of the disk's last track, at ncyl * secpercyl - nsect,
 * holds bt_csn, bt_mbz, bt_flag and then up to MAXBAD (32) entries of
 * {cyl, trk << 8 | sec}, ended by cyl 0xffff.  Entry i is replaced by the
 * sector ncyl * secpercyl - nsect - 1 - i, counting back from the table.
 * The kernel revectors a sector when the drive reports it bad; an image
 * reports nothing, so every listed sector is mapped.  isbad() stops at the
 * first entry above the sector it seeks, but bad144(8) writes the entries
 * in the order it is given them, so on the PDP-11 a bad sector listed after
 * a higher one is never replaced; filsys sorts them and replaces every one.
 * A table is entries each on the disk before the replacements, none listed
 * twice: anything else on the last track (zeroes, as simh leaves it, or a
 * filesystem's data) is no table, and nothing is remapped. */
static int bsd211_bad144_with(filsys_edition_t *fs, filsys_label_t *t, uint32_t nspc,
                         const char **why, uint8_t *b, uint32_t *keys) {
    uint32_t nsect = t->sects, ntrk = t->heads, ncyl = t->cyls;
    uint64_t disk = 0;
    if (!nsect || !ntrk || !ncyl || nspc < nsect * ntrk || ncyl < 2 ||
        filsys_dev_size(fs->fd, &disk) || (uint64_t)ncyl * nspc * SECT > disk)
        return 0;   /* no geometry to place a table by */
    uint32_t end = ncyl * nspc, at = end - nsect;
    if (end < 2 * nsect + 32)
        return 0;
    if (rd(fs, b, (136), (uint64_t)at * SECT) || bo_get16le(b + 4) != 0)
        return 0;
    int n = 0;
    for (; n < 32; n++) {
        uint16_t cyl = bo_get16le(b + 8 + 4 * n), ts = bo_get16le(b + 10 + 4 * n);
        if (cyl & 0x8000)
            break;   /* bblk < 0: the end */
        uint32_t key = (uint32_t)cyl << 16 | ts;
        if (cyl >= ncyl || (ts >> 8) >= ntrk || (ts & 0xff) >= nsect)
            return 0;
        for (int k = 0; k < n; k++)
            if (keys[k] == key)
                return 0;   /* listed twice: zeroes, or not a table */
        uint32_t sec = cyl * nspc + (ts >> 8) * nsect + (ts & 0xff);
        if (sec >= end - nsect - 32)
            return 0;   /* on the replacement sectors or the table's track */
        keys[n] = key;
    }
    for (int i = 0; i < n; i++) {
        uint16_t cyl = bo_get16le(b + 8 + 4 * i), ts = bo_get16le(b + 10 + 4 * i);
        remap_add(t, cyl * nspc + (ts >> 8) * nsect + (ts & 0xff), 1, at - 1 - i);
    }
    t->remap_mask = ~0;
    protect(t, at, nsect);
    if (n)
        protect(t, at - n, n);
    return remap_finish(t, disk / SECT, why);
}

static int bsd211_bad144(filsys_edition_t *fs, filsys_label_t *t, uint32_t nspc,
                         const char **why) {
    struct { uint8_t b[136]; uint32_t keys[32]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = bsd211_bad144_with(fs, t, nspc, why, b->b, b->keys);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int bsd211_table_with(filsys_edition_t *fs, filsys_label_t *t, const char **why, uint8_t *l) {
    if (rd(fs, l, SECT, SECT) || bo_get32me(l) != 0x82564557u ||
        bo_get32me(l + 108) != 0x82564557u)
        return -ENOENT;
    unsigned np = bo_get16le(l + 114);
    if (np > 8)
        return lfail(why, "2.11BSD disklabel: more than 8 partitions", -EINVAL);
    uint16_t x = 0;
    for (unsigned i = 0; i < 120 + 12 * np; i += 2)
        x ^= bo_get16le(l + i);
    if (x)
        return lfail(why, "2.11BSD disklabel: bad checksum", -EINVAL);
    memset(t, 0, sizeof *t);
    for (unsigned i = 0; i < np; i++) {
        uint32_t size = bo_get32me(l + 120 + 12 * i);
        uint32_t off = bo_get32me(l + 120 + 12 * i + 4);
        if (size == 0)
            continue;
        t->mask |= 1 << i;
        t->start[i] = off;
        t->size[i] = size;
        t->type[i] = l[120 + 12 * i + 10];
    }
    t->sects = bo_get16le(l + 40);
    t->heads = bo_get16le(l + 42);
    t->cyls = bo_get16le(l + 44);
    protect(t, 1, 1);
    return bsd211_bad144(fs, t, bo_get16le(l + 46), why);
}

static int bsd211_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    struct { uint8_t l[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = bsd211_table_with(fs, t, why, b->l);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- NeXT's disk label ------------------------------------------------ */

/* NeXTSTEP, OpenStep and early Darwin (bsd/dev/disk_label.h, driverkit's
 * label_subr.c, IOKit's IONeXTPartitionScheme.cpp).  Big-endian on every
 * machine.  Four copies, each the label's 7240 bytes rounded up to the drive's
 * block, each naming its own block.  A partition starts at (dl_front + p_base)
 * sectors of dl_secsize bytes, counted from the start of the whole disk.  On a
 * PC disk the copies are in the MBR partition of type 0xA7, and boot code
 * may lie over the first.
 *
 * An optical disk (the drive type "removable_rw_optical") is laid out by
 * NeXT's od driver, read from the m68k kernel of NeXTSTEP 3.3: two copies of
 * the label, at 1024-byte blocks 0 and 246880; after each, at + 4, the dlV3
 * bad-block table (3072 entries) and, at + 16, the sector bitmap. */
enum {
    NX_SIZE = 7240, NX_V3_SIZE = 560, NX_COPIES = 4, NX_NPART = 8, NX_MBR = 0xA7,
    NX_V1 = 0x4e655854 /* "NeXT" */, NX_V2 = 0x646c5632 /* "dlV2" */,
    NX_V3 = 0x646c5633 /* "dlV3" */,
    NX_BLKNO = 4, NX_DSIZE = 8, NX_TAG = 12, NX_DT = 0x2c,
    NX_NAME = NX_DT, NX_TYPE = NX_DT + 0x18, NX_SECSIZE = NX_DT + 0x30,
    NX_HEADS = NX_DT + 0x34, NX_SECTS = NX_DT + 0x38, NX_CYLS = NX_DT + 0x3c,
    NX_RPM = NX_DT + 0x40, NX_FRONT = NX_DT + 0x44, NX_NGROUPS = NX_DT + 0x48,
    NX_AGSIZE = NX_DT + 0x4a, NX_AGALTS = NX_DT + 0x4c, NX_AGOFF = NX_DT + 0x4e,
    NX_BOOT0 = NX_DT + 0x50, NX_BAD = 0x22e, NX_NBAD = 1670, NX_NBOOT = 2,
    NX_HD_HEADS = 4, NX_HD_SECTS = 32,
    NX_OD_BLOCK = 1024, NX_OD_COPY1 = 246880, NX_OD_BBT = 4, NX_OD_NBAD = 3072,
    NX_OD_BITMAP = 16,
    NX_ROOT = NX_DT + 0x90, NX_SWAP = NX_DT + 0x91, NX_PART = NX_DT + 0x92,
    NX_PARTLEN = 46, NX_CK_V3 = 0x22e, NX_CK = 0x1c46,
};

/* Where the checksum of this version lies, and how much it sums. */
static int nx_version(const uint8_t *l, size_t *at, size_t *len) {
    uint32_t v = bo_get32be(l);
    if (v == NX_V3) {
        *at = NX_CK_V3;
        *len = NX_V3_SIZE;
    } else if (v == NX_V1 || v == NX_V2) {
        *at = NX_CK;
        *len = NX_SIZE;
    } else {
        return -ENOENT;
    }
    return 0;
}

/* The driver's checksum_16: the sum of the big-endian words, carries folded
 * in once.  The block number and the checksum count as zero. */
static uint16_t nx_cksum(const uint8_t *l, size_t len, size_t at) {
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2)
        if (i != NX_BLKNO && i != NX_BLKNO + 2 && i != at)
            sum += bo_get16be(l + i);
    sum = (sum >> 16) + (sum & 0xffff);
    if (sum > 65535)
        sum -= 65535;
    return (uint16_t)sum;
}

/* Whether a good copy lies at byte `at`, naming block `blkno`. */
static int nx_copy_at(filsys_edition_t *fs, uint8_t *l, uint64_t at, uint64_t blkno) {
    size_t ck, len;
    if (rd(fs, l, NX_SIZE, at) || nx_version(l, &ck, &len))
        return -ENOENT;
    if (bo_get32be(l + NX_BLKNO) != blkno || nx_cksum(l, len, ck) != bo_get16be(l + ck))
        return -EINVAL;
    return 0;
}

/* Whether copy i lies good at its place for drive blocks of p bytes. */
static int nx_copy(filsys_edition_t *fs, uint8_t *l, uint64_t base, uint32_t p, int i) {
    uint32_t blocks = (NX_SIZE + p - 1) / p;
    return nx_copy_at(fs, l, base + (uint64_t)i * blocks * p, base / p + (uint32_t)i * blocks);
}

static int nx_optical(const uint8_t *l) {
    return !memcmp(l + NX_TYPE, "removable_rw_optical", sizeof "removable_rw_optical");
}

/* The 1024-byte blocks a copy of an optical label takes with what follows it:
 * the label, the bad-block table and the bitmap, of two bits a sector (a half
 * track, for version 1). */
static uint64_t nx_od_extent(const uint8_t *l) {
    uint64_t nsect = bo_get32be(l + NX_SECTS);
    uint64_t sects = (uint64_t)bo_get32be(l + NX_CYLS) * bo_get32be(l + NX_HEADS) * nsect;
    uint64_t bytes = bo_get32be(l) != NX_V1 ? sects >> 2 : nsect ? (sects / nsect) >> 1 : 0;
    return NX_OD_BITMAP + (bytes + NX_OD_BLOCK - 1) / NX_OD_BLOCK;
}

/* Whether a bad-block table of n entries names any. */
static int nx_any_bad(const uint8_t *tab, uint32_t n) {
    for (uint32_t i = 0; i < n && bo_get32be(tab + 4 * i) != 0xffffffffu; i++)
        if (bo_get32be(tab + 4 * i))
            return 1;
    return 0;
}

/* The dlV3 table behind the optical copy at block `blkno`, into *tab (the
 * caller frees its 4 * NX_OD_NBAD bytes). */
static int nx_od_table(filsys_edition_t *fs, uint32_t blkno, uint8_t **tab, const char **why) {
    *tab = filsys_alloc(FILSYS_AL_MOUNT, 4 * NX_OD_NBAD, 1);
    if (!*tab)
        return lfail(why, "out of memory", -ENOMEM);
    if (rd(fs, *tab, 4 * NX_OD_NBAD, ((uint64_t)blkno + NX_OD_BBT) * NX_OD_BLOCK)) {
        filsys_free(FILSYS_AL_MOUNT, *tab, 4 * NX_OD_NBAD);
        *tab = NULL;
        return lfail(why, "NeXT label: cannot read the bad-block table", -EINVAL);
    }
    return 0;
}

/* The byte a PC disk's NeXT partition starts at (the MBR entry of type
 * 0xA7), or 0.  `s` is a sector's room. */
static uint64_t nx_mbr_base(const uint8_t *s, int entry) {
    const uint8_t *e = s + 446 + 16 * entry;
    if (s[510] != 0x55 || s[511] != 0xAA || e[4] != NX_MBR)
        return 0;
    return (uint64_t)bo_get32le(e + 8) * SECT;
}

/* The first good copy, into l (NX_SIZE bytes).  *base is the byte the copies
 * are counted from, *phys the drive's block.  -EINVAL: only damaged ones. */
static int nx_find(filsys_edition_t *fs, uint8_t *l, uint64_t *base, uint32_t *phys) {
    uint64_t bases[5] = { 0 };
    int nbase = 1, damaged = 0;
    uint8_t *s = filsys_alloc(FILSYS_AL_MOUNT, SECT, 1);
    if (!s)
        return -ENOMEM;
    if (!rd(fs, s, SECT, 0))
        for (int i = 0; i < 4; i++)
            if (nx_mbr_base(s, i))
                bases[nbase++] = nx_mbr_base(s, i);
    filsys_free(FILSYS_AL_MOUNT, s, SECT);
    for (int b = 0; b < nbase; b++)
        for (int i = 0; i < NX_COPIES; i++)
            for (uint32_t p = 512; p <= 2048; p *= 2) {
                int rc = nx_copy(fs, l, bases[b], p, i);
                if (rc) {
                    damaged |= rc == -EINVAL;
                    continue;
                }
                /* The first copy is in one place for every drive block: the
                 * second tells which. */
                for (uint32_t q = 512; i == 0 && q <= 2048; q *= 2)
                    if (!nx_copy(fs, l, bases[b], q, 1)) {
                        p = q;
                        break;
                    }
                if (i == 0 && nx_copy(fs, l, bases[b], p, 0))
                    return -EINVAL;
                *base = bases[b];
                *phys = nx_optical(l) ? NX_OD_BLOCK : p;
                return 0;
            }
    if (!nx_copy_at(fs, l, (uint64_t)NX_OD_COPY1 * NX_OD_BLOCK, NX_OD_COPY1) && nx_optical(l)) {
        *base = 0;
        *phys = NX_OD_BLOCK;
        return 0;
    }
    return damaged ? -EINVAL : -ENOENT;
}

static int nx_sector_ok(uint32_t secsize) {
    return secsize >= 512 && secsize <= 8192 && !(secsize & (secsize - 1));
}

/* A bad-block table of n entries: a "NeXT" or "dlV2" label keeps 1670 in
 * itself, the od driver 3072 behind a "dlV3" one.  Ended by -1: entry i names a bad sector (absolute, of the label's sector
 * size) and is replaced by the i-th alternate, as NeXT's disk(8) counts them
 * (disk.c, bad()): the alternates of each group first, then those past the
 * last group.  0: the alternate is unused.  A "NeXT" (version 1) label
 * replaces half tracks, the later ones whole sectors. */
static int next_bad(const uint8_t *l, const uint8_t *tab, uint32_t n_entries,
                    filsys_label_t *t, uint32_t unit, const char **why) {
    uint32_t spt = bo_get32be(l + NX_SECTS), spbe = 1;
    if (bo_get32be(l) == NX_V1 && !(spbe = spt >> 1))
        return lfail(why, "NeXT label: bad blocks on a disk of no half tracks", -EINVAL);
    uint32_t front = bo_get16be(l + NX_FRONT), ngroups = bo_get16be(l + NX_NGROUPS);
    uint32_t agsize = bo_get16be(l + NX_AGSIZE), agoff = bo_get16be(l + NX_AGOFF);
    uint32_t apag = bo_get16be(l + NX_AGALTS) / spbe;
    for (uint32_t i = 0; i < n_entries; i++) {
        uint32_t bad = bo_get32be(tab + 4 * i);
        if (bad == 0xffffffffu)
            break;
        if (!bad)
            continue;
        uint64_t alt;
        if (apag && i / apag < ngroups)
            alt = front + (uint64_t)(i / apag) * agsize + agoff + (uint64_t)(i % apag) * spbe;
        else
            alt = front + (uint64_t)(i - apag * ngroups) * spbe + (uint64_t)ngroups * agsize;
        if (spbe > 1) {      /* the half track the sector lies in */
            uint32_t in = bad % spt;
            bad -= in - (in >= spbe ? spbe : 0);
        }
        uint64_t b = (uint64_t)bad * unit, a = alt * unit, n = (uint64_t)spbe * unit;
        if (b + n > UINT32_MAX || a + n > UINT32_MAX)
            return lfail(why, "NeXT label: a bad block lies past the disk", -EINVAL);
        int last = t->nremap - 1;
        if (last >= 0 && t->remap[last].bad + t->remap[last].len == b &&
            t->remap[last].alt + t->remap[last].len == a)
            t->remap[last].len += (uint32_t)n;
        else if (remap_add(t, (uint32_t)b, (uint32_t)n, (uint32_t)a))
            return lfail(why, "NeXT label: too many bad blocks", -EINVAL);
    }
    return 0;
}

static int next_parse(const uint8_t *l, uint64_t base, uint32_t phys, filsys_label_t *t,
                      const char **why) {
    uint32_t secsize = bo_get32be(l + NX_SECSIZE);
    if (!nx_sector_ok(secsize))
        return lfail(why, "NeXT label: bad sector size", -EINVAL);
    uint32_t unit = secsize / SECT, front = bo_get16be(l + NX_FRONT);
    memset(t, 0, sizeof *t);
    for (int i = 0; i < NX_NPART; i++) {
        const uint8_t *p = l + NX_PART + i * NX_PARTLEN;
        uint32_t start = bo_get32be(p), size = bo_get32be(p + 4);
        if ((int32_t)start < 0 || (int32_t)size <= 0)
            continue;
        t->mask |= 1 << i;
        t->start[i] = (uint64_t)(front + start) * unit;
        t->size[i] = (uint64_t)size * unit;
    }
    t->cyls = bo_get32be(l + NX_CYLS);
    t->heads = bo_get32be(l + NX_HEADS);
    t->sects = bo_get32be(l + NX_SECTS);
    t->big = 1;
    t->at = base;
    if (nx_optical(l)) {
        uint64_t n = nx_od_extent(l) * (NX_OD_BLOCK / SECT);
        protect(t, 0, n);
        protect(t, (uint64_t)NX_OD_COPY1 * (NX_OD_BLOCK / SECT), n);
    } else {
        protect(t, base / SECT,
                (uint64_t)NX_COPIES * ((NX_SIZE + phys - 1) / phys) * (phys / SECT));
    }
    uint32_t boot = bo_get32be(l + NX_BOOT0);
    if ((int32_t)boot >= 0)
        t->bootat = boot * unit;     /* the label records no length */
    if (bo_get32be(l) != NX_V3) {
        t->remap_mask = ~0;
        int rc = next_bad(l, l + NX_BAD, NX_NBAD, t, unit, why);
        if (rc)
            return rc;
    }
    return 0;
}

static int next_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    uint8_t *l = filsys_alloc(FILSYS_AL_MOUNT, NX_SIZE, 1);
    if (!l)
        return lfail(why, "out of memory", -ENOMEM);
    uint64_t base = 0;
    uint32_t phys = 0;
    int rc = nx_find(fs, l, &base, &phys);
    if (rc == -EINVAL)
        lfail(why, "NeXT label: no copy has its place and checksum right", rc);
    else if (!rc)
        rc = next_parse(l, base, phys, t, why);
    if (!rc && bo_get32be(l) == NX_V3 && nx_optical(l)) {
        uint8_t *tab = NULL;
        t->remap_mask = ~0;
        rc = nx_od_table(fs, bo_get32be(l + NX_BLKNO), &tab, why);
        if (!rc) {
            rc = next_bad(l, tab, NX_OD_NBAD, t, bo_get32be(l + NX_SECSIZE) / SECT, why);
            filsys_free(FILSYS_AL_MOUNT, tab, 4 * NX_OD_NBAD);
        }
    }
    uint64_t disk = 0;
    if (!rc && t->nremap && !(rc = filsys_dev_size(fs->fd, &disk) ? -EIO : 0))
        rc = remap_finish(t, disk / SECT, why);
    filsys_free(FILSYS_AL_MOUNT, l, NX_SIZE);
    return rc;
}

/* ---- helpers for the labels below ------------------------------------- */

static uint16_t g16(const uint8_t *p, int big) { return big ? bo_get16be(p) : bo_get16le(p); }
static uint32_t g32(const uint8_t *p, int big) { return big ? bo_get32be(p) : bo_get32le(p); }
static void p16(uint8_t *p, int big, uint16_t v) { if (big) bo_put16be(p, v); else bo_put16le(p, v); }
static void p32(uint8_t *p, int big, uint32_t v) { if (big) bo_put32be(p, v); else bo_put32le(p, v); }
static uint64_t g64le(const uint8_t *p) { return (uint64_t)bo_get32le(p + 4) << 32 | bo_get32le(p); }
static void p64le(uint8_t *p, uint64_t v) {
    bo_put32le(p, (uint32_t)v);
    bo_put32le(p + 4, (uint32_t)(v >> 32));
}

/* The XOR of the 16-bit words of p[0..n), in the label's byte order. */
static uint16_t xor16(const uint8_t *p, size_t n, int big) {
    uint16_t x = 0;
    for (size_t i = 0; i + 1 < n; i += 2)
        x ^= g16(p + i, big);
    return x;
}

/* CRC-32 (ISO 3309, reflected 0xEDB88320, as DragonFly's crc32()). */
static uint32_t crc32_iso(const uint8_t *p, size_t n) {
    uint32_t c = 0xffffffffu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++)
            c = c & 1 ? (c >> 1) ^ 0xedb88320u : c >> 1;
    }
    return c ^ 0xffffffffu;
}

static int disk_sectors(filsys_edition_t *fs, uint64_t *n) {
    if (filsys_dev_size(fs->fd, n))
        return -1;
    *n /= SECT;
    return 0;
}

/* The MBR entry of one of the system ids in `types` (ended by 0): the
 * active one, else the first.  -ENOENT when the disk has no MBR or no such
 * entry. */
static int mbr_find_with(filsys_edition_t *fs, const uint8_t *types, uint64_t *start,
                    uint64_t *size, uint8_t *sec, filsys_label_t *m) {
    int ux, pick = -1;
    if (mbr_read(fs, sec, m, &ux))
        return -ENOENT;
    for (int i = 1; i <= 4; i++) {
        if (!(m->mask & (1 << i)))
            continue;
        for (const uint8_t *t = types; *t; t++)
            if (m->type[i] == *t && (pick < 0 || (sec[446 + 16 * (i - 1)] == 0x80 &&
                                                 sec[446 + 16 * (pick - 1)] != 0x80)))
                pick = i;
    }
    if (pick < 0)
        return -ENOENT;
    *start = m->start[pick];
    *size = m->size[pick];
    return 0;
}

static int mbr_find(filsys_edition_t *fs, const uint8_t *types, uint64_t *start,
                    uint64_t *size) {
    struct { uint8_t sec[SECT]; filsys_label_t m; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = mbr_find_with(fs, types, start, size, b->sec, &b->m);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- Sun SMI label (illumos sys/dklabel.h, _SUNOS_VTOC_8) ------------ */

/* Sector 0, big-endian: the magic 0xDABE at 508, the 256 16-bit words XOR
 * to 0, the geometry at 420 to 439 (rpm, pcyl, apc, obs1, obs2, intrlv,
 * ncyl, acyl, nhead, nsect), 8 maps of {start cylinder, sectors} at 444,
 * and the SVR4 VTOC's tags at 142 when its sanity word (188) and version
 * (128) say it is there (SunOS 4 labels have none: Linux's sun.c reads them
 * the same way). */
static int smi_table_with(filsys_edition_t *fs, filsys_label_t *t, const char **why, uint8_t *l) {
    if (rd(fs, l, SECT, 0) || bo_get16be(l + 508) != 0xDABE)
        return -ENOENT;
    if (xor16(l, SECT, 1))
        return lfail(why, "Sun label: bad checksum", -EINVAL);
    memset(t, 0, sizeof *t);
    t->big = 1;
    t->cyls = bo_get16be(l + 432);
    t->heads = bo_get16be(l + 436);
    t->sects = bo_get16be(l + 438);
    uint64_t spc = (uint64_t)t->heads * t->sects;
    int vtoc = bo_get32be(l + 188) == 0x600DDEEEu && bo_get32be(l + 128) == 1 &&
               bo_get16be(l + 140) <= 8;
    for (int i = 0; i < 8; i++) {
        uint32_t cyl = bo_get32be(l + 444 + 8 * i), n = bo_get32be(l + 448 + 8 * i);
        if (!n)
            continue;
        if (!spc)
            return lfail(why, "Sun label: slices but no geometry", -EINVAL);
        t->mask |= 1 << i;
        t->start[i] = cyl * spc;
        t->size[i] = n;
        t->type[i] = vtoc ? bo_get16be(l + 142 + 4 * i) : 0;
    }
    protect(t, 0, 1);
    return 0;
}

static int smi_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    struct { uint8_t l[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = smi_table_with(fs, t, why, b->l);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- Solaris x86 VTOC (illumos sys/dklabel.h, _SUNOS_VTOC_16) -------- */

/* In an MBR partition of type 0xBF (or 0x82, the old id Linux also gives
 * its swap: only a sane VTOC makes it Solaris), at the partition's sector
 * 1, little-endian: v_sanity 0x600DDEEE at 12, v_version 1 at 16,
 * v_sectorsz 28, v_nparts 30, 16 partitions {tag, flag, start, size} at 72
 * with start counted from the partition, the geometry at 456 to 475 (pcyl,
 * ncyl, acyl, bcyl, nhead, nsect), and dkl_magic 0xDABE at 508 with the
 * XOR checksum at 510, as on SPARC. */
static int solaris_table_with(filsys_edition_t *fs, filsys_label_t *t, const char **why, uint8_t *l) {
    static const uint8_t types[] = { 0xBF, 0x82, 0 };
    uint64_t base, bsize;
    if (mbr_find(fs, types, &base, &bsize) || bsize < 2 ||
        rd(fs, l, SECT, (base + 1) * SECT) || bo_get32le(l + 12) != 0x600DDEEEu ||
        bo_get32le(l + 16) != 1)
        return -ENOENT;
    if (bo_get16le(l + 508) != 0xDABE || xor16(l, SECT, 0))
        return lfail(why, "Solaris VTOC: bad magic or checksum", -EINVAL);
    if (bo_get16le(l + 28) != SECT)
        return lfail(why, "Solaris VTOC: the sector size is not 512", -EINVAL);
    memset(t, 0, sizeof *t);
    unsigned np = bo_get16le(l + 30) > 8 ? 16 : 8;
    for (unsigned i = 0; i < np; i++) {
        const uint8_t *e = l + 72 + 12 * i;
        uint32_t start = bo_get32le(e + 4), size = bo_get32le(e + 8);
        if (!size)
            continue;
        if ((uint64_t)start + size > bsize)
            return lfail(why, "Solaris VTOC: a slice lies outside its fdisk partition",
                         -EINVAL);
        t->mask |= 1 << i;
        t->start[i] = base + start;
        t->size[i] = size;
        t->type[i] = bo_get16le(e);
    }
    t->active = mbr_active(fs);
    t->cyls = bo_get32le(l + 460);
    t->heads = bo_get32le(l + 468);
    t->sects = bo_get32le(l + 472);
    t->base = base;
    t->basesize = bsize;
    t->at = (base + 1) * SECT;
    protect(t, 0, 1);
    protect(t, base + 1, 1);
    return 0;
}

static int solaris_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    struct { uint8_t l[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = solaris_table_with(fs, t, why, b->l);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- the 4.4BSD disklabel and its descendants ------------------------ */

/* struct disklabel of 4.4BSD-Lite2, FreeBSD, NetBSD and OpenBSD, in its
 * machine's byte order: d_magic 0x82564557 at 0 and d_magic2 at 132,
 * d_checksum (the XOR of the 16-bit words through the last partition) at
 * 136, d_npartitions 138, d_secsize 40, d_nsectors 44, d_ntracks 48,
 * d_ncylinders 52, d_secperunit 60, partitions of 16 bytes from 148:
 * {p_size, p_offset, p_fsize, p_fstype, p_frag, p_cpg}.  OpenBSD's
 * d_version 1 (at 114) makes the p_fsize word {p_offseth, p_sizeh}, the
 * high 16 bits of 48-bit sectors.  p_offset as the label holds it: a
 * reader turns it into a sector of the disk.  `room` is the bytes at l. */
enum { BSD_MAXPART = FILSYS_NSLICE };
static const uint32_t BSD_MAGIC = 0x82564557u;

static int bsd44_parse(const uint8_t *l, size_t room, int big, filsys_label_t *t,
                       const char **why) {
    if (room < 148 || g32(l, big) != BSD_MAGIC || g32(l + 132, big) != BSD_MAGIC)
        return -ENOENT;
    unsigned np = g16(l + 138, big);
    if (np > BSD_MAXPART || 148 + 16 * np > room)
        return lfail(why, "BSD disklabel: more than 22 partitions", -EINVAL);
    if (xor16(l, 148 + 16 * np, big))
        return lfail(why, "BSD disklabel: bad checksum", -EINVAL);
    if (g32(l + 40, big) != SECT)
        return lfail(why, "BSD disklabel: the sector size is not 512", -EINVAL);
    int v48 = g16(l + 114, big) == 1;
    memset(t, 0, sizeof *t);
    t->big = big;
    t->sects = g32(l + 44, big);
    t->heads = g32(l + 48, big);
    t->cyls = g32(l + 52, big);
    for (unsigned i = 0; i < np; i++) {
        const uint8_t *p = l + 148 + 16 * i;
        uint64_t size = g32(p, big), off = g32(p + 4, big);
        if (v48) {
            off |= (uint64_t)g16(p + 8, big) << 32;
            size |= (uint64_t)g16(p + 10, big) << 32;
        }
        if (!size)
            continue;
        t->mask |= 1 << i;
        t->start[i] = off;
        t->size[i] = size;
        t->type[i] = p[12];
    }
    return 0;
}

/* A disklabel at sector 1 of the MBR partition of one of `types`.
 * FreeBSD's offsets count from partition c's (g_part_bsd.c: c is the slice,
 * at 0 or at the slice's own sector); NetBSD's and OpenBSD's are sectors of
 * the disk. */
static int bsd_in_mbr_with(filsys_edition_t *fs, filsys_label_t *t, const uint8_t *types,
                      int relative, const char **why, uint8_t *l) {
    uint64_t base, bsize;
    if (mbr_find(fs, types, &base, &bsize) || bsize < 2 ||
        rd(fs, l, SECT, (base + 1) * SECT))
        return -ENOENT;
    int rc = bsd44_parse(l, SECT, 0, t, why);
    if (rc)
        return rc;
    if (relative) {
        uint64_t rel = (t->mask & 4) ? t->start[2] : 0;
        for (int i = 0; i < BSD_MAXPART; i++) {
            if (!(t->mask & (1 << i)))
                continue;
            if (t->start[i] < rel) {
                t->mask &= ~(1 << i);   /* as g_part_bsd_read skips it */
                continue;
            }
            t->start[i] = base + t->start[i] - rel;
        }
    }
    t->active = mbr_active(fs);
    t->base = base;
    t->basesize = bsize;
    t->at = (base + 1) * SECT;
    protect(t, 0, 1);
    protect(t, base + 1, 1);
    return 0;
}

static int bsd_in_mbr(filsys_edition_t *fs, filsys_label_t *t, const uint8_t *types,
                      int relative, const char **why) {
    struct { uint8_t l[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = bsd_in_mbr_with(fs, t, types, relative, why, b->l);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* Found, a BSD's label is looked for in its own MBR partition only.  Named
 * by the user, it is looked for there first and then in the other BSDs'
 * (an old NetBSD or 386BSD disk in FreeBSD's 0xA5 is read as netbsd so). */
static int bsd_named(filsys_edition_t *fs, filsys_label_t *t, uint8_t own,
                     int relative, const char **why) {
    static const uint8_t any[] = { 0xA5, 0xA6, 0xA9, 0 };
    const uint8_t types[] = { own, 0 };
    int rc = bsd_in_mbr(fs, t, types, relative, why);
    if (rc == -ENOENT && fs->label)
        rc = bsd_in_mbr(fs, t, any, relative, why);
    return rc;
}

static int freebsd_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    return bsd_named(fs, t, 0xA5, 1, why);
}

static int openbsd_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    return bsd_named(fs, t, 0xA6, 0, why);
}

static int netbsd_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    return bsd_named(fs, t, 0xA9, 0, why);
}

/* A disklabel on a disk with no MBR around it: anywhere in the first 16
 * sectors, on a 4-byte boundary, in either byte order, as NetBSD's
 * readdisklabel looks for it (sector 1 on the PC and most ports, sector 0
 * at byte 64 on the VAX and the Alpha).  Offsets are sectors of the disk. */
static int bsd_table_with(filsys_edition_t *fs, filsys_label_t *t, const char **why, uint8_t *b) {
    uint64_t disk;
    if (disk_sectors(fs, &disk))
        return -ENOENT;
    size_t n = disk * SECT < (16 * SECT + 512) ? (size_t)(disk * SECT) : (16 * SECT + 512);
    if (n < 148 || rd(fs, b, n, 0))
        return -ENOENT;
    int damaged = 0;
    for (size_t o = 0; o + 148 <= n && o < 16 * SECT; o += 4)
        for (int big = 0; big < 2; big++) {
            const char *w = NULL;
            int rc = bsd44_parse(b + o, n - o, big, t, &w);
            if (rc == -ENOENT)
                continue;
            if (rc) {           /* both magics, so a label, but a damaged one; */
                if (!damaged && why)   /* say so unless a good one lies further on */
                    *why = w;
                damaged = 1;
                continue;
            }
            t->at = o;
            protect(t, o / SECT, (o % SECT + 148 + 16 * BSD_MAXPART + SECT - 1) / SECT);
            return 0;
        }
    return damaged ? -EINVAL : -ENOENT;
}

static int bsd_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    struct { uint8_t b[16 * SECT + 512]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = bsd_table_with(fs, t, why, b->b);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- DragonFly disklabel64 (sys/disklabel64.h, subr_disklabel64.c) --- */

/* At byte 512 of a DragonFly MBR partition (type 0x6C, or 0xA5 shared with
 * FreeBSD), little-endian: d_magic 0xc4464c59, d_crc (CRC-32 of d_magic
 * through the last partition, d_crc as 0) at 516, d_npartitions 524,
 * d_total_size 544, d_pbase 560, d_pstop 568, then 16 partitions of 64 bytes
 * from 712: {p_boffset, p_bsize (bytes from the slice's start), p_fstype}. */
enum { DL64_PART = 712, DL64_NPART = 16, DL64_LEN = 712 + 64 * 16 };
static const uint32_t DL64_MAGIC = 0xc4464c59u;

static int dragonfly_table_with(filsys_edition_t *fs, filsys_label_t *t, const char **why, uint8_t *l) {
    static const uint8_t types[] = { 0x6C, 0xA5, 0 };
    uint64_t base = 0, bsize = 0, disk;
    if (disk_sectors(fs, &disk))
        return -ENOENT;
    if (mbr_find(fs, types, &base, &bsize)) {
        base = 0;               /* a disk with no MBR: the label at its byte 512 */
        bsize = disk;
    }
    if (bsize * SECT < (DL64_LEN) || rd(fs, l, (DL64_LEN), base * SECT) ||
        bo_get32le(l + 512) != DL64_MAGIC)
        return -ENOENT;
    uint32_t np = bo_get32le(l + 524);
    if (np > DL64_NPART)
        return lfail(why, "disklabel64: more than 16 partitions", -EINVAL);
    uint32_t crc = bo_get32le(l + 516);
    bo_put32le(l + 516, 0);
    if (crc32_iso(l + 512, DL64_PART + 64 * np - 512) != crc)
        return lfail(why, "disklabel64: bad CRC", -EINVAL);
    memset(t, 0, sizeof *t);
    for (uint32_t i = 0; i < np; i++) {
        const uint8_t *p = l + DL64_PART + 64 * i;
        uint64_t off = g64le(p), len = g64le(p + 8);
        if (!len)
            continue;
        if (off % SECT || len % SECT || off / SECT + len / SECT > bsize)
            return lfail(why, "disklabel64: a partition is not whole sectors of its slice",
                         -EINVAL);
        t->mask |= 1 << i;
        t->start[i] = base + off / SECT;
        t->size[i] = len / SECT;
        t->type[i] = p[16];
    }
    t->base = base;
    t->basesize = bsize;
    t->at = base * SECT + 512;
    t->active = base ? mbr_active(fs) : 0;
    if (base)
        protect(t, 0, 1);
    protect(t, base + 1, (DL64_LEN - 512 + SECT - 1) / SECT);
    return 0;
}

static int dragonfly_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    struct { uint8_t l[DL64_LEN]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = dragonfly_table_with(fs, t, why, b->l);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- the window transport -------------------------------------------- */

struct window {
    const filsys_io_t *inner;
    uint64_t off, len;                   /* bytes of the disk */
    int nprot;
    uint64_t prot_off[4], prot_end[4];   /* bytes no write may touch */
    int nremap;
    struct { uint32_t bad, len, alt; } remap[];   /* as filsys_label_t's */
};

/* Move n bytes at byte a of the disk through the remap list: runs of good
 * sectors go to the disk as they are, a bad sector to its replacement. */
static int win_xfer(filsys_edition_t *fs, const struct window *w, void *buf,
                    size_t n, uint64_t a, int wr) {
    uint8_t *p = buf;
    while (n) {
        uint64_t s = a / SECT, to = a, run = n;
        int lo = 0, hi = w->nremap;      /* first entry ending after s */
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            if ((uint64_t)w->remap[mid].bad + w->remap[mid].len <= s)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo < w->nremap && w->remap[lo].bad <= s) {
            uint64_t endb = ((uint64_t)w->remap[lo].bad + w->remap[lo].len) * SECT;
            to = (uint64_t)w->remap[lo].alt * SECT + (a - (uint64_t)w->remap[lo].bad * SECT);
            if (run > endb - a)
                run = endb - a;
        } else if (lo < w->nremap && (uint64_t)w->remap[lo].bad * SECT - a < run) {
            run = (uint64_t)w->remap[lo].bad * SECT - a;
        }
        int rc = wr ? w->inner->write(fs, p, run, (off_t)to)
                    : w->inner->read(fs, p, run, (off_t)to);
        if (rc)
            return rc;
        p += run;
        a += run;
        n -= run;
    }
    return 0;
}

static int win_check(const struct window *w, size_t n, off_t off) {
    if (!w || off < 0 || n > w->len || (uint64_t)off > w->len - n)
        return -EINVAL;
    return 0;
}

static int win_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    const struct window *w = fs->io_state;
    int rc = win_check(w, n, off);
    return rc ? rc : win_xfer(fs, w, buf, n, w->off + (uint64_t)off, 0);
}

static int win_write(filsys_edition_t *fs, const void *buf, size_t n, off_t off) {
    const struct window *w = fs->io_state;
    int rc = win_check(w, n, off);
    if (rc)
        return rc;
    if (fs->readonly)
        return -EROFS;
    uint64_t a = w->off + (uint64_t)off, b = a + n;
    for (int i = 0; i < w->nprot; i++)
        if (a < w->prot_end[i] && w->prot_off[i] < b)
            return -EROFS;   /* the label or its tables */
    return win_xfer(fs, w, (void *)buf, n, a, 1);
}

static const filsys_io_t window_io;

static void win_release(filsys_edition_t *fs) {
    struct window *w = fs->io_state;
    if (!w)
        return;
    if (fs->io == &window_io)
        fs->io = w->inner;
    filsys_free(FILSYS_AL_MOUNT, w, sizeof *w + (size_t)w->nremap * sizeof w->remap[0]);
    fs->io_state = NULL;
}

static int win_span(const filsys_edition_t *fs, uint64_t *off, uint64_t *len) {
    const struct window *w = fs->io_state;
    if (!w)
        return -EINVAL;
    *off = w->off;
    *len = w->len;
    return 0;
}

static const filsys_io_t window_io = { win_read, win_write, win_release, win_span };

/* ---- the kinds -------------------------------------------------------- */

static const struct label_kind {
    const char *name;
    int (*table)(filsys_edition_t *fs, filsys_label_t *t, const char **why);
    int (*slices)(filsys_edition_t *fs, const char **why);   /* or these two */
    int (*bind)(filsys_edition_t *fs, int slice, const char **why);
} kinds[] = {
    /* The labels inside an MBR partition come before the MBR itself, and
     * the bare BSD label (found by a search) after every fixed place. */
    { "unixpc",    NULL, unixpc_slices, unixpc_bind },   /* AT&T UNIX PC / 3B1 */
    { "3b2",       b32_table,       NULL, NULL },        /* AT&T 3B2 VTOC */
    { "smi",       smi_table,       NULL, NULL },        /* Sun SPARC */
    { "bsd211",    bsd211_table,    NULL, NULL },        /* 2.11BSD disklabel */
    { "next",      next_table,      NULL, NULL },        /* NeXT, OpenStep, Darwin 0.x */
    { "vtoc",      vtoc_table,      NULL, NULL },        /* SVR4 i386 VTOC */
    { "solaris",   solaris_table,   NULL, NULL },        /* Solaris x86 VTOC */
    { "freebsd",   freebsd_table,   NULL, NULL },        /* in MBR 0xA5 */
    { "dragonfly", dragonfly_table, NULL, NULL },        /* disklabel64 */
    { "openbsd",   openbsd_table,   NULL, NULL },        /* in MBR 0xA6 */
    { "netbsd",    netbsd_table,    NULL, NULL },        /* in MBR 0xA9 */
    { "bsd",       bsd_table,       NULL, NULL },        /* 4.4BSD, no MBR */
    { "mbr",       mbr_table,       NULL, NULL },        /* PC fdisk table */
};
enum { NKINDS = sizeof kinds / sizeof kinds[0] };

static int kind_slices_with(const struct label_kind *k, filsys_edition_t *fs,
                       const char **why, filsys_label_t *t) {
    if (k->slices)
        return k->slices(fs, why);
    int rc = k->table(fs, t, why);
    return rc ? rc : t->mask;
}

static int kind_slices(const struct label_kind *k, filsys_edition_t *fs,
                       const char **why) {
    struct { filsys_label_t t; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = kind_slices_with(k, fs, why, &b->t);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int kind_bind_with(const struct label_kind *k, filsys_edition_t *fs, int slice,
                     const char **why, filsys_label_t *t) {
    if (k->bind)
        return k->bind(fs, slice, why);
    if (!fs->io)
        fs->io = &filsys_io_file;
    int rc = k->table(fs, t, why);
    if (rc)
        return rc;
    uint64_t disk = 0;
    if (filsys_dev_size(fs->fd, &disk))
        return lfail(why, "cannot size the disk", -EIO);
    if ((t->start[slice] + t->size[slice]) * SECT > disk)
        return lfail(why, "slice extends past the disk", -EINVAL);
    int nremap = (t->remap_mask >> slice) & 1 ? t->nremap : 0;
    struct window *w = filsys_alloc(FILSYS_AL_MOUNT,
                                    sizeof *w + (size_t)nremap * sizeof w->remap[0], 1);
    if (!w)
        return lfail(why, "out of memory", -ENOMEM);
    w->nremap = nremap;
    for (int i = 0; i < nremap; i++) {
        w->remap[i].bad = t->remap[i].bad;
        w->remap[i].len = t->remap[i].len;
        w->remap[i].alt = t->remap[i].alt;
    }
    w->inner = fs->io;
    w->off = t->start[slice] * SECT;
    w->len = t->size[slice] * SECT;
    w->nprot = t->nprot;
    for (int i = 0; i < t->nprot; i++) {
        w->prot_off[i] = t->prot_start[i] * SECT;
        w->prot_end[i] = (t->prot_start[i] + t->prot_len[i]) * SECT;
    }
    fs->io_state = w;
    fs->io = &window_io;
    fs->imgsize = w->len;
    if (why)
        *why = NULL;
    return 0;
}

static int kind_bind(const struct label_kind *k, filsys_edition_t *fs, int slice,
                     const char **why) {
    struct { filsys_label_t t; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = kind_bind_with(k, fs, slice, why, &b->t);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* The kind of label fs->label names: -1 for "none", -2 for no such kind. */
static int named_kind(const char *name) {
    if (!strcmp(name, "none"))
        return -1;
    for (int k = 0; k < NKINDS; k++)
        if (!strcmp(kinds[k].name, name))
            return k;
    return -2;
}

static const char *const bad_kind = "unknown disk label kind (unixpc, 3b2, smi, bsd211, next, "
    "vtoc, solaris, freebsd, dragonfly, openbsd, netbsd, bsd, mbr or none)";

int filsys_label_kind_known(const char *name) {
    return named_kind(name) >= 0;
}

/* The kind whose label is on the image, with its slice mask; -ENOENT if none.
 * A kind the user named (fs->label) is the only one read: autodetection is
 * overridden, and "none" is no label, the flat image. */
static int find_kind(filsys_edition_t *fs, const struct label_kind **out,
                     const char **why) {
    if (fs->label) {
        static char msg[64];
        int k = named_kind(fs->label);
        if (k == -2)
            return lfail(why, bad_kind, -EINVAL);
        if (k == -1)
            return lfail(why, "no disk label (label none)", -ENOENT);
        int mask = kind_slices(&kinds[k], fs, why);
        if (mask >= 0)
            *out = &kinds[k];
        else if (mask == -ENOENT) {
            snprintf(msg, sizeof msg, "no %s disk label", kinds[k].name);
            return lfail(why, msg, -ENOENT);
        }
        return mask;
    }
    for (int k = 0; k < NKINDS; k++) {
        int mask = kind_slices(&kinds[k], fs, why);
        if (mask == -ENOENT)
            continue;
        *out = &kinds[k];
        return mask;
    }
    if (why)
        *why = "no disk label";
    return -ENOENT;
}

int filsys_label_slices(filsys_edition_t *fs, const char **kind, const char **why) {
    const struct label_kind *k = NULL;
    int mask = find_kind(fs, &k, why);
    if (kind)
        *kind = k ? k->name : NULL;
    return mask;
}

int filsys_label_bind(filsys_edition_t *fs, int slice, const char **why) {
    const struct label_kind *k = NULL;
    int mask = find_kind(fs, &k, why);
    if (mask < 0)
        return mask;
    if (slice < 0 || slice >= FILSYS_NSLICE || !(mask & (1 << slice))) {
        if (why)
            *why = "the disk label has no such slice";
        return -ENOENT;
    }
    return kind_bind(k, fs, slice, why);
}

static int filsys_detect_slice_with(filsys_detect_t *out, int fd, uint64_t offset,
                        uint64_t size, int slice, const char *label, int filter,
                        const char **why, filsys_edition_t *ed) {
    if (slice == FILSYS_SLICE_NONE)
        return filsys_detect(out, fd, offset, size, filter, why);
    memset(ed, 0, sizeof *ed);
    ed->fd = fd;
    ed->io = &filsys_io_file;
    ed->label = label;
    if (filsys_label_bind(ed, slice, why))
        return -1;
    int rc = filsys_detect_io(out, ed, fd, 0, ed->imgsize, filter, why);
    filsys_io_release(ed);
    return rc;
}

int filsys_detect_slice(filsys_detect_t *out, int fd, uint64_t offset,
                        uint64_t size, int slice, const char *label, int filter,
                        const char **why) {
    struct { filsys_edition_t ed; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = filsys_detect_slice_with(out, fd, offset, size, slice, label, filter, why, &b->ed);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int filsys_label_pick_with(int fd, const char *label, int filter, int *slice,
                      const char **why, filsys_label_t *t, filsys_edition_t *ed, filsys_detect_t *det) {
    static char msg[256];
    memset(ed, 0, sizeof *ed);
    ed->fd = fd;
    ed->io = &filsys_io_file;
    ed->label = label;
    const char *kind = NULL;
    int mask = filsys_label_slices(ed, &kind, why);

    if (*slice != FILSYS_SLICE_NONE) {
        if (mask == -ENOENT) {
            if (why && !label)
                *why = "slice= given, but the image has no disk label";
            return -EINVAL;
        }
        if (mask < 0)
            return mask;
        if (*slice < 0 || *slice >= FILSYS_NSLICE || !(mask & (1 << *slice))) {
            if (why)
                *why = "the disk label has no such slice";
            return -ENOENT;
        }
        return 0;
    }
    if (mask == -ENOENT && label && strcmp(label, "none"))
        return mask;         /* the label named is not there: say so */
    if (mask == -ENOENT)
        return 0;            /* no label: the flat image */
    if (mask < 0)
        return mask;         /* a label, but damaged: say so, do not guess */

    int found = FILSYS_SLICE_NONE, n = 0, fmask = 0;
    int why_slice = -1;          /* the first slice that failed, and why: a */
    const char *why_first = NULL;   /* refused bad-block table fails them all */
    for (int s = 0; s < FILSYS_NSLICE; s++) {
        if (!(mask & (1 << s)))
            continue;
        const char *w = NULL;
        if (filsys_detect_slice(det, fd, 0, 0, s, label, filter, &w) != 0) {
            if (w && !why_first) {
                why_first = w;
                why_slice = s;
            }
            continue;
        }
        fmask |= 1 << s;
    }
    /* A BSD raw partition (c, or NetBSD's d) and a VTOC backup slice start
     * where the first slice may, and hold it: one filesystem found twice.
     * The smaller slice is the one meant, so a slice that encloses another
     * found at the same start is dropped. */
    if ((fmask & (fmask - 1)) && filsys_label_read(fd, label, t, NULL) == 0)
        for (int s = 0; s < FILSYS_NSLICE; s++)
            for (int r = 0; r < FILSYS_NSLICE; r++)
                if (r != s && (fmask & (1 << s)) && (fmask & (1 << r)) &&
                    t->start[r] == t->start[s] && t->size[r] < t->size[s])
                    fmask &= ~(1 << s);
    char list[4 * FILSYS_NSLICE] = "";
    size_t len = 0;
    for (int s = 0; s < FILSYS_NSLICE; s++)
        if (fmask & (1 << s)) {
            found = s;
            n++;
            len += (size_t)snprintf(list + len, sizeof list - len, " %d", s);
        }
    if (n == 1) {
        *slice = found;
        return 0;
    }
    if (n == 0 && !label) {
        /* A filesystem's own boot block can look like a label (a PC boot
         * sector carries 0xAA55): with no filesystem in any slice, the
         * flat image is the reading left. */
        const char *w = NULL;
        uint64_t size = 0;
        if (filsys_dev_size(fd, &size) == 0 &&
            filsys_detect(det, fd, 0, size, filter, &w) == 0)
            return 0;
    }
    if (n == 0 && why_first)
        snprintf(msg, sizeof msg, "%s disk label, but no filesystem in any slice "
                 "(slice %d: %s)", kind, why_slice, why_first);
    else if (n == 0)
        snprintf(msg, sizeof msg, "%s disk label, but no filesystem in any slice", kind);
    else
        snprintf(msg, sizeof msg, "%s disk label with filesystems in slices%s; "
                 "name one with slice=N", kind, list);
    if (why)
        *why = msg;
    return n == 0 ? -ENOENT : -EINVAL;
}

int filsys_label_pick(int fd, const char *label, int filter, int *slice,
                      const char **why) {
    struct { filsys_label_t t; filsys_edition_t ed; filsys_detect_t det; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = filsys_label_pick_with(fd, label, filter, slice, why, &b->t, &b->ed, &b->det);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- reading a label whole (disklabel.filsys) ------------------------- */

/* The UNIX PC label as a table: slices in whole tracks of the disk. */
static int unixpc_table_with(filsys_edition_t *fs, filsys_label_t *t, const char **why, uint8_t *sec) {
    unixpc_vhb_t v;
    if (rd(fs, sec, (UNIXPC_VHB), 0))
        return -ENOENT;
    int rc = unixpc_parse_vhb(sec, &v, why);
    if (rc)
        return rc;
    memset(t, 0, sizeof *t);
    t->cyls = v.cyls;
    t->heads = v.heads;
    t->sects = v.psectrk;
    t->floppy = v.floppy;
    t->bootat = v.loader_blk;
    t->bootlen = (uint32_t)v.loader_len * 1024;
    /* The label iv writes from a description, exactly: name, geometry,
     * flags, bad-block table and slices (the first that fits: FDnl and
     * FD28nl are one description under two names). */
    for (size_t i = 0; i < sizeof unixpc_iv / sizeof unixpc_iv[0] && !t->iv; i++) {
        const unixpc_iv_t *d = &unixpc_iv[i];
        char name[7] = { 0 };
        memcpy(name, sec + 8, 6);
        int same = !strcmp(name, d->name) && v.cyls == d->cyls && v.heads == d->heads &&
                   v.psectrk == d->sects && v.flags == (0x08 | d->flags) &&
                   sec[23] == d->step && v.bbt_len == d->bbt && (!d->bbt || v.bbt_blk == 1);
        for (int s = 1; s < UNIXPC_NSLICE && same; s++)
            same = v.part_start[s] == (s <= 3 ? d->start[s - 1] : 0);
        if (same)
            t->iv = (int)i + 1;
    }
    for (int i = 0; i < UNIXPC_NSLICE; i++) {
        uint32_t origin, nblocks;
        if (unixpc_slice(&v, i, &origin, &nblocks, NULL))
            continue;
        uint32_t tracks = (nblocks + v.blocks_per_track - 1) / v.blocks_per_track;
        t->mask |= 1 << i;
        t->start[i] = (uint64_t)v.part_start[i] * v.psectrk;
        t->size[i] = (uint64_t)tracks * v.psectrk;
    }
    protect(t, 0, 1);
    return 0;
}

static int unixpc_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    struct { uint8_t sec[UNIXPC_VHB]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = unixpc_table_with(fs, t, why, b->sec);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int filsys_label_read_with(int fd, const char *label, filsys_label_t *out, const char **why, filsys_edition_t *ed) {
    memset(ed, 0, sizeof *ed);
    ed->fd = fd;
    ed->io = &filsys_io_file;
    ed->label = label;
    int only = label ? named_kind(label) : -3;
    if (only == -2)
        return lfail(why, bad_kind, -EINVAL);
    if (only == -1)
        return lfail(why, "no disk label (label none)", -ENOENT);
    for (int k = 0; k < NKINDS; k++) {
        if (only >= 0 && k != only)
            continue;
        int rc = kinds[k].table ? kinds[k].table(ed, out, why)
                                : unixpc_table(ed, out, why);
        if (rc == -ENOENT)
            continue;
        if (rc == 0)
            out->kind = kinds[k].name;
        return rc;
    }
    if (only >= 0) {
        static char msg[64];
        snprintf(msg, sizeof msg, "no %s disk label", kinds[only].name);
        return lfail(why, msg, -ENOENT);
    }
    return lfail(why, "no disk label", -ENOENT);
}

int filsys_label_read(int fd, const char *label, filsys_label_t *out, const char **why) {
    struct { filsys_edition_t ed; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = filsys_label_read_with(fd, label, out, why, &b->ed);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- writing a label ---------------------------------------------------- */

/* Resolve the spec against the disk: sizes of 0 run to the next start or
 * the end; every slice must lie on the disk.  `first` is the lowest
 * numbered slice the kind has. */
static int resolve(filsys_label_t *t, uint64_t disk, int nslice, const char **why) {
    static char msg[96];
    if (t->mask & ~((1 << nslice) - 1)) {
        snprintf(msg, sizeof msg, "this label has slices 0 to %d only", nslice - 1);
        return lfail(why, msg, -EINVAL);
    }
    for (int i = 0; i < nslice; i++) {
        if (!(t->mask & (1 << i)))
            continue;
        if (t->size[i] == 0) {
            uint64_t next = disk;
            for (int j = 0; j < nslice; j++)
                if ((t->mask & (1 << j)) && t->start[j] > t->start[i] &&
                    t->start[j] < next)
                    next = t->start[j];
            t->size[i] = next > t->start[i] ? next - t->start[i] : 0;
        }
        if (t->size[i] == 0 || t->start[i] >= disk || t->size[i] > disk - t->start[i]) {
            snprintf(msg, sizeof msg, "slice %d does not fit on the disk "
                     "(%llu sectors)", i, (unsigned long long)disk);
            return lfail(why, msg, -EINVAL);
        }
    }
    return 0;
}

static int wr(int fd, const void *buf, size_t n, uint64_t off) {
    return filsys_pwrite(fd, buf, n, off) == (ssize_t)n ? 0 : -EIO;
}

/* Sector 0 as it is (its boot code kept), or zeros past the end. */
static void read0(int fd, uint8_t sec[SECT]) {
    if (filsys_pread(fd, sec, SECT, 0) != (ssize_t)SECT)
        memset(sec, 0, SECT);
}

/* New boot code over the code part of an MBR's sector 0: at most 446
 * bytes, or a whole boot sector (512 bytes, signature 0x55AA), whose
 * partition table is replaced by the label's. */
static int mbr_boot(const filsys_label_t *t, uint8_t sec[SECT], const char **why) {
    if (!t->boot)
        return 0;
    uint32_t n = t->bootlen;
    if (n == SECT && bo_get16le(t->boot + 510) == 0xAA55)
        n = 446;
    if (n > 446)
        return lfail(why, "MBR boot code is at most 446 bytes, or a 512-byte boot "
                     "sector ending in 0x55AA", -EINVAL);
    memset(sec, 0, 446);
    memcpy(sec, t->boot, n);
    return 0;
}

int filsys_label_iv(const char *desc, filsys_label_t *t, const char **why) {
    for (size_t i = 0; i < sizeof unixpc_iv / sizeof unixpc_iv[0]; i++) {
        const unixpc_iv_t *d = &unixpc_iv[i];
        if (strcmp(desc, d->desc))
            continue;
        memset(t, 0, sizeof *t);
        t->cyls = d->cyls;
        t->heads = d->heads;
        t->sects = d->sects;
        t->floppy = d->floppy;
        t->iv = (int)i + 1;
        for (int s = 0; s < 3 && d->start[s]; s++) {
            t->mask |= 1 << (s + 1);
            t->start[s + 1] = (uint64_t)d->start[s] * d->sects;
        }
        return 0;
    }
    return lfail(why, "no such iv description (disklabel.filsys -d list)", -ENOENT);
}

const char *filsys_label_iv_name(const filsys_label_t *t) {
    return t->iv > 0 && (size_t)t->iv <= sizeof unixpc_iv / sizeof unixpc_iv[0]
           ? unixpc_iv[t->iv - 1].desc : NULL;
}

void filsys_label_iv_list(FILE *f) {
    for (size_t i = 0; i < sizeof unixpc_iv / sizeof unixpc_iv[0]; i++) {
        const unixpc_iv_t *d = &unixpc_iv[i];
        fprintf(f, "%-15s %-8s %4u/%u/%-2u %s%s%s\n", d->desc, d->floppy ? "floppy" : "disk",
                d->cyls, d->heads, d->sects, d->name,
                *d->loader ? ", loader " : "", d->loader);
    }
}

static int write_unixpc_with(int fd, filsys_label_t *t, uint64_t disk, const char **why, uint8_t *sec, uint8_t *b) {
    static char msg[96];
    uint32_t spt = t->sects;
    const unixpc_iv_t *iv = t->iv > 0 && (size_t)t->iv <= sizeof unixpc_iv / sizeof unixpc_iv[0]
                            ? &unixpc_iv[t->iv - 1] : NULL;
    if (!t->cyls || !t->heads || spt < 2 || t->cyls > 65535 || t->heads > 65535 ||
        (uint64_t)t->heads * spt > 65535)
        return lfail(why, "the UNIX PC label needs a geometry (-g cyls/heads/sectors)",
                     -EINVAL);
    uint64_t tracks = (uint64_t)t->cyls * t->heads;
    if (tracks * spt > disk)
        return lfail(why, "the disk is smaller than its geometry", -EINVAL);
    int floppy = iv ? iv->floppy : unixpc_floppy_geometry(t->cyls, t->heads, spt);
    /* A floppy with no slice given gets iv's FDnl table: slice 1, the
     * filesystem, from track 1 to the end. */
    if (floppy && !(t->mask & ~1)) {
        t->mask |= 2;
        t->start[1] = spt;
        t->size[1] = 0;
    }
    t->mask |= 1;               /* slice 0, the whole disk, is always there */
    t->start[0] = 0;
    t->size[0] = tracks * spt;
    int rc = resolve(t, tracks * spt, UNIXPC_NSLICE, why);
    if (rc)
        return rc;
    /* The home block is the 1024-byte logical block 0; its second sector
     * (cpio's fields, on a floppy) is kept and counted in the checksum. */
    memset(sec, 0, (UNIXPC_VHB));
    if (filsys_pread(fd, sec + SECT, SECT, SECT) < 0)
        return lfail(why, "cannot read sector 1", -EIO);
    bo_put32be(sec, UNIXPC_MAGIC);
    /* iv names a disk after its description: every floppy description
     * (type FD) says "Floppy" and single density, so no density flag.  The
     * 3.51 Diagnostic Disk, which initialized most hard disks, names one
     * "WINCHESTER" cut to six (disktst.c, disksub.c). */
    if (iv)
        memcpy(sec + 8, iv->name, strlen(iv->name));
    else
        memcpy(sec + 8, floppy ? "Floppy" : "WINCHE", 6);
    bo_put16be(sec + 14, (uint16_t)t->cyls);
    bo_put16be(sec + 16, (uint16_t)t->heads);
    bo_put16be(sec + 18, (uint16_t)spt);
    bo_put16be(sec + 20, (uint16_t)(t->heads * spt));
    sec[22] = (uint8_t)(0x08 | (iv ? iv->flags : 0));   /* new-style table: start tracks */
    sec[23] = iv ? iv->step : 0;
    /* iv will not make a disk with an odd sector count (a spare in every
     * track) without a bad-block table; it puts it at logical block 1. */
    uint8_t bbt = iv ? iv->bbt : (uint8_t)(spt & 1);
    if (bbt) {
        bo_put32be(sec + 96, 1);
        bo_put16be(sec + 100, bbt);
    }
    /* The loader (iv's initResv): from the block after the bad-block table,
     * in whole 1024-byte blocks, and it must end before the first slice. */
    uint32_t bpt = (spt - (spt & 1)) / 2, ldr = 1u + bbt, nldr = 0;
    if (t->boot) {
        uint64_t first = tracks;
        for (int i = 1; i < UNIXPC_NSLICE; i++)
            if ((t->mask & (1 << i)) && t->start[i] / spt < first)
                first = t->start[i] / spt;
        nldr = (t->bootlen + 1023) / 1024;
        if (!nldr || nldr > 0xffff || ldr + nldr > first * bpt)
            return lfail(why, "the loader does not fit between the bad-block table and "
                         "the first slice", -EINVAL);
        bo_put32be(sec + 90, ldr);
        bo_put16be(sec + 94, (uint16_t)nldr);
    }
    bo_put16be(sec + 24, SECT);
    for (int i = 1; i < UNIXPC_NSLICE; i++) {
        if (!(t->mask & (1 << i)))
            continue;
        /* A new-style slice is a start track; it runs to the next one. */
        uint64_t end = t->start[i] + t->size[i], next = tracks * spt;
        for (int j = 1; j < UNIXPC_NSLICE; j++)
            if ((t->mask & (1 << j)) && t->start[j] > t->start[i] && t->start[j] < next)
                next = t->start[j];
        if (t->start[i] % spt || t->start[i] < spt || end != next) {
            snprintf(msg, sizeof msg, "slice %d: a UNIX PC slice starts on a track "
                     "after track 0 and runs to the next slice or the end", i);
            return lfail(why, msg, -EINVAL);
        }
        bo_put32be(sec + 26 + 4 * i, (uint32_t)(t->start[i] / spt));
    }
    uint32_t sum = 0;
    for (int i = 0; i < UNIXPC_VHB; i += 4)
        sum += bo_get32be(sec + i);
    bo_put32be(sec + 4, 0xffffffffu - sum);
    /* An empty table (iv's initBBT): no cells, the checksum word -1.
     * Logical block 1 is sectors 2 and 3 of track 0. */
    /* A logical block is two sectors of one track; a track's spare (an odd
     * count) is skipped. */
    for (uint32_t i = 0; i < (uint32_t)bbt + nldr; i++) {
        uint32_t blk = 1 + i;
        memset(b, 0, (UNIXPC_VHB));
        if (i < bbt)
            bo_put32be(b, 0xffffffffu);
        else if ((uint64_t)(i - bbt) * 1024 < t->bootlen) {
            uint32_t off = (i - bbt) * 1024, n = t->bootlen - off;
            memcpy(b, t->boot + off, n < 1024 ? n : 1024);
        }
        uint64_t s = (uint64_t)(blk / bpt) * spt + 2 * (blk % bpt);
        if ((rc = wr(fd, b, (UNIXPC_VHB), s * SECT)))
            return rc;
    }
    return wr(fd, sec, UNIXPC_VHB, 0);
}

static int write_unixpc(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
    struct { uint8_t sec[UNIXPC_VHB]; uint8_t b[UNIXPC_VHB]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = write_unixpc_with(fd, t, disk, why, b->sec, b->b);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* An MBR entry; CHS from the geometry when it fits, else the LBA marker. */
static void mbr_entry(uint8_t *e, const filsys_label_t *t, uint8_t boot,
                      uint8_t type, uint64_t start, uint64_t size) {
    memset(e, 0, 16);
    e[0] = boot;
    e[4] = type;
    for (int end = 0; end < 2; end++) {
        uint64_t lba = end ? start + size - 1 : start;
        uint8_t *c = e + (end ? 5 : 1);
        uint32_t hs = t->heads * t->sects;
        if (t->heads && t->sects && t->heads <= 255 && t->sects <= 63 &&
            lba / hs < 1024) {
            uint32_t cyl = (uint32_t)(lba / hs), r = (uint32_t)(lba % hs);
            c[0] = (uint8_t)(r / t->sects);
            c[1] = (uint8_t)((r % t->sects + 1) | ((cyl >> 2) & 0xc0));
            c[2] = (uint8_t)cyl;
        } else {
            c[0] = 254; c[1] = 0xff; c[2] = 0xff;
        }
    }
    bo_put32le(e + 8, (uint32_t)start);
    bo_put32le(e + 12, (uint32_t)size);
}

static int check32(const filsys_label_t *t, int n, const char **why) {
    for (int i = 0; i < n; i++)
        if ((t->mask & (1 << i)) && t->start[i] + t->size[i] > 0xffffffffu)
            return lfail(why, "a slice ends past sector 2^32", -EINVAL);
    return 0;
}

/* The label of kind `table` already on fd, if any, into *old.  0 if there
 * is one. */
static int existing_with(int fd, int (*table)(filsys_edition_t *, filsys_label_t *, const char **),
                    filsys_label_t *old, filsys_edition_t *ed) {
    memset(ed, 0, sizeof *ed);
    ed->fd = fd;
    ed->io = &filsys_io_file;
    const char *w = NULL;
    return table(ed, old, &w);
}

static int existing(int fd, int (*table)(filsys_edition_t *, filsys_label_t *, const char **),
                    filsys_label_t *old) {
    struct { filsys_edition_t ed; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = existing_with(fd, table, old, &b->ed);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int write_mbr_with(int fd, filsys_label_t *t, uint64_t disk, const char **why, uint8_t *sec, filsys_label_t *old) {
    if (t->mask & 1)
        return lfail(why, "MBR slices are 1 to 4", -EINVAL);
    for (int i = 1; i <= 4; i++)
        if ((t->mask & (1 << i)) && t->start[i] == 0)
            return lfail(why, "an MBR slice cannot start at sector 0", -EINVAL);
    for (int i = 1; i <= 4; i++) {
        unsigned type = (t->mask & (1 << i)) ? t->type[i] : 0;
        if (type > 0xff || type == 0x05 || type == 0x0f || type == 0x85)
            return lfail(why, "an MBR type is one byte, and not an extended partition's "
                         "(5, 0x0f, 0x85)", -EINVAL);
    }
    int rc = resolve(t, disk, 5, why);
    if (rc || (rc = check32(t, 5, why)))
        return rc;
    for (int i = 1; i <= 4; i++)
        for (int j = i + 1; j <= 4; j++)
            if ((t->mask & (1 << i)) && (t->mask & (1 << j)) &&
                t->start[i] < t->start[j] + t->size[j] &&
                t->start[j] < t->start[i] + t->size[i])
                return lfail(why, "MBR slices overlap", -EINVAL);
    /* Not given: the active entry on the disk stays, if the table keeps it. */
    int active = t->active;
    if (active > 0 && !(t->mask & (1 << active)))
        return lfail(why, "the active partition is not one of the slices", -EINVAL);
    if (!active) {
        if (existing(fd, mbr_table, old) == 0 && old->active > 0)
            active = old->active;
    }
    read0(fd, sec);
    if ((rc = mbr_boot(t, sec, why)))
        return rc;
    memset(sec + 446, 0, 64);
    for (int i = 1; i <= 4; i++)
        if (t->mask & (1 << i))
            mbr_entry(sec + 446 + 16 * (i - 1), t, i == active ? 0x80 : 0,
                      (uint8_t)(t->type[i] ? t->type[i] : 99), t->start[i], t->size[i]);
    bo_put16le(sec + 510, 0xAA55);
    return wr(fd, sec, SECT, 0);
}

static int write_mbr(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
    struct { uint8_t sec[SECT]; filsys_label_t old; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = write_mbr_with(fd, t, disk, why, b->sec, &b->old);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* An MBR with one active UNIX partition (slice 0 of the VTOC), pdinfo in
 * its sector 29 and the VTOC after it in the same sector, as SVR4's hd.c
 * reads them. */
static int write_vtoc_with(int fd, filsys_label_t *t, uint64_t disk, const char **why, uint8_t *mbr, uint8_t *pd) {
    if (!(t->mask & 1)) {
        /* Slice 0 is the UNIX partition: by default from the second track
         * (sector 1 without a geometry) to the end of the disk. */
        t->mask |= 1;
        t->start[0] = t->sects ? t->sects : 1;
        t->size[0] = disk > t->start[0] ? disk - t->start[0] : 0;
    } else if (t->size[0] == 0 && disk > t->start[0]) {
        t->size[0] = disk - t->start[0];   /* the partition holds the others */
    }
    if (t->start[0] == 0)
        return lfail(why, "VTOC slice 0 (the UNIX partition) cannot start at sector 0",
                     -EINVAL);
    int rc = resolve(t, disk, 16, why);
    if (rc || (rc = check32(t, 16, why)))
        return rc;
    uint64_t base = t->start[0], end = base + t->size[0];
    if (t->size[0] < 31)
        return lfail(why, "VTOC slice 0 is too small to hold pdinfo", -EINVAL);
    int nparts = 1;
    for (int i = 1; i < 16; i++) {
        if (!(t->mask & (1 << i)))
            continue;
        if (t->start[i] < base || t->start[i] + t->size[i] > end)
            return lfail(why, "a VTOC slice lies outside slice 0", -EINVAL);
        nparts = i + 1;
    }
    if (t->active > 1)
        return lfail(why, "a VTOC disk's MBR has one partition, entry 1", -EINVAL);
    read0(fd, mbr);
    if ((rc = mbr_boot(t, mbr, why)))
        return rc;
    memset(mbr + 446, 0, 64);
    mbr_entry(mbr + 446, t, t->active < 0 ? 0 : 0x80, 99, base, t->size[0]);
    bo_put16le(mbr + 510, 0xAA55);

    memset(pd, 0, (SECT));
    bo_put32le(pd + 4, 0xCA5E600Du);       /* sanity */
    bo_put32le(pd + 8, 1);                 /* version */
    bo_put32le(pd + 24, t->cyls);
    bo_put32le(pd + 28, t->heads);
    bo_put32le(pd + 32, t->sects);
    bo_put32le(pd + 36, SECT);
    bo_put32le(pd + 84, 29 * SECT + 128);  /* vtoc_ptr: after pdinfo */
    bo_put16le(pd + 88, 316);              /* vtoc_len */
    uint8_t *v = pd + 128;
    bo_put32le(v, 0x600DDEEEu);
    bo_put32le(v + 4, 1);
    memcpy(v + 8, "filsys", 6);
    bo_put16le(v + 16, (uint16_t)nparts);
    for (int i = 0; i < nparts; i++) {
        if (!(t->mask & (1 << i)))
            continue;
        uint8_t *e = v + 60 + 12 * i;
        bo_put16le(e, t->type[i] ? t->type[i] : (i == 0 ? 5 : 4)); /* V_BACKUP, V_USR */
        bo_put16le(e + 2, 0x200);                                  /* V_VALID */
        bo_put32le(e + 4, (uint32_t)t->start[i]);
        bo_put32le(e + 8, (uint32_t)t->size[i]);
    }
    if ((rc = wr(fd, mbr, SECT, 0)))
        return rc;
    return wr(fd, pd, SECT, (base + 29) * SECT);
}

static int write_vtoc(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
    struct { uint8_t mbr[SECT]; uint8_t pd[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = write_vtoc_with(fd, t, disk, why, b->mbr, b->pd);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* A new label puts logical sector 0 a cylinder in, as AT&T's disks have it.
 * Over a 3B2 label, what the command does not give is kept: logical sector 0,
 * the rest of the pdsector, the boot words, the volume name, the times, and
 * the flags of a slice that starts where it did. */
static int write_3b2_with(int fd, filsys_label_t *t, uint64_t disk, const char **why, uint8_t *pd, uint8_t *v) {
    if (t->boot)
        return lfail(why, "a 3B2 label takes no boot code", -EINVAL);
    int keep = filsys_pread(fd, pd, SECT, 0) == (ssize_t)SECT &&
               bo_get32be(pd + 4) == 0xCA5E600Du;
    int geom = t->cyls && t->heads && t->sects;
    if (!keep && !geom)
        return lfail(why, "a new 3B2 label needs a geometry (-g cyls/heads/sectors)",
                     -EINVAL);
    uint64_t ls = keep ? bo_get32be(pd + 40) : (uint64_t)t->heads * t->sects;
    if (ls + 2 > disk || ls > UINT32_MAX)
        return lfail(why, "the disk is too small for a 3B2 label", -EINVAL);
    int rc = resolve(t, disk, B32_NPART, why);
    if (rc || (rc = check32(t, B32_NPART, why)))
        return rc;
    for (int i = 0; i < B32_NPART; i++)
        if ((t->mask & (1 << i)) && t->start[i] < ls)
            return lfail(why, "a 3B2 slice cannot start before logical sector 0 "
                         "(one cylinder in on a new label)", -EINVAL);
    int old = keep && filsys_pread(fd, v, SECT, (ls + 1) * SECT) == (ssize_t)SECT &&
              bo_get32be(v + 12) == 0x600DDEEEu;
    if (!keep) {
        memset(pd, 0, (SECT));
        bo_put32be(pd + 4, 0xCA5E600Du);
        bo_put32be(pd + 8, 1);
        bo_put32be(pd + 36, SECT);
        bo_put32be(pd + 40, (uint32_t)ls);
    }
    if (geom) {
        bo_put32be(pd + 24, t->cyls);
        bo_put32be(pd + 28, t->heads);
        bo_put32be(pd + 32, t->sects);
    }
    if (!old) {
        memset(v, 0, (SECT));
        bo_put32be(v + 16, 1);                             /* v_version */
        bo_put16be(v + 28, SECT);
    }
    bo_put32be(v + 12, 0x600DDEEEu);
    bo_put16be(v + 30, B32_NPART);
    for (int i = 0; i < B32_NPART; i++) {
        uint8_t *e = v + B32_PART + 12 * i;
        if (!(t->mask & (1 << i))) {
            if (bo_get32be(e + 8))      /* an empty entry is left as it is */
                memset(e, 0, 12);
            continue;
        }
        uint32_t start = (uint32_t)(t->start[i] - ls);
        int same = old && bo_get32be(e + 8) && bo_get32be(e + 4) == start;
        unsigned tag = t->type[i];
        bo_put16be(e, (uint16_t)tag);
        if (!same)      /* V_UNMNT: the whole disk, boot, swap and backup */
            bo_put16be(e + 2, tag == 0 || tag == 1 || tag == 3 || tag == 5);
        bo_put32be(e + 4, start);
        bo_put32be(e + 8, (uint32_t)t->size[i]);
    }
    if ((rc = wr(fd, v, SECT, (ls + 1) * SECT)))
        return rc;
    return wr(fd, pd, SECT, 0);
}

static int write_3b2(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
    struct { uint8_t pd[SECT]; uint8_t v[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = write_3b2_with(fd, t, disk, why, b->pd, b->v);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* Sector 1, as a PDP-11 stores it. */
static int write_bsd211_with(int fd, filsys_label_t *t, uint64_t disk, const char **why, uint8_t *l, uint8_t *b0) {
    /* d_nsectors, d_ntracks, d_ncylinders and d_secpercyl are 16-bit words. */
    if (t->cyls > 0xffff || t->heads > 0xffff || t->sects > 0xffff ||
        (uint64_t)t->heads * t->sects > 0xffff)
        return lfail(why, "the 2.11BSD label cannot hold this geometry", -EINVAL);
    int rc = resolve(t, disk, 8, why);
    if (rc || (rc = check32(t, 8, why)))
        return rc;
    /* Over a 2.11BSD label, what the command does not give is kept: the
     * drive's type and names (4 to 37) and its data, d_rpm, d_interleave,
     * the skews and the rest (52 to 107).  Else they are zero and the type
     * name is "filsys". */
    if (filsys_pread(fd, l, SECT, SECT) != (ssize_t)SECT || bo_get32me(l) != 0x82564557u ||
        bo_get32me(l + 108) != 0x82564557u) {
        memset(l, 0, (SECT));
        memcpy(l + 6, "filsys", 6);        /* d_typename */
    }
    memset(l + 112, 0, SECT - 112);        /* the checksum, counts and partitions */
    bo_put32me(l, 0x82564557u);
    bo_put16le(l + 38, SECT);              /* d_secsize */
    bo_put16le(l + 40, (uint16_t)t->sects);
    bo_put16le(l + 42, (uint16_t)t->heads);
    bo_put16le(l + 44, (uint16_t)t->cyls);
    bo_put16le(l + 46, (uint16_t)(t->heads * t->sects));
    /* d_secperunit: the geometry's sectors, as 2.11BSD's labels give it
     * (an image may be shorter: simh grows it), else the disk's */
    uint64_t unit = (uint64_t)t->cyls * t->heads * t->sects;
    if (!unit)
        unit = disk;
    bo_put32me(l + 48, (uint32_t)(unit > 0xffffffffu ? 0xffffffffu : unit));
    bo_put32me(l + 108, 0x82564557u);
    int npart = 0;                         /* d_npartitions: to the last one used */
    for (int i = 0; i < 8; i++)
        if (t->mask & (1 << i))
            npart = i + 1;
    bo_put16le(l + 114, (uint16_t)npart);
    bo_put16le(l + 116, 512);              /* d_bbsize */
    bo_put16le(l + 118, 1024);             /* d_sbsize */
    for (int i = 0; i < 8; i++) {
        if (!(t->mask & (1 << i)))
            continue;
        uint8_t *e = l + 120 + 12 * i;
        bo_put32me(e, (uint32_t)t->size[i]);
        bo_put32me(e + 4, (uint32_t)t->start[i]);
        bo_put16le(e + 8, 1024);           /* p_fsize */
        e[10] = (uint8_t)(t->type[i] ? t->type[i] : 5);   /* FS_V71K */
        e[11] = 1;                         /* p_frag */
    }
    /* dkcksum: the 16-bit words up to the end of the last partition */
    uint16_t x = 0;
    for (int i = 0; i < 120 + 12 * npart; i += 2)
        x ^= bo_get16le(l + i);
    bo_put16le(l + 112, x);
    /* The boot block: sector 0, before the label. */
    if (t->boot) {
        if (t->bootlen > SECT)
            return lfail(why, "a 2.11BSD boot block is at most 512 bytes", -EINVAL);
        memset(b0, 0, (SECT));
        memcpy(b0, t->boot, t->bootlen);
        if ((rc = wr(fd, b0, SECT, 0)))
            return rc;
    }
    return wr(fd, l, SECT, SECT);
}

static int write_bsd211(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
    struct { uint8_t l[SECT]; uint8_t b0[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = write_bsd211_with(fd, t, disk, why, b->l, b->b0);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* ---- writing the SMI, Solaris, BSD and DragonFly labels ---------------- */

/* The MBR partition a nested label lives in: slice `whole` when the
 * command gives it, else the old label's, else the MBR's partition of one of
 * `types` already there (a label is written into it), else from the second
 * track (or sector 63 with no geometry) to the end of the disk. */
static int host_part_with(int fd, const uint8_t *types, filsys_label_t *t,
                     const filsys_label_t *old, int have_old, int whole, uint64_t disk,
                     uint64_t *base, uint64_t *size, const char **why, filsys_edition_t *ed) {
    memset(ed, 0, sizeof *ed);
    ed->fd = fd;
    ed->io = &filsys_io_file;
    if (whole >= 0 && (t->mask & (1 << whole))) {
        *base = t->start[whole];
        *size = t->size[whole] ? t->size[whole] : disk - (*base < disk ? *base : disk);
    } else if (have_old && old->base) {
        *base = old->base;
        *size = old->basesize;
    } else if (mbr_find(ed, types, base, size) == 0) {
        ;                       /* the partition is there; the label is new */
    } else {
        *base = t->sects ? t->sects : 63;
        *size = disk > *base ? disk - *base : 0;
    }
    if (*base == 0 || *size < 16 || *base + *size > disk || *base + *size > 0xffffffffu)
        return lfail(why, "the MBR partition for the label does not fit on the disk", -EINVAL);
    return 0;
}

static int host_part(int fd, const uint8_t *types, filsys_label_t *t,
                     const filsys_label_t *old, int have_old, int whole, uint64_t disk,
                     uint64_t *base, uint64_t *size, const char **why) {
    struct { filsys_edition_t ed; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = host_part_with(fd, types, t, old, have_old, whole, disk, base, size, why, &b->ed);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* The four active flags: entry `active` (1 to 4) alone, or none (-1). */
static int set_active(uint8_t sec[SECT], int active, const char **why) {
    if (active > 0 && !sec[446 + 16 * (active - 1) + 4])
        return lfail(why, "the active partition's MBR entry is empty", -EINVAL);
    for (int i = 0; i < 4; i++)
        sec[446 + 16 * i] = i + 1 == active ? 0x80 : 0;
    return 0;
}

/* Sector 0 as an MBR whose partition of system id `type` is [base, size):
 * the old entry of that type (or the first free one) is replaced, entries
 * that do not overlap it are kept, the boot code is kept or replaced by -b.
 * t->active says which entry is active; not given, ours is, or the flags
 * stay when the entry is already there. */
static int mbr_put_with(int fd, const filsys_label_t *t, uint8_t type, uint64_t base,
                   uint64_t size, const char **why, uint8_t *sec) {
    read0(fd, sec);
    int rc = mbr_boot(t, sec, why);
    if (rc)
        return rc;
    int valid = bo_get16le(sec + 510) == 0xAA55, slot = -1;
    /* The entry as it is already there: kept byte for byte (its CHS fields
     * and the active flags are the disk's own business). */
    for (int i = 0; i < 4 && valid; i++) {
        const uint8_t *e = sec + 446 + 16 * i;
        if (e[4] == type && bo_get32le(e + 8) == base && bo_get32le(e + 12) == size) {
            if (t->active && (rc = set_active(sec, t->active, why)))
                return rc;
            return wr(fd, sec, SECT, 0);
        }
    }
    for (int i = 0; i < 4; i++) {
        uint8_t *e = sec + 446 + 16 * i;
        if (!valid) {
            memset(e, 0, 16);
            continue;
        }
        uint64_t rel = bo_get32le(e + 8), num = bo_get32le(e + 12);
        if (e[4] == type && slot < 0) {
            slot = i;
        } else if (e[4] && rel < base + size && base < rel + num) {
            memset(e, 0, 16);   /* overlaps the new partition */
        }
    }
    for (int i = 0; i < 4 && slot < 0; i++)
        if (!sec[446 + 16 * i + 4])
            slot = i;
    if (slot < 0)
        return lfail(why, "the MBR has no free entry", -EINVAL);
    for (int i = 0; i < 4; i++)
        sec[446 + 16 * i] = 0;   /* ours is the active one */
    mbr_entry(sec + 446 + 16 * slot, t, 0x80, type, base, size);
    if (t->active && (rc = set_active(sec, t->active, why)))
        return rc;
    bo_put16le(sec + 510, 0xAA55);
    return wr(fd, sec, SECT, 0);
}

static int mbr_put(int fd, const filsys_label_t *t, uint8_t type, uint64_t base,
                   uint64_t size, const char **why) {
    struct { uint8_t sec[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = mbr_put_with(fd, t, type, base, size, why, b->sec);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* Sun SMI: sector 0, slices on whole cylinders, slice 2 the whole disk
 * (V_BACKUP) unless given; -b goes to sectors 1 to 15, the boot block. */
static int write_smi_with(int fd, filsys_label_t *t, uint64_t disk, const char **why, filsys_label_t *old, uint8_t *l, uint8_t *b) {
    uint64_t spc = (uint64_t)t->heads * t->sects;
    if (!spc || !t->cyls || t->cyls > 0xffff || t->heads > 0xffff || t->sects > 0xffff)
        return lfail(why, "the Sun label needs a geometry (-g cyls/heads/sectors)", -EINVAL);
    if (t->cyls * spc > disk)
        return lfail(why, "the disk is smaller than its geometry", -EINVAL);
    disk = t->cyls * spc;
    int have = existing(fd, smi_table, old) == 0;
    if (!(t->mask & 4) && !have) {          /* a new label: slice 2 the disk */
        t->mask |= 4;
        t->start[2] = 0;
        t->size[2] = disk;
        t->type[2] = 5;
    }
    int rc = resolve(t, disk, 8, why);
    if (rc || (rc = check32(t, 8, why)))
        return rc;
    for (int i = 0; i < 8; i++)
        if ((t->mask & (1 << i)) && t->start[i] % spc)
            return lfail(why, "a Sun slice starts on a cylinder (-s N:Nc:...)", -EINVAL);
    int keep = have && filsys_pread(fd, l, SECT, 0) == (ssize_t)SECT;
    if (!keep) {
        memset(l, 0, (SECT));
        snprintf((char *)l, 128, "filsys cyl %u alt 0 hd %u sec %u", t->cyls, t->heads,
                 t->sects);
        bo_put32be(l + 128, 1);                    /* v_version */
        bo_put16be(l + 140, 8);                    /* v_nparts */
        bo_put32be(l + 188, 0x600DDEEEu);          /* v_sanity */
        bo_put16be(l + 420, 3600);                 /* rpm */
        bo_put16be(l + 430, 1);                    /* interleave */
    }
    bo_put16be(l + 422, (uint16_t)(t->cyls + bo_get16be(l + 434)));   /* pcyl */
    bo_put16be(l + 432, (uint16_t)t->cyls);
    bo_put16be(l + 436, (uint16_t)t->heads);
    bo_put16be(l + 438, (uint16_t)t->sects);
    for (int i = 0; i < 8; i++) {
        uint8_t *m = l + 444 + 8 * i, *tag = l + 142 + 4 * i;
        if (!(t->mask & (1 << i))) {
            memset(m, 0, 8);
            if (!keep || bo_get32be(l + 188) == 0x600DDEEEu)
                memset(tag, 0, 4);
            continue;
        }
        bo_put32be(m, (uint32_t)(t->start[i] / spc));
        bo_put32be(m + 4, (uint32_t)t->size[i]);
        if (bo_get32be(l + 188) == 0x600DDEEEu) {
            int same = keep && (old->mask & (1 << i)) && old->start[i] == t->start[i];
            bo_put16be(tag, t->type[i] ? t->type[i] : i == 2 ? 5 : 4);
            if (!same)
                bo_put16be(tag + 2, i == 2 ? 1 : 0);   /* V_UNMNT on the backup slice */
        }
    }
    bo_put16be(l + 508, 0xDABE);
    bo_put16be(l + 510, 0);
    bo_put16be(l + 510, xor16(l, SECT, 1));
    if (t->boot) {
        if (t->bootlen > 15 * SECT)
            return lfail(why, "a Sun boot block is at most 15 sectors (7680 bytes)", -EINVAL);
        memset(b, 0, (15 * SECT));
        memcpy(b, t->boot, t->bootlen);
        if ((rc = wr(fd, b, (15 * SECT), SECT)))
            return rc;
    }
    return wr(fd, l, SECT, 0);
}

static int write_smi(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
    struct { filsys_label_t old; uint8_t l[SECT]; uint8_t b[15 * SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = write_smi_with(fd, t, disk, why, &b->old, b->l, b->b);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* Solaris x86: an MBR partition of type 0xBF (slice 2 when given, which is
 * the whole partition) with the VTOC in its sector 1, slices counted from
 * the partition. */
static int write_solaris_with(int fd, filsys_label_t *t, uint64_t disk, const char **why, filsys_label_t *old, uint8_t *l) {
    int have = existing(fd, solaris_table, old) == 0;
    uint64_t base, bsize;
    if (t->mask & 4)                       /* slice 2 is the partition */
        t->size[2] = t->size[2] ? t->size[2] : disk > t->start[2] ? disk - t->start[2] : 0;
    static const uint8_t types[] = { 0xBF, 0x82, 0 };
    int rc = host_part(fd, types, t, old, have, 2, disk, &base, &bsize, why);
    if (rc)
        return rc;
    if (!(t->mask & 4)) {
        t->mask |= 4;
        t->start[2] = base;
        t->size[2] = bsize;
        t->type[2] = 5;
    }
    if ((rc = resolve(t, disk, 16, why)) || (rc = check32(t, 16, why)))
        return rc;
    for (int i = 0; i < 16; i++)
        if ((t->mask & (1 << i)) &&
            (t->start[i] < base || t->start[i] + t->size[i] > base + bsize))
            return lfail(why, "a Solaris slice lies outside slice 2, its fdisk partition",
                         -EINVAL);
    int keep = have && old->base == base && filsys_pread(fd, l, SECT, (base + 1) * SECT) == (ssize_t)SECT;
    if (!keep) {
        memset(l, 0, (SECT));
        bo_put32le(l + 12, 0x600DDEEEu);   /* v_sanity */
        bo_put32le(l + 16, 1);             /* v_version */
        bo_put16le(l + 28, SECT);          /* v_sectorsz */
        bo_put16le(l + 30, 16);            /* v_nparts */
        snprintf((char *)l + 328, 128, "filsys cyl %u alt 0 hd %u sec %u", t->cyls, t->heads,
                 t->sects);
    }
    uint64_t spc = (uint64_t)t->heads * t->sects;
    uint32_t cyls = t->cyls ? t->cyls : spc ? (uint32_t)(bsize / spc) : 0;
    bo_put32le(l + 456, cyls + bo_get16le(l + 464));   /* pcyl */
    bo_put32le(l + 460, cyls);
    bo_put32le(l + 468, t->heads);
    bo_put32le(l + 472, t->sects);
    for (int i = 0; i < 16; i++) {
        uint8_t *e = l + 72 + 12 * i;
        if (!(t->mask & (1 << i))) {
            memset(e, 0, 12);
            continue;
        }
        int same = keep && (old->mask & (1 << i)) && old->start[i] == t->start[i];
        bo_put16le(e, t->type[i] ? t->type[i] : i == 2 ? 5 : 4);
        if (!same)
            bo_put16le(e + 2, i == 2 ? 1 : 0);
        bo_put32le(e + 4, (uint32_t)(t->start[i] - base));
        bo_put32le(e + 8, (uint32_t)t->size[i]);
    }
    bo_put16le(l + 508, 0xDABE);
    bo_put16le(l + 510, 0);
    bo_put16le(l + 510, xor16(l, SECT, 0));
    if ((rc = mbr_put(fd, t, 0xBF, base, bsize, why)))
        return rc;
    return wr(fd, l, SECT, (base + 1) * SECT);
}

static int write_solaris(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
    struct { filsys_label_t old; uint8_t l[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = write_solaris_with(fd, t, disk, why, &b->old, b->l);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* The 4.4BSD struct disklabel at l (room bytes), in byte order `big`, with
 * the slices of t; p_offset is a slice's sector less `sub`.  Over an old
 * label (keep) its drive fields and each kept partition's fsize, frag and
 * cpg stay; d_secperunit stays too, else it is `unit`.  `np` is the
 * smallest d_npartitions; v48 writes OpenBSD's version 1. */
static int bsd44_fill(uint8_t *l, int big, int keep, const filsys_label_t *old,
                      const filsys_label_t *t, uint64_t sub, unsigned np, int v48,
                      uint64_t unit, const char **why) {
    unsigned last = 0;
    for (int i = 0; i < BSD_MAXPART; i++)
        if (t->mask & (1 << i))
            last = (unsigned)i + 1;
    if (keep)
        np = g16(l + 138, big);   /* d_npartitions as it was, unless a slice is past it */
    if (last > np)
        np = last;
    if (np > BSD_MAXPART)
        return lfail(why, "a BSD disklabel has at most 22 partitions", -EINVAL);
    if (!keep) {
        memset(l, 0, 148 + 16 * BSD_MAXPART);
        memcpy(l + 8, "filsys", 6);                     /* d_typename */
        p32(l + 60, big, (uint32_t)(unit > 0xffffffffu ? 0xffffffffu : unit));
        if (v48)
            p16(l + 112, big, (uint16_t)(unit >> 32));  /* d_secperunith */
        else {
            p32(l + 140, big, 8192);                    /* d_bbsize */
            p32(l + 144, big, 8192);                    /* d_sbsize */
        }
    }
    p32(l, big, BSD_MAGIC);
    p32(l + 132, big, BSD_MAGIC);
    p32(l + 40, big, SECT);
    p32(l + 44, big, t->sects);
    p32(l + 48, big, t->heads);
    p32(l + 52, big, t->cyls);
    p32(l + 56, big, t->heads * t->sects);
    if (v48)
        p16(l + 114, big, 1);                           /* d_version */
    p16(l + 138, big, (uint16_t)np);
    for (unsigned i = 0; i < np; i++) {
        uint8_t *p = l + 148 + 16 * i;
        if (!(t->mask & (1 << i))) {
            if (g32(p, big) || (v48 && g16(p + 10, big)))
                memset(p, 0, 16);      /* a partition the command drops */
            else if (!keep)
                memset(p, 0, 16);
            continue;
        }
        if (t->start[i] < sub)
            return lfail(why, "a BSD partition starts before its slice", -EINVAL);
        uint64_t off = t->start[i] - sub, size = t->size[i];
        if ((off | size) >> (v48 ? 48 : 32))
            return lfail(why, "a BSD partition is past what the label can address", -EINVAL);
        int same = keep && (old->mask & (1 << i)) && old->start[i] == t->start[i];
        if (!same)
            memset(p, 0, 16);
        p32(p, big, (uint32_t)size);
        p32(p + 4, big, (uint32_t)off);
        if (v48) {
            p16(p + 8, big, (uint16_t)(off >> 32));
            p16(p + 10, big, (uint16_t)(size >> 32));
        }
        p[12] = (uint8_t)t->type[i];
    }
    p16(l + 136, big, 0);
    p16(l + 136, big, xor16(l, 148 + 16 * np, big));
    return 0;
}

/* The raw partitions BSD expects, when the command does not give them. */
static void bsd_raw(filsys_label_t *t, int part, uint64_t start, uint64_t size) {
    if (t->mask & (1 << part))
        return;
    t->mask |= 1 << part;
    t->start[part] = start;
    t->size[part] = size;
    t->type[part] = 0;
}

/* Default fstype FS_BSDFFS (7) for the slices the command gives no type. */
static void bsd_types(filsys_label_t *t, int raw1, int raw2) {
    for (int i = 0; i < BSD_MAXPART; i++)
        if ((t->mask & (1 << i)) && !t->type[i] && i != raw1 && i != raw2)
            t->type[i] = 7;
}

/* FreeBSD (MBR 0xA5, c the slice, offsets from c's), NetBSD (0xA9, c the
 * slice and d the disk, offsets absolute) and OpenBSD (0xA6, c the disk,
 * d_bstart and d_bend the slice, 48-bit, offsets absolute), each in sector
 * 1 of its MBR partition. */
static int write_bsd_mbr_with(int fd, filsys_label_t *t, uint64_t disk, const char *kind,
                         const char **why, filsys_label_t *old, uint8_t *l) {
    int fbsd = !strcmp(kind, "freebsd"), obsd = !strcmp(kind, "openbsd");
    int (*table)(filsys_edition_t *, filsys_label_t *, const char **) =
        fbsd ? freebsd_table : obsd ? openbsd_table : netbsd_table;
    int have = existing(fd, table, old) == 0;
    uint64_t base, bsize;
    static const uint8_t tf[] = { 0xA5, 0 }, to[] = { 0xA6, 0 }, tn[] = { 0xA9, 0 };
    int rc = host_part(fd, fbsd ? tf : obsd ? to : tn, t, old, have, obsd ? -1 : 2, disk,
                       &base, &bsize, why);
    if (rc)
        return rc;
    bsd_types(t, 2, obsd ? -1 : fbsd ? -1 : 3);
    if (obsd) {
        bsd_raw(t, 2, 0, disk);
    } else {
        bsd_raw(t, 2, base, bsize);
        if (!fbsd)
            bsd_raw(t, 3, 0, disk);
    }
    if ((rc = resolve(t, disk, BSD_MAXPART, why)))
        return rc;
    int keep = have && old->base == base && filsys_pread(fd, l, SECT, (base + 1) * SECT) == (ssize_t)SECT;
    /* FreeBSD: the offsets count from c's, which an old label may have put at
     * 0 or at the slice; a new one puts it at 0. */
    uint64_t sub = 0;
    if (fbsd) {
        uint64_t c = keep ? bo_get32le(l + 148 + 16 * 2 + 4) : 0;
        if (c > base)
            c = 0;
        if (t->start[2] != base)
            return lfail(why, "FreeBSD's slice c is its MBR partition", -EINVAL);
        sub = base - c;
    }
    if ((rc = bsd44_fill(l, 0, keep, old, t, sub, fbsd ? 8 : 16, obsd, disk, why)))
        return rc;
    if (obsd) {
        bo_put32le(l + 80, (uint32_t)base);               /* d_bstart */
        bo_put32le(l + 84, (uint32_t)(base + bsize));     /* d_bend */
        bo_put16le(l + 76, 0);
        bo_put16le(l + 78, 0);
        bo_put16le(l + 136, 0);
        bo_put16le(l + 136, xor16(l, 148 + 16 * bo_get16le(l + 138), 0));
    }
    if ((rc = mbr_put(fd, t, fbsd ? 0xA5 : obsd ? 0xA6 : 0xA9, base, bsize, why)))
        return rc;
    return wr(fd, l, SECT, (base + 1) * SECT);
}

static int write_bsd_mbr(int fd, filsys_label_t *t, uint64_t disk, const char *kind,
                         const char **why) {
    struct { filsys_label_t old; uint8_t l[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = write_bsd_mbr_with(fd, t, disk, kind, why, &b->old, b->l);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* A 4.4BSD disklabel with no MBR: where an old one lies, in its byte order;
 * a new one little-endian in sector 1 (the PC's place), c the whole disk.
 * -b: sector 0, when the label is not in it. */
static int write_bsd_with(int fd, filsys_label_t *t, uint64_t disk, const char **why, filsys_label_t *old, uint8_t *l, uint8_t *b0) {
    int have = existing(fd, bsd_table, old) == 0;
    uint64_t at = have ? old->at : SECT;
    int big = have ? old->big : 0;
    bsd_types(t, 2, -1);
    bsd_raw(t, 2, 0, disk);
    int rc = resolve(t, disk, BSD_MAXPART, why);
    if (rc)
        return rc;
    size_t room = (148 + 16 * BSD_MAXPART);
    int keep = have && filsys_pread(fd, l, room, at) == (ssize_t)room;
    uint64_t unit = (uint64_t)t->cyls * t->heads * t->sects;
    if ((rc = bsd44_fill(l, big, keep, old, t, 0, 8, 0, unit ? unit : disk, why)))
        return rc;
    if (t->boot) {
        if (at < SECT)
            return lfail(why, "this label lies in sector 0, where the boot code would go",
                         -EINVAL);
        if (t->bootlen > SECT)
            return lfail(why, "BSD boot code here is at most 512 bytes (sector 0)", -EINVAL);
        memset(b0, 0, (SECT));
        memcpy(b0, t->boot, t->bootlen);
        if ((rc = wr(fd, b0, SECT, 0)))
            return rc;
    }
    return wr(fd, l, 148 + 16 * (size_t)g16(l + 138, big), at);
}

static int write_bsd(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
    struct { filsys_label_t old; uint8_t l[148 + 16 * BSD_MAXPART]; uint8_t b0[SECT]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = write_bsd_with(fd, t, disk, why, &b->old, b->l, b->b0);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* DragonFly's disklabel64 at byte 512 of an MBR partition of type 0x6C. */
static int write_dragonfly_with(int fd, filsys_label_t *t, uint64_t disk, const char **why, filsys_label_t *old, uint8_t *l) {
    int have = existing(fd, dragonfly_table, old) == 0;
    uint64_t base, bsize;
    static const uint8_t types[] = { 0x6C, 0xA5, 0 };
    int rc = host_part(fd, types, t, old, have, -1, disk, &base, &bsize, why);
    if (rc)
        return rc;
    bsd_types(t, -1, -1);
    if ((rc = resolve(t, disk, DL64_NPART, why)))
        return rc;
    uint64_t lo = bsize;
    for (int i = 0; i < DL64_NPART; i++) {
        if (!(t->mask & (1 << i)))
            continue;
        if (t->start[i] < base + 4 || t->start[i] + t->size[i] > base + bsize)
            return lfail(why, "a DragonFly partition lies outside its slice, or on the label",
                         -EINVAL);
        if (t->start[i] - base < lo)
            lo = t->start[i] - base;
    }
    int keep = have && old->base == base &&
               filsys_pread(fd, l, (DL64_LEN), base * SECT) == (ssize_t)(DL64_LEN);
    if (!keep) {
        memset(l + 512, 0, (DL64_LEN) - 512);
        bo_put32le(l + 520, 4096);                       /* d_align */
        p64le(l + 544, bsize * SECT);                    /* d_total_size */
        p64le(l + 560, lo * SECT < 32768 ? lo * SECT : 32768);   /* d_pbase */
        p64le(l + 568, bsize * SECT);                    /* d_pstop */
    }
    bo_put32le(l + 512, DL64_MAGIC);
    uint32_t np = keep ? bo_get32le(l + 524) : DL64_NPART;
    for (int i = 0; i < DL64_NPART; i++)
        if ((t->mask & (1 << i)) && (uint32_t)i >= np)
            np = (uint32_t)i + 1;
    bo_put32le(l + 524, np);
    for (uint32_t i = 0; i < np; i++) {
        uint8_t *p = l + DL64_PART + 64 * i;
        if (!(t->mask & (1 << i))) {
            if (g64le(p + 8) || !keep)
                memset(p, 0, 64);
            continue;
        }
        if (!(keep && (old->mask & (1 << i)) && old->start[i] == t->start[i]))
            memset(p, 0, 64);
        p64le(p, (t->start[i] - base) * SECT);
        p64le(p + 8, t->size[i] * SECT);
        p[16] = (uint8_t)t->type[i];
    }
    bo_put32le(l + 516, 0);
    bo_put32le(l + 516, crc32_iso(l + 512, DL64_PART + 64 * np - 512));
    if ((rc = mbr_put(fd, t, 0x6C, base, bsize, why)))
        return rc;
    return wr(fd, l + 512, DL64_PART + 64 * np - 512, base * SECT + 512);
}

static int write_dragonfly(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
    struct { filsys_label_t old; uint8_t l[DL64_LEN]; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = write_dragonfly_with(fd, t, disk, why, &b->old, b->l);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* The front porch and the boot blocks of a NeXT label.  disk(8) puts two
 * copies of the boot code at 32 and 96 kilobytes into a 160 kilobyte porch,
 * and lets neither lie over the label's copies, past the porch or over the
 * other (disk.c, boot()).  The places count from the start of the disk. */
enum { NX_PORCH_K = 160, NX_BOOT_K0 = 32, NX_BOOT_K1 = 96 };

/* Check the label's boot places for `len` sectors of boot code (0: none):
 * `first` is the first sector past the label's copies, `end` the porch's end. */
static int nx_boot_check(const uint8_t *l, uint32_t unit, uint64_t first, uint64_t end,
                         uint64_t len, const char **why) {
    uint64_t at[NX_NBOOT];
    int n = 0;
    for (int i = 0; i < NX_NBOOT; i++) {
        uint32_t b = bo_get32be(l + NX_BOOT0 + 4 * i);
        if ((int32_t)b >= 0)
            at[n++] = (uint64_t)b * unit;
    }
    if (len && !n)
        return lfail(why, "this NeXT label names no place for boot code", -EINVAL);
    /* Without boot code only the porch matters: no slice takes in a place. */
    for (int i = 0; i < n; i++) {
        if (len && at[i] < first)
            return lfail(why, "a NeXT boot block would lie over the label", -EINVAL);
        if (at[i] >= end || len > end - at[i])
            return lfail(why, len ? "the boot code runs past the NeXT label's front porch"
                         : "a slice would take in the NeXT label's boot block", -EINVAL);
        if (len && i && at[i] != at[i - 1] && (at[i] < at[i - 1] || at[i] - at[i - 1] < len))
            return lfail(why, "the two copies of the boot code would overlap", -EINVAL);
    }
    return 0;
}

/* The boot code, zero-filled to whole sectors, to each place the label names. */
static int nx_boot_write(int fd, const filsys_label_t *t, const uint8_t *l, uint32_t unit,
                         const char **why) {
    size_t n = ((size_t)t->bootlen + unit * SECT - 1) / (unit * SECT) * (unit * SECT);
    uint8_t *b = filsys_alloc(FILSYS_AL_MOUNT, n, 1);
    if (!b)
        return lfail(why, "out of memory", -ENOMEM);
    memcpy(b, t->boot, t->bootlen);
    int rc = 0;
    for (int i = 0; i < NX_NBOOT && !rc; i++) {
        uint32_t at = bo_get32be(l + NX_BOOT0 + 4 * i);
        if ((int32_t)at >= 0 && wr(fd, b, n, (uint64_t)at * unit * SECT))
            rc = lfail(why, "cannot write the boot code", -EIO);
    }
    filsys_free(FILSYS_AL_MOUNT, b, n);
    return rc;
}

/* Where a disk without a NeXT label would have it. */
static int nx_new_base(int fd, uint64_t *base) {
    uint8_t *s = filsys_alloc(FILSYS_AL_MOUNT, SECT, 1);
    if (!s)
        return -ENOMEM;
    read0(fd, s);
    *base = 0;
    for (int i = 0; i < 4 && !*base; i++)
        *base = nx_mbr_base(s, i);
    filsys_free(FILSYS_AL_MOUNT, s, SECT);
    return 0;
}

/* NeXT's label, as dlV3 (an older one keeps its version): over a NeXT label
 * the drive's names, boot places, bad blocks and each partition's file system
 * fields are kept.  Else 1024-byte sectors, NeXT's own, or 512 in an MBR
 * partition as NeXT's disk(8) uses there, and partitions as disktab's. */
static int write_next(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
    int rc = resolve(t, disk, NX_NPART, why);
    if (rc || (rc = check32(t, NX_NPART, why)))
        return rc;
    uint8_t *l = filsys_alloc(FILSYS_AL_MOUNT, NX_SIZE, 1);
    if (!l)
        return lfail(why, "out of memory", -ENOMEM);
    filsys_edition_t *ed = filsys_alloc(FILSYS_AL_MOUNT, sizeof *ed, 1);
    if (!ed) {
        rc = lfail(why, "out of memory", -ENOMEM);
        goto out;
    }
    ed->fd = fd;
    ed->io = &filsys_io_file;
    uint64_t base = 0;
    uint32_t phys = SECT;
    int have = nx_find(ed, l, &base, &phys) == 0 && nx_sector_ok(bo_get32be(l + NX_SECSIZE));
    /* Whether the old label has bad blocks, wherever it keeps them. */
    int optical = have && nx_optical(l), bad = 0;
    if (have && bo_get32be(l) != NX_V3) {
        bad = nx_any_bad(l + NX_BAD, NX_NBAD);
    } else if (optical) {
        uint8_t *tab = NULL;
        if (!(rc = nx_od_table(ed, bo_get32be(l + NX_BLKNO), &tab, why))) {
            bad = nx_any_bad(tab, NX_OD_NBAD);
            filsys_free(FILSYS_AL_MOUNT, tab, 4 * NX_OD_NBAD);
        }
    }
    filsys_free(FILSYS_AL_MOUNT, ed, sizeof *ed);
    if (rc)
        goto out;
    if (!have) {
        memset(l, 0, NX_SIZE);
        phys = SECT;
        if (nx_new_base(fd, &base)) {
            rc = lfail(why, "out of memory", -ENOMEM);
            goto out;
        }
    }
    uint32_t secsize = have ? bo_get32be(l + NX_SECSIZE) : base ? 512 : 1024;
    uint32_t unit = secsize / SECT;
    uint32_t blocks = (NX_SIZE + phys - 1) / phys;
    uint64_t past = base / SECT + (uint64_t)NX_COPIES * blocks * (phys / SECT);
    /* The optical disk's second copy, which no slice may take in. */
    uint64_t od1 = 0, odn = 0, low = disk;
    if (optical) {
        odn = nx_od_extent(l) * (NX_OD_BLOCK / SECT);
        od1 = (uint64_t)NX_OD_COPY1 * (NX_OD_BLOCK / SECT);
        past = odn;
    }
    for (int i = 0; i < NX_NPART; i++) {
        if (!(t->mask & (1 << i)))
            continue;
        if (t->start[i] % unit || t->size[i] % unit) {
            rc = lfail(why, "a NeXT slice is whole sectors of the label's size", -EINVAL);
            goto out;
        }
        if (t->start[i] < low)
            low = t->start[i];
        if (optical && t->start[i] < od1 + odn && od1 < t->start[i] + t->size[i]) {
            rc = lfail(why, "a NeXT slice would take in the label's second copy", -EINVAL);
            goto out;
        }
    }
    if (low < past) {
        rc = lfail(why, "a NeXT slice starts past the label's four copies", -EINVAL);
        goto out;
    }
    uint32_t front = bo_get16be(l + NX_FRONT), porch = NX_PORCH_K * 1024 / secsize;
    uint64_t room = (low - base / SECT) / unit;
    if (!have || base / SECT + (uint64_t)front * unit > low) {
        /* A bad block's alternate is counted from the front porch. */
        if (bad) {
            rc = lfail(why, "the label has bad blocks: its front porch cannot move", -EINVAL);
            goto out;
        }
        front = room < porch ? (uint32_t)room : porch;
    }
    uint64_t end = base / SECT + (uint64_t)front * unit;
    if (!have) {
        bo_put32be(l, NX_V3);
        memcpy(l + NX_NAME, "filsys disk", 11);
        memcpy(l + NX_TYPE, "fixed_rw_scsi", 13);
        bo_put32be(l + NX_RPM, 3600);
        for (int i = 0; i < NX_NBOOT; i++) {
            uint64_t at = base / SECT / unit + (i ? NX_BOOT_K1 : NX_BOOT_K0) * 1024u / secsize;
            int fits = at * unit >= past && at * unit < end;
            bo_put32be(l + NX_BOOT0 + 4 * i, fits ? (uint32_t)at : 0xffffffffu);
        }
        l[NX_ROOT] = 'a';
        l[NX_SWAP] = 'b';
    }
    uint64_t bootsects = t->boot ? ((uint64_t)t->bootlen + secsize - 1) / secsize * unit : 0;
    if ((rc = nx_boot_check(l, unit, past, end, bootsects, why)))
        goto out;
    bo_put32be(l + NX_DSIZE, (uint32_t)(disk / unit));
    bo_put32be(l + NX_SECSIZE, secsize);
    if (t->cyls && t->heads && t->sects) {
        bo_put32be(l + NX_CYLS, t->cyls);
        bo_put32be(l + NX_HEADS, t->heads);
        bo_put32be(l + NX_SECTS, t->sects);
    } else if (!have || !bo_get32be(l + NX_HEADS)) {
        /* NeXT\x27s newfs wants a geometry: its disk(8)\x27s for a hard disk */
        bo_put32be(l + NX_HEADS, NX_HD_HEADS);
        bo_put32be(l + NX_SECTS, NX_HD_SECTS);
        bo_put32be(l + NX_CYLS, (uint32_t)(disk / unit / (NX_HD_HEADS * NX_HD_SECTS)));
    }
    bo_put16be(l + NX_FRONT, (uint16_t)front);
    for (int i = 0; i < NX_NPART; i++) {
        uint8_t *p = l + NX_PART + i * NX_PARTLEN;
        int was = have && (int32_t)bo_get32be(p) >= 0 && (int32_t)bo_get32be(p + 4) > 0;
        if (!(t->mask & (1 << i))) {
            memset(p, 0, NX_PARTLEN);
            bo_put32be(p, 0xffffffffu);
            bo_put32be(p + 4, 0xffffffffu);
            continue;
        }
        if (!was) {
            memset(p, 0, NX_PARTLEN);
            bo_put16be(p + 8, 8192);                 /* p_bsize */
            bo_put16be(p + 10, 1024);                /* p_fsize */
            p[12] = 't';                             /* p_opt: time */
            bo_put16be(p + 14, 16);                  /* p_cpg */
            bo_put16be(p + 16, 4096);                /* p_density */
            p[18] = 10;                              /* p_minfree */
            p[19] = 1;                               /* p_newfs */
            memcpy(p + 37, "4.4BSD", 6);             /* p_type */
        }
        bo_put32be(p, (uint32_t)(t->start[i] / unit - front));
        bo_put32be(p + 4, (uint32_t)(t->size[i] / unit));
    }
    size_t at, len;
    if ((rc = nx_version(l, &at, &len)))
        goto out;
    bo_put16be(l + at, 0);
    bo_put16be(l + at, nx_cksum(l, len, at));
    /* The copies: four in a row, or the optical disk's two, of which a dlV3
     * one stops short of the table behind it. */
    int copies = !optical ? NX_COPIES : disk >= od1 + odn ? 2 : 1;
    size_t bytes = optical && bo_get32be(l) == NX_V3 ? NX_OD_BLOCK : NX_SIZE;
    for (int i = 0; i < copies && !rc; i++) {
        uint64_t blkno = optical ? (i ? NX_OD_COPY1 : 0) : base / phys + (uint32_t)i * blocks;
        bo_put32be(l + NX_BLKNO, (uint32_t)blkno);
        if (wr(fd, l, bytes, blkno * phys))
            rc = lfail(why, "cannot write the label", -EIO);
    }
    if (!rc && t->boot)
        rc = nx_boot_write(fd, t, l, unit, why);
out:
    filsys_free(FILSYS_AL_MOUNT, l, NX_SIZE);
    return rc;
}

static int filsys_label_write_with(int fd, const char *kind, const filsys_label_t *spec,
                       const char **why, filsys_label_t *t) {
    uint64_t disk = 0;
    if (filsys_dev_size(fd, &disk))
        return lfail(why, "cannot size the disk", -EIO);
    disk /= SECT;
    *t = *spec;
    if (t->active < -1 || t->active > 4)
        return lfail(why, "an MBR has entries 1 to 4", -EINVAL);
    if (t->active && (!strcmp(kind, "unixpc") || !strcmp(kind, "smi") ||
                     !strcmp(kind, "bsd211") || !strcmp(kind, "bsd") ||
                     !strcmp(kind, "3b2") || !strcmp(kind, "next")))
        return lfail(why, "this label has no active partition", -EINVAL);
    if (!strcmp(kind, "unixpc"))
        return write_unixpc(fd, t, disk, why);
    if (!strcmp(kind, "mbr"))
        return write_mbr(fd, t, disk, why);
    if (!strcmp(kind, "vtoc"))
        return write_vtoc(fd, t, disk, why);
    if (!strcmp(kind, "bsd211"))
        return write_bsd211(fd, t, disk, why);
    if (!strcmp(kind, "3b2"))
        return write_3b2(fd, t, disk, why);
    if (!strcmp(kind, "smi"))
        return write_smi(fd, t, disk, why);
    if (!strcmp(kind, "next"))
        return write_next(fd, t, disk, why);
    if (!strcmp(kind, "solaris"))
        return write_solaris(fd, t, disk, why);
    if (!strcmp(kind, "freebsd") || !strcmp(kind, "netbsd") || !strcmp(kind, "openbsd"))
        return write_bsd_mbr(fd, t, disk, kind, why);
    if (!strcmp(kind, "bsd"))
        return write_bsd(fd, t, disk, why);
    if (!strcmp(kind, "dragonfly"))
        return write_dragonfly(fd, t, disk, why);
    return lfail(why, "unknown label kind (unixpc, 3b2, smi, bsd211, next, vtoc, solaris, freebsd, "
                 "dragonfly, openbsd, netbsd, bsd, mbr)", -EINVAL);
}

int filsys_label_write(int fd, const char *kind, const filsys_label_t *spec,
                       const char **why) {
    struct { filsys_label_t t; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = filsys_label_write_with(fd, kind, spec, why, &b->t);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int filsys_label_active_with(int fd, int entry, const char **why, uint8_t *sec, filsys_label_t *t, filsys_edition_t *ed) {
    memset(ed, 0, sizeof *ed);
    ed->fd = fd;
    ed->io = &filsys_io_file;
    int ux;
    if (entry != -1 && (entry < 1 || entry > 4))
        return lfail(why, "an MBR has entries 1 to 4", -EINVAL);
    if (mbr_read(ed, sec, t, &ux))
        return lfail(why, "no PC partition table (MBR)", -ENOENT);
    if (entry > 0 && !(t->mask & (1 << entry)))
        return lfail(why, "that MBR entry is empty or an extended partition", -ENOENT);
    int rc = set_active(sec, entry, why);
    return rc ? rc : wr(fd, sec, SECT, 0);
}

int filsys_label_active(int fd, int entry, const char **why) {
    struct { uint8_t sec[SECT]; filsys_label_t t; filsys_edition_t ed; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        if (why)
            *why = "out of memory";
        return -ENOMEM;
    }
    int rc = filsys_label_active_with(fd, entry, why, b->sec, &b->t, &b->ed);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

enum { SURVEY_MAX = 12 };

typedef struct {
    filsys_detect_t c[SURVEY_MAX];
    uint64_t impossible[SURVEY_MAX], faults[SURVEY_MAX];
    int ok[SURVEY_MAX];
    filsys_edition_t ed;
} survey_t;

static int survey_gather(survey_t *v, const char *path, uint64_t offset, int slice,
                         const char *label) {
    int fd = open(path, O_RDONLY), n = 0;
    uint64_t size = 0;
    const char *why = NULL;
    if (fd < 0)
        return 0;
    if (slice == FILSYS_SLICE_NONE) {
        if (filsys_dev_size(fd, &size) == 0)
            n = filsys_detect_all_via(v->c, SURVEY_MAX, &filsys_io_file, fd, NULL,
                                      size, offset, size);
    } else {
        v->ed.fd = fd;
        v->ed.io = &filsys_io_file;
        v->ed.label = label;
        if (filsys_label_bind(&v->ed, slice, &why) == 0) {
            n = filsys_detect_all_via(v->c, SURVEY_MAX, v->ed.io, fd,
                                      v->ed.io_state, v->ed.imgsize, 0, v->ed.imgsize);
            filsys_io_release(&v->ed);
        }
    }
    close(fd);
    return n;
}

/* Open candidate `i` read-only as a tool would, and count what is wrong. */
static void survey_walk(survey_t *v, int i, const char *path, uint64_t offset,
                        int slice, const char *label) {
    const filsys_detect_t *c = &v->c[i];
    filsys_geom_t geom = {c->blocksize, c->freemap, (char *)c->byteorder};
    filsys_t *k = NULL;
    const char *err = NULL;
    if (filsys_open_disk(&k, c->edition, path, 1, offset, getuid(), getgid(),
                         c->packing, c->arch, 0,
                         &geom, 1, &err, slice, label))
        return;
    v->ok[i] = filsys_faults(k, &v->impossible[i], &v->faults[i]) == 0;
    (void)filsys_close(k);
}

static void survey_with(survey_t *v, filsys_detect_t *det, const char *path,
                        uint64_t offset, int slice, const char *label) {
    int n = survey_gather(v, path, offset, slice, label);
    det->tie = det->differs = 0;
    /* several systems could have made a UFS volume: walk all of it */
    if (det->systems & (det->systems - 1)) {
        filsys_t *k = NULL;
        const char *err = NULL;
        filsys_geom_t geom = {det->blocksize, det->freemap, (char *)det->byteorder};
        if (!filsys_open_disk(&k, det->edition, path, 1, offset, getuid(), getgid(), NULL,
                              NULL, 0, &geom, 1, &err, slice, label)) {
            unsigned left = filsys_systems(k);
            if (left)
                det->systems = (uint8_t)left;
            (void)filsys_close(k);
        }
    }
    if (n < 2)
        return;
    uint64_t best_i = UINT64_MAX, best_f = UINT64_MAX;
    for (int i = 0; i < n; i++) {
        survey_walk(v, i, path, offset, slice, label);
        if (!v->ok[i])
            continue;
        if (v->impossible[i] < best_i ||
            (v->impossible[i] == best_i && v->faults[i] < best_f)) {
            best_i = v->impossible[i];
            best_f = v->faults[i];
        }
    }
    int left = 0, editions[3], first = -1;
    for (int i = 0; i < n; i++)
        if (v->ok[i] && v->impossible[i] == best_i && v->faults[i] == best_f) {
            if (first < 0)
                first = i;
            if (left < 3)
                editions[left++] = v->c[i].edition;
        }
    if (first < 0) {    /* none would open: all stand */
        det->tie = filsys_detect_tie(v->c, n, NULL);
        return;
    }
    uint8_t systems = det->edition == v->c[first].edition ? det->systems : v->c[first].systems;
    *det = v->c[first];
    det->systems = systems;
    det->neditions = left;
    memcpy(det->editions, editions, sizeof det->editions);
    if (det->conf == FILSYS_PROBE_MAGIC)
        return;
    int kept = 0;
    for (int i = 0; i < n; i++)     /* kept <= i: in place, after first's use */
        if (v->ok[i] && v->impossible[i] == best_i && v->faults[i] == best_f)
            v->c[kept++] = v->c[i];
    det->tie = filsys_detect_tie(v->c, kept, NULL);
    if (det->tie > FILSYS_TIE_NONE) {
        filsys_t *k = NULL;
        const char *err = NULL;
        filsys_geom_t geom = {det->blocksize, det->freemap, (char *)det->byteorder};
        det->differs = 1;
        if (!filsys_open_disk(&k, det->edition, path, 1, offset, getuid(), getgid(),
                              det->packing, det->arch, 0, &geom, 1, &err, slice, label)) {
            det->differs = filsys_tie_shows(k, det->tie);
            (void)filsys_close(k);
        }
    }
}

int filsys_survey(filsys_detect_t *det, const char *path, uint64_t offset,
                  int slice, const char *label) {
    survey_t *v = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *v, 1);
    if (!v)
        return -ENOMEM;
    survey_with(v, det, path, offset, slice, label);
    filsys_free(FILSYS_AL_SCRATCH, v, sizeof *v);
    return 0;
}

void filsys_tell_alike(const filsys_detect_t *det, const char *prog,
                       const char *image, const char *how) {
    char names[96];
    if (filsys_detect_editions(det, names, sizeof names) > 1)
        fprintf(stderr, "%s: %s: cannot tell %s apart; taken as %s (-v picks%s)\n",
                prog, image, names, filsys_getformat(det->edition).name,
                !strcmp(names, "v7|sysiii") ? ", sysiii with arch=pdp11" : "");
    if (how && ffs_systems_text(det->systems, names, sizeof names) > 1)
        fprintf(stderr, "%s: %s: could be from %s (%s picks)\n", prog, image, names, how);
}

int filsys_refuse_tie(const filsys_detect_t *det, int writing, const char *prog,
                      const char *image) {
    char names[96];
    if (det->tie == FILSYS_TIE_NONE ||
        !(det->tie < 0 || det->differs || (det->tie == FILSYS_TIE_SUPER && writing)) ||
        filsys_detect_editions(det, names, sizeof names) < 2)
        return 0;
    fprintf(stderr, "%s: %s: could be %s, %s: name the edition with -v%s\n", prog, image,
            names,
            det->tie < 0 ? "which differ"
            : det->differs ? "and files on it read differently"
                           : "which write the superblock differently",
            !strcmp(names, "v7|sysiii") ? " (sysiii with arch=pdp11)" : "");
    return 1;
}
