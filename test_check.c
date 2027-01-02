/* test_check.c - test_matrix: fsck: icheck order, linked directories, free lists, bad blocks.
 *
 * SPDX-License-Identifier: ISC */
#include "test_matrix.h"
static int scan_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    uint64_t first = (uint64_t)off / scan_bsize, last = ((uint64_t)off + n - 1) / scan_bsize;
    if ((first <= scan_bad_a && scan_bad_a <= last) || (first <= scan_bad_b && scan_bad_b <= last))
        return -EIO;
    return filsys_io_file.read(fs, buf, n, off);
}
static const filsys_io_t scan_io = { scan_read, NULL, NULL, NULL };

/* V7 and 32V: the free list is rebuilt in the order of their icheck -s
 * (icheck.c, makefree), as a native repair of the Bostic V7 and 32V disks
 * showed; mkfs writes their s_m/s_n defaults (3, 500); the totals are right
 * (icheck's s_tfree is one too high and its s_tinode 0); and the last block,
 * which icheck never frees when fsize-1 is a multiple of s_n, is free. */
static uint32_t ick_get32(const uint8_t *b, int pdp) {
    return pdp ? ((uint32_t)b[1] << 24 | (uint32_t)b[0] << 16 | (uint32_t)b[3] << 8 | b[2])
               : ((uint32_t)b[3] << 24 | (uint32_t)b[2] << 16 | (uint32_t)b[1] << 8 | b[0]);
}
static int ick_check(const char *ed, int pdp, const char *mopt, uint32_t fsize) {
    const char *img = "test_matrix_icheck.img";
    char cmd[512], out[4096];
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v %s %s %s %u >/dev/null 2>&1; "
             "./fsck.filsys -v %s -s -y %s >/dev/null 2>&1; ./fsck.filsys -n -v %s %s 2>&1",
             ed, mopt, img, fsize, ed, img, ed, img);
    tool_out(cmd, out, sizeof out);
    if (!strstr(out, "errors=0") || !strstr(out, "missing=0"))
        return 0;
    FILE *f = fopen(img, "rb");
    if (!f)
        return 0;
    static uint8_t d[2000 * 512];
    size_t got = fread(d, 1, sizeof d, f);
    fclose(f);
    if (got < (size_t)fsize * 512)
        return 0;
    /* the superblock: PDP-11 V7 packing, or 32V's 4-byte alignment */
    const uint8_t *sb = d + 512;
    int fs_o = pdp ? 2 : 4, nf_o = pdp ? 6 : 8, fr_o = pdp ? 8 : 12, tm_o = pdp ? 414 : 420;
    uint32_t isize = sb[0] | sb[1] << 8;
    int m = sb[tm_o + 10] | sb[tm_o + 11] << 8, n = sb[tm_o + 12] | sb[tm_o + 13] << 8;
    uint32_t tfree = ick_get32(sb + tm_o + 4, pdp);
    uint32_t tinode = sb[tm_o + 8] | sb[tm_o + 9] << 8;
    if (ick_get32(sb + fs_o, pdp) != fsize)
        return 0;
    /* the free blocks in the order alloc() takes them */
    static uint32_t walk[2000];
    uint32_t nwalk = 0;
    int nfree = (int16_t)(sb[nf_o] | sb[nf_o + 1] << 8);
    uint32_t cache[50];
    for (int i = 0; i < nfree && i < 50; i++)
        cache[i] = ick_get32(sb + fr_o + 4 * i, pdp);
    while (nfree > 0 && nwalk < 2000) {
        uint32_t b = cache[--nfree];
        if (b == 0)
            break;
        walk[nwalk++] = b;
        if (nfree == 0) {
            const uint8_t *c = d + (size_t)b * 512;
            nfree = pdp ? (int16_t)(c[0] | c[1] << 8) : (int)ick_get32(c, 0);
            for (int i = 0; i < nfree && i < 50; i++)
                cache[i] = ick_get32(c + (pdp ? 2 : 4) + 4 * i, pdp);
        }
    }
    /* icheck's order over the same blocks: alloc() takes them in reverse */
    static uint8_t isfree[2000];
    memset(isfree, 0, sizeof isfree);
    for (uint32_t i = 0; i < nwalk; i++)
        isfree[walk[i]] = 1;
    int nn = n, mm = m;
    char flg[500] = {0};
    int adr[500];
    for (int j = 0, i = 0; j < nn; j++) {
        while (flg[i])
            i = (i + 1) % nn;
        adr[j] = i + 1;
        flg[i] = 1;
        i = (i + mm) % nn;
    }
    static uint32_t order[2000];
    uint32_t norder = 0;
    uint32_t dd = fsize - 1;
    while (dd % (uint32_t)nn)
        dd++;
    if (dd == fsize - 1 && isfree[dd])
        order[norder++] = dd;
    for (; dd > 0; dd -= (uint32_t)nn)
        for (int i = 0; i < nn; i++) {
            if (dd < (uint32_t)adr[i])
                continue;
            uint32_t b = dd - (uint32_t)adr[i];
            if (b >= isize && b < fsize && isfree[b])
                order[norder++] = b;
        }
    if (norder != nwalk)
        return 0;
    for (uint32_t i = 0; i < nwalk; i++)
        if (walk[i] != order[norder - 1 - i])
            return 0;
    uint32_t maxino = (isize - 2) * 8, used = 0;
    for (uint32_t ino = 1; ino <= maxino; ino++) {
        const uint8_t *ip = d + 1024 + (size_t)(ino - 1) * 64;
        if (ip[0] | ip[1])
            used++;
    }
    unlink(img);
    return tfree == nwalk && tinode == maxino - used &&
           (strcmp(mopt, "") ? (m == 1 && n == 1) : (m == 3 && n == 500)) &&
           isfree[fsize - 1];
}

