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

#include "filsys.h"
#include "filsys_ops.h"
#include "byteorder.h"
#include "unixpc.h"
#include "unixpc_iv.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SECT 512u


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
        /* SVR4's hd.c uses the active UNIX partition (systid 99). */
        if (type == 99 && (*unix_entry < 0 || boot == 0x80))
            *unix_entry = i + 1;
    }
    if (!t->mask)
        return -ENOENT;
    protect(t, 0, 1);
    return 0;
}

static int mbr_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    uint8_t sec[SECT];
    int ux;
    (void)why;
    return mbr_read(fs, sec, t, &ux);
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
static int vtoc_alts(filsys_edition_t *fs, filsys_label_t *t, uint64_t at,
                     uint64_t ustart, uint64_t usize, uint64_t disk, const char **why) {
    uint8_t a[2048];
    if (rd(fs, a, sizeof a, at) || bo_get32le(a) != 0xdeadbeefu)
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
        if (!seen && remap_add(t, b, 1, sbase + n))
            return lfail(why, "VTOC: too many alternates", -EINVAL);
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
        if (!skip && remap_add(t, tr * nsecs, nsecs, tbase + n * nsecs))
            return lfail(why, "VTOC: too many alternates", -EINVAL);
    }
    t->remap_mask = ~1;
    return remap_finish(t, disk / SECT, why);
}

static int vtoc_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    uint8_t sec[SECT];
    filsys_label_t m;
    int ux;
    if (mbr_read(fs, sec, &m, &ux) || ux < 0)
        return -ENOENT;
    uint64_t base = m.start[ux];
    uint8_t pd[SECT];
    if (rd(fs, pd, SECT, (base + 29) * SECT) || bo_get32le(pd + 4) != 0xCA5E600Du)
        return -ENOENT;   /* an MBR, but no VTOC in its UNIX partition */
    if (bo_get32le(pd + 36) != SECT)
        return lfail(why, "VTOC: the sector size is not 512", -EINVAL);
    uint32_t vptr = bo_get32le(pd + 84);
    uint8_t v[316];
    if (rd(fs, v, sizeof v, base * SECT + vptr) || bo_get32le(v) != 0x600DDEEEu)
        return lfail(why, "VTOC: pdinfo names no sane VTOC", -EINVAL);
    unsigned nparts = bo_get16le(v + 16);
    if (nparts > FILSYS_NSLICE)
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
    t->cyls = bo_get32le(pd + 24);
    t->heads = bo_get32le(pd + 28);
    t->sects = bo_get32le(pd + 32);
    uint32_t aptr = bo_get32le(pd + 92);
    uint16_t alen = bo_get16le(pd + 96);
    if (aptr && alen) {
        int rc = vtoc_alts(fs, t, base * SECT + aptr, m.start[ux], m.size[ux], disk, why);
        if (rc)
            return rc;
        protect(t, base + aptr / SECT, (aptr % SECT + alen + SECT - 1) / SECT);
    }
    protect(t, 0, 1);
    protect(t, base + 29, 1);
    protect(t, base + vptr / SECT, (vptr % SECT + sizeof v + SECT - 1) / SECT);
    return 0;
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
static int bsd211_bad144(filsys_edition_t *fs, filsys_label_t *t, uint32_t nspc,
                         const char **why) {
    uint32_t nsect = t->sects, ntrk = t->heads, ncyl = t->cyls;
    uint64_t disk = 0;
    if (!nsect || !ntrk || !ncyl || nspc < nsect * ntrk || ncyl < 2 ||
        filsys_dev_size(fs->fd, &disk) || (uint64_t)ncyl * nspc * SECT > disk)
        return 0;   /* no geometry to place a table by */
    uint32_t end = ncyl * nspc, at = end - nsect;
    if (end < 2 * nsect + 32)
        return 0;
    uint8_t b[136];
    if (rd(fs, b, sizeof b, (uint64_t)at * SECT) || bo_get16le(b + 4) != 0)
        return 0;
    int n = 0;
    uint32_t keys[32];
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

static int bsd211_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    uint8_t l[SECT];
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
    /* Order matters: a VTOC lives inside an MBR, so it is tried first. */
    { "unixpc", NULL, unixpc_slices, unixpc_bind },   /* AT&T UNIX PC / 3B1 */
    { "bsd211", bsd211_table, NULL, NULL },           /* 2.11BSD disklabel */
    { "vtoc",   vtoc_table,   NULL, NULL },           /* SVR4 i386 VTOC */
    { "mbr",    mbr_table,    NULL, NULL },           /* PC fdisk table */
};
enum { NKINDS = sizeof kinds / sizeof kinds[0] };

