/* test_faults.c - test_matrix: injected faults, crashes and random operation sequences.
 *
 * SPDX-License-Identifier: ISC */
#include "test_matrix.h"

/* Crash-consistency: allocator state must reach disk before any reference to an
 * allocated block.  Write a file (allocating blocks and inodes) and, *before*
 * the close that would flush the superblock/bitmap, run fsck: write_inode must
 * have already flushed the allocator, so no block is both free and referenced
 * (dup==0).  Without the fl_dirty flush this fails on every format: the batched
 * superblock leaves the allocated blocks listed free while the inode references
 * them. */
void crash_consistency(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        char img[64], what[96];
        snprintf(img, sizeof img, "test_matrix_%s_crash.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("crash mkfs", 0); unlink(img); continue; }

        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("crash open", 0); unlink(img); continue;
        }
        /* Enough blocks to overflow the free-list cache (50/100) and force
         * indirect blocks, so the allocator is genuinely exercised. */
        uint64_t size = f.direct * 12;
        uint8_t *buf = malloc(size ? size : 1);
        memset(buf, 'c', size);
        filsys_create(fs, "/big", 0644, 0, 0, NULL);
        int wr = filsys_write(fs, "/big", buf, (size_t)size, 0);
        free(buf);
        /* FFS writes its group maps at once but the summaries of them at a
         * sync, as the BSD kernels do; after a crash fsck -p puts them right */
        if (f.edition == FILSYS_UFS1 || f.edition == FILSYS_UFS2)
            filsys_sync(fs);
        snprintf(what, sizeof what, "%s crash-consistency", f.name);
        ok(what, wr == (int)size && fsck_is_clean(f.name, img));
        filsys_close(fs);
        unlink(img);
    }
}

/* ---- fault injection ----------------------------------------------------- */

/* A byte-slice transport that fails exactly one read or write (the g_fail_at-th
 * one) with -EIO, then delegates to the real file io.  The mutation's error
 * handling must unwind the partial update to a state with dup==0; salvage must
 * then recover the leaks it is allowed to leave. */
typedef enum { FAIL_NONE, FAIL_WRITE, FAIL_READ } fail_mode_e;
static fail_mode_e g_fmode = FAIL_NONE;
static int g_fail_at;   /* 1-based index of the read/write to fail (0 = never) */
static int g_fcount;    /* reads/writes seen since (re)arm */
static off_t g_fail_off = -1;  /* exact write offset to fail (FAIL_WRITE; -1 = never) */

static int fault_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    if (g_fmode == FAIL_READ && g_fail_at > 0) {
        g_fcount++;
        if (g_fcount == g_fail_at)
            return -EIO;
    }
    return filsys_io_file.read(fs, buf, n, off);
}
static int fault_write(filsys_edition_t *fs, const void *buf, size_t n, off_t off) {
    if (g_fmode == FAIL_WRITE && g_fail_at > 0) {
        g_fcount++;
        if (g_fcount == g_fail_at)
            return -EIO;
    }
    if (g_fmode == FAIL_WRITE && g_fail_off >= 0 && off == g_fail_off)
        return -EIO;
    return filsys_io_file.write(fs, buf, n, off);
}
static const filsys_io_t fault_io = { fault_read, fault_write, NULL, NULL };

/* A write that fails while a block is freed or an inode allocated is reported:
 * fail each write of create and of a truncate long enough to dump free-list
 * blocks, and require an error every time, with a filesystem salvage mends. */
void free_error_tests(void) {
    static const int editions[] = { FILSYS_V7, FILSYS_PDP7 };
    const char *img = "test_matrix_freeerr.img";
    static uint8_t data[200 * 512];
    memset(data, 'x', sizeof data);
    for (size_t e = 0; e < sizeof editions / sizeof editions[0]; e++) {
        for (int op = 0; op < 2; op++) {
            int reached = 0, silent = 0, built = 1;
            for (int n = 1; built; n++) {
                filsys_t *fs;
                /* PDP-7 has one size, and files of a few hundred blocks only. */
                uint32_t blocks = editions[e] == FILSYS_PDP7 ? 0 : 2000;
                size_t len = editions[e] == FILSYS_PDP7 ? 12800 : sizeof data / 2;
                unlink(img);
                if (mkfs_image(editions[e], img, blocks, NULL) != 0 ||
                    filsys_open(&fs, editions[e], img, 0, 0, 0, 0, NULL)) {
                    built = 0;
                    break;
                }
                if (op) {
                    filsys_create(fs, "/f", 0644, 0, 0, NULL);
                    built = filsys_write(fs, "/f", data, len, 0) == (ssize_t)len;
                }
                filsys_set_io(fs, &fault_io);
                g_fmode = FAIL_WRITE;
                g_fail_at = n;
                g_fcount = 0;
                int rc = op ? filsys_truncate(fs, "/f", 0)
                            : filsys_create(fs, "/g", 0644, 0, 0, NULL);
                int hit = g_fcount >= n;
                g_fmode = FAIL_NONE;
                filsys_close(fs);
                if (!hit)
                    break;
                reached++;
                silent += rc == 0;
            }
            char what[96];
            snprintf(what, sizeof what, "%s %s: no failed write goes unreported",
                     editions[e] == FILSYS_V7 ? "v7" : "pdp7", op ? "truncate" : "create");
            ok(what, built && reached && !silent);
        }
    }
    unlink(img);
}

/* filsys_open_io: a mount with no file, on a transport the caller owns (the
 * way a kernel driver mounts).  The image is held in memory; what it reads
 * must be what the file mount reads, writes must land in the buffer and leave
 * a clean filesystem, and the transport is released exactly once. */
struct memdisk {
    uint8_t *p;
    uint64_t len;
    int released;
};
static int mem_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    struct memdisk *m = fs->io_state;
    if (off < 0 || (uint64_t)off > m->len || n > m->len - (uint64_t)off)
        return -EIO;
    memcpy(buf, m->p + off, n);
    return 0;
}
static int mem_write(filsys_edition_t *fs, const void *buf, size_t n, off_t off) {
    struct memdisk *m = fs->io_state;
    if (off < 0 || (uint64_t)off > m->len || n > m->len - (uint64_t)off)
        return -EIO;
    memcpy(m->p + off, buf, n);
    return 0;
}
static void mem_release(filsys_edition_t *fs) {
    struct memdisk *m = fs->io_state;
    m->released++;
}
static const filsys_io_t mem_io = { mem_read, mem_write, mem_release, NULL };

static int slurp(const char *path, uint8_t **p, uint64_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    *p = malloc(n > 0 ? (size_t)n : 1);
    int rc = n > 0 && *p && fread(*p, 1, (size_t)n, f) == (size_t)n ? 0 : -1;
    fclose(f);
    *len = (uint64_t)n;
    return rc;
}