void icheck_order_tests(void) {
    ok("v7: mkfs writes s_m 3, s_n 500; -s lays the free list in icheck's order, totals right",
       ick_check("v7", 1, "", 2000));
    ok("32v: the same, and its s_tfree/s_tinode are written",
       ick_check("32v", 0, "", 2000));
    ok("v7 with s_n 1: the last block, which icheck never frees, is free",
       ick_check("v7", 1, "-m 1 -n 1", 2000));
    ok("v7 with fsize-1 a multiple of 500: the last block is free",
       ick_check("v7", 1, "", 1501));
}

/* F2-F4 and F8-F9 of docs/comparison.md. */
static int patch_dir_entry(const char *img, filsys_t *fs, const char *dir,
                           const char *from, const char *to) {
    /* Find the 16-byte entry named `from` in `dir`'s first block and rename it
     * in place to `to`, or (to == NULL) clear its inode number: the damage the
     * library itself now refuses to make. */
    uint32_t dino;
    filsys_inode_t dip;
    if (filsys_lookup(fs, dir, &dino, &dip))
        return -1;
    uint64_t pa = 0, pl = 0;
    int type = 0;
    if (filsys_bmap_ino(fs, dino, 0, 512, &pa, &pl, &type) || !pa)
        return -1;
    int fd = open(img, O_RDWR);
    if (fd < 0)
        return -1;
    uint8_t b[512];
    int done = -1;
    if (pread(fd, b, 512, (off_t)pa) == 512) {
        for (int i = 0; i < 512; i += 16)
            if ((b[i] | b[i + 1]) && !strncmp((char *)b + i + 2, from, 14)) {
                if (to) {
                    memset(b + i + 2, 0, 14);
                    memcpy(b + i + 2, to, strlen(to));
                } else {
                    b[i] = b[i + 1] = 0;
                }
                done = pwrite(fd, b, 512, (off_t)pa) == 512 ? 0 : -1;
                break;
            }
    }
    close(fd);
    return done;
}

/* Linked directories (V7 lets the superuser link a directory, and filsys
 * keeps that; README "Hard-linking a directory").  Such a directory has several
 * names but one "..", and only the parent ".." names counts it.  rename moved
 * ".." to the new parent whatever it named, and lowered the old parent, so a
 * name moved out of a parent ".." did not name left one count high and one low
 * (fsck: "too low: unsafe"); rename over an empty directory that had another
 * name freed it under that name; rmdir of the last name lowered the parent that
 * name was in.  Each case is a script the comparison property test found,
 * shrunk to its last operation, run on every directory format. */
void linked_dir_tests(void) {
    static const char *const cases[] = {
        "m/d1 m/d2 m/d2/d2 l/d2/d2,/d1/d1 r/d1/d1,/a",
        "m/d1 m/d2 m/d2/d1 r/d2,/d1/e m/d1/e/b l/d1/e/d1,/d1/e/e r/d1/e/b,/d1/e/e",
        "m/d1 m/d2 l/d1,/d2/a r/d2/a,/a",
        "m/d1 m/d2 m/d1/d1 l/d1/d1,/d2/d2 l/d2/d2,/dd r/dd,/d1/c",
        "m/d1 m/d2 m/d1/e m/b r/d1/e,/d2/c l/b,/d1/b r/d2/c,/d1/b",
        "m/d1 m/d2 l/d1,/d2/c r/d2/c,/d2/dd",
        "m/a m/b m/a/x l/a/x,/b/y d/a/x d/b/y",
    };
    const char *eds[] = { "v6", "v7", "bsd29", "bsd211", "sysvr2", "sysvr4", "xenix" };
    const char *img = "test_matrix_ldir.img";
    char cmd[512], out[4096], what[160];
    for (size_t e = 0; e < sizeof eds / sizeof eds[0]; e++) {
        for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
            filsys_t *fs = NULL;
            unlink(img);
            snprintf(cmd, sizeof cmd, "./mkfs.filsys -v %s %s 4000 >/dev/null 2>&1", eds[e], img);
            tool_out(cmd, out, sizeof out);
            int rcs = 0;
            if (filsys_open(&fs, filsys_edition_by_name(eds[e]), img, 0, 0, 0, 0, NULL) != 0) {
                rcs = -1;
            } else {
                char buf[256];
                snprintf(buf, sizeof buf, "%s", cases[c]);
                char *save = NULL;
                for (char *op = strtok_r(buf, " ", &save); op && rcs == 0; op = strtok_r(NULL, " ", &save)) {
                    char *b = strchr(op + 1, ',');
                    if (b) *b++ = 0;
                    switch (op[0]) {
                    case 'm': rcs = filsys_mkdir(fs, op + 1, 0755, 0, 0); break;
                    case 'l': rcs = filsys_link(fs, op + 1, b); break;
                    case 'r': rcs = filsys_rename(fs, op + 1, b, 0, 0); break;
                    case 'd': rcs = filsys_rmdir(fs, op + 1); break;
                    }
                }
                /* the replaced name's other name (case 5: /b) still a directory */
                if (rcs == 0 && c == 4) {
                    uint32_t ino;
                    filsys_stat_t sb;
                    rcs = filsys_lookup(fs, "/b", &ino, NULL) == 0 &&
                          filsys_stat_ino(fs, ino, &sb) == 0 && S_ISDIR(sb.mode) ? 0 : -1;
                }
                filsys_close(fs);
            }
            snprintf(what, sizeof what, "%s: linked directory case %zu runs and fsck is clean",
                     eds[e], c + 1);
            ok(what, rcs == 0 && fsck_is_clean(eds[e], img));
        }
    }
    unlink(img);
}

