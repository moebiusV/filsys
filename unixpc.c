/* unixpc.c - UNIX PC / 3B1 volume home block and spare-sector map.
 *
 * Sector 0 is read through the inner filsys_io_t before the slice translation
 * is installed.  After unixpc_bind(), fs->io offsets are bytes within the
 * selected slice; each 512-byte half is mapped to a physical LBA.  The last
 * sector of a track is a spare and is written only as a bad-block alternate.
 *
 * SPDX-License-Identifier: ISC
 */
#define _POSIX_C_SOURCE 200809L

#include "unixpc.h"
#include "byteorder.h"
#include "filsys.h"

#include <stdlib.h>
#include <string.h>

enum {
    UNIXPC_NEWPART = 0x08,
    UNIXPC_BBT_CELLS = 128,          /* 1024 / 8 */
    /* HDMAXBADBLK is 128, but gdldbbtbl fills bb[] from j = 1 ("Do not use
     * entry zero"), so the driver holds 127 bad blocks */
    UNIXPC_BBT_MAX = 127
};

struct unixpc_bad {
    uint32_t bad_lba;
    uint32_t alt_lba;
};

struct unixpc_map {
    const filsys_io_t *inner;
    unixpc_vhb_t vhb;
    uint32_t origin;                 /* absolute logical block of slice byte 0 */
    uint32_t nblocks;
    uint64_t logical_bytes;
    uint64_t phys_off;
    uint64_t phys_len;
    struct unixpc_bad bad[UNIXPC_BBT_MAX];
    int nbad;
    /* Sectors no write through the map may touch: the volume home block and
     * the bad-block table's sectors.  Slice 0 starts at track 0 and holds them. */
    uint32_t meta[2 + 2 * 8];
    int nmeta;
};

static uint32_t sum32(const uint8_t *p, size_t n) {
    uint32_t s = 0;
    for (size_t i = 0; i + 4 <= n; i += 4)
        s += bo_get32be(p + i);
    return s;
}

static int fail(const char **why, const char *msg) {
    if (why)
        *why = msg;
    return -EINVAL;
}

int unixpc_floppy_geometry(uint32_t cyls, uint32_t heads, uint32_t psectrk) {
    return psectrk % 2 == 0 && heads >= 1 && heads <= 2 && cyls >= 1 && cyls <= 80;
}

int unixpc_parse_vhb(const uint8_t sec[UNIXPC_VHB], unixpc_vhb_t *out,
                     const char **why) {
    memset(out, 0, sizeof *out);
    if (bo_get32be(sec) != UNIXPC_MAGIC) {
        if (why)
            *why = "not a UNIX PC volume";
        return -ENOENT;   /* no label of this kind: not an error */
    }
    /* gd.c's gdcsum(buf, 256): the 32-bit words of the whole 1024-byte
     * logical block sum to -1, not those of the first 512 bytes as the
     * comment on struct vhbd in gdisk.h says. */
    if (sum32(sec, UNIXPC_VHB) != 0xffffffffu)
        return fail(why, "bad volume home block checksum");
    out->cyls = bo_get16be(sec + 14);
    out->heads = bo_get16be(sec + 16);
    out->psectrk = bo_get16be(sec + 18);
    out->pseccyl = bo_get16be(sec + 20);
    out->flags = sec[22];
    out->sectorsz = bo_get16be(sec + 24);
    out->newstyle = (out->flags & UNIXPC_NEWPART) != 0;
    if (out->sectorsz != UNIXPC_SECTOR)
        return fail(why, "sector size is not 512");
    if (out->psectrk < 2)
        return fail(why, "physical sectors per track < 2");
    if (out->heads == 0 || out->cyls == 0 ||
        (uint32_t)out->pseccyl != (uint32_t)out->heads * out->psectrk)
        return fail(why, "sectors per cylinder do not match heads");
    out->tracks = (uint32_t)out->cyls * out->heads;
    /* Sector numbers below are 32-bit (track * psectrk + sector).  They
     * cannot wrap: cyls and pseccyl (= heads * psectrk, checked above) are
     * 16-bit, so the disk has at most 65535 * 65535 < 2^32 sectors. */
    /* A 1024-byte block is two sectors of one track.  A track with an odd
     * sector count (17 on the Winchester) keeps its last sector as a spare,
     * an alternate for a bad one; an even count (8 on the floppy) has no
     * spare and every sector holds data. */
    out->spare = (uint8_t)(out->psectrk & 1);
    out->blocks_per_track =
        (uint32_t)(out->psectrk - out->spare) * out->sectorsz / 1024;
    if (out->blocks_per_track == 0)
        return fail(why, "logical blocks per track is zero");
    out->floppy = (uint8_t)(!memcmp(sec + 8, "Floppy", 6) || !memcmp(sec + 8, "FLOPPY", 6) ||
                            (out->flags & (UNIXPC_FPDENSITY | UNIXPC_FPMIXDENS)) ||
                            unixpc_floppy_geometry(out->cyls, out->heads, out->psectrk));
    for (int i = 0; i < UNIXPC_NSLICE; i++) {
        const uint8_t *p = sec + 26 + 4 * i;
        if (out->newstyle) {
            out->part_start[i] = bo_get32be(p);
        } else {
            out->part_start[i] = bo_get16be(p);
            out->part_count[i] = bo_get16be(p + 2);
        }
        if (out->part_start[i] > out->tracks)
            return fail(why, "slice start past end of disk");
    }
    out->loader_blk = bo_get32be(sec + 90);
    out->loader_len = bo_get16be(sec + 94);
    out->bbt_blk = bo_get32be(sec + 96);
    out->bbt_len = bo_get16be(sec + 100);
    if (why)
        *why = NULL;
    return 0;
}