void transport_mount_tests(void) {
    const char *img = "test_matrix_io.img", *img2 = "test_matrix_io2.img";
    unlink(img);
    unlink(img2);
    filsys_desc_t d = filsys_getformat(FILSYS_V7);
    size_t big = (size_t)d.ndaddr * d.bsize + 3000;   /* reaches an indirect block */
    uint8_t *data = malloc(big), *back = malloc(big);
    for (size_t i = 0; i < big; i++)
        data[i] = (uint8_t)(i * 7 + 3);
    filsys_t *fs;
    int setup = mkfs_image(FILSYS_V7, img, 4000, NULL) == 0 &&
                filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL) == 0;
    if (setup) {
        setup = filsys_mkdir(fs, "/d", 0755, 0, 0) == 0 &&
                filsys_create(fs, "/d/f", 0644, 0, 0, NULL) == 0 &&
                filsys_write(fs, "/d/f", data, big, 0) == (ssize_t)big;
        filsys_statfs_t sf;
        setup = setup && filsys_statfs(fs, &sf) == 0;
        setup = filsys_close(fs) == 0 && setup;
    }
    struct memdisk m = {0};
    setup = setup && slurp(img, &m.p, &m.len) == 0;
    ok("open_io: setup", setup);
    if (!setup)
        goto out;

    /* read-only: the same bytes, names and totals as the file mount */
    filsys_statfs_t sfile, smem;
    int rc = filsys_open(&fs, FILSYS_V7, img, 1, 0, 0, 0, NULL);
    if (rc == 0) {
        rc = filsys_statfs(fs, &sfile);
        filsys_close(fs);
    }
    rc = rc ? rc : filsys_open_io(&fs, FILSYS_V7, &mem_io, &m, m.len, 1, 0, 0,
                                  NULL, 0, NULL);
    ok("open_io: read-only mount", rc == 0);
    if (rc == 0) {
        uint32_t dino = 0, fino = 0;
        int walked = filsys_walk(fs, filsys_rootino(fs), "d", &dino) == 0 &&
                     filsys_walk(fs, dino, "f", &fino) == 0;
        ok("open_io: walk /d/f", walked);
        memset(back, 0, big);
        ok("open_io: reads what was written",
           walked && filsys_read_ino(fs, fino, back, big, 0) == (ssize_t)big &&
           memcmp(back, data, big) == 0);
        ok("open_io: statfs matches the file mount",
           filsys_statfs(fs, &smem) == 0 && smem.blocks == sfile.blocks &&
           smem.bfree == sfile.bfree && smem.files == sfile.files &&
           smem.ffree == sfile.ffree);
        ok("open_io: a read-only mount refuses a write",
           filsys_create(fs, "/x", 0644, 0, 0, NULL) == -EROFS);
        ok("open_io: close", filsys_close(fs) == 0);
        ok("open_io: transport released once", m.released == 1);
    }

    /* read-write: the writes land in the buffer and the image stays clean */
    m.released = 0;
    rc = filsys_open_io(&fs, FILSYS_V7, &mem_io, &m, m.len, 0, 0, 0, NULL, 0, NULL);
    ok("open_io: read-write mount", rc == 0);
    if (rc == 0) {
        int w = filsys_create(fs, "/d/g", 0644, 0, 0, NULL) == 0 &&
                filsys_write(fs, "/d/g", "hello", 5, 0) == 5 &&
                filsys_unlink(fs, "/d/f", 0) == 0;
        ok("open_io: write, create, unlink", w);
        ok("open_io: close flushes", filsys_close(fs) == 0 && m.released == 1);
        FILE *f = fopen(img2, "wb");
        int saved = f && fwrite(m.p, 1, (size_t)m.len, f) == (size_t)m.len;
        if (f)
            saved = fclose(f) == 0 && saved;
        ok("open_io: the buffer's image is clean", saved && fsck_is_clean("v7", img2));
        char got[8] = "";
        uint32_t ino;
        filsys_inode_t ip;
        rc = filsys_open(&fs, FILSYS_V7, img2, 1, 0, 0, 0, NULL);
        if (rc == 0) {
            ok("open_io: the file mount sees the writes",
               filsys_read(fs, "/d/g", got, 5, 0) == 5 && memcmp(got, "hello", 5) == 0 &&
               filsys_lookup(fs, "/d/f", &ino, &ip) == -ENOENT);
            filsys_close(fs);
        } else {
            ok("open_io: the file mount sees the writes", 0);
        }
    }

    /* refusals: the transport is released when a started open fails */
    m.released = 0;
    ok("open_io: no transport state -> EINVAL",
       filsys_open_io(&fs, FILSYS_V7, &mem_io, NULL, m.len, 1, 0, 0, NULL, 0, NULL) == -EINVAL);
    m.released = 0;
    ok("open_io: a V7 volume is no V1 -> EINVAL, released",
       filsys_open_io(&fs, FILSYS_V1, &mem_io, &m, m.len, 1, 0, 0, NULL, 0, NULL) == -EINVAL &&
       m.released == 1);
    m.released = 0;
    ok("open_io: a transport shorter than the filesystem -> EINVAL, released",
       filsys_open_io(&fs, FILSYS_V7, &mem_io, &m, m.len / 2, 1, 0, 0, NULL, 0, NULL) == -EINVAL &&
       m.released == 1);
out:
    free(m.p);
    free(data);
    free(back);
    unlink(img);
    unlink(img2);
}

/* st_blocks error channel: an unreadable indirect block must make
 * filsys_stat_ino fail with -EIO, not silently report st_blocks == 0.  Drive
 * the indirect read through the fault-injection transport: count the reads a
 * clean stat performs, then fail the last one (the indirect block is read
 * last, after the inode) and require the error to propagate. */
