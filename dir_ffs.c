/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* dir_ffs.c - Fast File System directories: variable-length entries that do
 * not cross a 512-byte chunk.  An entry is a 32-bit inode number, a 16-bit
 * record length, the name length and the name.  4.2BSD stores the length in
 * 16 bits; 4.4BSD in 8, after a byte of file type.  Read-only so far. */
#include "filsys_sys.h"

#include "filsys_ops.h"
#include "check.h"
#include "ffs.h"

enum {
    DIRBLK = 512,
    DIRHDR = 8,
    DT_WHITEOUT = 14,
};

/* The next live entry at or after st->next_off.  A malformed record ends the
 * walk: a damaged directory yields what comes before the damage. */
static int ffs_dir_iter(filsys_iter_state_t *st, uint32_t *ino, const char **name,
                        uint16_t *namlen, uint64_t *next_off) {
    filsys_edition_t *fs = st->fs;
    filsys_inode_t *ip = &st->ip;

    while (st->next_off < ip->size) {
        uint64_t off = st->next_off;
        uint64_t chunk = off & ~(uint64_t)(DIRBLK - 1);
        if (st->buf_off != chunk || st->buf_n == 0) {
            size_t n = DIRBLK;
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
        st->next_off = chunk + DIRBLK;
    }
    return 0;
}

static int ffs_dir_lookup(filsys_edition_t *fs, filsys_inode_t *ip,
                          const char *name, uint32_t *ino) {
    size_t bytes = sizeof(filsys_iter_state_t) + DIRBLK;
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

static int ffs_dir_add(filsys_edition_t *fs, filsys_inode_t *ip, uint32_t ino,
                       const char *name) {
    (void)fs; (void)ip; (void)ino; (void)name;
    return -EROFS;
}

static int ffs_dir_remove(filsys_edition_t *fs, filsys_inode_t *ip, const char *name) {
    (void)fs; (void)ip; (void)name;
    return -EROFS;
}

const struct filsys_dir_ops dir_ffs = {
    .dir_iter   = ffs_dir_iter,
    .dir_add    = ffs_dir_add,
    .dir_remove = ffs_dir_remove,
    .dir_lookup = ffs_dir_lookup,
};