/* System V's free list (SVR2 and SVR4): mkfs and fsck -s lay it out as the
 * UNIX PC 3.51 mkfs.c and fsck.c do, AT&T's SVR2 code: s_dinfo[0] and [1] are
 * the gap and cylinder in 512-byte sectors (7 and 400 by default, and when
 * fsck finds them invalid); each cylinder is freed every gap-th block, from the
 * end of the disk down, so allocation runs up from the i-list; and mkfs makes
 * one inode for every four blocks. */
void sysv_freelist_tests(void) {
    const char *a = "test_matrix_svfl_a.img", *b = "test_matrix_svfl_b.img";
    char cmd[512], out[4096];
    uint8_t sa[512], sb[512];
    static uint8_t ia[6000 * 1024], ib[6000 * 1024];
    unlink(a);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v sysvr2 -B 1024 %s 6000 >/dev/null 2>&1", a);
    tool_out(cmd, out, sizeof out);
    int fa = open(a, O_RDONLY);
    int got = fa >= 0 && pread(fa, sa, 512, 512) == 512;
    ok("sysvr2 mkfs: s_dinfo 7 and 400, one inode for every four blocks",
       got && bo_get16le(sa + 424) == 7 && bo_get16le(sa + 426) == 400 &&
       bo_get16le(sa + 0) == 6000 / 64 + 2);
    filsys_t *fs = NULL;
    uint32_t first = 0;
    if (filsys_open(&fs, FILSYS_SVR2, a, 0, 0, 0, 0, NULL) == 0) {
        uint32_t ino;
        filsys_inode_t ip;
        if (filsys_create(fs, "/f", S_IFREG | 0644, 0, 0, &ino) == 0 &&
            filsys_write(fs, "/f", "x", 1, 0) == 1 && filsys_read_inode(fs, ino, &ip) == 0)
            first = ip.addr[0];
        filsys_close(fs);
    }
    /* the root took isize (95); then every third 1K block (gap 7 sectors) */
    ok("sysvr2: allocation runs up the disk from the i-list, at the gap", first == 98);
    if (fa >= 0)
        close(fa);

    /* fsck -s lays down the list mkfs laid: the image comes back the same but
     * for s_time (at 420) and what follows it in the superblock */
    unlink(a);
    tool_out(cmd, out, sizeof out);
    snprintf(cmd, sizeof cmd, "cp %s %s && ./fsck.filsys -s -v sysvr2 %s >/dev/null 2>&1", a, b, b);
    tool_out(cmd, out, sizeof out);
    fa = open(a, O_RDONLY);
    int fb = open(b, O_RDWR);
    got = fa >= 0 && fb >= 0 && pread(fa, ia, sizeof ia, 0) == (ssize_t)sizeof ia &&
          pread(fb, ib, sizeof ib, 0) == (ssize_t)sizeof ib;
    /* the cache's slots past s_nfree (at 8) hold whatever was there: mkfs's
     * last one is the block the root took; they are not part of the list */
    if (got)
        for (uint32_t k = bo_get16le(ia + 512 + 8); k < 50; k++) {
            memset(ia + 512 + 12 + 4 * k, 0, 4);
            memset(ib + 512 + 12 + 4 * k, 0, 4);
        }
    ok("sysvr2 fsck -s rebuilds exactly the free list mkfs laid down",
       got && memcmp(ia, ib, 512 + 420) == 0 && memcmp(ia + 1024, ib + 1024, sizeof ia - 1024) == 0);

    /* s_dinfo zeroed: fsck -s says so and uses 7 and 400, as the 3B1's does */
    memset(sb, 0, 8);
    int z = fb >= 0 && pwrite(fb, sb, 4, 512 + 424) == 4;
    if (fb >= 0)
        close(fb);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -s -v sysvr2 %s >/dev/null 2>&1", b);
    tool_out(cmd, out, sizeof out);
    fb = open(b, O_RDONLY);
    got = z && fb >= 0 && pread(fb, sb, 512, 512) == 512 && pread(fb, ib, sizeof ib, 0) == (ssize_t)sizeof ib;
    ok("sysvr2 fsck -s: an invalid s_dinfo becomes 7 and 400, the same list",
       got && bo_get16le(sb + 424) == 7 && bo_get16le(sb + 426) == 400 &&
       memcmp(ia + 1024, ib + 1024, sizeof ia - 1024) == 0);
    if (fa >= 0)
        close(fa);
    if (fb >= 0)
        close(fb);
    unlink(a);
    unlink(b);
}