void stat_blocks_eio(void) {
    char img[64] = "test_matrix_stblk_eio.img";
    unlink(img);
    filsys_desc_t d = filsys_getformat(FILSYS_V7);
    uint64_t direct = (uint64_t)d.ndaddr * d.bsize;
    if (mkfs_image(FILSYS_V7, img, 4000, NULL) != 0) {
        ok("st_blocks eio mkfs", 0);
        return;
    }
    filsys_t *fs;
    if (filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL)) {
        ok("st_blocks eio open", 0);
        unlink(img);
        return;
    }

    /* one byte past the direct slots forces a single indirect block */
    uint8_t *buf = malloc(direct + 1);
    memset(buf, 'b', direct + 1);
    filsys_create(fs, "/f", 0644, 0, 0, NULL);
    ssize_t wr = filsys_write(fs, "/f", buf, (size_t)(direct + 1), 0);
    free(buf);
    filsys_inode_t ip;
    uint32_t ino;
    if (wr != (ssize_t)(direct + 1) || filsys_lookup(fs, "/f", &ino, &ip)) {
        ok("st_blocks eio setup", 0);
        filsys_close(fs);
        unlink(img);
        return;
    }

    /* count the reads a clean stat performs (arm, never fail, then disarm) */
    filsys_stat_t st;
    g_fmode = FAIL_READ;
    g_fail_at = 0x7fffffff;   /* count every read without failing */
    g_fcount = 0;
    filsys_set_io(fs, &fault_io);
    int rc = filsys_stat_ino(fs, ino, &st);
    int total = g_fcount;
    g_fmode = FAIL_NONE;
    ok("st_blocks eio: clean stat succeeds", rc == 0 && total > 0);

    /* fail the last read -- the indirect block -- and require -EIO */
    g_fmode = FAIL_READ;
    g_fail_at = total;
    g_fcount = 0;
    filsys_set_io(fs, &fault_io);
    rc = filsys_stat_ino(fs, ino, &st);
    g_fmode = FAIL_NONE;
    ok("st_blocks eio: unreadable indirect block -> -EIO", rc == -EIO);

    filsys_close(fs);
    unlink(img);
}

/* The four reproductions from docs/CODE_REVIEW.md, pinned as regressions so
 * the fixes have something to turn green.  Each case makes its own scratch
 * image. */
void review_regressions(void) {
    /* 1: 2.11BSD dir read output-capacity overflow.  A one-letter name is an
     * 8-byte record, but the old reader sized its output array by size/12+1,
     * so 20 short names wrote past the end.  The fixed iterator counts records
     * first; assert the directory reads back intact (an ASan build traps the
     * regression here). */
    {
        char img[64] = "test_matrix_bsd211_dirs.img";
        unlink(img);
        if (mkfs_image(FILSYS_BSD211, img, 4000, NULL) != 0) { ok("review 1: mkfs", 0); return; }
        filsys_t *fs;
        if (filsys_open(&fs, FILSYS_BSD211, img, 0, 0, 0, 0, NULL)) { ok("review 1: open", 0); unlink(img); return; }
        filsys_mkdir(fs, "/d", 0755, 0, 0);
        char p[8] = "/d/x";
        int created = 0;
        for (int i = 0; i < 20; i++) {
            p[3] = (char)('a' + i);
            if (filsys_create(fs, p, 0644, 0, 0, NULL) == 0)
                created++;
        }
        uint32_t dino;
        int drc = filsys_lookup(fs, "/d", &dino, NULL);
        filsys_iter_t it;
        size_t n = 0;
        if (drc == 0 && (drc = filsys_dir_seek(fs, dino, 0, &it)) == 0) {
            uint32_t eino; const char *name; uint16_t namlen; uint64_t next;
            while (filsys_dir_next(&it, &eino, &name, &namlen, &next) == 1)
                n++;
            filsys_dir_release(&it);
        }
        ok("review 1: 20 short names read back", created == 20 && drc == 0 && n >= 20);
        filsys_close(fs);
        unlink(img);
    }

    /* 2: V6 chmod drops ILARG (silent data corruption) and create(0000) omits
     * IALLOC (the inode reads back as free). */
    {
        char img[64] = "test_matrix_v6_mode.img";
        unlink(img);
        if (mkfs_image(FILSYS_V6, img, 2000, NULL) != 0) { ok("review 2: mkfs", 0); return; }
        filsys_t *fs;
        if (filsys_open(&fs, FILSYS_V6, img, 0, 0, 0, 0, NULL)) { ok("review 2: open", 0); unlink(img); return; }
        enum { BIG = 5000 };
        uint8_t buf[BIG], rb[BIG];
        for (int i = 0; i < BIG; i++) buf[i] = (uint8_t)(i & 0xff);
        filsys_create(fs, "/big", 0644, 0, 0, NULL);
        filsys_write(fs, "/big", buf, BIG, 0);
        filsys_chmod(fs, "/big", 0600);
        ssize_t r = filsys_read(fs, "/big", rb, BIG, 0);
        ok("review 2: chmod preserves ILARG (data unchanged)",
           r == (ssize_t)BIG && memcmp(rb, buf, BIG) == 0);

        uint32_t zino;
        filsys_inode_t zip;
        filsys_create(fs, "/zero", 0000, 0, 0, NULL);
        filsys_lookup(fs, "/zero", &zino, &zip);
        ok("review 2: create(mode 0000) sets IALLOC", zip.mode != 0);
        filsys_close(fs);
        unlink(img);
    }

    /* 3: a failed create (dir_add committed, inode write faulted) must not
     * leave the name dangling on a freed inode for the next ialloc to alias. */
    {
        char img[64] = "test_matrix_v7_dangle.img";
        unlink(img);
        filsys_desc_t d = filsys_getformat(FILSYS_V7);
        if (mkfs_image(FILSYS_V7, img, 2000, NULL) != 0) { ok("review 3: mkfs", 0); return; }
        filsys_t *fs;
        if (filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL)) { ok("review 3: open", 0); unlink(img); return; }
        filsys_create(fs, "/keep", 0644, 0, 0, NULL);
        filsys_link(fs, "/keep", "/slot");
        filsys_unlink(fs, "/slot", 0);            /* free the slot; the inode survives */

        g_fmode = FAIL_WRITE;
        g_fail_at = 0;
        g_fail_off = (off_t)(2 * d.bsize);     /* the i-list block holding ino 2 */
        filsys_set_io(fs, &fault_io);
        int rc = filsys_create(fs, "/new", 0644, 0, 0, NULL);
        g_fmode = FAIL_NONE;
        g_fail_off = -1;
        filsys_set_io(fs, &filsys_io_file);

        uint32_t x;
        filsys_inode_t ip;
        int lrc = filsys_lookup(fs, "/new", &x, &ip);
        ok("review 3: failed create leaves no dangling /new",
           rc != 0 && (lrc != 0 || ip.mode != 0));
        filsys_close(fs);
        unlink(img);
    }

    /* 4: namespace creation validation -- EEXIST on a duplicate name, ENOTDIR
     * when the parent is a regular file, and mkdir refused over an existing
     * name. */
    {
        char img[64] = "test_matrix_v7_ns.img";
        unlink(img);
        if (mkfs_image(FILSYS_V7, img, 2000, NULL) != 0) { ok("review 4: mkfs", 0); return; }
        filsys_t *fs;
        if (filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL)) { ok("review 4: open", 0); unlink(img); return; }
        uint32_t a, b;
        int r1 = filsys_create(fs, "/same", 0644, 0, 0, &a);
        int r2 = filsys_create(fs, "/same", 0644, 0, 0, &b);
        ok("review 4: duplicate create -> -EEXIST", r1 == 0 && r2 == -EEXIST);
        ok("review 4: mkdir over existing name refused",
           filsys_mkdir(fs, "/same", 0755, 0, 0) == -EEXIST);
        filsys_create(fs, "/plain", 0644, 0, 0, &a);
        ok("review 4: create under a regular file -> -ENOTDIR",
           filsys_create(fs, "/plain/child", 0644, 0, 0, &b) == -ENOTDIR);
        filsys_close(fs);
        unlink(img);
    }
}

