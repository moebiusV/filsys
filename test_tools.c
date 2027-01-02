/* test_tools.c - test_matrix: the programs: findfs, extract, disklabel and mkfs arguments.
 *
 * SPDX-License-Identifier: ISC */
#include "test_matrix.h"

/* What findfs names each edition in its first-line report.  A few editions share
 * their on-disk superblock with another, so findfs reports the family rather than
 * the specific edition: System III's is 32V-shaped (no s_magic, 4-byte aligned),
 * and SVR4 adds only s_state to the SVR2 superblock.  (2.9BSD and 2.11BSD share
 * a superblock too, but findfs tells them apart by reading the root directory's
 * entry format -- see bsd211_root_dir.) */
static const char *findfs_name(int edition) {
    switch (edition) {
    case FILSYS_PDP7:     return "PDP-7";
    case FILSYS_V1:       return "v1";
    case FILSYS_V6:       return "v6";
    case FILSYS_V7:       return "v7";
    case FILSYS_32V:      return "vax32";
    case FILSYS_COHERENT: return "Coherent";
    case FILSYS_XENIX:    return "Xenix";
    case FILSYS_BSD41:    return "bsd41";
    case FILSYS_BSD29:    return "2.9BSD";
    case FILSYS_BSD211:   return "2.11BSD";
    case FILSYS_RETROBSD: return "RetroBSD";
    case FILSYS_SYSIII:   return "sysiii";
    case FILSYS_SVR2:     return "sysvr2";
    case FILSYS_SVR4:     return "sysvr4";
    case FILSYS_V8:       return "v8";
    case FILSYS_V9:       return "v9";
    case FILSYS_V10:      return "v10";
    case FILSYS_UFS1:     return "UFS1";
    case FILSYS_UFS2:     return "UFS2";
    default:              return NULL;
    }
}

/* findfs self-detection: for each edition, mkfs an image and require findfs's
 * *first* line to be that edition's validated hit at offset 0 -- not a rejected
 * near-miss (a 1K-block fs's own bytes also parse as a 512-byte near-miss at
 * byte 512, which must not print first). */
void findfs_self_detect(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0)
            continue;
        const char *want = findfs_name(f.edition);
        char img[64], cmd[512], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_find.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("findfs mkfs", 0); unlink(img); continue; }

        snprintf(cmd, sizeof cmd, "./findfs.filsys %s", img);
        const char *says = tool_says(cmd);
        static char line[256];
        int len = (int)strcspn(says, "\n");
        snprintf(line, sizeof line, "%.*s", len, says);

        int at_zero = strstr(line, "block 0") || strstr(line, "byte 0");
        int validated = (strstr(line, "chain ok") || strstr(line, "bitmap free list")) &&
                        !strstr(line, "REJECTED");
        int named = want && strstr(line, want);
        snprintf(what, sizeof what, "%s findfs self-detect", f.name);
        ok(what, at_zero && validated && named);
        unlink(img);
    }
}

/* The edition filsys_detect names for img at offset 0, or -1. */
static int detected_edition(const char *img) {
    int fd = open(img, O_RDONLY);
    uint64_t size = 0;
    filsys_detect_t det;
    const char *why = NULL;
    int ed = -1;
    if (fd >= 0 && filsys_dev_size(fd, &size) == 0 &&
        filsys_detect(&det, fd, 0, size, -1, &why) == 0)
        ed = det.edition;
    if (fd >= 0)
        close(fd);
    return ed;
}

/* Set word k of the PDP-7 root inode on a fresh PDP-7 image. */
static int p7_set_root_word(const char *img, int k, uint32_t v) {
    filsys_desc_t desc = filsys_getformat(FILSYS_PDP7);
    uint32_t bb = desc.word->block_bytes;
    uint8_t blk[P7_MAXBLOCKBYTES];
    off_t at = (off_t)p7_itod(P7_ROOTINO) * bb;
    int fd = open(img, O_RDWR);
    int rc = fd >= 0 && pread(fd, blk, bb, at) == (ssize_t)bb ? 0 : -1;
    if (rc == 0) {
        desc.word->put(blk, p7_itoo(P7_ROOTINO) + (uint32_t)k, v);
        rc = pwrite(fd, blk, bb, at) == (ssize_t)bb ? 0 : -1;
    }
    if (fd >= 0)
        close(fd);
    return rc;
}

/* A V7 disk was named PDP-7 after ordinary use: the PDP-7 probe also tries
 * a second RB09 surface, and its root test was two flag bits, which a
 * quarter of random data passes.  A filesystem on surface 1 is at its own
 * offset, not at 0, and a root inode must be a directory's in full. */
void pdp7_misdetect_tests(void) {
    filsys_desc_t desc = filsys_getformat(FILSYS_PDP7);
    uint64_t surf = (uint64_t)P7_NBLOCKS * desc.word->block_bytes;
    const char *v7 = "test_matrix_p7s1.img", *p7 = "test_matrix_p7root.img";
    unlink(v7);
    unlink(p7);

    /* A V7 filesystem, and past its end a PDP-7 surface where the
     * probe's surface 1 lies. */
    int built = mkfs_image(FILSYS_V7, v7, 4000, NULL) == 0 &&
                mkfs_image(FILSYS_PDP7, p7, 0, NULL) == 0;
    ok("pdp7 misdetect: images made", built);
    if (built) {
        uint8_t *buf = malloc((size_t)surf);
        int in = open(p7, O_RDONLY), out = open(v7, O_RDWR);
        int copied = buf && in >= 0 && out >= 0 &&
                     pread(in, buf, (size_t)surf, 0) == (ssize_t)surf &&
                     pwrite(out, buf, (size_t)surf, (off_t)surf) == (ssize_t)surf;
        if (in >= 0) close(in);
        if (out >= 0) close(out);
        free(buf);
        ok("pdp7 misdetect: a PDP-7 surface 1 does not name the disk at 0",
           copied && detected_edition(v7) == FILSYS_V7);
        char cmd[256], out_s[4096];
        snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1", v7);
        tool_out(cmd, out_s, sizeof out_s);
        snprintf(cmd, sizeof cmd, "byte %llu", (unsigned long long)surf);
        ok("pdp7 misdetect: findfs still finds it at its own offset",
           strstr(out_s, cmd) != NULL && strstr(out_s, "PDP-7") != NULL);
    }

    /* The root inode keeps IUSED|IDIR but is not a directory's. */
    struct { const char *what; int word; uint32_t v; } bad[] = {
        { "a root with no link", 9, 0 },
        { "a root of 3 words", 10, 3 },
        { "a root with no block", 1, 0 },
        { "a root block in the i-list", 1, 5 },
        { "a special root", 0, P7_IUSED | P7_IDIR | P7_ISPEC },
    };
    ok("pdp7 misdetect: a fresh PDP-7 is detected",
       built && detected_edition(p7) == FILSYS_PDP7);
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char what[128];
        snprintf(what, sizeof what, "pdp7 misdetect: %s is not PDP-7", bad[i].what);
        unlink(p7);
        ok(what, mkfs_image(FILSYS_PDP7, p7, 0, NULL) == 0 &&
                 p7_set_root_word(p7, bad[i].word, bad[i].v) == 0 &&
                 detected_edition(p7) != FILSYS_PDP7);
    }
    unlink(v7);
    unlink(p7);
}

/* V8-family bitmap free-space forms: drive the in-superblock and
 * out-of-superblock bitmaps through write/read/truncate/fsck, the same cycle
 * run() drives for the free-list forms.  This pins the bitmap allocator's
 * balloc/bfree and the bigmap's tail-metadata exclusion (data_end). */
void bitmap_roundtrip(void) {
    static const struct {
        const char *name;
        int edition;
        uint32_t blocksize;
        int freemap;
    } forms[] = {
        { "v8",  FILSYS_V8,  4096, FILSYS_FREEMAP_BITMAP },
        { "v9",  FILSYS_V9,  8192, FILSYS_FREEMAP_BITMAP },
        { "v10", FILSYS_V10, 4096, FILSYS_FREEMAP_BITMAP },
        { "v10", FILSYS_V10, 4096, FILSYS_FREEMAP_BIGMAP },
    };
    for (size_t i = 0; i < sizeof forms / sizeof forms[0]; i++) {
        char img[64], gspec[64], what[96];
        const char *fm = forms[i].freemap == FILSYS_FREEMAP_BITMAP ? "bitmap" : "bigmap";
        snprintf(gspec, sizeof gspec, "blocksize=%u,freemap=%s", forms[i].blocksize, fm);
        snprintf(img, sizeof img, "test_matrix_%s_%s.img", forms[i].name, fm);
        unlink(img);
        filsys_geom_t geom = { forms[i].blocksize, forms[i].freemap, NULL };
        if (mkfs_image(forms[i].edition, img, 1000, &geom) != 0) {
            snprintf(what, sizeof what, "%s %s mkfs", forms[i].name, fm);
            ok(what, 0);
            unlink(img);
            continue;
        }
        filsys_t *fs;
        if (filsys_open_arch(&fs, forms[i].edition, img, 0, 0, 0, 0, NULL,
                             NULL, 0, &geom, 0, NULL)) {
            snprintf(what, sizeof what, "%s %s open", forms[i].name, fm);
            ok(what, 0);
            unlink(img);
            continue;
        }

        uint64_t sz = 8192;   /* several blocks, past the direct-block boundary */
        uint8_t *buf = malloc(sz), *back = malloc(sz);
        int wr = 0, rd = 0, trunc_ok = 0;
        if (buf && back) {
            for (uint64_t j = 0; j < sz; j++)
                buf[j] = (uint8_t)(j & 0x7f);
            filsys_create(fs, "/big", 0644, 0, 0, NULL);
            wr = filsys_write(fs, "/big", buf, (size_t)sz, 0) == (int)sz;
            memset(back, 0, sz);
            rd = wr && filsys_read(fs, "/big", back, (size_t)sz, 0) == (int)sz &&
                 memcmp(buf, back, sz) == 0;
            trunc_ok = filsys_truncate(fs, "/big", 0) == 0;
            filsys_unlink(fs, "/big", 0);
        }
        free(buf);
        free(back);
        snprintf(what, sizeof what, "%s %s write", forms[i].name, fm); ok(what, wr);
        snprintf(what, sizeof what, "%s %s read", forms[i].name, fm);  ok(what, rd);
        snprintf(what, sizeof what, "%s %s truncate", forms[i].name, fm); ok(what, trunc_ok);
        filsys_close(fs);

        char fcmd[512];
        const char *out = "";
        snprintf(fcmd, sizeof fcmd, "./fsck.filsys -f -v %s -g %s %s",
                 forms[i].name, gspec, img);
        out = tool_says(fcmd);
        snprintf(what, sizeof what, "%s %s fsck clean", forms[i].name, fm);
        ok(what, strstr(out, "errors=0") && strstr(out, "missing=0") &&
                 strstr(out, "dup=0"));
        unlink(img);
    }
}