static int kind_slices(const struct label_kind *k, filsys_edition_t *fs,
                       const char **why) {
    if (k->slices)
        return k->slices(fs, why);
    filsys_label_t t;
    int rc = k->table(fs, &t, why);
    return rc ? rc : t.mask;
}

static int kind_bind(const struct label_kind *k, filsys_edition_t *fs, int slice,
                     const char **why) {
    if (k->bind)
        return k->bind(fs, slice, why);
    if (!fs->io)
        fs->io = &filsys_io_file;
    filsys_label_t t;
    int rc = k->table(fs, &t, why);
    if (rc)
        return rc;
    uint64_t disk = 0;
    if (filsys_dev_size(fs->fd, &disk))
        return lfail(why, "cannot size the disk", -EIO);
    if ((t.start[slice] + t.size[slice]) * SECT > disk)
        return lfail(why, "slice extends past the disk", -EINVAL);
    int nremap = (t.remap_mask >> slice) & 1 ? t.nremap : 0;
    struct window *w = filsys_alloc(FILSYS_AL_MOUNT,
                                    sizeof *w + (size_t)nremap * sizeof w->remap[0], 1);
    if (!w)
        return lfail(why, "out of memory", -ENOMEM);
    w->nremap = nremap;
    for (int i = 0; i < nremap; i++) {
        w->remap[i].bad = t.remap[i].bad;
        w->remap[i].len = t.remap[i].len;
        w->remap[i].alt = t.remap[i].alt;
    }
    w->inner = fs->io;
    w->off = t.start[slice] * SECT;
    w->len = t.size[slice] * SECT;
    w->nprot = t.nprot;
    for (int i = 0; i < t.nprot; i++) {
        w->prot_off[i] = t.prot_start[i] * SECT;
        w->prot_end[i] = (t.prot_start[i] + t.prot_len[i]) * SECT;
    }
    fs->io_state = w;
    fs->io = &window_io;
    fs->imgsize = w->len;
    if (why)
        *why = NULL;
    return 0;
}