/* One mutator: setup builds the preconditions with the fault disabled, op is
 * the single mutation driven at each failing boundary, and max_class is the
 * worst failure class its crash/fault prefixes may legitimately produce (never
 * D -- aliasing -- which is the integrity contract). */
typedef struct {
    const char *name;
    void (*setup)(filsys_t *fs);
    int  (*op)(filsys_t *fs);
    filsys_fail_class_t max_class;
} mutator_t;

static void setup_none(filsys_t *fs) { (void)fs; }
static void setup_file(filsys_t *fs) {   /* a 4096-byte (8-block) file exists */
    uint8_t buf[4096];
    memset(buf, 'a', sizeof buf);
    filsys_create(fs, "/f", 0644, 0, 0, NULL);
    filsys_write(fs, "/f", buf, sizeof buf, 0);
}
static void setup_dir(filsys_t *fs) { filsys_mkdir(fs, "/d", 0755, 0, 0); }
/* A file already past its direct blocks, so the append below allocates through
 * an indirect block that is on disk (F1 of docs/comparison.md: the
 * indirect block named a new block before the free list was flushed).  Written
 * 512 bytes at a time up to 90000 bytes, or as far as the edition's file size
 * allows (V1, PDP-7). */
static void setup_bigfile(filsys_t *fs) {
    uint8_t buf[512];
    memset(buf, 'a', sizeof buf);
    filsys_create(fs, "/f", 0644, 0, 0, NULL);
    for (off_t off = 0; off < 90000; off += (off_t)sizeof buf)
        if (filsys_write(fs, "/f", buf, sizeof buf, off) != (ssize_t)sizeof buf)
            break;
}

static int op_create(filsys_t *fs)   { return filsys_create(fs, "/f", 0644, 0, 0, NULL); }
static int op_mkdir(filsys_t *fs)    { return filsys_mkdir(fs, "/d", 0755, 0, 0); }
static int op_mknod(filsys_t *fs)    { return filsys_mknod(fs, "/c", S_IFCHR | 0644, (dev_t)0x0103, 0, 0); }
static int op_write(filsys_t *fs) {
    uint8_t buf[4096];
    memset(buf, 'b', sizeof buf);
    return filsys_write(fs, "/f", buf, sizeof buf, 0);
}
static int op_truncate(filsys_t *fs) { return filsys_truncate(fs, "/f", 0); }
/* cut a file within its last block, which FFS holds as fragments */
static int op_shrink(filsys_t *fs)   { return filsys_truncate(fs, "/f", 100); }
static int op_unlink(filsys_t *fs)   { return filsys_unlink(fs, "/f", 0); }
static int op_rmdir(filsys_t *fs)    { return filsys_rmdir(fs, "/d"); }
static int op_link(filsys_t *fs)     { return filsys_link(fs, "/f", "/g"); }
static int op_symlink(filsys_t *fs)  { return filsys_symlink(fs, "/t", "/lnk"); }
static int op_rename(filsys_t *fs)   { return filsys_rename(fs, "/f", "/g", 0, 0); }
static int op_append(filsys_t *fs) {
    uint8_t buf[2500];
    memset(buf, 'c', sizeof buf);
    filsys_inode_t ip;
    uint32_t ino;
    if (filsys_lookup(fs, "/f", &ino, &ip))
        return -ENOENT;
    return (int)filsys_write(fs, "/f", buf, sizeof buf, (off_t)ip.size);
}

/* rename with a replaced target, and a directory rename -- these exercise the
 * deferred-target-free and the parent-link/".." fixups that the plain
 * file->new-name rename does not reach. */
static void setup_file2(filsys_t *fs) {   /* /f and /g both exist */
    uint8_t buf[4096];
    memset(buf, 'a', sizeof buf);
    filsys_create(fs, "/f", 0644, 0, 0, NULL);
    filsys_write(fs, "/f", buf, sizeof buf, 0);
    filsys_create(fs, "/g", 0644, 0, 0, NULL);
    filsys_write(fs, "/g", buf, sizeof buf, 0);
}
static void setup_dir2(filsys_t *fs) {    /* /d1 and /d2 both exist (empty) */
    filsys_mkdir(fs, "/d1", 0755, 0, 0);
    filsys_mkdir(fs, "/d2", 0755, 0, 0);
}
static int op_rename_over(filsys_t *fs)     { return filsys_rename(fs, "/f", "/g", 0, 0); }
static int op_rename_dir(filsys_t *fs)      { return filsys_rename(fs, "/d", "/e", 0, 0); }
static int op_rename_dir_over(filsys_t *fs) { return filsys_rename(fs, "/d1", "/d2", 0, 0); }

/* Deferred free (hard_remove): /f is created, then unlinked with defer=1 so its
 * inode stays orphaned; the op frees it, driving filsys_free_ino's itrunc /
 * write_inode / ifree sequence through the fault and crash injectors. */
static uint32_t g_open_ino;
static void setup_open_unlink(filsys_t *fs) {
    uint8_t buf[512];
    memset(buf, 'a', sizeof buf);
    filsys_create(fs, "/f", 0644, 0, 0, NULL);
    filsys_write(fs, "/f", buf, sizeof buf, 0);
    filsys_inode_t ip;
    if (filsys_lookup(fs, "/f", &g_open_ino, &ip) == 0)
        filsys_unlink(fs, "/f", 1);   /* defer: leave the inode orphaned */
}
static int op_close_ino(filsys_t *fs) { return filsys_free_ino(fs, g_open_ino); }

/* Fail the 1st, 2nd, ... read/write of a single mutator and require, after every
 * injected failure: no aliasing (dup==0) and a salvage-recoverable filesystem
 * (fsck -s then errors==0).  The loop stops once an injection point does fewer
 * I/O ops than the fail index (i.e. the failure was never reached). */