/* The statfs-vs-fsck invariant: for every mkfs-able edition, the free-block and
 * free-inode counts statfs reports must equal what fsck -f computes by walking
 * the free list and i-list.  This catches a format whose on-disk totals are
 * unreadable or unmaintained (e.g. 32V/System III's pack4 superblock), where
 * statfs would silently report zero or a stale count. */
void statfs_fsck_agreement(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0)
            continue;

        char img[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_statfs.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) {
            snprintf(what, sizeof what, "%s statfs mkfs", f.name);
            ok(what, 0);
            unlink(img);
            continue;
        }

        filsys_t *fs = NULL;
        int rc = filsys_open(&fs, f.edition, img, 1, 0, getuid(), getgid(), NULL);
        if (rc) {
            snprintf(what, sizeof what, "%s statfs open", f.name);
            ok(what, 0);
            unlink(img);
            continue;
        }
        filsys_statfs_t st;
        rc = filsys_statfs(fs, &st);
        filsys_close(fs);
        if (rc) {
            snprintf(what, sizeof what, "%s statfs call", f.name);
            ok(what, 0);
            unlink(img);
            continue;
        }

        uint64_t fb = 0, fi = 0;
        if (fsck_free_counts(f.name, img, &fb, &fi) != 0) {
            snprintf(what, sizeof what, "%s fsck summary parse", f.name);
            ok(what, 0);
            unlink(img);
            continue;
        }
        snprintf(what, sizeof what, "%s statfs free blocks == fsck", f.name);
        ok(what, (uint64_t)st.bfree == fb);
        /* V1 and PDP-7 reserve inode numbers outside their allocatable range (V1's
         * inode map starts at inode 41; PDP-7 reserves the low inodes), so fsck's
         * all-inodes walk counts those reserved slots as free while statfs reports
         * only the allocatable ones.  The free-block invariant is the universal
         * one; the free-inode invariant applies to the editions whose inode space
         * is a single contiguous allocatable range. */
        if (f.edition != FILSYS_V1 && f.edition != FILSYS_PDP7 &&
            f.edition != FILSYS_UFS1 && f.edition != FILSYS_UFS2) {   /* which keep inodes 0 and 1 */
            snprintf(what, sizeof what, "%s statfs free inodes == fsck", f.name);
            ok(what, (uint64_t)st.ffree == fi);
        } else {
            skip_for(f.name, "statfs free inodes == fsck",
                     "some inode numbers are reserved and cannot be allocated");
        }
        unlink(img);
    }
}

/* The ownership table + mutation trace (instrument.c) are compiled only with
 * FILSYS_INSTRUMENT; without it every hook is a no-op and there is nothing to
 * assert.  With it, a run of the allocator/directory transitions must leave
 * zero violations: no block handed out twice, none freed while already free.
 * This is the "allocator test on its own" that the crash/fault prefixes only
 * reach indirectly through fsck. */
void instrument_test(void) {
#ifdef FILSYS_INSTRUMENT
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0)
            continue;

        char img[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_instr.img", f.name);
        unlink(img);
        /* The table is a global: disable it across mkfs, whose salvage op
         * (makefree) bulk-bfrees every free block to rebuild the free list --
         * those are not the mutations under test. */
        filsys_instr_reset(0);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("instr mkfs", 0); unlink(img); continue; }
        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("instr open", 0); unlink(img); continue;
        }

        filsys_instr_reset(f.nblk);

        /* Exercise allocator + directory transitions end to end. */
        uint8_t buf[8192];
        memset(buf, 'x', sizeof buf);
        filsys_create(fs, "/f", 0644, 0, 0, NULL);
        filsys_write(fs, "/f", buf, sizeof buf, 0);   /* multi-block: several balloc */
        filsys_link(fs, "/f", "/g");
        filsys_mkdir(fs, "/d", 0755, 0, 0);
        filsys_rename(fs, "/g", "/d/h", 0, 0);
        filsys_truncate(fs, "/f", 0);                 /* bfree the blocks back */
        filsys_unlink(fs, "/d/h", 0);
        filsys_rmdir(fs, "/d");
        filsys_unlink(fs, "/f", 0);

        int v = filsys_instr_violations();
        snprintf(what, sizeof what, "%s instrumentation (violations=%d)", f.name, v);
        ok(what, v == 0);

        filsys_close(fs);
        unlink(img);
        /* Leave the table disabled so a later test's mkfs (makefree -> bfree)
         * does not fire on a stale ownership table. */
        filsys_instr_reset(0);
    }
#else
    skip("instrumentation", "built without FILSYS_INSTRUMENT");
#endif
}

/* Does directory `path` contain an entry named `name`?  The iterator hands back
 * every entry, "." and ".." included where they are real on-disk names. */
static int dir_has(filsys_t *fs, const char *path, const char *name) {
    uint32_t ino;
    if (filsys_lookup(fs, path, &ino, NULL) != 0)
        return 0;
    filsys_iter_t it;
    if (filsys_dir_seek(fs, ino, 0, &it) != 0)
        return 0;
    size_t want = strlen(name);
    uint32_t eino; const char *n; uint16_t namlen; uint64_t next;
    int found = 0;
    while (filsys_dir_next(&it, &eino, &n, &namlen, &next) == 1) {
        if (namlen == want && memcmp(n, name, want) == 0) {
            found = 1;
            break;
        }
    }
    filsys_dir_release(&it);
    return found;
}

/* 2.11BSD directory records must not span a 512-byte DIRBLKSIZ boundary: a new
 * entry that would cross one pads the previous record to the chunk edge and
 * starts the entry at the next boundary.  Grow a directory past several chunk
 * boundaries with maximum-length names and require every name to round-trip
 * plus fsck to stay clean -- a spanning record stops the iterator, so the names
 * behind it would be lost and the link counts would read as missing. */
/* 2.11BSD directories hold whole 512-byte chunks: entries go into the slack
 * of existing records, the directory grows a chunk at a time, and a removed
 * entry joins the record before it.  The image stays autodetected. */
void bsd211_dir_chunk_test(void) {
    const char *img = "test_matrix_bsddir.img";
    char cmd[256], nm[32];
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v bsd211 %s 2000", img);
    int status;
    tool_run(cmd, &status);
    if (status != 0)
        ok("bsd211: mkfs for the directory test", 0);
    filsys_t *fs = NULL;
    const char *err = NULL;
    int made = 0, aligned = 1;
    filsys_stat_t st;
    uint64_t full = 0;
    if (filsys_open_arch(&fs, FILSYS_BSD211, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                         1, &err) == 0) {
        uint32_t ino;
        for (int i = 0; i < 80; i++) {
            snprintf(nm, sizeof nm, "/file-with-a-long-name-%02d", i);
            made += filsys_create(fs, nm, 0644, 0, 0, &ino) == 0;
            if (filsys_stat_ino(fs, 2, &st) || st.size % 512)
                aligned = 0;
        }
        full = st.size;
        for (int i = 0; i < 80; i += 2) {
            snprintf(nm, sizeof nm, "/file-with-a-long-name-%02d", i);
            made += filsys_unlink(fs, nm, 0) == 0;
        }
        for (int i = 0; i < 20; i++) {
            snprintf(nm, sizeof nm, "/again-%02d", i);
            made += filsys_create(fs, nm, 0644, 0, 0, &ino) == 0;
        }
        filsys_stat_ino(fs, 2, &st);
        filsys_close(fs);
    }
    ok("bsd211: 80 creates, 40 removes, 20 creates", made == 140);
    ok("bsd211: the root grows by whole 512-byte chunks", aligned && st.size % 512 == 0);
    ok("bsd211: new entries fill the freed slack (the root does not grow)",
       full > 512 && st.size == full);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", img);
    const char *out = tool_says(cmd);
    ok("bsd211: autodetected and clean after it all",
       strstr(out, "errors=0") && !strstr(out, "cannot determine"));
    unlink(img);
}