void comparison_fix_tests(void) {
    char cmd[512], out[4096];
    const char *img = "test_matrix_cmp.img";
    filsys_t *fs = NULL;
    const char *err = NULL;

    /* F2: V7's kernel never keeps s_tfree/s_tinode, so statfs counts. */
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 4000 >/dev/null 2>&1", img);
    tool_out(cmd, out, sizeof out);
    int wrote = 0;
    int fd = open(img, O_RDWR);
    if (fd >= 0) {   /* s_tfree at 418 (middle-endian), s_tinode at 422 */
        uint8_t w[6] = { 0, 0, 0x34, 0x12, 0x99, 0x09 };
        wrote = pwrite(fd, w, sizeof w, 512 + 418) == (ssize_t)sizeof w;
        close(fd);
    }
    filsys_statfs_t st;
    memset(&st, 0, sizeof st);
    int sok = filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0 &&
              filsys_statfs(fs, &st) == 0;
    if (fs) { filsys_close(fs); fs = NULL; }
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    char want[64];
    snprintf(want, sizeof want, "free blocks=%llu ", (unsigned long long)st.bfree);
    ok("v7 statfs counts free blocks instead of trusting a stale s_tfree",
       wrote && sok && st.bfree != 0x1234 && strstr(out, want) != NULL);

    /* F8: s_tinode stays right when inodes are freed into a full cache. */
    {
        int tok = 1;
        const char *eds[] = { "sysvr2", "sysvr4" };
        for (int e = 0; e < 2; e++) {
            unlink(img);
            snprintf(cmd, sizeof cmd, "./mkfs.filsys -v %s %s 8000 >/dev/null 2>&1", eds[e], img);
            tool_out(cmd, out, sizeof out);
            if (filsys_open(&fs, filsys_edition_by_name(eds[e]), img, 0, 0, 0, 0, NULL) != 0) {
                tok = 0;
                continue;
            }
            char nm[32];
            for (int i = 0; i < 160; i++) {
                snprintf(nm, sizeof nm, "/f%d", i);
                filsys_create(fs, nm, 0644, 0, 0, NULL);
            }
            for (int i = 0; i < 160; i++) {
                snprintf(nm, sizeof nm, "/f%d", i);
                filsys_unlink(fs, nm, 0);
            }
            filsys_close(fs);
            fs = NULL;
            snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v %s %s 2>&1", eds[e], img);
            tool_out(cmd, out, sizeof out);
            if (!strstr(out, "errors=0"))
                tok = 0;
        }
        ok("s_tinode counts inodes freed into a full cache (sysvr2, sysvr4)", tok);
    }
    /* ... and preen corrects a wrong total, as System V fsck does */
    {
        unlink(img);
        snprintf(cmd, sizeof cmd, "./mkfs.filsys -v sysvr2 %s 8000 >/dev/null 2>&1", img);
        tool_out(cmd, out, sizeof out);
        int pfd = open(img, O_RDWR);
        int pw = 0;
        if (pfd >= 0) {   /* s_tinode at 436 (little-endian sysvr2) */
            uint8_t w[2] = { 0x10, 0 };
            pw = pwrite(pfd, w, 2, 512 + 436) == 2;
            close(pfd);
        }
        snprintf(cmd, sizeof cmd, "./fsck.filsys -p -f -v sysvr2 %s 2>&1", img);
        tool_out(cmd, out, sizeof out);
        int said = strstr(out, "superblock totals corrected") != NULL;
        snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v sysvr2 %s 2>&1", img);
        tool_out(cmd, out, sizeof out);
        ok("fsck -p corrects a wrong s_tinode", pw && said && strstr(out, "errors=0"));
    }

    /* F9: named pipes where the edition has the type, EPERM where it has not */
    {
        const char *eds[] = { "sysiii", "sysvr2", "sysvr4", "xenix", "coherent", "v7" };
        int fok = 1;
        for (int e = 0; e < 6; e++) {
            unlink(img);
            snprintf(cmd, sizeof cmd, "./mkfs.filsys -v %s %s 4000 >/dev/null 2>&1", eds[e], img);
            tool_out(cmd, out, sizeof out);
            if (filsys_open(&fs, filsys_edition_by_name(eds[e]), img, 0, 0, 0, 0, NULL) != 0) {
                fok = 0;
                continue;
            }
            int rc = filsys_mknod(fs, "/p", S_IFIFO | 0644, 0, 0, 0);
            filsys_stat_t sb;
            uint32_t pino = 0;
            memset(&sb, 0, sizeof sb);
            int isv7 = e == 5;
            if (isv7)
                fok &= rc == -EPERM;
            else
                fok &= rc == 0 && filsys_lookup(fs, "/p", &pino, NULL) == 0 &&
                       filsys_stat_ino(fs, pino, &sb) == 0 && S_ISFIFO(sb.mode) &&
                       filsys_unlink(fs, "/p", 0) == 0;
            filsys_close(fs);
            fs = NULL;
            snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v %s %s 2>&1", eds[e], img);
            tool_out(cmd, out, sizeof out);
            fok &= strstr(out, "errors=0") != NULL;
        }
        ok("mkfifo on System III/V, Xenix and Coherent; EPERM on V7", fok);
    }

    /* F4: path calls refuse what would corrupt the volume. */
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 4000 >/dev/null 2>&1", img);
    tool_out(cmd, out, sizeof out);
    if (filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        filsys_create(fs, "/a", 0644, 0, 0, NULL);
        filsys_create(fs, "/b", 0644, 0, 0, NULL);
        filsys_create(fs, "/f", 0644, 0, 0, NULL);
        filsys_mkdir(fs, "/d", 0755, 0, 0);
        ok("link onto an existing name is EEXIST", filsys_link(fs, "/a", "/b") == -EEXIST);
        ok("rename into a regular file is ENOTDIR", filsys_rename(fs, "/a", "/f/x", 0, 0) == -ENOTDIR);
        ok("rmdir of d/. is EINVAL", filsys_rmdir(fs, "/d/.") == -EINVAL);
        ok("rename of d/. is EINVAL", filsys_rename(fs, "/d/.", "/e", 0, 0) == -EINVAL);
        ok("truncate of a directory is EISDIR", filsys_truncate(fs, "/d", 0) == -EISDIR);
        ok("write into a directory is EISDIR", filsys_write(fs, "/d", "x", 1, 0) == -EISDIR);
        ok("unlink of a directory is EISDIR", filsys_unlink(fs, "/d", 0) == -EISDIR);
        ok("rename of a missing name to itself is ENOENT", filsys_rename(fs, "/nx", "/nx", 0, 0) == -ENOENT);
        ok("rename of a name to itself is a no-op", filsys_rename(fs, "/a", "/a", 0, 0) == 0);
        /* the refusals above must not stop rename moving a directory, which
         * drops the old name of a directory as unlink may not */
        filsys_mkdir(fs, "/d/sub", 0755, 0, 0);
        /* OB-18: 2.11BSD's rename leaves the parent one link high when it
         * replaces a directory, and its rmdir then refuses the emptied
         * parent; here the parent ends right and empties */
        filsys_mkdir(fs, "/q", 0755, 0, 0);
        filsys_mkdir(fs, "/q/x", 0755, 0, 0);
        filsys_mkdir(fs, "/q/y", 0755, 0, 0);
        ok("a directory renamed over an empty one leaves the parent's count right",
           filsys_rename(fs, "/q/x", "/q/y", 0, 0) == 0 &&
           filsys_rmdir(fs, "/q/y") == 0 && filsys_rmdir(fs, "/q") == 0);
        ok("a directory still renames, across parents too",
           filsys_rename(fs, "/d", "/e", 0, 0) == 0 &&
           filsys_mkdir(fs, "/p", 0755, 0, 0) == 0 &&
           filsys_rename(fs, "/e/sub", "/p/sub", 0, 0) == 0 &&
           filsys_rmdir(fs, "/p/sub") == 0 && filsys_rmdir(fs, "/p") == 0);
        filsys_close(fs);
        fs = NULL;
    }
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("after the refused calls the volume is clean", strstr(out, "errors=0") != NULL);

    /* F3: two entries of one name in a directory (made by hand: "b" -> "a"). */
    int patched = -1;
    if (filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        patched = patch_dir_entry(img, fs, "/", "b", "a");
        filsys_close(fs);
        fs = NULL;
    }
    tool_out(cmd, out, sizeof out);
    ok("fsck reports a name that appears twice in a directory",
       patched == 0 && strstr(out, "name \"a\" appears more than once"));

    /* F3: a directory cut off from the root (its entry cleared by hand). */
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 4000 >/dev/null 2>&1", img);
    tool_out(cmd, out, sizeof out);
    patched = -1;
    if (filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        filsys_mkdir(fs, "/d", 0755, 0, 0);
        filsys_mkdir(fs, "/d/s", 0755, 0, 0);
        patched = patch_dir_entry(img, fs, "/", "d", NULL);
        filsys_close(fs);
        fs = NULL;
    }
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("fsck reports directories not reachable from the root",
       patched == 0 && strstr(out, "is not reachable from the root"));
    unlink(img);
}