static void fault_mutator(const struct fmt *f, const mutator_t *mut,
                          fail_mode_e mode, const char *label) {
    for (int n = 0; ; n++) {
        char img[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_fault.img", f->name);
        unlink(img);
        filsys_instr_reset(0);          /* disabled across mkfs (makefree bulk-bfrees) */
        if (mkfs_image(f->edition, img, f->blocks, NULL) != 0) { ok("fault mkfs", 0); unlink(img); return; }

        filsys_t *fs;
        if (filsys_open(&fs, f->edition, img, 0, 0, 0, 0, NULL)) {
            ok("fault open", 0); unlink(img); return;
        }
        filsys_set_io(fs, &fault_io);
        filsys_instr_reset(f->nblk);    /* track the mutations under test */
        mut->setup(fs);                 /* fault disabled */

        /* n == 0 is the success path: no injected failure, and the result must
         * be clean (class A).  n >= 1 injects a failure at the n-th I/O and
         * bounds the result by the mutator's permitted class.  Without the
         * n == 0 pass, classify_image() would only ever see images left by a
         * *failed* operation and a success-path aliasing defect would pass. */
        filsys_fail_class_t bound = (n == 0) ? FILSYS_CK_A : mut->max_class;
        if (n == 0) {
            g_fmode = FAIL_NONE;
            g_fail_at = 0;
        } else {
            g_fmode = mode;
            g_fail_at = n;
        }
        g_fcount = 0;
        (void)mut->op(fs);
        int reached = g_fcount;         /* reads/writes the op performed */
        g_fmode = FAIL_NONE;
        filsys_close(fs);

        filsys_fail_class_t cls = classify_image(f->edition, img);
        int class_ok = cls <= bound;
        int recov_ok = fsck_recover_clean(f->name, img);
        int instr_ok = filsys_instr_violations() == 0;
        if (n == 0)
            snprintf(what, sizeof what, "%s %s success", f->name, mut->name);
        else
            snprintf(what, sizeof what, "%s %s fail-%s-%d", f->name, mut->name, label, n);
        if (!class_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [class %c]", "ACBD"[cls]);
        if (!recov_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [recover]");
        if (!instr_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [instrument]");
        ok(what, class_ok && recov_ok && instr_ok);
        unlink(img);

        if (n > 0 && reached < n)       /* failure never reached: done */
            return;
    }
}

/* ---- test selection (developer iteration) --------------------------------
 *
 * The full soak (fault injection + crash-prefix enumeration + property
 * sequences) is minutes across every edition; iterating on one mutator is
 * painful.  Two env vars narrow it without a rebuild:
 *
 *   FILSYS_ONLY=crash|fault|property   run just that slow phase (skip the fast
 *                                      gate and the other phases)
 *   FILSYS_MUT=<substring>             within fault/crash, keep only mutators
 *                                      whose name contains the substring
 *
 * e.g. FILSYS_ONLY=crash FILSYS_MUT=rename runs only the crash-prefix
 * enumeration of the rename family. */
const char *g_only;      /* FILSYS_ONLY */
const char *g_mut;       /* FILSYS_MUT */
static int mut_selected(const char *name) {
    return !g_mut || strstr(name, g_mut) != NULL;
}

void fault_test(void) {
    static const mutator_t mut[] = {
        { "create",   setup_none, op_create,   FILSYS_CK_B },
        { "mkdir",    setup_none, op_mkdir,    FILSYS_CK_B },
        { "mknod",    setup_none, op_mknod,    FILSYS_CK_B },
        { "write",    setup_file, op_write,    FILSYS_CK_B },
        { "append_indirect", setup_bigfile, op_append, FILSYS_CK_B },
        { "truncate", setup_file, op_truncate, FILSYS_CK_B },
        { "shrink",   setup_file, op_shrink,   FILSYS_CK_B },
        { "shrink_indirect", setup_bigfile, op_shrink, FILSYS_CK_B },
        { "unlink",   setup_file, op_unlink,   FILSYS_CK_B },
        { "rmdir",    setup_dir,  op_rmdir,    FILSYS_CK_B },
        { "link",     setup_file, op_link,     FILSYS_CK_B },
        { "symlink",  setup_none, op_symlink,  FILSYS_CK_B },
        { "rename",   setup_file, op_rename,   FILSYS_CK_B },  /* rollback may orphan the source */
        { "rename_over",     setup_file2, op_rename_over,     FILSYS_CK_B },
        { "rename_dir",      setup_dir,   op_rename_dir,      FILSYS_CK_C },
        { "rename_dir_over", setup_dir2,  op_rename_dir_over, FILSYS_CK_B },
        { "close_ino",       setup_open_unlink, op_close_ino, FILSYS_CK_B },
    };
    static const struct { fail_mode_e mode; const char *label; } modes[] = {
        { FAIL_WRITE, "write" },
        { FAIL_READ,  "read"  },
    };

    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        for (size_t m = 0; m < sizeof mut / sizeof mut[0]; m++)
            if (mut_selected(mut[m].name))
                for (size_t mo = 0; mo < sizeof modes / sizeof modes[0]; mo++)
                    fault_mutator(&f, &mut[m], modes[mo].mode, modes[mo].label);
    }
}

/* ---- crash-prefix enumeration (soft updates) ----------------------------
 *
 * The fault-injection suite above samples the crash space (one injected EIO at
 * a time, with the mutation's error handling free to unwind): that proves the
 * *process-error* boundary.  The host-crash boundary is different -- the
 * process simply dies, so no error handling runs, and the on-disk state is
 * exactly the prefix of the write sequence that landed before the crash.
 *
 * A bounded mutation is only ~8-12 writes, so every prefix is enumerable: run
 * the op once cleanly to learn its write count W, then re-run it for each
 * k = 0..W, killing the process after k writes (longjmp out of the write
 * transport, before write k+1 lands).  Each image must be alias-free (dup==0,
 * soft-updates rule 2) and fsck-salvageable back to clean (rule 3 leaves only
 * recoverable leaks).  Complete over the operation, not a sample of it.
 *
 * The longjmp is a hard crash, so the mutation's error handling never runs and
 * any allocation still in flight (dir_add / dir_remove's block buffer) is
 * abandoned -- that is the point, but it means this phase must run under ASan
 * with leak detection OFF (ASAN_OPTIONS=detect_leaks=0): LSan would report the
 * abandoned buffers as leaks when they are crash artifacts, not library bugs. */

static jmp_buf g_crash_jmp;
static int g_crash_at;      /* crash before this 1-based write (0 = never) */
static int g_crash_count;   /* writes seen since (re)arm */

static int crash_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    return filsys_io_file.read(fs, buf, n, off);
}
static int crash_write(filsys_edition_t *fs, const void *buf, size_t n, off_t off) {
    g_crash_count++;
    if (g_crash_at > 0 && g_crash_count == g_crash_at)
        longjmp(g_crash_jmp, 1);   /* crash: this write never lands */
    return filsys_io_file.write(fs, buf, n, off);
}
static const filsys_io_t crash_io = { crash_read, crash_write, NULL, NULL };

/* Closing after a crash must not flush: close clears s_fmod and re-writes the
 * superblock, which would stamp the in-memory (post-op) state over the crashed
 * image and mask the crash.  Swap to a discard transport first. */
static int discard_write(filsys_edition_t *fs, const void *buf, size_t n, off_t off) {
    (void)fs; (void)buf; (void)n; (void)off;
    return 0;
}
static const filsys_io_t discard_io = { crash_read, discard_write, NULL, NULL };

static void crash_mutator(const struct fmt *f, const mutator_t *mut) {
    char img[64], what[128];
    filsys_t *fs;

    /* learn the op's write count W on a clean run */
    snprintf(img, sizeof img, "test_matrix_%s_crash.img", f->name);
    unlink(img);
    filsys_instr_reset(0);          /* disabled across mkfs */
    if (mkfs_image(f->edition, img, f->blocks, NULL) != 0) { ok("crash mkfs", 0); unlink(img); return; }
    if (filsys_open(&fs, f->edition, img, 0, 0, 0, 0, NULL)) {
        ok("crash open", 0); unlink(img); return;
    }
    filsys_set_io(fs, &crash_io);
    g_crash_at = 0;
    mut->setup(fs);
    g_crash_count = 0;
    (void)mut->op(fs);
    int W = g_crash_count;
    filsys_close(fs);
    /* This fault-disabled run is the success path and must be class A.  The
     * k == 0..W prefixes below are crash states, which may leak within the
     * mutator's bound; only this clean close is required to be A. */
    filsys_fail_class_t run_cls = classify_image(f->edition, img);
    snprintf(what, sizeof what, "%s %s success", f->name, mut->name);
    if (run_cls != FILSYS_CK_A)
        snprintf(what + strlen(what), sizeof what - strlen(what), " [class %c]", "ACBD"[run_cls]);
    ok(what, run_cls == FILSYS_CK_A);
    unlink(img);
    if (W == 0)
        return;

    /* enumerate every prefix k = 0..W */
    for (int k = 0; k <= W; k++) {
        unlink(img);
        filsys_instr_reset(0);          /* disabled across mkfs */
        if (mkfs_image(f->edition, img, f->blocks, NULL) != 0) { ok("crash mkfs", 0); unlink(img); return; }
        if (filsys_open(&fs, f->edition, img, 0, 0, 0, 0, NULL)) {
            ok("crash open", 0); unlink(img); return;
        }
        filsys_set_io(fs, &crash_io);
        filsys_instr_reset(f->nblk);    /* track the mutations under test */
        g_crash_at = 0;
        mut->setup(fs);
        g_crash_count = 0;
        g_crash_at = k + 1;
        if (setjmp(g_crash_jmp) == 0)
            (void)mut->op(fs);   /* longjmps out on write k+1 (k < W) */
        filsys_set_io(fs, &discard_io);   /* close without flushing */
        filsys_close(fs);

        filsys_fail_class_t cls = classify_image(f->edition, img);
        int class_ok = cls <= mut->max_class;
        int recov_ok = fsck_recover_clean(f->name, img);
        int instr_ok = filsys_instr_violations() == 0;
        snprintf(what, sizeof what, "%s %s crash-prefix-%d", f->name, mut->name, k);
        if (!class_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [class %c]", "ACBD"[cls]);
        if (!recov_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [recover]");
        if (!instr_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [instrument]");
        ok(what, class_ok && recov_ok && instr_ok);
        unlink(img);
    }
}

void crash_prefix_test(void) {
    /* mkdir is deliberately absent: its crash prefixes orphan the new directory
     * (the inode and . / .. are written before the parent entry, per rule 1),
     * and fsck cannot auto-repair an orphan *directory* without a lost+found
     * phase.  That is a limit of the format -- V7 mkdir is non-atomic, and the
     * original relied on `sync` before halt -- not an aliasing defect: dup==0
     * still holds at every prefix.  mkdir's *error* path (where the rollback
     * runs) is covered by fault_test below. */
    static const mutator_t mut[] = {
        { "create",   setup_none, op_create,   FILSYS_CK_B },
        { "write",    setup_file, op_write,    FILSYS_CK_B },
        { "append_indirect", setup_bigfile, op_append, FILSYS_CK_B },
        { "truncate", setup_file, op_truncate, FILSYS_CK_B },
        { "shrink",   setup_file, op_shrink,   FILSYS_CK_B },
        { "shrink_indirect", setup_bigfile, op_shrink, FILSYS_CK_B },
        { "unlink",   setup_file, op_unlink,   FILSYS_CK_B },
        { "rmdir",    setup_dir,  op_rmdir,    FILSYS_CK_B },
        { "link",     setup_file, op_link,     FILSYS_CK_B },
        { "symlink",  setup_none, op_symlink,  FILSYS_CK_B },
        { "rename",   setup_file, op_rename,   FILSYS_CK_B },  /* rollback may orphan the source */
        { "rename_over",     setup_file2, op_rename_over,     FILSYS_CK_B },
        { "rename_dir",      setup_dir,   op_rename_dir,      FILSYS_CK_C },
        { "rename_dir_over", setup_dir2,  op_rename_dir_over, FILSYS_CK_B },
        { "close_ino", setup_open_unlink, op_close_ino, FILSYS_CK_B },
    };
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        for (size_t m = 0; m < sizeof mut / sizeof mut[0]; m++)
            if (mut_selected(mut[m].name))
                crash_mutator(&f, &mut[m]);
    }
}

/* ---- property-based operation sequences ----------------------------------
 *
 * The matrix above is hand-written, which by construction only finds bugs
 * someone thought to write a case for.  This drives *random* operation
 * histories against the library and a tiny in-memory model, then checks two
 * invariants after the dust settles: the image is fsck-clean, and every file
 * the model thinks exists has the size it should.  A deterministic PRNG keeps
 * the whole thing reproducible. */

static uint64_t g_prng;
static uint32_t prng_next(void) {
    g_prng ^= g_prng >> 12;
    g_prng ^= g_prng << 25;
    g_prng ^= g_prng >> 27;
    return (uint32_t)((g_prng * 0x2545F4914F6CDD1DULL) >> 32);
}

enum { NMODEL = 8, PROP_STEPS = 128 };
static uint64_t g_model[NMODEL];   /* file size; ~0ULL = absent */

void property_sequences(void) {
    static const char *names[] = { "/a", "/b", "/c", "/d", "/e", "/f", "/g", "/h" };
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        char img[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_prop.img", f.name);
        unlink(img);
        filsys_instr_reset(0);          /* disabled across mkfs */
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("prop mkfs", 0); unlink(img); continue; }
        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("prop open", 0); unlink(img); continue;
        }
        filsys_instr_reset(f.nblk);     /* track the mutations under test */
        for (int j = 0; j < NMODEL; j++)
            g_model[j] = ~0ULL;
        /* Prologue: guarantee a couple of sized files exist before the walk, so
         * inode_destroy's block-freeing path is reached — the uniform op-mix
         * otherwise under-reaches it (unlink removes only zero-length files).
         * Writing one block past the direct capacity forces the large-file /
         * indirect path, so the indirect subtree free is exercised too. */
        {
            uint64_t psz = f.direct + f.bsize;
            uint8_t *big = malloc((size_t)psz);
            if (big) {
                memset(big, 'a', (size_t)psz);
                for (int p = 0; p < 2; p++) {
                    filsys_create(fs, names[p], 0644, 0, 0, NULL);
                    if (filsys_write(fs, names[p], big, (size_t)psz, 0) == (ssize_t)psz)
                        g_model[p] = psz;
                }
                free(big);
            }
        }
        g_prng = 0x9e3779b97f4a7c15ULL;
        filsys_fail_class_t worst = FILSYS_CK_A;

        for (int step = 0; step < PROP_STEPS; step++) {
            int slot = (int)(prng_next() % NMODEL);
            const char *nm = names[slot];
            int op = (int)(prng_next() % 5);
            uint64_t sz = (uint64_t)(prng_next() % 6) * 512;   /* 0..2560 */
            int rc = 0;
            uint8_t buf[512];
            memset(buf, 'a' + slot, sizeof buf);

            switch (op) {
            case 0:  /* create if absent, else overwrite block 0 */
                if (g_model[slot] == ~0ULL) {
                    rc = filsys_create(fs, nm, 0644, 0, 0, NULL);
                    if (rc == 0) g_model[slot] = 0;
                } else {
                    rc = filsys_write(fs, nm, buf, sizeof buf, 0);
                    if (g_model[slot] == 0 && rc == (int)sizeof buf)
                        g_model[slot] = sizeof buf;
                }
                break;
            case 1:  /* truncate to a new size */
                if (g_model[slot] != ~0ULL) {
                    rc = filsys_truncate(fs, nm, (off_t)sz);
                    if (rc == 0) g_model[slot] = sz;
                }
                break;
            case 2:  /* unlink — prefer a sized file so blocks are actually freed */
            {
                int s = slot;
                if (g_model[slot] == ~0ULL || g_model[slot] == 0)
                    for (int j = 1; j < NMODEL; j++) {
                        int k = (slot + j) % NMODEL;
                        if (g_model[k] != ~0ULL && g_model[k] > 0) { s = k; break; }
                    }
                if (g_model[s] != ~0ULL) {
                    rc = filsys_unlink(fs, names[s], 0);
                    if (rc == 0) g_model[s] = ~0ULL;
                }
                break;
            }
            case 3:  /* append one block past the current size */
                if (g_model[slot] != ~0ULL) {
                    rc = filsys_write(fs, nm, buf, sizeof buf, (off_t)g_model[slot]);
                    if (rc == (int)sizeof buf) g_model[slot] += sizeof buf;
                }
                break;
            case 4:  /* overwrite the whole current size */
                if (g_model[slot] != ~0ULL && g_model[slot] > 0) {
                    size_t n = (size_t)(g_model[slot] < 4096 ? g_model[slot] : 4096);
                    uint8_t *big = malloc(n ? n : 1);
                    memset(big, 'a' + slot, n);
                    rc = filsys_write(fs, nm, big, n, 0);
                    free(big);
                }
                break;
            }
            (void)rc;

            /* Close and reopen every 32 steps: a fresh open re-reads the
             * on-disk state, so a defect is attributed to this window and its
             * class is folded into `worst` as we go. */
            if ((step + 1) % 32 == 0 && step + 1 < PROP_STEPS) {
                filsys_close(fs);
                filsys_fail_class_t w = classify_image(f.edition, img);
                if (w > worst)
                    worst = w;
                if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL) != 0) {
                    ok("prop reopen", 0);
                    fs = NULL;
                    break;
                }
            }
        }
        if (fs)
            filsys_close(fs);   /* flush the superblock, then check */

        /* Authoritative verdict on the closed image, not the live handle. */
        filsys_fail_class_t final_cls = classify_image(f.edition, img);
        if (final_cls > worst)
            worst = final_cls;

        int clean = worst == FILSYS_CK_A;
        /* every surviving file must read back at the modelled size */
        int sizes_ok = 1;
        filsys_t *r;
        if (filsys_open(&r, f.edition, img, 1, 0, 0, 0, NULL) == 0) {
            for (int j = 0; j < NMODEL && sizes_ok; j++) {
                filsys_inode_t ip;
                uint32_t ino;
                if (g_model[j] == ~0ULL)
                    continue;
                if (filsys_lookup(r, names[j], &ino, &ip) != 0 ||
                    (uint64_t)ip.size != g_model[j])
                    sizes_ok = 0;
            }
            filsys_close(r);
        } else
            sizes_ok = 0;

        int instr_ok = filsys_instr_violations() == 0;
        snprintf(what, sizeof what, "%s property-sequences (worst class %c)",
                 f.name, "ACBD"[worst]);
        if (!instr_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [instrument]");
        ok(what, clean && sizes_ok && instr_ok);
        unlink(img);
    }
}

/* Rename semantics: the POSIX type rules and the no-cycle rule.  Deterministic
 * (no fault injection): each rejected operation must return the right errno and
 * leave the filesystem clean.  The cycle rule walks ".." entries, which the
 * PDP-7 backend synthesizes (always pointing at the root, since a real PDP-7
 * directory stores no parent link), so that one check is skipped there. */
void rename_semantics(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        char img[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_ren.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("rename mkfs", 0); unlink(img); continue; }

        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("rename open", 0); unlink(img); continue;
        }

        filsys_create(fs, "/f", 0644, 0, 0, NULL);
        filsys_mkdir(fs, "/d", 0755, 0, 0);

        snprintf(what, sizeof what, "%s rename file->dir EISDIR", f.name);
        ok(what, filsys_rename(fs, "/f", "/d", 0, 0) == -EISDIR);
        snprintf(what, sizeof what, "%s rename dir->file ENOTDIR", f.name);
        ok(what, filsys_rename(fs, "/d", "/f", 0, 0) == -ENOTDIR);

        if (f.edition == FILSYS_PDP7)
            skip_for(f.name, "rename into own subtree", "directories store no parent link");
        if (f.edition != FILSYS_PDP7) {
            filsys_mkdir(fs, "/a", 0755, 0, 0);
            filsys_mkdir(fs, "/a/b", 0755, 0, 0);
            snprintf(what, sizeof what, "%s rename dir->descendant EINVAL", f.name);
            ok(what, filsys_rename(fs, "/a", "/a/b/c", 0, 0) == -EINVAL);
            /* The cycle check must run before any target removal: an existing
             * target inside the source subtree is left untouched. */
            filsys_create(fs, "/a/b/t", 0644, 0, 0, NULL);
            uint32_t tino; filsys_inode_t tip;
            snprintf(what, sizeof what, "%s rename dir->descendant keeps target", f.name);
            ok(what, filsys_rename(fs, "/a", "/a/b/t", 0, 0) == -EINVAL &&
                      filsys_lookup(fs, "/a/b/t", &tino, &tip) == 0);
        }

        filsys_close(fs);
        snprintf(what, sizeof what, "%s rename rejected clean", f.name);
        ok(what, fsck_is_clean(f.name, img));
        unlink(img);
    }
}