int unixpc_slice(const unixpc_vhb_t *v, int slice,
                 uint32_t *origin, uint32_t *nblocks, const char **why) {
    if (slice < 0 || slice >= UNIXPC_NSLICE)
        return fail(why, "slice number out of range");
    uint32_t start = v->part_start[slice];
    if (slice != 0 && start == 0) {
        if (why)
            *why = "slice is absent";
        return -ENOENT;
    }
    uint32_t next = v->tracks;
    for (int i = 0; i < UNIXPC_NSLICE; i++) {
        if (i == slice)
            continue;
        uint32_t s = v->part_start[i];
        if (i != 0 && s == 0)
            continue;
        if (s > start && s < next)
            next = s;
    }
    uint32_t bpt = v->blocks_per_track;
    if (!v->newstyle) {
        uint32_t count = v->part_count[slice];
        if (count == 0)
            return fail(why, "slice length is zero");
        uint64_t end = (uint64_t)start * bpt + count;
        if (end > (uint64_t)next * bpt)
            return fail(why, "old-style slice crosses the next partition");
        if (end > (uint64_t)v->tracks * bpt)
            return fail(why, "slice extends past the disk");
        *origin = start * bpt;
        *nblocks = count;
    } else {
        if (next <= start)
            return fail(why, "slice length is zero");
        *origin = start * bpt;
        *nblocks = (next - start) * bpt;
    }
    if (*nblocks == 0)
        return fail(why, "slice length is zero");
    if (why)
        *why = NULL;
    return 0;
}

int unixpc_map_block(const unixpc_vhb_t *v, uint32_t block,
                     uint32_t lba[2], const char **why) {
    uint64_t maxb = (uint64_t)v->tracks * v->blocks_per_track;
    if ((uint64_t)block >= maxb)
        return fail(why, "logical block past end of disk");
    uint32_t bpt = v->blocks_per_track;
    uint32_t track = block / bpt;
    uint32_t index = block % bpt;
    uint32_t first = track * v->psectrk + index * 2;
    uint32_t sec0 = index * 2;
    uint32_t sec1 = sec0 + 1;
    if (sec0 >= (uint32_t)(v->psectrk - v->spare) ||
        sec1 >= (uint32_t)(v->psectrk - v->spare))
        return fail(why, "logical block maps onto the spare sector");
    uint32_t nsec = v->tracks * v->psectrk;
    if (first + 1 >= nsec)
        return fail(why, "logical block past end of disk");
    lba[0] = first;
    lba[1] = first + 1;
    if (why)
        *why = NULL;
    return 0;
}