/* Three finds from the real images in prebsd (2026-12-03). */
void real_image_detect_tests(void) {
    char cmd[1024], out[8192];

    /* Coherent ends its free chain with a block whose count is 0 (coh.386/fs2.c
     * bfree); the probe refused that, so no Coherent 4.10 floppy was found.
     * mkfs now writes the same end, the probe accepts it, and the allocator
     * stops there: fill the disk, then fsck. */
    const char *ci = "test_matrix_coh.img";
    unlink(ci);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v coherent %s 2880 >/dev/null 2>&1 && ./findfs.filsys %s 2>&1", ci, ci);
    tool_out(cmd, out, sizeof out);
    ok("coherent: findfs finds a filesystem whose chain ends in a 0-count block",
       strstr(out, "Coherent filesystem at block 0") != NULL);
    int chain_end0 = 0;
    int fd = open(ci, O_RDONLY);
    if (fd >= 0) {
        uint8_t b[512];
        if (pread(fd, b, 512, 512) == 512) {
            uint32_t head = (uint32_t)(b[8] | b[9] << 8) << 16 | (uint32_t)(b[10] | b[11] << 8);
            for (int hops = 0; head && hops < 100; hops++) {
                if (pread(fd, b, 512, (off_t)head * 512) != 512)
                    break;
                if ((b[0] | b[1] << 8) == 0) { chain_end0 = 1; break; }
                head = (uint32_t)(b[2] | b[3] << 8) << 16 | (uint32_t)(b[4] | b[5] << 8);
            }
        }
        close(fd);
    }
    ok("coherent: mkfs ends the chain as Coherent's bfree does", chain_end0);
    filsys_t *fs = NULL;
    const char *err = NULL;
    int full = 0;
    if (filsys_open_arch(&fs, FILSYS_COHERENT, ci, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        static char big[512 * 32];
        memset(big, 'c', sizeof big);
        uint32_t ino;
        for (int i = 0; i < 400 && !full; i++) {
            char nm[32];
            snprintf(nm, sizeof nm, "/f%d", i);
            if (filsys_create(fs, nm, 0644, 0, 0, &ino) != 0) { full = 1; break; }
            if (filsys_write(fs, nm, big, sizeof big, 0) != (ssize_t)sizeof big) full = 1;
        }
        filsys_close(fs);
    }
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", ci);
    tool_out(cmd, out, sizeof out);
    ok("coherent: filled to ENOSPC through the 0-count end, fsck clean",
       full && strstr(out, "errors=0") && strstr(out, "dup=0"));
    unlink(ci);

    /* findfs jumped to the end of a filesystem it found and then stepped one
     * block further, so a filesystem starting right there (System V R2's /usr
     * after its root) was never probed. */
    const char *a = "test_matrix_adj.img", *b2 = "test_matrix_adj2.img";
    unlink(a); unlink(b2);
    snprintf(cmd, sizeof cmd,
             "./mkfs.filsys -v v7 %s 1000 >/dev/null 2>&1 && ./mkfs.filsys -v v7 %s 1000 >/dev/null 2>&1",
             a, b2);
    tool_out(cmd, out, sizeof out);
    int joined = append_file(b2, a) == 0;
    snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1", a);
    tool_out(cmd, out, sizeof out);
    ok("findfs finds a filesystem that starts where the one before it ends",
       joined && strstr(out, "at block 0 ") && strstr(out, "at block 1000 "));
    unlink(a); unlink(b2);

    /* It kept 256 candidates and dropped the rest without a word. */
    unlink(a); unlink(b2);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 100 >/dev/null 2>&1", a);
    tool_out(cmd, out, sizeof out);
    int appended = 0;
    while (appended < 300 && append_file(a, b2) == 0)
        appended++;
    snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1", b2);
    int count = 0;
    for (const char *p = tool_says(cmd); p; p = strchr(p, '\n'), p = p ? p + 1 : NULL)
        count += !strncmp(p, "found a ", 8);
    ok("findfs reports more than 256 filesystems", appended == 300 && count == 300);
    unlink(a); unlink(b2);

    /* simh grows a disk file only as far as the guest wrote: a filesystem may
     * run a few blocks past the end of its file.  Those read as zeros; a
     * superblock claiming much more than the file is still refused. */
    const char *s = "test_matrix_short.img";
    unlink(s);
    snprintf(cmd, sizeof cmd,
             "./mkfs.filsys -v v7 %s 2000 >/dev/null 2>&1", s);
    tool_out(cmd, out, sizeof out);
    int cut = set_size(s, 1999 * 512) == 0;
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", s);
    tool_out(cmd, out, sizeof out);
    ok("a file one block short of its filesystem opens", cut && strstr(out, "used blocks=") != NULL);
    cut = set_size(s, 1000 * 512) == 0;
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", s);
    tool_out(cmd, out, sizeof out);
    ok("a file half the size of its filesystem is refused", cut && strstr(out, "used blocks=") == NULL);
    unlink(s);
}

void mkfs_badblock_tests(void) {
    const char *img = "test_matrix_bad.img", *lst = "test_matrix_bad.lst";
    char cmd[512], out[4096];
    FILE *f = fopen(lst, "w");
    if (f) {
        fputs("# from badblocks\n300\n301\n302\n\n400   # a comment\n300\n", f);
        fclose(f);
    }
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 -l %s %s 2000 2>&1; ./fsck.filsys -n -v v7 %s 2>&1", lst, img, img);
    tool_out(cmd, out, sizeof out);
    ok("mkfs -l: the list is read and the filesystem is clean", strstr(out, "errors=0") && strstr(out, "dup=0"));

    filsys_t *fs = NULL;
    const char *err = NULL;
    filsys_stat_t st;
    memset(&st, 0, sizeof st);
    int filled = 0;
    if (filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        filsys_stat_ino(fs, 1, &st);
        /* fill the disk: no data may land on a bad block (fsck below would see
         * the block owned twice) */
        static char big[512 * 64];
        memset(big, 'x', sizeof big);
        uint32_t ino;
        for (int i = 0; i < 200; i++) {
            char nm[32];
            snprintf(nm, sizeof nm, "/fill%d", i);
            if (filsys_create(fs, nm, 0644, 0, 0, &ino) != 0)
                break;
            if (filsys_write(fs, nm, big, sizeof big, 0) != (ssize_t)sizeof big)
                break;
            filled++;
        }
        filsys_close(fs);
    }
    ok("mkfs -l: inode 1 holds the 4 distinct blocks", st.size == 4 * 512);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("mkfs -l: a full disk never reuses a bad block", filled > 0 && strstr(out, "dup=0") && strstr(out, "errors=0"));

    f = fopen(lst, "w");
    if (f) { fputs("5\n", f); fclose(f); }
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 -l %s %s 2000 2>&1", lst, img);
    tool_out(cmd, out, sizeof out);
    ok("mkfs -l: a bad block in the i-list is refused", strstr(out, "i-list") != NULL);
    f = fopen(lst, "w");
    if (f) { fputs("300\nfoo\n", f); fclose(f); }
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 -l %s %s 2000 2>&1", lst, img);
    tool_out(cmd, out, sizeof out);
    ok("mkfs -l: a malformed list names its file and line", strstr(out, lst) && strstr(out, ":2"));
    f = fopen(lst, "w");
    if (f) { fputs("300\n", f); fclose(f); }
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v6 -l %s %s 2000 2>&1", lst, img);
    tool_out(cmd, out, sizeof out);
    ok("mkfs -l: an edition with no bad-block inode refuses it", strstr(out, "no bad-block inode") != NULL);

    /* -o counts 512-byte blocks whatever the filesystem's own block size */
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v8 -o 64 %s 2000 2>&1", img);
    tool_out(cmd, out, sizeof out);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v8 -o 64 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    struct stat ost;
    ok("mkfs, fsck -o: 512-byte blocks on a 1 KB-block filesystem",
       strstr(out, "errors=0") && stat(img, &ost) == 0 && ost.st_size == 64 * 512 + 2000 * 1024);

    /* -c: a scan through a transport that cannot read two blocks */
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    filsys_mkfs_opts_t o;
    memset(&o, 0, sizeof o);
    o.blocks = 2000;
    o.scan = 1;
    o.bsize = 0;
    scan_bsize = 1024;
    scan_bad_a = 700;
    scan_bad_b = 1500;
    uint64_t w = 0;
    filsys_io_t io = scan_io;
    io.write = filsys_io_file.write;
    int made = fd >= 0 && ftruncate(fd, 2000 * 1024) == 0 &&
               filsys_mkfs(FILSYS_BSD211, &io, fd, 0, &o, &w, &err) == 0;
    if (fd >= 0)
        close(fd);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v bsd211 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("mkfs -c: unreadable blocks found by the scan, filesystem clean",
       made && strstr(out, "errors=0") && strstr(out, "dup=0"));
    fs = NULL;
    memset(&st, 0, sizeof st);
    if (filsys_open_arch(&fs, FILSYS_BSD211, img, 1, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        filsys_stat_ino(fs, 1, &st);
        filsys_close(fs);
    }
    ok("mkfs -c: inode 1 holds the two unreadable blocks", st.size == 2 * 1024);
    unlink(img);
    unlink(lst);
}

/* Make an image, create /n, return its inode number (0 on failure). */
static uint32_t make_with_file(const char *ed, int edition, const char *img, const char *extra) {
    char cmd[256], out[1024];
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v %s %s %s 2000 2>&1", ed, extra, img);
    tool_out(cmd, out, sizeof out);
    filsys_t *fs = NULL;
    const char *err = NULL;
    uint32_t ino = 0;
    if (filsys_open_arch(&fs, edition, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        if (filsys_create(fs, "/n", 0644, 0, 0, &ino))
            ino = 0;
        filsys_close(fs);
    }
    return ino;
}

static void set_mode(const char *img, off_t ilist, uint32_t ino, uint16_t mode) {
    int fd = open(img, O_RDWR);
    uint8_t m[2] = { (uint8_t)mode, (uint8_t)(mode >> 8) };
    if (fd >= 0) {
        if (pwrite(fd, m, 2, ilist + (off_t)(ino - 1) * 64) != 2) {}
        close(fd);
    }
}

/* The clean marks as their kernels keep them, Xenix named files, and the
 * 512-byte Xenix filsys cannot read. */
void sysv_xenix_state_tests(void) {
    char cmd[256], out[4096];
    const char *img = "test_matrix_state.img";
    uint8_t sb[1024];

    /* SVR4: clean is s_state + s_time == FsOKAY (s5vfsops.c), after mkfs and
     * after a write. */
    uint32_t ino = make_with_file("sysvr4", FILSYS_SVR4, img, "-B 1024");
    int fd = open(img, O_RDONLY);
    int r4 = ino && fd >= 0 && pread(fd, sb, 512, 512) == 512;
    uint32_t st = bo_get32le(sb + 500), tm = bo_get32le(sb + 420);
    if (fd >= 0) close(fd);
    ok("sysvr4: a closed volume has s_state + s_time == FsOKAY",
       r4 && st + tm == 0x7c269d38u && st != 0x7c269d38u);
    snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("sysvr4: the kernel's clean mark is recognised as R4", strstr(out, "sysvr4") != NULL);

    /* Xenix: s_clean 0106 when closed; IFNAM accepted */
    ino = make_with_file("xenix", FILSYS_XENIX, img, "");
    fd = open(img, O_RDONLY);
    int xr = ino && fd >= 0 && pread(fd, sb, 1024, 1024) == 1024;
    if (fd >= 0) close(fd);
    ok("xenix: s_clean is 0106 after a clean close", xr && sb[644] == 0106);
    set_mode(img, 2048, ino, 0050000 | 0644);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v xenix %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("xenix: a named file (IFNAM) is a known type", strstr(out, "errors=0") && !strstr(out, "unknown type"));
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v xenix %s 2>&1", img);
    fd = open(img, O_RDWR);
    uint8_t one[4] = { 1, 0, 0, 0 };
    if (fd >= 0) {
        if (pwrite(fd, one, 4, 1024 + 1020) != 4) {}
        close(fd);
    }
    filsys_t *fs = NULL;
    const char *err = NULL;
    int rc = filsys_open_arch(&fs, FILSYS_XENIX, img, 1, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err);
    if (rc == 0) filsys_close(fs);
    ok("xenix: 512-byte blocks (s_type 1) are refused, not misread", rc != 0);
    snprintf(cmd, sizeof cmd, "./findfs.filsys -V %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("xenix: findfs says why it cannot read 512-byte Xenix", strstr(out, "512-byte-block Xenix") != NULL);

    /* V7: 050000 is no type of V7's; multiplexed files are */
    ino = make_with_file("v7", FILSYS_V7, img, "");
    set_mode(img, 1024, ino, 0050000 | 0644);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("v7: mode 050000 is an unknown type", strstr(out, "unknown type") != NULL);
    unlink(img);
}

/* fsck -l and -c: bad blocks added to a live filesystem. */
static uint32_t fsck_bad_blk;
static int fsck_scan_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    uint64_t first = (uint64_t)off / 512, last = ((uint64_t)off + n - 1) / 512;
    if (first <= fsck_bad_blk && fsck_bad_blk <= last)
        return -EIO;
    return filsys_io_file.read(fs, buf, n, off);
}

void fsck_badblock_tests(void) {
    const char *img = "test_matrix_fbad.img", *lst = "test_matrix_fbad.lst";
    char cmd[512], out[4096];
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 2000 >/dev/null 2>&1", img);
    tool_out(cmd, out, sizeof out);
    /* a file that owns some blocks */
    filsys_t *fs = NULL;
    const char *err = NULL;
    uint32_t fino = 0;
    static char data[512 * 4];
    memset(data, 'd', sizeof data);
    if (filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        if (filsys_create(fs, "/f", 0644, 0, 0, &fino) == 0)
            (void)filsys_write(fs, "/f", data, sizeof data, 0);
        filsys_close(fs);
    }
    filsys_edition_t e;
    memset(&e, 0, sizeof e);
    e.desc = filsys_getformat(FILSYS_V7);
    filsys_inode_t fip;
    uint32_t owned = 0;
    if (filsys_fl_alloc(&e, &e.desc) == 0 && v7fs_open(&e, img, 1, &e.desc, 0) == 0) {
        if (e.desc.ops->inode->read_inode(&e, fino, &fip) == 0)
            owned = fip.addr[0];
        v7fs_close(&e);
    }
    filsys_fl_free(&e);

    FILE *f = fopen(lst, "w");
    if (f) {
        fprintf(f, "1900\n1901\n%u\n", owned);
        fclose(f);
    }
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 -l %s %s 2>&1", lst, img);
    tool_out(cmd, out, sizeof out);
    ok("fsck -n -l: says what it would do, and names the file's inode",
       strstr(out, "1900 would go into") && strstr(out, "belongs to inode"));
    snprintf(cmd, sizeof cmd, "./fsck.filsys -y -v v7 -l %s %s 2>&1; echo rc=$?", lst, img);
    tool_out(cmd, out, sizeof out);
    ok("fsck -y -l: free blocks taken, an owned one refused (exit 1)",
       strstr(out, "1900 goes into") && strstr(out, "1901 goes into") && strstr(out, "rc=1"));
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("fsck -l: the filesystem is clean afterwards", strstr(out, "errors=0") && strstr(out, "dup=0"));
    char back[sizeof data];
    fs = NULL;
    int same = 0;
    if (filsys_open_arch(&fs, FILSYS_V7, img, 1, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        same = filsys_read(fs, "/f", back, sizeof back, 0) == (ssize_t)sizeof back &&
               !memcmp(back, data, sizeof data);
        filsys_close(fs);
    }
    ok("fsck -l: the file owning a listed block is untouched", same);

    /* -c: a scan through a transport that cannot read block 1700 */
    memset(&e, 0, sizeof e);
    e.desc = filsys_getformat(FILSYS_V7);
    filsys_check_t rep;
    int rc = -99;
    fsck_bad_blk = 1700;
    filsys_io_t io = { fsck_scan_read, NULL, NULL, NULL };
    if (filsys_fl_alloc(&e, &e.desc) == 0 && v7fs_open(&e, img, 0, &e.desc, 0) == 0) {
        io.write = e.io->write;
        e.io = &io;
        rc = filsys_add_badblocks(&e, NULL, 0, 1, 0, &rep);
        e.io = &filsys_io_file;
        v7fs_close(&e);
    }
    filsys_fl_free(&e);
    ok("fsck -c: the unreadable block is taken", rc == 0 && rep.used_blocks == 1);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("fsck -c: clean afterwards", strstr(out, "errors=0") && strstr(out, "dup=0"));
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v6 -c %s 2>&1; echo rc=$?", img);
    tool_out(cmd, out, sizeof out);
    ok("fsck -c: V6 (no bad-block inode) refuses", strstr(out, "no bad-block inode") != NULL);
    unlink(img);
    unlink(lst);
}

/* filsys_set_report: the check's lines go where they are sent and nowhere
 * else, and what is counted does not depend on where. */
typedef struct {
    size_t len;
    char text[4096];
} heard_t;

static void hear(void *arg, const char *text) {
    heard_t *h = arg;
    size_t n = strlen(text);
    if (n < sizeof h->text - h->len) {
        memcpy(h->text + h->len, text, n + 1);
        h->len += n;
    }
}

void report_sink_tests(void) {
    char cmd[256], out[1024];
    const char *img = "test_matrix_sink.img", *cap = "test_matrix_sink.out";
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 2000 >/dev/null 2>&1", img);
    tool_out(cmd, out, sizeof out);
    filsys_t *fs = NULL;
    const char *err = NULL;
    uint32_t ino = 0;
    if (filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        (void)filsys_create(fs, "/f", 0644, 0, 0, &ino);
        filsys_close(fs);
    }
    ok("report sink: a file to damage", ino != 0);
    set_mode(img, 1024, ino, 0);        /* a name for a free inode */

    static heard_t heard;
    memset(&heard, 0, sizeof heard);
    filsys_check_t with, without;
    memset(&with, 0, sizeof with);
    memset(&without, 0, sizeof without);
    int heard_rc = -99, silent_rc = -99;
    long printed = -1;
    fs = NULL;
    if (filsys_open_arch(&fs, FILSYS_V7, img, 1, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        fflush(stdout);
        int keep = dup(1);
        int fd = open(cap, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (keep >= 0 && fd >= 0 && dup2(fd, 1) >= 0) {
            filsys_set_report(fs, hear, &heard);
            heard_rc = filsys_invariants(fs, &with);
            filsys_set_report(fs, NULL, NULL);
            silent_rc = filsys_invariants(fs, &without);
            (void)filsys_check(fs);
            fflush(stdout);
            printed = (long)lseek(fd, 0, SEEK_END);
            dup2(keep, 1);
        }
        if (fd >= 0) close(fd);
        if (keep >= 0) close(keep);
        filsys_close(fs);
    }
    ok("report sink: the lines reach the sink", strstr(heard.text, "free inode") != NULL);
    ok("report sink: nothing goes to stdout", printed == 0);
    ok("report sink: NULL drops them, the count is the same",
       heard_rc == -1 && silent_rc == -1 && with.errors && with.errors == without.errors);
    unlink(img);
    unlink(cap);
}
