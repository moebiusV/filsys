/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* dir_var.c - directories of variable-length entries that do not cross a
 * chunk: 2.11BSD's and the Fast File System's.  An entry is an inode number,
 * a 16-bit record length, a name length and the name.
 *
 * 2.11BSD: a 16-bit inode number, a 16-bit name length, 512-byte chunks, and
 * the name's NUL counted in the record.  FFS: a 32-bit inode number, chunks
 * of the volume's DIRBLKSIZ (512 bytes; 1024 on NeXT's and Apple's volumes);
 * 4.2BSD stores the name length in 16 bits, 4.4BSD in 8, after a byte of file
 * type. */
#include "filsys_sys.h"

#include "v7fs.h"
#include "filsys_ops.h"
#include "check.h"
#include "ffs.h"

enum {
    FFS_DIRHDR = 8,
    DT_WHITEOUT = 14,
};

/* ---- the record ---------------------------------------------------------- */

typedef struct {
    uint32_t ino;       /* 0: the record is free */
    uint16_t reclen;
    uint16_t namlen;
} var_rec;

/* UFS's records and RetroBSD's begin with a 32-bit inode number, so their
 * header is 8 bytes and reclen is at 4; 2.11BSD's is 6, reclen at 2. */
static int var_wide(const filsys_edition_t *fs) {
    return fs->desc.is_ufs || fs->desc.dir_wide;
}

static size_t var_hdr(const filsys_edition_t *fs) {
    return var_wide(fs) ? FFS_DIRHDR : BSD211_DIRHDRSZ;
}

static size_t var_chunk(const filsys_edition_t *fs) {
    return fs->desc.is_ufs ? fs->ffs.dirblk
         : fs->desc.dir_wide ? fs->desc.bsize : BSD211_DIRBLKSIZ;
}

/* Bytes an entry with a name of `len` needs: header, name, NUL, padding. */
static uint32_t var_dirsiz(const filsys_edition_t *fs, size_t len) {
    return ((uint32_t)(var_hdr(fs) + len) + 1 + 3) & ~3u;
}

/* The record at c+rel, in a chunk that ends at c+end.  Every walk goes through
 * here, so the bounds rules are stated once: the header is inside the chunk,
 * the length is a multiple of four that does not run past it, and the name
 * (2.11BSD: and its NUL) fits inside the record.  -1 if it is malformed.
 * d_namlen is the image's word and sizes the copies, so the name's bound
 * matters as much as the record's. */
static int var_record(const filsys_edition_t *fs, const uint8_t *c, size_t rel,
                      size_t end, var_rec *r) {
    if (rel + var_hdr(fs) > end)
        return -1;
    const uint8_t *d = c + rel;
    size_t nul = 0;
    if (var_wide(fs)) {
        r->ino = fs->desc.bo->get32(d);
        r->reclen = fs->desc.bo->get16(d + 4);
        r->namlen = fs->desc.is_ufs && fs->ffs.newfmt ? d[7] : fs->desc.bo->get16(d + 6);
        nul = !fs->desc.is_ufs;
    } else {
        r->ino = fs->desc.bo->get16(d);
        r->reclen = fs->desc.bo->get16(d + 2);
        r->namlen = fs->desc.bo->get16(d + 4);
        nul = 1;
    }
    if (r->reclen < var_hdr(fs) || r->reclen < BSD211_DIRMINSZ ||
        (r->reclen & 3u) || rel + r->reclen > end ||
        var_hdr(fs) + r->namlen + nul > r->reclen)
        return -1;
    return 0;
}

static void var_set_reclen(const filsys_edition_t *fs, uint8_t *d, uint32_t n) {
    fs->desc.bo->put16(d + (var_wide(fs) ? 4 : 2), (uint16_t)n);
}