void bsd211_dir_framing(void) {
    char img[64] = "test_matrix_bsd211_framing.img";
    unlink(img);
    if (mkfs_image(FILSYS_BSD211, img, 4000, NULL) != 0) { ok("bsd211 framing mkfs", 0); return; }
    filsys_t *fs;
    if (filsys_open(&fs, FILSYS_BSD211, img, 0, 0, 0, 0, NULL)) { ok("bsd211 framing open", 0); unlink(img); return; }

    filsys_mkdir(fs, "/d", 0755, 0, 0);

    /* 16 maximum-length names: each record is dirsiz(63)=72 bytes, so the 8th
     * and later entries in a fresh 20-byte directory cross a 512-byte boundary. */
    enum { N = 16 };
    char name[BSD211_MAXNAMLEN + 1], path[80];
    memset(name, 'x', BSD211_MAXNAMLEN);
    name[BSD211_MAXNAMLEN] = 0;
    for (int k = 0; k < N; k++) {
        name[BSD211_MAXNAMLEN - 1] = "0123456789abcdef"[k];
        snprintf(path, sizeof path, "/d/%s", name);
        filsys_create(fs, path, 0644, 0, 0, NULL);
    }

    int all = 1;
    for (int k = 0; k < N && all; k++) {
        name[BSD211_MAXNAMLEN - 1] = "0123456789abcdef"[k];
        if (!dir_has(fs, "/d", name))
            all = 0;
    }
    ok("bsd211 dir framing: names survive chunk boundaries", all);

    filsys_close(fs);
    ok("bsd211 dir framing: fsck clean", fsck_is_clean("bsd211", img));

    /* Damage the record that starts the directory's second chunk: an add
     * must refuse, not write a new chunk over it. */
    int fd = open(img, O_RDWR);
    off_t at = -1;
    uint8_t sec[512], after[512];
    for (off_t o = 0; fd >= 0 && pread(fd, sec, sizeof sec, o) == sizeof sec; o += sizeof sec)
        if (sec[6] == 'x' && sec[7] == 'x') {   /* a long name at byte 6 */
            at = o;
            break;
        }
    int hurt = 0;
    if (at >= 0) {
        sec[2] = sec[3] = 0;                    /* d_reclen */
        hurt = pwrite(fd, sec, sizeof sec, at) == sizeof sec;
    }
    int rc = 0;
    if (hurt && !filsys_open(&fs, FILSYS_BSD211, img, 0, 0, 0, 0, NULL)) {
        memset(name, 'y', BSD211_MAXNAMLEN);
        snprintf(path, sizeof path, "/d/%s", name);
        rc = filsys_create(fs, path, 0644, 0, 0, NULL);
        filsys_close(fs);
    }
    ok("bsd211 damaged chunk: an add is -EIO and the chunk is left as it was",
       hurt && rc == -EIO && pread(fd, after, sizeof after, at) == sizeof after &&
       !memcmp(sec, after, sizeof sec));
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* A directory that spans many blocks and is mutated (unlink/rename) between
 * reads must keep a consistent listing: surviving names present, removed names
 * gone, and the longest legal name intact.  This is the area most exposed to
 * the macFUSE non-zero-first-offset readdir behaviour. */
void readdir_randomized(void) {
    enum { N = 2000 };
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0)
            continue;

        char img[64], what[128], nm[80];
        snprintf(img, sizeof img, "test_matrix_%s_readdir.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("readdir mkfs", 0); unlink(img); continue; }
        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) { ok("readdir open", 0); unlink(img); continue; }

        filsys_mkdir(fs, "/d", 0755, 0, 0);
        for (int k = 0; k < N; k++) {
            snprintf(nm, sizeof nm, "/d/f%d", k);
            filsys_create(fs, nm, 0644, 0, 0, NULL);
        }

        /* mutate: delete every 3rd, rename every 5th survivor */
        for (int k = 0; k < N; k++) {
            if (k % 3 == 0) {
                snprintf(nm, sizeof nm, "/d/f%d", k);
                filsys_unlink(fs, nm, 0);
            } else if (k % 5 == 0) {
                char from[80], to[80];
                snprintf(from, sizeof from, "/d/f%d", k);
                snprintf(to, sizeof to, "/d/r%d", k);
                filsys_rename(fs, from, to, 0, 0);
            }
        }

        snprintf(what, sizeof what, "%s readdir unlink/rename listing", f.name);
        ok(what,
           dir_has(fs, "/d", "f1") && !dir_has(fs, "/d", "f0") &&
           dir_has(fs, "/d", "r5") && !dir_has(fs, "/d", "f5") &&
           dir_has(fs, "/d", "f2") && !dir_has(fs, "/d", "f3"));

        /* the longest legal name round-trips */
        uint32_t maxnl = filsys_getformat(f.edition).max_namlen;
        char lname[256], lpath[264];
        for (uint32_t c = 0; c < maxnl; c++)
            lname[c] = (char)('a' + (c % 26));
        lname[maxnl] = 0;
        snprintf(lpath, sizeof lpath, "/d/%s", lname);
        snprintf(what, sizeof what, "%s readdir long name", f.name);
        ok(what, filsys_create(fs, lpath, 0644, 0, 0, NULL) == 0 && dir_has(fs, "/d", lname));

        filsys_close(fs);
        unlink(img);
    }
}

/* The range primitive: a block number past the end of the image must be
 * rejected at the block-I/O boundary -- with -EINVAL -- rather than read or
 * written out of bounds.  A synthetic descriptor with imgsize == 4096 stands in
 * for a 4 KB image, so the check is exercised without real I/O. */
/* A directory has no holes: a block past its last written one, inside its
 * size, does not exist, and reading it is an error (filsys_dir_read), never a
 * block of zeros.  fsck reports it instead of walking the directory to its
 * claimed size (a forged size made the checker read gigabytes of nothing). */
void dir_hole_test(void) {
    const char *img = "test_matrix_dirhole.img";
    unlink(img);
    if (mkfs_image(FILSYS_V7, img, 2000, NULL) != 0) { ok("dir hole: mkfs", 0); return; }
    filsys_t *fs = NULL;
    uint32_t ino = 0;
    filsys_inode_t ip;
    int ready = filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL) == 0 &&
                filsys_mkdir(fs, "/d", 0755, 0, 0) == 0 &&
                filsys_lookup(fs, "/d", &ino, &ip) == 0;
    if (fs)
        filsys_close(fs);
    if (ready) {
        /* Grow the directory's size, not its blocks: open the edition as
         * fsck does, since filsys_t is opaque here. */
        filsys_edition_t e = {0};
        e.desc = filsys_getformat(FILSYS_V7);
        v7_inode_t raw;
        ready = filsys_fl_alloc(&e, &e.desc) == 0 &&
                v7fs_open(&e, img, 0, &e.desc, 0) == 0;
        if (ready) {
            ready = v7fs_read_inode(&e, ino, &raw) == 0;
            raw.size = 64u * e.desc.bsize;   /* 63 blocks that do not exist */
            ready = ready && v7fs_write_inode(&e, ino, &raw) == 0;
            v7fs_close(&e);
        }
        filsys_fl_free(&e);
    }
    ok("dir hole: image prepared", ready);
    char cmd[256];
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s", img);
    const char *out = tool_says(cmd);
    ok("dir hole: fsck reports the unreadable directory",
       strstr(out, "unreadable past byte") != NULL);
    unlink(img);
}

void range_check_test(void) {
    filsys_edition_t fs = {0};
    fs.desc = filsys_getformat(FILSYS_V7);
    uint8_t buf[512];

    fs.imgsize = 4096;
    ok("range: accept in-range block", filsys_check_range(&fs, 0, 512) == 0);
    ok("range: reject past-end range", filsys_check_range(&fs, 4000, 200) == -EINVAL);
    ok("range: reject out-of-range block read",
       v7fs_read_block(&fs, 0xFFFFFFu, buf) == -EINVAL);

    fs.imgsize = 0;   /* unknown size (mkfs/detect): unchecked */
    ok("range: unknown size is unchecked", filsys_check_range(&fs, UINT64_MAX, 512) == 0);
}

/* On-disk numbers that size an array or an allocation are checked: the count
 * in a free-list chain block, and a 2.11BSD directory's size. */
void damaged_count_tests(void) {
    const char *img = "test_matrix_count.img";
    filsys_edition_t fs = {0};
    fs.desc = filsys_getformat(FILSYS_V7);
    fs.fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    fs.io = &filsys_io_file;
    fs.isize = 10;
    fs.fsize = 100;
    filsys_bno_t *cache = calloc(fs.desc.nicfree, sizeof *cache);
    uint8_t blk[512];
    memset(blk, 0xff, sizeof blk);
    if (fs.fd < 0 || !cache || pwrite(fs.fd, blk, sizeof blk, 50 * 512) != 512) {
        ok("damaged chain block: setup", 0);
    } else {
        fs.fl.free = cache;
        fs.fl.free[0] = 50;
        fs.fl.nfree = 1;
        filsys_bno_t bno = 0;
        ok("damaged chain block: allocation is -EIO and the list is left as it was",
           v7fs_balloc(&fs, &bno) == -EIO && fs.fl.nfree == 1 && fs.fl.free[0] == 50);
    }
    if (fs.fd >= 0)
        close(fs.fd);
    filsys_scratch_free(&fs);
    free(cache);
    unlink(img);

    filsys_edition_t bsd = {0};
    bsd.desc = filsys_getformat(FILSYS_BSD211);
    bsd.fsize = 100;
    v7_inode_t ip = {0};
    ip.size = 0x7fffffff;
    uint32_t ino;
    ok("bsd211: a directory larger than its filesystem is -EIO",
       bsd211_dir_lookup(&bsd, &ip, "x", &ino) == -EIO);
}

/* disklabel.filsys refuses what it cannot write, and leaves the disk as it
 * found it: no new file, no longer image. */
void disklabel_refusal_tests(void) {
    const char *img = "test_matrix_refuse.img";
    static const char *const args[] = {
        "-t nosuch -g 100/4/17",
        "-t mbr -g 100/4/17 -s 1:999999:10",
        "-t mbr -g 100/4/17 -s 1:-1",
        "-t mbr -g 100/4/17 -s 1:63:18446744073709551615c",
        "-t mbr -g -1/4/17 -s 1:63",
        "-t mbr -g 4294967295/65536/65536 -s 1:63",
        "-t mbr -g 100/4/17 -s 1:63:1000:256",
        "-t mbr -g 100/4/17 -s 1:63:1000:5",
        "-t bsd211 -g 70000/4/17 -s 0:0:1000",
        "-t bsd211 -g 100/300/300 -s 0:0:1000",
    };
    char cmd[256], out[1024], what[160];
    struct stat st;
    for (size_t k = 0; k < sizeof args / sizeof args[0]; k++) {
        unlink(img);
        snprintf(cmd, sizeof cmd, "./disklabel.filsys %s %s 2>&1; echo rc=$?", args[k], img);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "disklabel %s: refused, no file left", args[k]);
        ok(what, strstr(out, "rc=1") && stat(img, &st) != 0);
    }
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    int made = fd >= 0 && ftruncate(fd, 4096) == 0;
    if (fd >= 0)
        close(fd);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t unixpc -g 100/4/17 -s 1:3 %s 2>&1; echo rc=$?",
             img);
    tool_out(cmd, out, sizeof out);
    ok("disklabel -t unixpc refused: the image keeps its length",
       made && strstr(out, "rc=1") && stat(img, &st) == 0 && st.st_size == 4096);
    unlink(img);
}

/* mkfs.filsys takes a number whole or not at all. */
void mkfs_number_tests(void) {
    const char *img = "test_matrix_num.img";
    static const char *const args[] = {
        "%s 5000000000", "%s 10k", "-- %s -1", "-m 65536 %s 2000", "-n x %s 2000",
        "-o 18446744073709551615 %s 2000", "-B 4294967808 %s 2000",
    };
    char tail[128], cmd[256], out[1024], what[160];
    struct stat st;
    for (size_t k = 0; k < sizeof args / sizeof args[0]; k++) {
        unlink(img);
        snprintf(tail, sizeof tail, args[k], img);
        snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 2>&1; echo rc=$?", tail);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "mkfs %s: refused, no file made", tail);
        ok(what, strstr(out, "rc=1") && strstr(out, "bad ") && stat(img, &st) != 0);
    }
    unlink(img);

    /* Options go before, between or after the operands, and "--" ends them. */
    static const struct { const char *cmd, *say; int rc; } opt[] = {
        {"./mkfs.filsys test_matrix_num.img 2000 -v v7", "filesystem written", 0},
        {"./mkfs.filsys -vv7 -- test_matrix_num.img 2000", "filesystem written", 0},
        {"./fsck.filsys test_matrix_num.img -n -v v7", "errors=0", 0},
        {"./fsck.filsys -nf -- test_matrix_num.img", "errors=0", 0},
        {"./fsck.filsys -Z test_matrix_num.img", "invalid option -- 'Z'", 2},
        {"./mkfs.filsys test_matrix_num.img -v", "option requires an argument -- 'v'", 1},
        {"./disklabel.filsys -Z test_matrix_num.img", "invalid option -- 'Z'", 1},
    };
    for (size_t k = 0; k < sizeof opt / sizeof opt[0]; k++) {
        char rc[16];
        snprintf(cmd, sizeof cmd, "%s 2>&1; echo rc=$?", opt[k].cmd);
        snprintf(rc, sizeof rc, "rc=%d", opt[k].rc);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "options: %s", opt[k].cmd);
        ok(what, strstr(out, opt[k].say) && strstr(out, rc));
    }
    unlink(img);
}