/* Historical Unix lets the superuser hard-link a directory, so a directory can
 * have several names.  The library must honor that: rmdir of one name only drops
 * a link, it frees the directory when the last name goes away; and a directory
 * must never be linked into its own subtree (a cycle).  PDP-7 is skipped -- its
 * directories store no parent link and its nlink is synthesized. */
void dir_link_semantics(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        if (f.edition == FILSYS_PDP7) {
            skip_for(f.name, "directory hard links",
                     "directories store no parent link, and nlink is synthesized");
            continue;
        }
        char img[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_dirlink.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("dirlink mkfs", 0); unlink(img); continue; }

        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("dirlink open", 0); unlink(img); continue;
        }

        /* hard-link a directory, then remove one name at a time */
        filsys_mkdir(fs, "/d", 0755, 0, 0);
        snprintf(what, sizeof what, "%s link dir", f.name);
        ok(what, filsys_link(fs, "/d", "/e") == 0);
        uint32_t dino = 0, eino = 0;
        filsys_inode_t dip, eip;
        snprintf(what, sizeof what, "%s dir link same inode", f.name);
        ok(what, filsys_lookup(fs, "/d", &dino, &dip) == 0 &&
                  filsys_lookup(fs, "/e", &eino, &eip) == 0 && dino == eino);

        snprintf(what, sizeof what, "%s rmdir one link keeps the other", f.name);
        ok(what, filsys_rmdir(fs, "/d") == 0 && filsys_lookup(fs, "/e", &eino, &eip) == 0);

        snprintf(what, sizeof what, "%s rmdir last link frees it", f.name);
        ok(what, filsys_rmdir(fs, "/e") == 0 && filsys_lookup(fs, "/e", &eino, &eip) != 0);

        /* a directory may not be linked into its own subtree */
        filsys_mkdir(fs, "/a", 0755, 0, 0);
        filsys_mkdir(fs, "/a/b", 0755, 0, 0);
        snprintf(what, sizeof what, "%s link dir into descendant EINVAL", f.name);
        ok(what, filsys_link(fs, "/a", "/a/b/c") == -EINVAL);

        filsys_close(fs);
        snprintf(what, sizeof what, "%s dir-link clean", f.name);
        ok(what, fsck_is_clean(f.name, img));
        unlink(img);
    }
}