static void var_put(const filsys_edition_t *fs, uint8_t *d, uint32_t ino,
                    uint32_t reclen, const char *name, size_t len, uint8_t type) {
    if (var_wide(fs)) {
        fs->desc.bo->put32(d, ino);
        if (fs->desc.is_ufs && fs->ffs.newfmt) {
            d[6] = type;
            d[7] = (uint8_t)len;
        } else {
            fs->desc.bo->put16(d + 6, (uint16_t)len);
        }
    } else {
        fs->desc.bo->put16(d, (uint16_t)ino);
        fs->desc.bo->put16(d + 4, (uint16_t)len);
    }
    var_set_reclen(fs, d, reclen);
    memset(d + var_hdr(fs), 0, var_dirsiz(fs, len) - var_hdr(fs));
    memcpy(d + var_hdr(fs), name, len);
}

/* Take the record at c+rel out of its chunk: it joins the one before it, at
 * c+prev; the first of a chunk (prev == rel) is only marked free. */
static void var_drop(const filsys_edition_t *fs, uint8_t *c, size_t prev,
                     size_t rel, uint16_t reclen) {
    if (prev != rel) {
        var_set_reclen(fs, c + prev, (uint32_t)(rel - prev) + reclen);
        return;
    }
    if (var_wide(fs))
        fs->desc.bo->put32(c + rel, 0);
    else
        fs->desc.bo->put16(c + rel, 0);
}

/* ---- reading ------------------------------------------------------------- */

/* The next live entry at or after st->next_off, read a chunk at a time; the
 * name is a pointer into the chunk.  A malformed record ends the walk: a
 * damaged directory yields what comes before the damage. */
int var_dir_iter(filsys_iter_state_t *st, uint32_t *ino, const char **name,
                 uint16_t *namlen, uint64_t *next_off) {
    filsys_edition_t *fs = st->fs;
    filsys_inode_t *ip = &st->ip;
    const size_t blk = var_chunk(fs);

    while (st->next_off < ip->size) {
        uint64_t off = st->next_off;
        uint64_t chunk = off & ~(uint64_t)(blk - 1);
        if (st->buf_off != chunk || st->buf_n == 0) {
            size_t n = blk;
            if (n > ip->size - chunk)
                n = (size_t)(ip->size - chunk);
            ssize_t got = filsys_dir_read(fs, ip, st->buf, n, (off_t)chunk);
            if (got < 0)
                return (int)got;
            st->buf_off = (size_t)chunk;
            st->buf_n = (size_t)got;
        }
        /* Walk the chunk from its start: a resume offset in the middle of a
         * record must not be taken for one. */
        size_t rel = 0;
        var_rec r;
        while (rel + var_hdr(fs) <= st->buf_n) {
            if (var_record(fs, st->buf, rel, st->buf_n, &r) ||
                r.namlen > fs->desc.max_namlen)
                return 0;
            const uint8_t *d = st->buf + rel;
            /* FFS passes over an entry with no name, and a whiteout */
            if (chunk + rel >= off && r.ino != 0 &&
                !(fs->desc.is_ufs && (r.namlen == 0 ||
                  (fs->ffs.newfmt && d[6] == DT_WHITEOUT)))) {
                *ino = r.ino;
                *name = (const char *)(d + var_hdr(fs));
                *namlen = r.namlen;
                *next_off = chunk + rel + r.reclen;
                st->next_off = *next_off;
                return 1;
            }
            rel += r.reclen;
        }
        st->next_off = chunk + blk;
    }
    return 0;
}

static int var_dir_lookup(filsys_edition_t *fs, filsys_inode_t *ip,
                          const char *name, uint32_t *ino) {
    size_t bytes = sizeof(filsys_iter_state_t) + var_chunk(fs);
    filsys_iter_state_t *st = filsys_alloc(FILSYS_AL_SCRATCH, bytes, 1);
    if (!st)
        return -ENOMEM;
    st->fs = fs;
    st->ip = *ip;
    st->buf = (uint8_t *)(st + 1);
    size_t want = strlen(name);
    uint32_t found;
    const char *ename;
    uint16_t len;
    uint64_t next;
    int rc;
    while ((rc = var_dir_iter(st, &found, &ename, &len, &next)) == 1)
        if (len == want && memcmp(ename, name, len) == 0) {
            *ino = found;
            break;
        }
    filsys_free(FILSYS_AL_SCRATCH, st, bytes);
    return rc == 1 ? 0 : rc ? rc : -ENOENT;
}