/* The four boot flags of an image's MBR, as a bit mask of the set entries. */
static int active_mask(const char *img) {
    uint8_t s[512];
    int fd = open(img, O_RDONLY), mask = -1;
    if (fd >= 0 && pread(fd, s, 512, 0) == 512) {
        mask = 0;
        for (int i = 0; i < 4; i++)
            if (s[446 + 16 * i] == 0x80)
                mask |= 1 << i;
    }
    if (fd >= 0)
        close(fd);
    return mask;
}

/* tool_out of a command made from a format. */
__attribute__((format(printf, 3, 4)))
void run_fmt(char *out, size_t n, const char *fmt, ...) {
    char cmd[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof cmd, fmt, ap);
    va_end(ap);
    tool_out(cmd, out, n);
}

/* How many bytes of two files of one length differ; -1 when they cannot be
 * compared.  In C: cmp(1) is not everywhere, and wc(1) pads on some. */
static long bytes_differing(const char *a, const char *b) {
    FILE *f = fopen(a, "rb"), *g = fopen(b, "rb");
    long n = -1;
    if (f && g) {
        int x, y;
        n = 0;
        do {
            x = getc(f);
            y = getc(g);
            n += x != y;
        } while (x != EOF && y != EOF);
        if (x != y)
            n = -1;
    }
    if (f)
        fclose(f);
    if (g)
        fclose(g);
    return n;
}

/* disklabel.filsys -a: the MBR's active partition. */
void active_partition_tests(void) {
    const char *img = "test_matrix_active.img", *copy = "test_matrix_active.cpy";
    char out[2048];
    const char *table = "-g 100/4/17 -s 1:63:1000 -s 2:1063:1000";
    unlink(img);
    run_fmt(out, sizeof out, "./disklabel.filsys -t mbr -a 2 %s %s 2>&1; echo rc=$?", table, img);
    ok("-a 2 with -t mbr", strstr(out, "rc=0") && active_mask(img) == 2 &&
       strstr(out, "active: MBR entry 2") && strstr(out, "-t mbr -a 2 "));
    run_fmt(out, sizeof out, "./disklabel.filsys -t mbr %s %s 2>&1; echo rc=$?", table, img);
    ok("a relabel without -a keeps the active entry",
       strstr(out, "rc=0") && active_mask(img) == 2);
    run_fmt(out, sizeof out, "cp %s %s; ./disklabel.filsys -a 1 %s >/dev/null 2>&1; echo rc=$?",
        img, copy, img);
    ok("-a 1 alone changes the two flag bytes and nothing else",
       strstr(out, "rc=0") && bytes_differing(copy, img) == 2 && active_mask(img) == 1);
    run_fmt(out, sizeof out, "./disklabel.filsys -a none %s 2>&1; echo rc=$?", img);
    ok("-a none", strstr(out, "rc=0") && active_mask(img) == 0 && strstr(out, "active: none") &&
       strstr(out, "-t mbr -a none "));
    run_fmt(out, sizeof out, "./disklabel.filsys -a 3 %s 2>&1; echo rc=$?", img);
    ok("-a of an empty entry is refused", strstr(out, "rc=1") && active_mask(img) == 0);
    run_fmt(out, sizeof out, "./disklabel.filsys -a 5 %s 2>&1; echo rc=$?", img);
    ok("-a 5 is refused", strstr(out, "rc=1") != NULL);
    unlink(img);
    run_fmt(out, sizeof out, "./disklabel.filsys -t mbr -a 3 %s %s 2>&1; echo rc=$?", table, img);
    ok("-t with -a of no slice is refused, no file left",
       strstr(out, "rc=1") && access(img, F_OK) != 0);
    run_fmt(out, sizeof out, "./disklabel.filsys -t smi -a 1 -g 100/4/17 %s 2>&1; echo rc=$?", img);
    ok("-a on a label with no MBR is refused", strstr(out, "no active partition") &&
       strstr(out, "rc=1") && access(img, F_OK) != 0);
    static const char *const nested[] = { "vtoc", "solaris", "freebsd", "openbsd", "netbsd",
                                          "dragonfly" };
    for (size_t k = 0; k < sizeof nested / sizeof nested[0]; k++) {
        char what[96];
        unlink(img);
        run_fmt(out, sizeof out, "./disklabel.filsys -t %s -g 100/4/17 %s 2>&1; echo rc=$?", nested[k], img);
        int made = strstr(out, "rc=0") && active_mask(img) == 1;
        run_fmt(out, sizeof out, "./disklabel.filsys -t %s -a none -g 100/4/17 %s 2>&1; echo rc=$?", nested[k], img);
        int off = strstr(out, "rc=0") && active_mask(img) == 0 && strstr(out, "-a none ");
        run_fmt(out, sizeof out, "./disklabel.filsys -a 1 %s 2>&1; echo rc=$?", img);
        snprintf(what, sizeof what, "%s: active by default, -a none, -a 1", nested[k]);
        ok(what, made && off && strstr(out, "rc=0") && active_mask(img) == 1 &&
           strstr(out, "active: MBR entry 1"));
    }
    unlink(img);
    unlink(copy);
}

/* Overwrite every run of bytes `from` in the image with `to`, of one length. */
static int patch_bytes(const char *img, const char *from, const char *to, size_t n) {
    int fd = open(img, O_RDWR), hits = 0;
    off_t end = fd < 0 ? 0 : lseek(fd, 0, SEEK_END);
    uint8_t *d = end > 0 ? malloc((size_t)end) : NULL;
    if (d && pread(fd, d, (size_t)end, 0) == (ssize_t)end)
        for (off_t i = 0; i + (off_t)n <= end; i++)
            if (!memcmp(d + i, from, n))
                hits += pwrite(fd, to, n, i) == (ssize_t)n;
    free(d);
    if (fd >= 0)
        close(fd);
    return hits;
}

/* extract.filsys: the tree comes out as it is on the disk, and an image built
 * to write outside the destination does not. */
void extract_tests(void) {
    const char *img = "test_matrix_extract.img", *dir = "test_matrix_extract.out";
    char out[2048], p[128];
    struct stat a, b;
    run_fmt(out, sizeof out, "rm -rf %s test_matrix_outside", dir);
    filsys_t *fs = NULL;
    uint8_t data[3000];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i % 251);
    if (mkfs_image(FILSYS_BSD211, img, 4000, NULL) != 0 ||
        filsys_open(&fs, FILSYS_BSD211, img, 0, 0, 0, 0, NULL)) {
        ok("extract: image", 0);
        return;
    }
    filsys_mkdir(fs, "/d", 0755, 0, 0);
    filsys_create(fs, "/d/f", 0640, 0, 0, NULL);
    filsys_write(fs, "/d/f", data, sizeof data, 0);
    filsys_link(fs, "/d/f", "/d/g");
    filsys_create(fs, "/sparse", 0, 0, 0, NULL);
    filsys_write(fs, "/sparse", "end", 3, 100000);
    filsys_symlink(fs, "d/f", "/s");
    /* what the hostile names are made of */
    filsys_create(fs, "/qqqqqqqq", 0644, 0, 0, NULL);
    ok("extract: the trap link", filsys_symlink(fs, "../test_matrix_outside", "/trapAAAA") == 0);
    filsys_mkdir(fs, "/trapBBBB", 0755, 0, 0);
    filsys_create(fs, "/trapBBBB/planted", 0644, 0, 0, NULL);
    filsys_create(fs, "/cleared", 0644, 0, 0, NULL);
    uint32_t cleared = 0, child;
    filsys_iter_t it;
    const char *name;
    uint16_t len;
    uint64_t next;
    if (!filsys_dir_seek(fs, filsys_rootino(fs), 0, &it)) {
        while (filsys_dir_next(&it, &child, &name, &len, &next) == 1)
            if (len == 7 && !memcmp(name, "cleared", 7))
                cleared = child;
        filsys_dir_release(&it);
    }
    filsys_close(fs);

    run_fmt(out, sizeof out, "./extract.filsys %s %s 2>&1; echo rc=$?", img, dir);
    ok("extract: a clean image", strstr(out, "rc=0") != NULL);
    uint8_t back[3000];
    snprintf(p, sizeof p, "%s/d/f", dir);
    int fd = open(p, O_RDONLY);
    ok("extract: a file's bytes", fd >= 0 && read(fd, back, sizeof back) == sizeof back &&
       !memcmp(back, data, sizeof data));
    if (fd >= 0)
        close(fd);
    int have = stat(p, &a) == 0;
    snprintf(p, sizeof p, "%s/d/g", dir);
    ok("extract: a hard link is one file, its mode kept",
       have && stat(p, &b) == 0 && a.st_ino == b.st_ino && (a.st_mode & 0777) == 0640);
    snprintf(p, sizeof p, "%s/sparse", dir);
    ok("extract: a sparse file of mode 0 can be read, at its size",
       stat(p, &a) == 0 && a.st_size == 100003 && (a.st_mode & 0600) == 0600);
    snprintf(p, sizeof p, "%s/s", dir);
    char target[64] = "";
    ok("extract: a symbolic link", readlink(p, target, sizeof target - 1) == 3 &&
       !strcmp(target, "d/f"));
    run_fmt(out, sizeof out, "./extract.filsys %s %s 2>&1; echo rc=$?", img, dir);
    ok("extract: a destination with files in it is refused",
       strstr(out, "not empty") && strstr(out, "rc=2"));

    /* A name whose inode has been cleared, as on an AT&T 3B2 floppy:
     * 64-byte inodes from the third 1K block. */
    static const uint8_t zeros[64];
    fd = open(img, O_WRONLY);
    int zapped = fd >= 0 && cleared &&
                 pwrite(fd, zeros, 64, 2048 + (off_t)(cleared - 1) * 64) == 64;
    if (fd >= 0)
        close(fd);
    run_fmt(out, sizeof out, "rm -rf %s; ./extract.filsys %s %s 2>&1; echo rc=$?", dir, img, dir);
    snprintf(p, sizeof p, "%s/cleared", dir);
    ok("extract: a name with a free inode is reported, not made",
       zapped && strstr(out, "cleared: names a free inode") && strstr(out, "rc=1") &&
       access(p, F_OK) != 0);

    /* A name that climbs out, and a directory named like a symbolic link that
     * points out. */
    int made = patch_bytes(img, "qqqqqqqq", "../../zz", 8) > 0 &&
               patch_bytes(img, "trapBBBB", "trapAAAA", 8) > 0;
    run_fmt(out, sizeof out, "rm -rf %s; mkdir test_matrix_outside; "
            "./extract.filsys %s %s 2>&1; echo rc=$?; ls -A test_matrix_outside", dir, img, dir);
    ok("extract: a name with '/' and a name used twice are refused, nothing outside",
       made && strstr(out, "no file can have") && strstr(out, "trapAAAA: File exists") &&
       strstr(out, "rc=1") &&
       !strstr(out, "planted") && access("../zz", F_OK) != 0);
    run_fmt(out, sizeof out, "rm -rf %s test_matrix_outside", dir);
    unlink(img);
}