/* The kind whose label is on the image, with its slice mask; -ENOENT if none. */
static int find_kind(filsys_edition_t *fs, const struct label_kind **out,
                     const char **why) {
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

int filsys_detect_slice(filsys_detect_t *out, int fd, uint64_t offset,
                        uint64_t size, int slice, int filter, const char **why) {
    if (slice == FILSYS_SLICE_NONE)
        return filsys_detect(out, fd, offset, size, filter, why);
    filsys_edition_t ed;
    memset(&ed, 0, sizeof ed);
    ed.fd = fd;
    ed.io = &filsys_io_file;
    if (filsys_label_bind(&ed, slice, why))
        return -1;
    int rc = filsys_detect_io(out, &ed, fd, 0, ed.imgsize, filter, why);
    filsys_io_release(&ed);
    return rc;
}

int filsys_label_pick(int fd, int filter, int *slice, const char **why) {
    static char msg[256];
    filsys_edition_t ed;
    memset(&ed, 0, sizeof ed);
    ed.fd = fd;
    ed.io = &filsys_io_file;
    const char *kind = NULL;
    int mask = filsys_label_slices(&ed, &kind, why);

    if (*slice != FILSYS_SLICE_NONE) {
        if (mask == -ENOENT) {
            if (why)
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
    if (mask == -ENOENT)
        return 0;            /* no label: the flat image */
    if (mask < 0)
        return mask;         /* a label, but damaged: say so, do not guess */

    int found = FILSYS_SLICE_NONE, n = 0;
    int why_slice = -1;          /* the first slice that failed, and why: a */
    const char *why_first = NULL;   /* refused bad-block table fails them all */
    char list[4 * FILSYS_NSLICE] = "";
    size_t len = 0;
    for (int s = 0; s < FILSYS_NSLICE; s++) {
        if (!(mask & (1 << s)))
            continue;
        filsys_detect_t det;
        const char *w = NULL;
        if (filsys_detect_slice(&det, fd, 0, 0, s, filter, &w) != 0) {
            if (w && !why_first) {
                why_first = w;
                why_slice = s;
            }
            continue;
        }
        found = s;
        n++;
        len += (size_t)snprintf(list + len, sizeof list - len, " %d", s);
    }
    if (n == 1) {
        *slice = found;
        return 0;
    }
    if (n == 0) {
        /* A filesystem's own boot block can look like a label (a PC boot
         * sector carries 0xAA55): with no filesystem in any slice, the
         * flat image is the reading left. */
        filsys_detect_t det;
        const char *w = NULL;
        uint64_t size = 0;
        if (filsys_dev_size(fd, &size) == 0 &&
            filsys_detect(&det, fd, 0, size, filter, &w) == 0)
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

/* ---- reading a label whole (disklabel.filsys) ------------------------- */

/* The UNIX PC label as a table: slices in whole tracks of the disk. */
static int unixpc_table(filsys_edition_t *fs, filsys_label_t *t, const char **why) {
    uint8_t sec[UNIXPC_VHB];
    unixpc_vhb_t v;
    if (rd(fs, sec, sizeof sec, 0))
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

int filsys_label_read(int fd, filsys_label_t *out, const char **why) {
    filsys_edition_t ed;
    memset(&ed, 0, sizeof ed);
    ed.fd = fd;
    ed.io = &filsys_io_file;
    for (int k = 0; k < NKINDS; k++) {
        int rc = kinds[k].table ? kinds[k].table(&ed, out, why)
                                : unixpc_table(&ed, out, why);
        if (rc == -ENOENT)
            continue;
        if (rc == 0)
            out->kind = kinds[k].name;
        return rc;
    }
    return lfail(why, "no disk label", -ENOENT);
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
    return pwrite(fd, buf, n, (off_t)off) == (ssize_t)n ? 0 : -EIO;
}

/* Sector 0 as it is (its boot code kept), or zeros past the end. */
static void read0(int fd, uint8_t sec[SECT]) {
    if (pread(fd, sec, SECT, 0) != (ssize_t)SECT)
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

static int write_unixpc(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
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
    uint8_t sec[UNIXPC_VHB];
    memset(sec, 0, sizeof sec);
    if (pread(fd, sec + SECT, SECT, SECT) < 0)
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
    uint8_t b[UNIXPC_VHB];
    for (uint32_t i = 0; i < (uint32_t)bbt + nldr; i++) {
        uint32_t blk = 1 + i;
        memset(b, 0, sizeof b);
        if (i < bbt)
            bo_put32be(b, 0xffffffffu);
        else if ((uint64_t)(i - bbt) * 1024 < t->bootlen) {
            uint32_t off = (i - bbt) * 1024, n = t->bootlen - off;
            memcpy(b, t->boot + off, n < 1024 ? n : 1024);
        }
        uint64_t s = (uint64_t)(blk / bpt) * spt + 2 * (blk % bpt);
        if ((rc = wr(fd, b, sizeof b, s * SECT)))
            return rc;
    }
    return wr(fd, sec, UNIXPC_VHB, 0);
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

static int write_mbr(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
    if (t->mask & 1)
        return lfail(why, "MBR slices are 1 to 4", -EINVAL);
    for (int i = 1; i <= 4; i++)
        if ((t->mask & (1 << i)) && t->start[i] == 0)
            return lfail(why, "an MBR slice cannot start at sector 0", -EINVAL);
    int rc = resolve(t, disk, 5, why);
    if (rc || (rc = check32(t, 5, why)))
        return rc;
    for (int i = 1; i <= 4; i++)
        for (int j = i + 1; j <= 4; j++)
            if ((t->mask & (1 << i)) && (t->mask & (1 << j)) &&
                t->start[i] < t->start[j] + t->size[j] &&
                t->start[j] < t->start[i] + t->size[i])
                return lfail(why, "MBR slices overlap", -EINVAL);
    uint8_t sec[SECT];
    read0(fd, sec);
    if ((rc = mbr_boot(t, sec, why)))
        return rc;
    memset(sec + 446, 0, 64);
    for (int i = 1; i <= 4; i++)
        if (t->mask & (1 << i))
            mbr_entry(sec + 446 + 16 * (i - 1), t, 0,
                      (uint8_t)(t->type[i] ? t->type[i] : 99), t->start[i], t->size[i]);
    bo_put16le(sec + 510, 0xAA55);
    return wr(fd, sec, SECT, 0);
}

/* An MBR with one active UNIX partition (slice 0 of the VTOC), pdinfo in
 * its sector 29 and the VTOC after it in the same sector, as SVR4's hd.c
 * reads them. */
static int write_vtoc(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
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
    int rc = resolve(t, disk, FILSYS_NSLICE, why);
    if (rc || (rc = check32(t, FILSYS_NSLICE, why)))
        return rc;
    uint64_t base = t->start[0], end = base + t->size[0];
    if (t->size[0] < 31)
        return lfail(why, "VTOC slice 0 is too small to hold pdinfo", -EINVAL);
    int nparts = 1;
    for (int i = 1; i < FILSYS_NSLICE; i++) {
        if (!(t->mask & (1 << i)))
            continue;
        if (t->start[i] < base || t->start[i] + t->size[i] > end)
            return lfail(why, "a VTOC slice lies outside slice 0", -EINVAL);
        nparts = i + 1;
    }
    uint8_t mbr[SECT];
    read0(fd, mbr);
    if ((rc = mbr_boot(t, mbr, why)))
        return rc;
    memset(mbr + 446, 0, 64);
    mbr_entry(mbr + 446, t, 0x80, 99, base, t->size[0]);
    bo_put16le(mbr + 510, 0xAA55);

    uint8_t pd[SECT];
    memset(pd, 0, sizeof pd);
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

/* Sector 1, as a PDP-11 stores it. */
static int write_bsd211(int fd, filsys_label_t *t, uint64_t disk, const char **why) {
    int rc = resolve(t, disk, 8, why);
    if (rc || (rc = check32(t, 8, why)))
        return rc;
    /* Over a 2.11BSD label, what the command does not give is kept: the
     * drive's type and names (4 to 37) and its data, d_rpm, d_interleave,
     * the skews and the rest (52 to 107).  Else they are zero and the type
     * name is "filsys". */
    uint8_t l[SECT];
    if (pread(fd, l, SECT, SECT) != (ssize_t)SECT || bo_get32me(l) != 0x82564557u ||
        bo_get32me(l + 108) != 0x82564557u) {
        memset(l, 0, sizeof l);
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
        uint8_t b0[SECT];
        if (t->bootlen > SECT)
            return lfail(why, "a 2.11BSD boot block is at most 512 bytes", -EINVAL);
        memset(b0, 0, sizeof b0);
        memcpy(b0, t->boot, t->bootlen);
        if ((rc = wr(fd, b0, SECT, 0)))
            return rc;
    }
    return wr(fd, l, SECT, SECT);
}

int filsys_label_write(int fd, const char *kind, const filsys_label_t *spec,
                       const char **why) {
    uint64_t disk = 0;
    if (filsys_dev_size(fd, &disk))
        return lfail(why, "cannot size the disk", -EIO);
    disk /= SECT;
    filsys_label_t t = *spec;
    if (!strcmp(kind, "unixpc"))
        return write_unixpc(fd, &t, disk, why);
    if (!strcmp(kind, "mbr"))
        return write_mbr(fd, &t, disk, why);
    if (!strcmp(kind, "vtoc"))
        return write_vtoc(fd, &t, disk, why);
    if (!strcmp(kind, "bsd211"))
        return write_bsd211(fd, &t, disk, why);
    return lfail(why, "unknown label kind (unixpc, mbr, vtoc, bsd211)", -EINVAL);
}