/* ---- 2.11BSD: add and remove hold the directory whole --------------------- */

/* No sound directory is near this: 65535 inodes of 72-byte records are under
 * 5 MB.  RetroBSD's i-numbers go further, and 16 MB still holds over 200,000
 * of the longest names. */
enum { BSD211_MAXDIRSZ = 16 * 1024 * 1024 };

/* A directory's size is the image's word: check it before it sizes an
 * allocation or a walk. */
static int bsd211_too_big(const filsys_edition_t *fs, const v7_inode_t *ip) {
    return ip->size > BSD211_MAXDIRSZ ||
           ip->size > (uint64_t)fs->fsize * fs->desc.bsize;
}

/* Read the whole directory into a malloc'd buffer.  *n receives the byte count.
 * The caller frees. */
static int bsd211_slurp(filsys_edition_t *fs, v7_inode_t *ip, uint8_t **out, size_t *n) {
    if (bsd211_too_big(fs, ip))
        return -EIO;
    uint8_t *buf = filsys_alloc(FILSYS_AL_SCRATCH, ip->size ? ip->size : 1, 0);
    if (!buf)
        return -ENOMEM;
    ssize_t got = filsys_dir_read(fs, ip, buf, ip->size, 0);
    if (got < 0) { filsys_free(FILSYS_AL_SCRATCH, buf, ip->size ? ip->size : 1); return (int)got; }
    *out = buf;
    *n = (size_t)got;
    return 0;
}

/* The record after the one at *off (reclen r->reclen, 0 before the first) in a
 * directory held whole.  0 at the end or at the first malformed record. */
static int bsd211_next(const filsys_edition_t *fs, const uint8_t *buf, size_t n,
                       size_t *off, var_rec *r) {
    size_t at = *off + r->reclen;
    size_t end = (at / var_chunk(fs) + 1) * var_chunk(fs);
    if (var_record(fs, buf, at, end < n ? end : n, r) ||
        r->namlen > fs->desc.max_namlen)
        return 0;
    *off = at;
    return 1;
}

int bsd211_dir_lookup(filsys_edition_t *fs, v7_inode_t *ip, const char *name, uint32_t *ino) {
    if (bsd211_too_big(fs, ip))
        return -EIO;
    return var_dir_lookup(fs, ip, name, ino);
}

int bsd211_dir_add(filsys_edition_t *fs, v7_inode_t *ip, uint32_t ino, const char *name) {
    uint8_t *chunk = filsys_scratch(fs, SC_BSD211_DIR_ADD_CHUNK, (uint32_t)var_chunk(fs));
    if (!chunk)
        return -ENOMEM;
    memset(chunk, 0, var_chunk(fs));
    size_t namlen = strlen(name);
    if (namlen == 0 || namlen > fs->desc.max_namlen)
        return -ENAMETOOLONG;
    if (strchr(name, '/'))
        return -EINVAL;
    uint32_t need = var_dirsiz(fs, namlen);

    uint8_t *buf = NULL;
    size_t n = 0;
    int rc = bsd211_slurp(fs, ip, &buf, &n);
    if (rc)
        return rc;

    /* As 2.11BSD's direnter: the first record with room for the new entry
     * in its slack takes it.  A free record (d_ino 0) is reused whole; a
     * live one is cut to its own size and the new entry takes the rest. */
    var_rec r = {0};
    size_t off = 0, end = 0;
    while (bsd211_next(fs, buf, n, &off, &r)) {
        end = off + r.reclen;
        uint32_t used = r.ino ? var_dirsiz(fs, r.namlen) : 0;
        if (r.reclen < used + need)
            continue;
        uint32_t reclen = r.reclen - used;
        if (used)
            var_set_reclen(fs, buf + off, used);
        memset(buf + off + used, 0, reclen);
        var_put(fs, buf + off + used, ino, reclen, name, namlen, 0);
        ssize_t w = filsys_file_write(fs, ip, buf, n, 0);
        filsys_free(FILSYS_AL_SCRATCH, buf, ip->size ? ip->size : 1);
        return w < 0 ? (int)w : 0;
    }
    filsys_free(FILSYS_AL_SCRATCH, buf, ip->size ? ip->size : 1);

    /* No room: the directory grows by one 512-byte chunk (DIRBLKSIZ) holding
     * the new entry, whose record fills the chunk.  It goes at the end of the
     * directory, which is where the last valid record of a sound one ends, on
     * a chunk boundary; a damaged directory is not grown over the damage. */
    if (end != ip->size || end % var_chunk(fs))
        return -EIO;
    memset(chunk, 0, var_chunk(fs));
    var_put(fs, chunk, ino, var_chunk(fs), name, namlen, 0);
    ssize_t w = filsys_file_write(fs, ip, chunk, var_chunk(fs), (off_t)end);
    return w < 0 ? (int)w : 0;
}