/* RetroBSD: a volume of its own, unlike 2.11BSD's in every record. */
void retrobsd_tests(void) {
    const char *img = "test_matrix_retro.img";
    filsys_t *fs = NULL;
    const char *why = NULL;
    static uint8_t data[300 * 1024], back[sizeof data];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i * 7 + i / 1024);

    ok("retrobsd: mkfs", mkfs_image(FILSYS_RETROBSD, img, 4000, NULL) == 0);
    uint8_t sb[1024] = {0}, di[64] = {0};
    int fd = open(img, O_RDONLY);
    int got = fd >= 0 && pread(fd, sb, sizeof sb, 0) == sizeof sb &&
              pread(fd, di, sizeof di, 1024 + 64) == sizeof di;
    if (fd >= 0) close(fd);
    ok("retrobsd: superblock in block 0, between its magic words",
       got && !memcmp(sb, "FS<<", 4) && !memcmp(sb + 1020, ">>FS", 4));
    ok("retrobsd: i-list as fsutil sizes it", got && bo_get32le(sb + 4) == 17 &&
                                              bo_get32le(sb + 8) == 4000);
    ok("retrobsd: root inode is the second of block 1",
       got && (bo_get16le(di) & 0170000) == 0040000 && bo_get32le(di + 12) == 1024);
    /* as fsutil: lost+found in the first data block, the root in the second,
     * nothing near the end (RetroBSD panics after reading its partition's last
     * block) */
    ok("retrobsd: the lowest blocks are used first",
       got && bo_get32le(di + 16) == bo_get32le(sb + 4) + 1);

    filsys_detect_t d;
    ok("retrobsd: detected by its magic",
       filsys_identify_disk(&d, img, 0, FILSYS_SLICE_NONE, NULL, FILSYS_UNIX, NULL,
                            &why) == 0 &&
       d.edition == FILSYS_RETROBSD && d.blocksize == 1024 && d.fsize == 4000);

    if (filsys_open(&fs, FILSYS_RETROBSD, img, 0, 0, 0, 0, NULL)) {
        ok("retrobsd: open", 0);
        unlink(img);
        return;
    }
    uint32_t dir = 0, ino = 0, dev = 0;
    filsys_inode_t ip;
    int made = filsys_mkdir(fs, "/dir", 0755, 0, 0) == 0 &&
               filsys_create(fs, "/dir/a-name-of-more-than-fourteen", 0644, 0, 0, &ino) == 0 &&
               filsys_write(fs, "/dir/a-name-of-more-than-fourteen", data, sizeof data, 0) ==
                   (ssize_t)sizeof data &&
               filsys_symlink(fs, "dir/a-name-of-more-than-fourteen", "/ln") == 0 &&
               filsys_mknod(fs, "/tty", S_IFCHR | 0600, 0x305, 0, 0) == 0 &&
               filsys_chown(fs, "/tty", 70000, 80000) == 0;
    ok("retrobsd: directory, file, link, device and 32-bit ids made", made);
    for (int i = 0; i < 100; i++) {     /* more than one directory block */
        char name[64];
        snprintf(name, sizeof name, "/dir/entry-%03d-long-enough", i);
        made &= filsys_create(fs, name, 0644, 0, 0, &ino) == 0;
    }
    for (int i = 0; i < 100; i += 2) {
        char name[64];
        snprintf(name, sizeof name, "/dir/entry-%03d-long-enough", i);
        made &= filsys_unlink(fs, name, 0) == 0;
    }
    made &= filsys_rename(fs, "/dir/entry-001-long-enough", "/moved", 0, 0) == 0;
    ok("retrobsd: a directory of several blocks added to and removed from", made);
    filsys_close(fs);

    int raw = 0;
    fd = open(img, O_RDONLY);
    for (int n = 2; fd >= 0 && n <= 16 * 16 && pread(fd, di, sizeof di, 1024 + 64 * (n - 1)) == 64; n++)
        if ((bo_get16le(di) & 0170000) == 0020000)
            raw = bo_get32le(di + 16) == 0 && bo_get32le(di + 20) == 0x305 &&
                  bo_get32le(di + 4) == 70000 && bo_get32le(di + 8) == 80000;
    if (fd >= 0) close(fd);
    ok("retrobsd: device number in the second address, ids in 32 bits", raw);

    if (filsys_open(&fs, FILSYS_RETROBSD, img, 1, 0, 0, 0, NULL)) {
        ok("retrobsd: reopen", 0);
        unlink(img);
        return;
    }
    ok("retrobsd: file read back",
       filsys_lookup(fs, "/dir", &dir, &ip) == 0 &&
       filsys_lookup(fs, "/dir/a-name-of-more-than-fourteen", &ino, &ip) == 0 &&
       ip.size == sizeof data &&
       filsys_read(fs, "/dir/a-name-of-more-than-fourteen", back, sizeof back, 0) ==
           (ssize_t)sizeof data && !memcmp(data, back, sizeof data));
    ok("retrobsd: device and ids read back",
       filsys_lookup(fs, "/tty", &dev, &ip) == 0 && ip.addr[0] == 0x305 &&
       ip.uid == 70000 && ip.gid == 80000);
    ok("retrobsd: renamed and removed names",
       filsys_lookup(fs, "/moved", &ino, &ip) == 0 &&
       filsys_lookup(fs, "/dir/entry-002-long-enough", &ino, &ip) == -ENOENT &&
       filsys_lookup(fs, "/dir/entry-003-long-enough", &ino, &ip) == 0);
    filsys_check_t rep;
    ok("retrobsd: checks clean", filsys_invariants(fs, &rep) == 0 && rep.errors == 0);
    filsys_close(fs);

    /* Blocks numbered past 65535, which an indirect block holds in 32 bits
     * (OB-19), on a volume with a swap size, which is not ours to change. */
    uint8_t swapsz[4] = { 7, 0, 0, 0 }, kept[4] = {0};
    made = mkfs_image(FILSYS_RETROBSD, img, 70000, NULL) == 0;
    fd = open(img, O_RDWR);
    made &= fd >= 0 && pwrite(fd, swapsz, 4, 12) == 4;
    if (fd >= 0) close(fd);
    if (!made || filsys_open(&fs, FILSYS_RETROBSD, img, 0, 0, 0, 0, NULL)) {
        ok("retrobsd: high blocks: made", 0);
        unlink(img);
        return;
    }
    uint64_t paddr = 0, plen = 0;
    int type = 0;
    /* blocks are handed out from the bottom, so fill the first 64 MB */
    enum { CHUNK = 256 * 1024, CHUNKS = 265 };
    int filled = filsys_create(fs, "/high", 0644, 0, 0, &ino) == 0;
    for (int i = 0; filled && i < CHUNKS; i++)
        filled = filsys_write(fs, "/high", data, CHUNK, (off_t)i * CHUNK) == CHUNK;
    ok("retrobsd: high blocks: a file in indirect blocks past 65535",
       filled &&
       filsys_bmap_ino(fs, ino, (uint64_t)(CHUNKS - 1) * CHUNK, 1024, &paddr, &plen, &type) == 0 &&
       paddr / 1024 > 65535 &&
       filsys_read(fs, "/high", back, CHUNK, (off_t)(CHUNKS - 1) * CHUNK) == CHUNK &&
       !memcmp(data, back, CHUNK));
    ok("retrobsd: high blocks: checks clean",
       filsys_invariants(fs, &rep) == 0 && rep.errors == 0);
    filsys_close(fs);
    fd = open(img, O_RDONLY);
    ok("retrobsd: the swap size is kept",
       fd >= 0 && pread(fd, kept, 4, 12) == 4 && !memcmp(kept, swapsz, 4));
    if (fd >= 0) close(fd);
    unlink(img);
}

/* A new volume hands out blocks in the order its own system's mkfs would: the
 * free list laid from the end of the disk down, at that mkfs's spacing.  The
 * numbers are what the originals' own bflist() and alloc() give for 4000
 * blocks, with their defaults and with an -m and -n they would not take. */
void allocation_order_tests(void) {
    static const struct { int edition; uint32_t want[4]; const char *mn; } t[] = {
        { FILSYS_BSD29, { 166, 162, 167, 163 }, NULL },     /* 5, 10 */
        { FILSYS_BSD211, { 166, 168, 170, 172 }, NULL },    /* 2, 100 */
        { FILSYS_SYSIII, { 167, 170, 173, 176 }, NULL },    /* 3, 500 */
        { FILSYS_V8, { 239, 242, 245, 248 }, NULL },        /* 3, 1000 */
        { FILSYS_V10, { 239, 242, 245, 248 }, NULL },
        { FILSYS_BSD29, { 165, 168, 164, 167 }, "-m 50 -n 10" },      /* m > n: 3 */
        { FILSYS_SYSIII, { 165, 168, 164, 167 }, "-m 50 -n 10" },
        { FILSYS_BSD211, { 186, 195, 204, 213 }, "-m 9 -n 2000" },   /* n cut to 750 */
        { FILSYS_BSD211, { 168, 171, 174, 177 }, "-m 3 -n 600" },    /* more than fsck takes */
        { FILSYS_V8, { 251, 260, 269, 278 }, "-m 9 -n 2000" },       /* n cut to 1000 */
    };
    const char *img = "test_matrix_order.img";
    static const uint8_t data[4 * 1024];
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        filsys_desc_t desc = filsys_getformat(t[i].edition);
        filsys_t *fs = NULL;
        uint32_t ino = 0, got[4] = {0};
        char what[96], cmd[256];
        snprintf(cmd, sizeof cmd, "./mkfs.filsys -v %s %s %s 4000 >/dev/null 2>&1",
                 desc.name, t[i].mn ? t[i].mn : "", img);
        unlink(img);
        int fd = open(img, O_WRONLY | O_CREAT, 0644);
        if (fd >= 0)
            close(fd);
        int made = fd >= 0 && system(cmd) == 0 &&
                   filsys_open(&fs, t[i].edition, img, 0, 0, 0, 0, NULL) == 0 &&
                   filsys_create(fs, "/f", 0644, 0, 0, &ino) == 0 &&
                   filsys_write(fs, "/f", data, 4 * desc.bsize, 0) == (ssize_t)(4 * desc.bsize);
        for (int b = 0; made && b < 4; b++) {
            uint64_t paddr = 0, plen = 0;
            int type = 0;
            made = filsys_bmap_ino(fs, ino, (uint64_t)b * desc.bsize, desc.bsize,
                                   &paddr, &plen, &type) == 0;
            got[b] = (uint32_t)(paddr / desc.bsize);
        }
        if (fs)
            filsys_close(fs);
        snprintf(what, sizeof what, "%s %s: blocks handed out in its mkfs's order", desc.name,
                 t[i].mn ? t[i].mn : "defaults");
        ok(what, made && !memcmp(got, t[i].want, sizeof got));
        unlink(img);
    }
}