/* One 1024-byte bad-block table block, read as the 3.51 driver reads it
 * (io/gd.c gdldbbtbl, io/gdhd.c): cell 0 holds the checksum and, in altblk,
 * the next table block (0 ends the chain); cells 1 to 127 are four
 * big-endian ushorts: cylinder, physical sector within the cylinder, the
 * absolute track whose spare sector replaces it, and nxtind.  A cell of
 * cylinder 0 and sector 0 ends the table.  The driver ignores nxtind and
 * cell 0's count (it builds its own chains), and keeps the first of two
 * cells for one sector; so does this.  Two bad sectors sent to one spare,
 * which the driver accepts and which would overwrite each other, are
 * refused, as is a replacement that is itself listed bad.  *end is set at
 * the end of the table. */
static int bbt_block(struct unixpc_map *m, const uint8_t *blk, uint16_t *next_out,
                     int *end, const char **why) {
    if (sum32(blk, 1024) != 0xffffffffu)
        return fail(why, "bad block table checksum");
    *next_out = bo_get16be(blk + 4);
    *end = 0;
    uint32_t ntracks = (uint32_t)m->vhb.cyls * m->vhb.heads;
    for (int i = 1; i < UNIXPC_BBT_CELLS; i++) {
        /* The driver tests j < szbb before it looks at a cell: once 127 are
         * held it reads no more, says "Bad block table overflow" if another
         * block follows, and the caller ignores that ((void)gdldbbtbl): the
         * 127 stay in force and the disk is used.  So does this. */
        if (m->nbad == UNIXPC_BBT_MAX) {
            *end = 1;
            break;
        }
        const uint8_t *p = blk + i * 8;
        uint16_t cyl = bo_get16be(p), bad = bo_get16be(p + 2), alt = bo_get16be(p + 4);
        if (cyl == 0 && bad == 0) {
            *end = 1;
            break;
        }
        if (!m->vhb.spare)
            return fail(why, "bad blocks listed on a disk with no spare sectors");
        if (cyl >= m->vhb.cyls)
            return fail(why, "bad block table names a cylinder past the disk");
        if (bad >= m->vhb.pseccyl)
            return fail(why, "bad block sector is outside its cylinder");
        if (alt >= ntracks)
            return fail(why, "bad block alternate track is past the disk");
        uint32_t bad_lba = (uint32_t)cyl * m->vhb.pseccyl + bad;
        uint32_t alt_lba = (uint32_t)alt * m->vhb.psectrk + (uint32_t)(m->vhb.psectrk - 1);
        int dup = 0;
        for (int k = 0; k < m->nbad; k++) {
            if (m->bad[k].bad_lba == bad_lba)
                dup = 1;   /* the driver keeps the first */
            else if (m->bad[k].alt_lba == alt_lba)
                return fail(why, "two bad blocks share one alternate");
        }
        if (dup)
            continue;
        m->bad[m->nbad].bad_lba = bad_lba;
        m->bad[m->nbad].alt_lba = alt_lba;
        m->nbad++;
    }
    if (m->nbad == UNIXPC_BBT_MAX)
        *end = 1;   /* full after this block: the driver reads no further */
    if (why)
        *why = NULL;
    return 0;
}

static int read_logical(filsys_edition_t *fs, const filsys_io_t *inner,
                        const unixpc_vhb_t *v, uint32_t block, uint8_t *buf,
                        const char **why) {
    uint32_t lba[2];
    if (unixpc_map_block(v, block, lba, why))
        return -EINVAL;
    if (inner->read(fs, buf, UNIXPC_SECTOR, (off_t)lba[0] * UNIXPC_SECTOR) ||
        inner->read(fs, buf + UNIXPC_SECTOR, UNIXPC_SECTOR,
                    (off_t)lba[1] * UNIXPC_SECTOR))
        return fail(why, "bad block table block is unreadable");
    return 0;
}

