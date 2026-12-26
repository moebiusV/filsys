/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* dir_ffs.c - Fast File System directories: variable-length entries that do
 * not cross a chunk of the volume's DIRBLKSIZ (512 bytes; 1024 on NeXT's and
 * Apple's volumes).  An entry is a 32-bit inode number, a 16-bit
 * record length, the name length and the name.  4.2BSD stores the length in
 * 16 bits; 4.4BSD in 8, after a byte of file type. */
#include "filsys_sys.h"

#include "filsys_ops.h"
#include "check.h"
#include "ffs.h"

enum {
    DIRHDR = 8,
    DT_WHITEOUT = 14,
};

/* The next live entry at or after st->next_off.  A malformed record ends the
 * walk: a damaged directory yields what comes before the damage. */
static int ffs_dir_iter(filsys_iter_state_t *st, uint32_t *ino, const char **name,
                        uint16_t *namlen, uint64_t *next_off) {
    filsys_edition_t *fs = st->fs;
    filsys_inode_t *ip = &st->ip;
    const size_t blk = fs->ffs.dirblk;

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
        while (rel + DIRHDR <= st->buf_n) {
            const uint8_t *d = st->buf + rel;
            uint32_t eino = fs->desc.bo->get32(d);
            uint16_t reclen = fs->desc.bo->get16(d + 4);
            uint16_t nlen = fs->ffs.newfmt ? d[7] : fs->desc.bo->get16(d + 6);
            if (reclen < DIRHDR || (reclen & 3u) || rel + reclen > st->buf_n)
                return 0;
            if ((uint32_t)nlen + DIRHDR > reclen || nlen > FFS_MAXNAMLEN)
                return 0;
            if (chunk + rel >= off && eino != 0 && nlen != 0 &&
                !(fs->ffs.newfmt && d[6] == DT_WHITEOUT)) {
                *ino = eino;
                *name = (const char *)(d + DIRHDR);
                *namlen = nlen;
                *next_off = chunk + rel + reclen;
                st->next_off = *next_off;
                return 1;
            }
            rel += reclen;
        }
        st->next_off = chunk + blk;
    }
    return 0;
}

static int ffs_dir_lookup(filsys_edition_t *fs, filsys_inode_t *ip,
                          const char *name, uint32_t *ino) {
    size_t bytes = sizeof(filsys_iter_state_t) + fs->ffs.dirblk;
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
    while ((rc = ffs_dir_iter(st, &found, &ename, &len, &next)) == 1)
        if (len == want && memcmp(ename, name, len) == 0) {
            *ino = found;
            break;
        }
    filsys_free(FILSYS_AL_SCRATCH, st, bytes);
    return rc == 1 ? 0 : rc ? rc : -ENOENT;
}

/* Bytes an entry with a name of `len` needs: header, name, NUL, padding. */
static uint32_t dirsiz(size_t len) {
    return (DIRHDR + (uint32_t)len + 1 + 3) & ~3u;
}

static void put_entry(filsys_edition_t *fs, uint8_t *d, uint32_t ino,
                      uint32_t reclen, const char *name, size_t len, uint8_t type) {
    fs->desc.bo->put32(d, ino);
    fs->desc.bo->put16(d + 4, (uint16_t)reclen);
    if (fs->ffs.newfmt) {
        d[6] = type;
        d[7] = (uint8_t)len;
    } else {
        fs->desc.bo->put16(d + 6, (uint16_t)len);
    }
    memset(d + DIRHDR, 0, dirsiz(len) - DIRHDR);
    memcpy(d + DIRHDR, name, len);
}

/* Read chunk `at` of the directory, whole. */
static int chunk_read(filsys_edition_t *fs, filsys_inode_t *ip, uint8_t *c, uint64_t at) {
    const size_t blk = fs->ffs.dirblk;
    ssize_t got = filsys_dir_read(fs, ip, c, blk, (off_t)at);
    return got < 0 ? (int)got : got == (ssize_t)blk ? 0 : -EIO;
}

/* The record at c+rel, or -1 if it is malformed. */
static int record(filsys_edition_t *fs, const uint8_t *c, size_t rel,
                  uint16_t *reclen, uint16_t *nlen) {
    const size_t blk = fs->ffs.dirblk;
    if (rel + DIRHDR > blk)
        return -1;
    *reclen = fs->desc.bo->get16(c + rel + 4);
    *nlen = fs->ffs.newfmt ? c[rel + 7] : fs->desc.bo->get16(c + rel + 6);
    if (*reclen < DIRHDR || (*reclen & 3u) || rel + *reclen > blk ||
        (uint32_t)*nlen + DIRHDR > *reclen)
        return -1;
    return 0;
}

/* Put the entry in the first record with room in its slack, or grow the
 * directory by a chunk. */
static int add_in(filsys_edition_t *fs, filsys_inode_t *ip, uint8_t *c,
                  uint32_t ino, const char *name, size_t len, uint8_t type) {
    const size_t blk = fs->ffs.dirblk;
    uint32_t need = dirsiz(len);
    for (uint64_t at = 0; at + blk <= ip->size; at += blk) {
        int rc = chunk_read(fs, ip, c, at);
        if (rc)
            return rc;
        uint16_t reclen, nlen;
        for (size_t rel = 0; rel < blk; rel += reclen) {
            if (record(fs, c, rel, &reclen, &nlen))
                return -EIO;
            uint32_t used = fs->desc.bo->get32(c + rel) ? dirsiz(nlen) : 0;
            if (reclen < used + need)
                continue;
            if (used)
                fs->desc.bo->put16(c + rel + 4, (uint16_t)used);
            put_entry(fs, c + rel + used, ino, reclen - used, name, len, type);
            ssize_t w = filsys_file_write(fs, ip, c, blk, (off_t)at);
            return w < 0 ? (int)w : 0;
        }
    }
    if (ip->size % blk)
        return -EIO;
    memset(c, 0, blk);
    put_entry(fs, c, ino, (uint32_t)blk, name, len, type);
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
        uint16_t reclen, nlen;
        size_t prev = blk;
        for (size_t rel = 0; rel < blk; rel += reclen) {
            if (record(fs, c, rel, &reclen, &nlen))
                return -EIO;
            if (!fs->desc.bo->get32(c + rel) || nlen != len ||
                memcmp(c + rel + DIRHDR, name, len) != 0) {
                prev = rel;
                continue;
            }
            if (prev == blk)
                fs->desc.bo->put32(c + rel, 0);
            else
                fs->desc.bo->put16(c + prev + 4, (uint16_t)(
                    fs->desc.bo->get16(c + prev + 4) + reclen));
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
        uint16_t reclen, nlen;
        size_t prev = blk;
        for (size_t rel = 0; rel < blk; prev = rel, rel += reclen) {
            if (!record(fs, c, rel, &reclen, &nlen))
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
    .dir_iter   = ffs_dir_iter,
    .dir_add    = ffs_dir_add,
    .dir_remove = ffs_dir_remove,
    .dir_lookup = ffs_dir_lookup,
    .dir_salvage = ffs_dir_salvage,
};