void damaged_size_tests(void) {
    const char *img = "test_matrix_sizes.img", *dir = "test_matrix_sizes.out";
    char out[2048], p[128];
    filsys_t *fs = NULL;
    uint32_t ino = 0;
    run_fmt(out, sizeof out, "rm -rf %s", dir);

    /* Holes are stepped over, not read: 16 GiB of them. */
    const off_t mid = (off_t)5 << 20, far = (off_t)1 << 34;
    int made = mkfs_image(FILSYS_UFS2, img, 2000, NULL) == 0 &&
               filsys_open(&fs, FILSYS_UFS2, img, 0, 0, 0, 0, NULL) == 0;
    made = made && filsys_create(fs, "/holes", 0644, 0, 0, NULL) == 0 &&
           filsys_write(fs, "/holes", "a", 1, 0) == 1 &&
           filsys_write(fs, "/holes", "m", 1, mid) == 1 &&
           filsys_write(fs, "/holes", "end", 3, far) == 3;
    if (fs) filsys_close(fs);
    run_fmt(out, sizeof out, "./extract.filsys %s %s 2>&1; echo rc=$?", img, dir);
    snprintf(p, sizeof p, "%s/holes", dir);
    struct stat st;
    char a = 0, m = 0, e[3] = {0};
    int fd = open(p, O_RDONLY);
    ok("extract: a file that is mostly hole",
       made && strstr(out, "rc=0") && fd >= 0 && fstat(fd, &st) == 0 &&
       st.st_size == far + 3 &&
       pread(fd, &a, 1, 0) == 1 && a == 'a' && pread(fd, &m, 1, mid) == 1 &&
       m == 'm' && pread(fd, e, 3, far) == 3 && !memcmp(e, "end", 3));
    /* APFS may fill a gap of a few megabytes, so only the long hole counts. */
    ok("extract: and its long hole stays one",
       fd >= 0 && fstat(fd, &st) == 0 && st.st_blocks < (1 << 30) / 512);
    if (fd >= 0)
        close(fd);
    run_fmt(out, sizeof out, "rm -rf %s", dir);

    /* A double indirect block naming one block over and over: 16384 blocks of
     * file on a volume of 200. */
    fs = NULL;
    filsys_inode_t ip;
    made = mkfs_image(FILSYS_V7, img, 200, NULL) == 0 &&
           filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL) == 0;
    made = made && filsys_create(fs, "/bomb", 0644, 0, 0, &ino) == 0 &&
           filsys_write(fs, "/bomb", "x", 1, (off_t)138 * 512) == 1 &&
           filsys_truncate(fs, "/bomb", (off_t)(138 + 16384) * 512) == 0 &&
           filsys_read_inode(fs, ino, &ip) == 0;
    if (fs) filsys_close(fs);
    uint8_t blk[512];
    filsys_bno_t at = made ? ip.addr[11] : 0;
    fd = made ? open(img, O_RDWR) : -1;
    made = fd >= 0;
    for (int level = 0; made && level < 2; level++) {
        made = at && pread(fd, blk, sizeof blk, (off_t)at * 512) == (ssize_t)sizeof blk;
        for (int i = 4; made && i < 512; i += 4)
            memcpy(blk + i, blk, 4);
        made = made && pwrite(fd, blk, sizeof blk, (off_t)at * 512) == (ssize_t)sizeof blk;
        /* a PDP-11 long: the high word first, each little-endian */
        at = (filsys_bno_t)(blk[2] | blk[3] << 8) | (filsys_bno_t)(blk[0] | blk[1] << 8) << 16;
    }
    if (fd >= 0)
        close(fd);
    run_fmt(out, sizeof out, "./extract.filsys -v v7 %s %s 2>&1; echo rc=$?", img, dir);
    ok("extract: more data than the volume holds is cut off",
       made && strstr(out, "more data than the volume holds") && strstr(out, "rc=1"));
    run_fmt(out, sizeof out, "rm -rf %s", dir);

    /* A size past what the block map reaches: fsck says so, and leaves it. */
    fs = NULL;
    made = mkfs_image(FILSYS_V7, img, 200, NULL) == 0 &&
           filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL) == 0;
    made = made && filsys_create(fs, "/long", 0644, 0, 0, &ino) == 0;
    if (fs) filsys_close(fs);
    static const uint8_t huge[4] = { 0xff, 0x7f, 0xff, 0xff }; /* 0x7fffffff */
    uint8_t back[4] = {0};
    const off_t size_at = 1024 + (off_t)(ino - 1) * 64 + 8;
    fd = made ? open(img, O_RDWR) : -1;
    made = fd >= 0 && pwrite(fd, huge, 4, size_at) == 4;
    run_fmt(out, sizeof out, "./fsck.filsys -f -y -v v7 %s 2>&1; echo rc=$?", img);
    ok("fsck: a size the format cannot hold is reported",
       made && strstr(out, "is more than this format holds"));
    ok("fsck: and left as it is",
       made && pread(fd, back, 4, size_at) == 4 && !memcmp(back, huge, 4));
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* Confusion matrix and regression tests covering non-default arches, V8/V9/V10
 * geometries, PDP-7 packings, UFS flavors, and every detection bug fixed by
 * unifying identification in the library. */