int bsd211_dir_remove(filsys_edition_t *fs, v7_inode_t *ip, const char *name) {
    size_t namlen = strlen(name);
    uint8_t *buf = NULL;
    size_t n = 0;
    int rc = bsd211_slurp(fs, ip, &buf, &n);
    if (rc)
        return rc;

    /* As 2.11BSD's dirremove: the record joins the one before it in its
     * chunk; the first record of a chunk is only marked free (d_ino 0). */
    var_rec r = {0};
    size_t off = 0, prev = 0;
    while (bsd211_next(fs, buf, n, &off, &r)) {
        if (off % var_chunk(fs) == 0)
            prev = off;
        if (r.ino == 0 || r.namlen != namlen ||
            memcmp(buf + off + var_hdr(fs), name, namlen) != 0) {
            prev = off;
            continue;
        }
        var_drop(fs, buf, prev, off, r.reclen);
        ssize_t w = filsys_file_write(fs, ip, buf, n, 0);
        filsys_free(FILSYS_AL_SCRATCH, buf, ip->size ? ip->size : 1);
        return w < 0 ? (int)w : 0;
    }
    filsys_free(FILSYS_AL_SCRATCH, buf, ip->size ? ip->size : 1);
    return -ENOENT;
}

/* ---- FFS: a chunk at a time ---------------------------------------------- */

/* Read chunk `at` of the directory, whole. */
static int chunk_read(filsys_edition_t *fs, filsys_inode_t *ip, uint8_t *c, uint64_t at) {
    const size_t blk = fs->ffs.dirblk;
    ssize_t got = filsys_dir_read(fs, ip, c, blk, (off_t)at);
    return got < 0 ? (int)got : got == (ssize_t)blk ? 0 : -EIO;
}

/* Put the entry in the first record with room in its slack, or grow the
 * directory by a chunk. */
static int add_in(filsys_edition_t *fs, filsys_inode_t *ip, uint8_t *c,
                  uint32_t ino, const char *name, size_t len, uint8_t type) {
    const size_t blk = fs->ffs.dirblk;
    uint32_t need = var_dirsiz(fs, len);
    for (uint64_t at = 0; at + blk <= ip->size; at += blk) {
        int rc = chunk_read(fs, ip, c, at);
        if (rc)
            return rc;
        var_rec r;
        for (size_t rel = 0; rel < blk; rel += r.reclen) {
            if (var_record(fs, c, rel, blk, &r))
                return -EIO;
            uint32_t used = r.ino ? var_dirsiz(fs, r.namlen) : 0;
            if (r.reclen < used + need)
                continue;
            if (used)
                var_set_reclen(fs, c + rel, used);
            var_put(fs, c + rel + used, ino, r.reclen - used, name, len, type);
            ssize_t w = filsys_file_write(fs, ip, c, blk, (off_t)at);
            return w < 0 ? (int)w : 0;
        }
    }
    if (ip->size % blk)
        return -EIO;
    memset(c, 0, blk);
    var_put(fs, c, ino, (uint32_t)blk, name, len, type);
    ssize_t w = filsys_file_write(fs, ip, c, blk, (off_t)ip->size);
    return w < 0 ? (int)w : 0;
}