static int load_bbt_with(filsys_edition_t *fs, struct unixpc_map *m, const char **why,
        uint8_t *blk) {
    if (m->vhb.bbt_len == 0)
        return 0;   /* no table: no sector is remapped */
    if (m->vhb.bbt_len > 8)
        return fail(why, "bad block table continues past its length");
    const filsys_io_t *inner = m->inner;
    uint32_t blkno = m->vhb.bbt_blk;
    uint32_t seen[8];
    for (int n = 0; ; n++) {
        /* The driver follows the chain until a 0 link or the end cell.  A
         * block with no end cell linking back to an earlier one, whose
         * cells are duplicates, makes it read them for ever: its table
         * never fills, so it never reports overflow.  The chain is held to
         * the reserved area's length and refused if it loops. */
        if (n == m->vhb.bbt_len)
            return fail(why, "bad block table continues past its length");
        for (int k = 0; k < n; k++)
            if (seen[k] == blkno)
                return fail(why, "bad block table chain loops");
        seen[n] = blkno;
        uint16_t next = 0;
        int end = 0;
        if (read_logical(fs, inner, &m->vhb, blkno, blk, why))
            return -EINVAL;
        uint32_t lba[2];
        if (unixpc_map_block(&m->vhb, blkno, lba, why) == 0) {
            m->meta[m->nmeta++] = lba[0];
            m->meta[m->nmeta++] = lba[1];
        }
        if (bbt_block(m, blk, &next, &end, why))
            return -EINVAL;
        if (end || next == 0)
            break;
        blkno = next;
    }
    /* A replacement that is itself listed bad holds nothing. */
    for (int i = 0; i < m->nbad; i++)
        for (int k = 0; k < m->nbad; k++)
            if (m->bad[k].bad_lba == m->bad[i].alt_lba)
                return fail(why, "bad block replacement is itself bad");
    return 0;
}