void test_confusion_matrix(void) {
    const char *img = "test_matrix_cm.img";
    char cmd[512], out[4096], what[160];
    const char *why = NULL;

    /* 1. Non-default architectures via mkfs -a + filsys_identify_disk */
    static const struct {
        int ed; const char *vname, *arch, *want_arch; int blocks;
    } arches[] = {
        { FILSYS_V7,     "v7",     "68k",   "68k",   2000 },
        { FILSYS_SYSIII, "sysiii", "pdp11", "pdp11", 2000 },
        { FILSYS_SYSIII, "sysiii", "68k",   "68k",   2000 },
        { FILSYS_SYSIII, "sysiii", "3b20",  "3b20",  2000 },
        { FILSYS_SVR2,   "sysvr2", "68k",   NULL,    2000 },
        { FILSYS_SVR2,   "sysvr2", "pdp11", "pdp11", 2000 },
        { FILSYS_XENIX,  "xenix",  "68k",   "68k",   2000 },
    };
    for (size_t i = 0; i < sizeof arches / sizeof arches[0]; i++) {
        unlink(img);
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = (filsys_bno_t)arches[i].blocks;
        opts.arch = arches[i].arch;
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, (off_t)arches[i].blocks * 1024) == 0 &&
                   filsys_mkfs(arches[i].ed, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        if (fd >= 0) close(fd);
        filsys_detect_t d;
        int rc = made ? filsys_identify_disk(&d, img, 0, FILSYS_SLICE_NONE, NULL,
                                             arches[i].ed, NULL, &why) : -1;
        snprintf(what, sizeof what, "confusion: %s -a %s detected", arches[i].vname, arches[i].arch);
        ok(what, rc == 0 && d.edition == arches[i].ed &&
                 (!arches[i].want_arch || (d.arch && !strcmp(d.arch, arches[i].want_arch))));
        unlink(img);
    }

    /* 2. Coherent volume with s_nfree <= 50 must still open under -v coherent
     * (regression for filsys_detect_via first-hit early-return on V7). */
    unlink(img);
    if (mkfs_image(FILSYS_COHERENT, img, 2000, NULL) == 0) {
        int fd = open(img, O_RDWR);
        uint8_t zero[4 * 14] = {0};
        uint8_t nfree_b[2] = { 10, 0 };
        int patched = fd >= 0 &&
                      pwrite(fd, nfree_b, 2, 512 + 6) == 2 &&
                      pwrite(fd, zero, sizeof zero, 512 + 8 + 4 * 50) == (ssize_t)sizeof zero;
        if (fd >= 0) close(fd);
        filsys_detect_t d;
        ok("regression: coherent with nfree<=50 still matches -v coherent",
           patched && filsys_identify_disk(&d, img, 0, FILSYS_SLICE_NONE, NULL,
                                           FILSYS_COHERENT, NULL, &why) == 0 &&
           d.edition == FILSYS_COHERENT);
    } else {
        ok("regression: coherent mkfs", 0);
    }
    unlink(img);

    /* 3. Small V6 volumes with s_isize == 1 and 2 must be detected cleanly
     * (regression for V6 isize+2 off-by-two and min_isize==3). */
    for (uint16_t isz = 1; isz <= 2; isz++) {
        unlink(img);
        int made = mkfs_image(FILSYS_V6, img, 400, NULL) == 0;
        if (made) {
            int fd = open(img, O_RDWR);
            uint8_t sb[512] = {0}, root[512] = {0}, dir[512] = {0};
            uint16_t dstart = (uint16_t)(isz + 2);
            bo_le.put16(sb + 0, isz);
            bo_le.put16(sb + 2, 400);
            bo_le.put16(sb + 4, 1);
            bo_le.put16(sb + 6, 0);
            bo_le.put16(root + 0, V6_IALLOC | V6_IFDIR | 0755);
            bo_le.put16(root + 8, dstart);
            bo_le.put16(root + 6, 32);
            bo_le.put16(dir + 0, 1); dir[2] = '.';
            bo_le.put16(dir + 16, 1); dir[18] = '.'; dir[19] = '.';
            made = fd >= 0 &&
                   pwrite(fd, sb, 512, 512) == 512 &&
                   pwrite(fd, root, 512, 1024) == 512 &&
                   pwrite(fd, dir, 512, (off_t)dstart * 512) == 512;
            if (fd >= 0) close(fd);
        }
        filsys_detect_t d;
        snprintf(what, sizeof what, "regression: small v6 with s_isize=%u detected", isz);
        ok(what, made && filsys_identify_disk(&d, img, 0, FILSYS_SLICE_NONE, NULL,
                                              FILSYS_V6, NULL, &why) == 0 &&
                 d.edition == FILSYS_V6);
        unlink(img);
    }

    /* 4. 68k SVR2 (pack4=0) with s_time == FsOKAY - 2 must stay SVR2
     * (byte 500 is s_type==2, not s_state). */
    unlink(img);
    {
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 2000;
        opts.arch = "68k";
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, 2000L * 1024) == 0 &&
                   filsys_mkfs(FILSYS_SVR2, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        uint8_t tb[4];
        bo_be.put32(tb, (uint32_t)V7_SYSV_STATE_CLEAN - 2u);
        made = made && pwrite(fd, tb, 4, 512 + sb_time_off(0, V7_NICFREE)) == 4;
        if (fd >= 0) close(fd);
        filsys_detect_t d;
        ok("regression: 68k sysvr2 with s_type=2 stays sysvr2",
           made && filsys_identify_disk(&d, img, 0, FILSYS_SLICE_NONE, NULL,
                                        FILSYS_UNIX, NULL, &why) == 0 &&
           d.edition == FILSYS_SVR2);
    }
    unlink(img);

    /* 5. Solaris with fs_logbno == 2 (collides with SB_INODEFMT == 1324)
     * must clear systems and stay read-only / old inode format. */
    unlink(img);
    {
        int made = mkfs_image(FILSYS_UFS1, img, 4000, NULL) == 0;
        int fd = made ? open(img, O_RDWR) : -1;
        uint8_t w[4];
        const uint32_t t = 1000000000u;
        bo_le.put32(w, t);
        made = fd >= 0 && pwrite(fd, w, 4, 8192 + 32) == 4;
        bo_le.put32(w, 0x7c269d38u - t);
        made = made && pwrite(fd, w, 4, 8192 + 132) == 4;
        bo_le.put32(w, 2);   /* fs_logbno == 2 == SB_INODEFMT */
        made = made && pwrite(fd, w, 4, 8192 + 1324) == 4;
        if (fd >= 0) close(fd);
        filsys_detect_t d;
        int rc = made ? filsys_identify_disk(&d, img, 0, FILSYS_SLICE_NONE, NULL,
                                             FILSYS_UNIX, NULL, &why) : -1;
        ok("regression: solaris fs_logbno=2 has no BSD systems and is read-only",
           rc == 0 && d.systems == 0 && d.label_system == 0 && d.readonly == 1);
        filsys_t *fs = NULL;
        ok("regression: solaris fs_logbno=2 opens ro with newfmt=0",
           filsys_open(&fs, FILSYS_UFS1, img, 1, 0, 0, 0, NULL) == 0);
        if (fs) filsys_close(fs);
    }
    unlink(img);

    /* 6. UFS tell conflict: maybe must stay FLM_ALL (never collapsed to best),
     * label_system must stay 0, and ffs_devword > 255 must be refused. */
    unlink(img);
    {
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 8000;
        opts.flavor = FILSYS_FLAVOR_OPENBSD;
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, 8000L * 512) == 0 &&
                   filsys_mkfs(FILSYS_UFS1, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        uint8_t w[4], zero4[4] = {0};
        bo_le.put32(w, 1000000000u);   /* FreeBSD fs_mtime on an OpenBSD volume */
        made = made && pwrite(fd, w, 4, 8192 + 1208) == 4 &&
               pwrite(fd, zero4, 4, 8192 + 860) == 4;   /* fs_maxbsize 0 conflicts with fs_mtime */
        if (fd >= 0) close(fd);
        filsys_detect_t d;
        int rc = made ? filsys_identify_disk(&d, img, 0, FILSYS_SLICE_NONE, NULL,
                                             FILSYS_UNIX, NULL, &why) : -1;
        ok("regression: UFS conflict keeps systems ambiguous and label_system 0",
           rc == 0 && (d.systems & (d.systems - 1)) != 0 && d.label_system == 0);
        filsys_t *fs = NULL;
        uint64_t rdev = 0;
        ok("regression: UFS conflict refuses major/minor > 255",
           filsys_open(&fs, FILSYS_UFS1, img, 1, 0, 0, 0, NULL) == 0 &&
           filsys_devword(fs, 1, 300, &rdev) != 0);
        if (fs) filsys_close(fs);
    }
    unlink(img);

    /* 7. findfs -v filtering for pdp7, sysiii, v10, bsd29, bsd211. */
    static const struct { int ed; const char *tok; } ffilt[] = {
        { FILSYS_PDP7,   "pdp7"   },
        { FILSYS_SYSIII, "sysiii" },
        { FILSYS_V10,    "v10"    },
        { FILSYS_BSD29,  "bsd29"  },
        { FILSYS_BSD211, "bsd211" },
    };
    for (size_t i = 0; i < sizeof ffilt / sizeof ffilt[0]; i++) {
        unlink(img);
        int made = mkfs_image(ffilt[i].ed, img, ffilt[i].ed == FILSYS_PDP7 ? 0 : 2000, NULL) == 0;
        snprintf(cmd, sizeof cmd, "./findfs.filsys -v %s %s 2>&1; echo rc=$?",
                 ffilt[i].tok, img);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "regression: findfs -v %s finds its volume", ffilt[i].tok);
        ok(what, made && strstr(out, "rc=0") != NULL);
        unlink(img);
    }

    /* 8. extract.filsys refuses an ambiguous V8/V10 volume with bit 01000. */
    unlink(img);
    {
        int made = mkfs_image(FILSYS_V8, img, 2000, NULL) == 0;
        int fd = made ? open(img, O_RDWR) : -1;
        uint8_t mode[2] = { (uint8_t)0101755, (uint8_t)(0101755 >> 8) };
        made = fd >= 0 && pwrite(fd, mode, 2, 2048 + 128) == 2;
        if (fd >= 0) close(fd);
        run_fmt(out, sizeof out, "rm -rf test_matrix_ext_tie; ./extract.filsys %s test_matrix_ext_tie 2>&1; echo rc=$?", img);
        ok("regression: extract refuses V8/V10 volume with bit 01000",
           made && strstr(out, "rc=2") != NULL && strstr(out, "name the edition") != NULL);
        run_fmt(out, sizeof out, "rm -rf test_matrix_ext_tie");
    }
    unlink(img);

    /* 9. mkfs -S + fsck -n on sliced V6, V1, and PDP-7 inside MBR. */
    static const struct { int ed; const char *name; uint64_t sects; const char *blocks; } sliced[] = {
        { FILSYS_V6,   "v6",   4000, "2000" },
        { FILSYS_V1,   "v1",   4000, "2000" },
        { FILSYS_PDP7, "pdp7", 6000, ""     },
    };
    for (size_t i = 0; i < sizeof sliced / sizeof sliced[0]; i++) {
        unlink(img);
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        int made = fd >= 0 && ftruncate(fd, (off_t)(64 + sliced[i].sects) * 512) == 0;
        if (fd >= 0) close(fd);
        snprintf(cmd, sizeof cmd, "./disklabel.filsys -t mbr -s 1:64:%llu %s 2>&1 && "
                 "./mkfs.filsys -v %s -S 1 %s %s 2>&1 && "
                 "./fsck.filsys -n -S 1 %s 2>&1; echo rc=$?",
                 (unsigned long long)sliced[i].sects, img,
                 sliced[i].name, img, sliced[i].blocks, img);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "regression: sliced %s mkfs -S 1 + fsck -n clean", sliced[i].name);
        ok(what, made && strstr(out, "errors=0") != NULL && strstr(out, "rc=0") != NULL);
        unlink(img);
    }

    /* With no size given, V1 takes the most that fits its slice: a multiple of
     * 16 blocks, no more than its superblock can map. */
    static const struct { unsigned sects, blocks; } v1fit[] = {
        { 4001, 4000 }, { 40000, 6528 },
    };
    for (size_t i = 0; i < sizeof v1fit / sizeof v1fit[0]; i++) {
        unlink(img);
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        int made = fd >= 0 && ftruncate(fd, (off_t)(64 + v1fit[i].sects) * 512) == 0;
        if (fd >= 0) close(fd);
        snprintf(cmd, sizeof cmd, "./disklabel.filsys -t mbr -s 1:64:%u %s 2>&1 && "
                 "./mkfs.filsys -v v1 -S 1 %s 2>&1 && "
                 "./fsck.filsys -n -S 1 %s 2>&1; echo rc=$?", v1fit[i].sects, img, img, img);
        tool_out(cmd, out, sizeof out);
        filsys_detect_t d;
        snprintf(what, sizeof what, "regression: v1 takes %u blocks of a slice of %u",
                 v1fit[i].blocks, v1fit[i].sects);
        ok(what, made && strstr(out, "errors=0") != NULL && strstr(out, "rc=0") != NULL &&
                 filsys_identify_disk(&d, img, 0, 1, NULL, FILSYS_UNIX, NULL, &why) == 0 &&
                 d.edition == FILSYS_V1 && d.fsize == v1fit[i].blocks);
        unlink(img);
    }

    /* A UFS slice that begins with its disk label: the label and the boot
     * code round it stay, and no UFS1 superblock is left under a UFS2. */
    static const struct { const char *label, *spec; uint64_t at; } front[] = {
        { "freebsd", "-s 0:63:40000",             63 },
        { "smi",     "-g 400/4/17 -s 0:0:27200",  0 },
    };
    for (size_t i = 0; i < 2 * sizeof front / sizeof front[0]; i++) {
        size_t l = i / 2;
        int two = i % 2;                  /* ufs1, then ufs2 over it */
        off_t boot = (off_t)(front[l].at + 2) * 512;
        if (!two) {
            unlink(img);
            int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
            int made = fd >= 0 && ftruncate(fd, 20 << 20) == 0;
            snprintf(cmd, sizeof cmd, "./disklabel.filsys -t %s %s %s 2>&1",
                     front[l].label, front[l].spec, img);
            tool_out(cmd, out, sizeof out);
            if (!made || pwrite(fd, "bootcode", 8, boot) != 8)
                ok("regression: labelled disk for UFS made", 0);
            if (fd >= 0) close(fd);
        }
        snprintf(cmd, sizeof cmd, "./mkfs.filsys -v ufs%d -S 0 %s 2>&1 && "
                 "./fsck.filsys -n -S 0 %s 2>&1; echo rc=$?", two + 1, img, img);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "regression: ufs%d in a slice at its %s label",
                 two + 1, front[l].label);
        ok(what, strstr(out, "errors=0") != NULL && strstr(out, "rc=0") != NULL);
        filsys_detect_t d;
        snprintf(what, sizeof what, "regression: ufs%d over the %s label is detected",
                 two + 1, front[l].label);
        ok(what, filsys_identify_disk(&d, img, 0, 0, NULL, FILSYS_UNIX, NULL, &why) == 0 &&
                 d.edition == (two ? FILSYS_UFS2 : FILSYS_UFS1));
        char code[8] = "";
        int fd = open(img, O_RDONLY);
        snprintf(cmd, sizeof cmd, "./disklabel.filsys %s 2>&1", img);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "regression: ufs%d keeps the %s label and boot code",
                 two + 1, front[l].label);
        ok(what, fd >= 0 && pread(fd, code, 8, boot) == 8 && !memcmp(code, "bootcode", 8) &&
                 strstr(out, "disk label") != NULL);
        if (two) {
            /* the magic of the UFS1 superblock, little-endian as made here */
            uint8_t magic[4] = {0};
            ok("regression: no UFS1 superblock is left under the UFS2",
               fd >= 0 && pread(fd, magic, 4, (off_t)front[l].at * 512 + 8192 + 1372) == 4 &&
               memcmp(magic, "\x54\x19\x01\x00", 4));
        }
        if (fd >= 0) close(fd);
        if (two) unlink(img);
    }

    /* 10. All PDP-7 packings and V8/V9/V10 geometries round-trip through detect. */
    static const char *const pack[] = { "rb09", "packed18", "rim" };
    for (size_t i = 0; i < 3; i++) {
        unlink(img);
        snprintf(cmd, sizeof cmd, "./mkfs.filsys -v pdp7 -P %s %s 2>&1", pack[i], img);
        tool_out(cmd, out, sizeof out);
        filsys_detect_t d;
        snprintf(what, sizeof what, "confusion: pdp7 packing %s detected", pack[i]);
        ok(what, filsys_identify_disk(&d, img, 0, FILSYS_SLICE_NONE, NULL,
                                      FILSYS_UNIX, NULL, &why) == 0 &&
                 d.edition == FILSYS_PDP7 && d.packing && !strcmp(d.packing, pack[i]));
        unlink(img);
    }

    /* 11. findfs -s: the skip past a volume found stays on the stride grid. */
    {
        const char *two = "test_matrix_second.img";
        unlink(img);
        int made = mkfs_image(FILSYS_V7, img, 1000, NULL) == 0 &&
                   mkfs_image(FILSYS_V7, two, 1000, NULL) == 0;
        int from = made ? open(two, O_RDONLY) : -1;
        int to = made ? open(img, O_RDWR) : -1;
        made = from >= 0 && to >= 0;
        for (int b = 0; made && b < 1000; b++) {
            uint8_t blk[512];
            made = pread(from, blk, sizeof blk, (off_t)b * 512) == (ssize_t)sizeof blk &&
                   pwrite(to, blk, sizeof blk, (off_t)(1254 + b) * 512) == (ssize_t)sizeof blk;
        }
        if (from >= 0) close(from);
        if (to >= 0) close(to);
        run_fmt(out, sizeof out, "./findfs.filsys -s 418 %s 2>&1", img);
        ok("regression: findfs -s finds a second volume on the stride",
           made && strstr(out, "at block 0 ") != NULL &&
           strstr(out, "at block 1254 ") != NULL);
        unlink(two);
        unlink(img);
    }

    /* 12. Where the class fixes no block size, the one probed is reported:
     * findfs reckons a volume's end as fsize * blocksize. */
    static const struct { int ed; const char *name; } sized[] = {
        { FILSYS_SVR2, "sysvr2" }, { FILSYS_SVR4, "sysvr4" },
        { FILSYS_UFS1, "ufs1" },   { FILSYS_UFS2, "ufs2" },
    };
    for (size_t i = 0; i < sizeof sized / sizeof sized[0]; i++) {
        unlink(img);
        struct stat st;
        filsys_detect_t d;
        int made = mkfs_image(sized[i].ed, img, 2000, NULL) == 0 &&
                   stat(img, &st) == 0 &&
                   filsys_identify_disk(&d, img, 0, FILSYS_SLICE_NONE, NULL,
                                        FILSYS_UNIX, NULL, &why) == 0;
        uint64_t len = made ? (uint64_t)d.fsize * d.blocksize : 0;
        snprintf(what, sizeof what, "regression: %s detected with its block size", sized[i].name);
        ok(what, made && len <= (uint64_t)st.st_size && len > (uint64_t)st.st_size / 2);
        unlink(img);
    }
}