static int ffs_dir_add(filsys_edition_t *fs, filsys_inode_t *ip, uint32_t ino,
                       const char *name) {
    const size_t blk = fs->ffs.dirblk;
    size_t len = strlen(name);
    if (len == 0 || len > FFS_MAXNAMLEN)
        return -ENAMETOOLONG;
    if (memchr(name, '/', len))
        return -EINVAL;
    filsys_inode_t target;
    int rc = fs->desc.ops->inode->read_inode(fs, ino, &target);
    if (rc)
        return rc;
    uint8_t *c = filsys_alloc(FILSYS_AL_BLOCK, blk, 0);
    if (!c)
        return -ENOMEM;
    /* the type byte is the inode's type bits */
    rc = add_in(fs, ip, c, ino, name, len, (uint8_t)(target.mode >> 12));
    filsys_free(FILSYS_AL_BLOCK, c, blk);
    if (rc == 0 && len == 2 && name[0] == '.' && name[1] == '.')
        rc = ffs_note_parent(fs, ip->ino, ino);
    return rc;
}

/* The record joins the one before it in its chunk; the first of a chunk is
 * only marked free. */
static int remove_in(filsys_edition_t *fs, filsys_inode_t *ip, uint8_t *c,
                     const char *name, size_t len) {
    const size_t blk = fs->ffs.dirblk;
    for (uint64_t at = 0; at + blk <= ip->size; at += blk) {
        int rc = chunk_read(fs, ip, c, at);
        if (rc)
            return rc;
        var_rec r;
        size_t prev = 0;
        for (size_t rel = 0; rel < blk; prev = rel, rel += r.reclen) {
            if (var_record(fs, c, rel, blk, &r))
                return -EIO;
            if (!r.ino || r.namlen != len ||
                memcmp(c + rel + FFS_DIRHDR, name, len) != 0)
                continue;
            var_drop(fs, c, prev, rel, r.reclen);
            ssize_t w = filsys_file_write(fs, ip, c, blk, (off_t)at);
            return w < 0 ? (int)w : 0;
        }
    }
    return -ENOENT;
}

static int ffs_dir_remove(filsys_edition_t *fs, filsys_inode_t *ip, const char *name) {
    const size_t blk = fs->ffs.dirblk;
    uint8_t *c = filsys_alloc(FILSYS_AL_BLOCK, blk, 0);
    if (!c)
        return -ENOMEM;
    int rc = remove_in(fs, ip, c, name, strlen(name));
    filsys_free(FILSYS_AL_BLOCK, c, blk);
    return rc;
}

/* The record before a malformed one is made to reach the end of its chunk; a
 * chunk whose first record is malformed becomes one free record. */
static int ffs_dir_salvage(filsys_edition_t *fs, filsys_inode_t *ip, int fix,
                           uint64_t *at_out) {
    const size_t blk = fs->ffs.dirblk;
    uint8_t *c = filsys_alloc(FILSYS_AL_BLOCK, blk, 0);
    if (!c)
        return -ENOMEM;
    int found = 0, rc = 0;
    for (uint64_t at = 0; !rc && at + blk <= ip->size; at += blk) {
        rc = chunk_read(fs, ip, c, at);
        if (rc)
            break;
        var_rec r;
        size_t prev = blk;
        for (size_t rel = 0; rel < blk; prev = rel, rel += r.reclen) {
            if (!var_record(fs, c, rel, blk, &r))
                continue;
            if (!found)
                *at_out = at + rel;
            found = 1;
            if (fix) {
                if (prev == blk) {
                    memset(c, 0, blk);
                    fs->desc.bo->put16(c + 4, (uint16_t)blk);
                } else {
                    fs->desc.bo->put16(c + prev + 4, (uint16_t)(blk - prev));
                }
                ssize_t w = filsys_file_write(fs, ip, c, blk, (off_t)at);
                rc = w < 0 ? (int)w : 0;
            }
            break;
        }
    }
    filsys_free(FILSYS_AL_BLOCK, c, blk);
    return rc ? rc : found;
}

const struct filsys_dir_ops dir_ffs = {
    .dir_iter   = var_dir_iter,
    .dir_add    = ffs_dir_add,
    .dir_remove = ffs_dir_remove,
    .dir_lookup = var_dir_lookup,
    .dir_salvage = ffs_dir_salvage,
};