/* Durability loss: a successful shrink whose free-list flush never reaches disk
 * must not alias.  Write a large (multi-chain-reload) file, snapshot the
 * superblock, shrink it, splice the old superblock back (the shrink's bfree
 * flush "never happened"), and require: no aliasing (dup==0 -- the freed blocks
 * are "used but unreferenced", a leak), salvage recovers (errors==0), and the
 * retained half is byte-exact (data integrity, which metadata-only checks miss).
 * Free-list formats keep their cache in block 1; V1's bitmap and PDP-7's
 * free-list head are skipped here. */
void durability_test(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        if (f.edition == FILSYS_V1 || f.edition == FILSYS_PDP7) {
            skip_for(f.name, "shrink with a lost free-list write",
                     "no free-block cache in the superblock block");
            continue;
        }

        filsys_desc_t desc = filsys_getformat(f.edition);
        uint32_t bsize = desc.bsize;

        char img[64], sb[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_dur.img", f.name);
        snprintf(sb,  sizeof sb,  "test_matrix_%s_dur.sb",  f.name);
        unlink(img); unlink(sb);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("dur mkfs", 0); unlink(img); continue; }

        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("dur open", 0); unlink(img); unlink(sb); continue;
        }

        size_t full = bsize * 1000, half = full / 2;   /* multi-reload, then shrink */
        uint8_t *buf = malloc(full);
        for (size_t k = 0; k < full; k++)
            buf[k] = (uint8_t)(k % 251);
        filsys_create(fs, "/big", 0644, 0, 0, NULL);
        if (filsys_write(fs, "/big", buf, full, 0) != (int)full) {
            ok("dur write", 0); free(buf); filsys_close(fs); unlink(img); unlink(sb); continue;
        }

        /* snapshot the superblock AFTER the write, BEFORE the shrink */
        if (copy_at(img, (off_t)bsize, sb, 0, bsize) != 0) { ok("dur snapshot", 0); free(buf); filsys_close(fs); unlink(img); unlink(sb); continue; }

        filsys_truncate(fs, "/big", (off_t)half);   /* itrunc: inode write before bfree */
        filsys_close(fs);

        /* the shrink's free-list flush never landed: splice the snapshot back */
        if (copy_at(sb, 0, img, (off_t)bsize, bsize) != 0) { ok("dur splice", 0); free(buf); unlink(img); unlink(sb); continue; }

        int dup_ok  = fsck_dup_zero(f.name, img);     /* no aliasing */
        int salv_ok = fsck_recover_clean(f.name, img); /* salvage -> clean */
        int data_ok = 0;                              /* retained half intact */
        filsys_t *r;
        if (filsys_open(&r, f.edition, img, 0, 0, 0, 0, NULL) == 0) {
            uint8_t *back = malloc(half);
            data_ok = filsys_read(r, "/big", back, half, 0) == (int)half &&
                      memcmp(buf, back, half) == 0;
            free(back);
            filsys_close(r);
        }
        snprintf(what, sizeof what, "%s durability", f.name);
        ok(what, dup_ok && salv_ok && data_ok);
        free(buf);
        unlink(img); unlink(sb);
    }
}