/* filsys_choose_codec: a file's words as text, as 4-byte slots and packed.
 * The last two give back every byte of a whole number of words, and a file
 * written in one reads in the others as the same words. */
static filsys_t *codec_open(const char *img, const char *packing, const char *codec,
                            int readonly) {
    filsys_t *fs = NULL;
    if (filsys_open(&fs, FILSYS_PDP7, img, readonly, 0, 0, 0, packing))
        return NULL;
    if (filsys_choose_codec(fs, codec)) {
        filsys_close(fs);
        return NULL;
    }
    return fs;
}

/* Word i of the pattern: all 18 bits are used. */
static uint32_t codec_word(uint32_t i) {
    return i == 0 ? 0777777 : (i * 2654435761u) & 0777777;
}

static void codec_fill(uint8_t *buf, int raw, uint32_t words) {
    memset(buf, 0, (size_t)words * 4);
    for (uint32_t i = 0; i < words; i++)
        if (raw)
            bo_put18packed(buf, i, codec_word(i));
        else
            bo_le.put32(buf + 4 * i, codec_word(i));
}

static int codec_holds(filsys_t *fs, const char *path, const uint8_t *want, size_t n) {
    static uint8_t got[8192];
    uint32_t ino = 0;
    filsys_inode_t ip;
    return fs && filsys_lookup(fs, path, &ino, &ip) == 0 && ip.size == n &&
           filsys_read_ino(fs, ino, got, sizeof got, 0) == (ssize_t)n && !memcmp(got, want, n);
}

void pdp7_codec_tests(void) {
    static const char *const packings[] = { "rb09", "packed18", "rim" };
    static uint8_t data[8192], text[2048];
    const char *img = "test_matrix_codec.img";
    char cmd[256], out[1024], what[128];
    enum { WORDS = 1024 };
    for (int p = 0; p < 3; p++) {
        for (int raw = 0; raw < 2; raw++) {
            const char *codec = raw ? "raw18" : "simh32";
            size_t n = raw ? WORDS * 9 / 4 : WORDS * 4;
            unlink(img);
            snprintf(cmd, sizeof cmd, "./mkfs.filsys -v pdp7 -P %s %s >/dev/null 2>&1",
                     packings[p], img);
            tool_out(cmd, out, sizeof out);
            codec_fill(data, raw, WORDS);
            filsys_t *fs = codec_open(img, packings[p], codec, 0);
            uint32_t ino = 0;
            int wrote = fs && filsys_create(fs, "/f", 0644, 0, 0, &ino) == 0 &&
                        filsys_write(fs, "/f", data, n, 0) == (ssize_t)n;
            if (fs)
                wrote = filsys_close(fs) == 0 && wrote;
            fs = codec_open(img, packings[p], codec, 1);
            snprintf(what, sizeof what, "codec %s, %s: every bit comes back", codec, packings[p]);
            ok(what, wrote && codec_holds(fs, "/f", data, n) && filsys_check(fs) == 0);
            if (fs)
                filsys_close(fs);
            /* the same file read as text: the low 7 bits of each half */
            for (uint32_t i = 0; i < WORDS; i++) {
                text[2 * i] = (uint8_t)((codec_word(i) >> 9) & 0x7f);
                text[2 * i + 1] = (uint8_t)(codec_word(i) & 0x7f);
            }
            /* a last word whose low half is 0 ends an odd count of bytes */
            size_t tn = (codec_word(WORDS - 1) & 0x1ff) ? 2 * WORDS : 2 * WORDS - 1;
            fs = codec_open(img, packings[p], "text7", 1);
            snprintf(what, sizeof what, "codec %s, %s: read as text7", codec, packings[p]);
            ok(what, codec_holds(fs, "/f", text, tn));
            if (fs)
                filsys_close(fs);
        }
    }
    /* raw18 sizes of a few words, the padding bits of the last byte clear */
    unlink(img);
    tool_out("./mkfs.filsys -v pdp7 test_matrix_codec.img >/dev/null 2>&1", out, sizeof out);
    filsys_t *fs = codec_open(img, NULL, "raw18", 0);
    int good = fs != NULL;
    for (uint32_t words = 1; good && words <= 9; words++) {
        char path[8];
        uint32_t ino = 0;
        size_t n = (words * 9 + 3) / 4;
        snprintf(path, sizeof path, "/w%u", words);
        codec_fill(data, 1, words);
        good = filsys_create(fs, path, 0644, 0, 0, &ino) == 0 &&
               filsys_write(fs, path, data, n, 0) == (ssize_t)n &&
               filsys_chmod(fs, path, 0600) == 0 &&     /* the inode rewritten */
               codec_holds(fs, path, data, n);
    }
    ok("codec raw18: 1 to 9 words keep their size", good);
    if (fs)
        filsys_close(fs);
    /* simh32 will not cut a value to fit */
    fs = codec_open(img, NULL, "simh32", 0);
    uint32_t ino = 0;
    static const uint8_t big[4] = { 0, 0, 4, 0 };       /* 01000000 */
    ok("codec simh32: a value over 18 bits is refused",
       fs && filsys_create(fs, "/big", 0644, 0, 0, &ino) == 0 &&
       filsys_write(fs, "/big", big, sizeof big, 0) == -EINVAL &&
       filsys_write(fs, "/big", big + 2, 1, 6) == -EINVAL &&
       filsys_check(fs) == 0);
    ok("codec: an unknown name is refused", fs && filsys_choose_codec(fs, "six") == -EINVAL);
    if (fs)
        filsys_close(fs);
    unlink(img);
    tool_out("./mkfs.filsys -v v7 test_matrix_codec.img 2000 >/dev/null 2>&1", out, sizeof out);
    fs = NULL;
    ok("codec: the PDP-7 only",
       filsys_open(&fs, FILSYS_V7, img, 1, 0, 0, 0, NULL) == 0 &&
       filsys_choose_codec(fs, "raw18") == -EINVAL);
    if (fs)
        filsys_close(fs);
    unlink(img);
}