static int load_bbt(filsys_edition_t *fs, struct unixpc_map *m, const char **why) {
    struct {
        uint8_t blk[1024];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = load_bbt_with(fs, m, why, b->blk);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static const filsys_io_t unixpc_io;

static int unixpc_bind_with(filsys_edition_t *fs, int slice, const char **why,
        uint8_t *sec) {
    if (!fs->io)
        fs->io = &filsys_io_file;
    const filsys_io_t *inner = fs->io;
    if (inner->read(fs, sec, UNIXPC_VHB, 0))
        return fail(why, "cannot read volume home block");
    struct unixpc_map *m = filsys_alloc(FILSYS_AL_MOUNT, sizeof *m, 1);
    if (!m)
        return fail(why, "out of memory");
    m->inner = inner;
    m->meta[m->nmeta++] = 0;   /* the volume home block, both sectors */
    m->meta[m->nmeta++] = 1;
    int rc = unixpc_parse_vhb(sec, &m->vhb, why);
    if (rc) {
        filsys_free(FILSYS_AL_MOUNT, m, sizeof *m);
        return rc;
    }
    uint32_t origin = 0, nblocks = 0;
    rc = unixpc_slice(&m->vhb, slice, &origin, &nblocks, why);
    if (rc) {
        filsys_free(FILSYS_AL_MOUNT, m, sizeof *m);
        return rc;
    }
    m->origin = origin;
    m->nblocks = nblocks;
    m->logical_bytes = (uint64_t)nblocks * 1024;
    uint32_t bpt = m->vhb.blocks_per_track;
    uint32_t start_track = origin / bpt;
    uint32_t ntracks = (nblocks + bpt - 1) / bpt;
    m->phys_off = (uint64_t)start_track * m->vhb.psectrk * UNIXPC_SECTOR;
    m->phys_len = (uint64_t)ntracks * m->vhb.psectrk * UNIXPC_SECTOR;
    uint64_t sz = 0;
    if (filsys_dev_size(fs->fd, &sz) != 0 || m->phys_off + m->phys_len > sz) {
        filsys_free(FILSYS_AL_MOUNT, m, sizeof *m);
        return fail(why, "slice extends past the disk");
    }
    if (load_bbt(fs, m, why)) {
        filsys_free(FILSYS_AL_MOUNT, m, sizeof *m);
        return -EINVAL;
    }
    fs->io_state = m;
    fs->imgsize = m->logical_bytes;
    fs->io = &unixpc_io;
    if (why)
        *why = NULL;
    return 0;
}

int unixpc_bind(filsys_edition_t *fs, int slice, const char **why) {
    struct {
        uint8_t sec[UNIXPC_VHB];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = unixpc_bind_with(fs, slice, why, b->sec);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int remap_lba(const struct unixpc_map *m, uint32_t phys, uint32_t *out,
                     int *is_alt) {
    *is_alt = 0;
    for (int i = 0; i < m->nbad; i++) {
        if (m->bad[i].bad_lba == phys) {
            *out = m->bad[i].alt_lba;
            *is_alt = 1;
            return 0;
        }
    }
    *out = phys;
    return 0;
}

/* off is a byte offset in the slice.  Split on 512-byte halves so one side
 * of a logical block can be remapped and the other not. */
static int unixpc_xfer(filsys_edition_t *fs, void *buf, size_t n, off_t off, int write) {
    struct unixpc_map *m = fs->io_state;
    if (!m || !m->inner)
        return -EIO;
    if (write && fs->readonly)
        return -EROFS;
    if (off < 0)
        return -EINVAL;
    uint64_t u = (uint64_t)off;
    if (n > m->logical_bytes || u > m->logical_bytes - n)
        return -EINVAL;
    uint8_t *p = buf;
    while (n) {
        uint32_t sec = (uint32_t)(u / UNIXPC_SECTOR);
        uint32_t blk = sec / 2;
        int half = (int)(sec % 2);
        size_t into = (size_t)(u % UNIXPC_SECTOR);
        size_t chunk = UNIXPC_SECTOR - into;
        if (chunk > n)
            chunk = n;
        uint32_t lba[2];
        const char *why = NULL;
        if (unixpc_map_block(&m->vhb, m->origin + blk, lba, &why))
            return -EIO;
        uint32_t phys = lba[half];
        int is_alt = 0;
        if (remap_lba(m, phys, &phys, &is_alt))
            return -EIO;
        /* A spare is written only when it is the alternate for this half. */
        if (m->vhb.spare && !is_alt &&
            (phys % m->vhb.psectrk) == (uint32_t)(m->vhb.psectrk - 1))
            return -EIO;
        if (write) {
            for (int i = 0; i < m->nmeta; i++)
                if (m->meta[i] == phys)
                    return -EROFS;   /* the label or its bad-block table */
        }
        off_t poff = (off_t)phys * UNIXPC_SECTOR + (off_t)into;
        int rc = write ? m->inner->write(fs, p, chunk, poff)
                       : m->inner->read(fs, p, chunk, poff);
        if (rc)
            return rc;
        p += chunk;
        n -= chunk;
        u += chunk;
    }
    return 0;
}

static int unixpc_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    return unixpc_xfer(fs, buf, n, off, 0);
}

static int unixpc_write(filsys_edition_t *fs, const void *buf, size_t n, off_t off) {
    return unixpc_xfer(fs, (void *)buf, n, off, 1);
}

/* Drop the map and put the inner transport back (filsys_io_release). */
static void unixpc_release(filsys_edition_t *fs) {
    struct unixpc_map *m = fs->io_state;
    if (!m)
        return;
    if (fs->io == &unixpc_io && m->inner)
        fs->io = m->inner;
    filsys_free(FILSYS_AL_MOUNT, m, sizeof *m);
    fs->io_state = NULL;
}

/* The physical span of the slice, one spare sector per track (image lock). */
static int unixpc_span(const filsys_edition_t *fs, uint64_t *off, uint64_t *len) {
    const struct unixpc_map *m = fs->io_state;
    if (!m)
        return -EINVAL;
    *off = m->phys_off;
    *len = m->phys_len;
    return 0;
}

static const filsys_io_t unixpc_io = {
    unixpc_read, unixpc_write, unixpc_release, unixpc_span
};

static int unixpc_slices_with(filsys_edition_t *fs, const char **why,
        uint8_t *sec) {
    const filsys_io_t *io = fs->io ? fs->io : &filsys_io_file;
    if (io->read(fs, sec, UNIXPC_VHB, 0))
        return -ENOENT;   /* too short to hold a label */
    unixpc_vhb_t v;
    int rc = unixpc_parse_vhb(sec, &v, why);
    if (rc)
        return rc;
    int mask = 0;
    for (int i = 0; i < UNIXPC_NSLICE; i++) {
        uint32_t origin, nblocks;
        if (unixpc_slice(&v, i, &origin, &nblocks, NULL) == 0)
            mask |= 1 << i;
    }
    return mask;
}

int unixpc_slices(filsys_edition_t *fs, const char **why) {
    struct {
        uint8_t sec[UNIXPC_VHB];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = unixpc_slices_with(fs, why, b->sec);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}
